"""Fetches the files that get a game's motion data out of it: the d4r release this was tested with, from d4r's own page.
Qt-free, stdlib only. Used by the Framenator tab (into the user's data folder) and by `meat3-fg motion install`, which
packaging/install.sh --framegen-motion runs (into /usr/local/lib/meat3-fg).

d4r (https://github.com/countervolts/d4r, GPL-3.0) is not passed on by meat3. Its release zip has no NVIDIA DLL in it; its install.sh,
which downloads those, is left out here and never run. NVIDIA's files come from the user (meat3/core/mvkit.py lays them over)."""
from __future__ import annotations

import hashlib
import os
import shutil
import urllib.request
import zipfile

VERSION = "0.1.5"
URL = "https://github.com/countervolts/d4r/releases/download/v0.1.5/d4r-0.1.5-linux.zip"
SHA256 = "a9c2e455c8eca286cd11bae73061411a2668e9505365b831375331765b4733df"
SIZE = 176032441                # of the zip
UNPACKED = 480 * 1000 * 1000
SIZE_TEXT = "176 MB to download, 480 MB on the disk"
FSR = "amd_fidelityfx_upscaler_dx12.dll"      # kept apart in <dest>-fsr: The Witcher 3 runs without it, Subnautica 2 with it
SKIP = ("install.sh", "D4R_README.txt")
_CHUNK = 1 << 20


class Cancelled(Exception):
    pass


def stamp(dest: str) -> str:
    try:
        with open(dest + ".stamp", encoding="utf-8") as f:
            return f.read().strip()
    except OSError:
        return ""


def installed(dest: str) -> bool:
    return os.path.isdir(dest) and stamp(dest) == SHA256


def _read(src, out, progress) -> str:
    """Copies src to out (when given); the sha256 of it. progress(bytes) may raise Cancelled."""
    h, done = hashlib.sha256(), 0
    while True:
        b = src.read(_CHUNK)
        if not b:
            return h.hexdigest()
        h.update(b)
        if out is not None:
            out.write(b)
        done += len(b)
        if done > SIZE:
            raise ValueError("the file is larger than it should be")
        if progress:
            progress(done)


def _unpack(zip_path: str, to: str, fsr: str) -> None:
    with zipfile.ZipFile(zip_path) as z:
        for i in z.infolist():
            parts = i.filename.split("/")
            low = parts[-1].lower()
            if i.is_dir() or i.filename in SKIP or low.startswith(("nvngx_dlss", "_nvngx")):
                continue
            if i.filename.startswith("/") or "\\" in i.filename or ".." in parts or ":" in i.filename:
                raise ValueError(f"unexpected name in the archive: {i.filename!r}")
            dst = os.path.join(fsr if i.filename == FSR else to, *parts)
            os.makedirs(os.path.dirname(dst), mode=0o755, exist_ok=True)
            with z.open(i) as src, open(dst, "wb") as out:
                shutil.copyfileobj(src, out, _CHUNK)
            os.chmod(dst, 0o755 if (i.external_attr >> 16) & 0o111 else 0o644)


def install(dest: str, source: str = "", progress=None, url: str = URL) -> str:
    """Puts the files in dest, "" or why not. source: a copy of the zip that is already here. What was there before stays until the
    new files are complete."""
    if installed(dest):
        return ""
    parent = os.path.dirname(os.path.abspath(dest))
    part, new, new_fsr = dest + ".part", dest + ".new", dest + "-fsr.new"
    try:
        os.makedirs(parent, mode=0o755, exist_ok=True)
        free = shutil.disk_usage(parent).free
        if free < UNPACKED + SIZE:
            return f"not enough space in {parent}: {(UNPACKED + SIZE) // 10**6} MB are needed, {free // 10**6} MB are free"
        if source:
            with open(source, "rb") as f:
                got = _read(f, None, progress)
            part = source
        else:
            req = urllib.request.Request(url, headers={"User-Agent": "meat3"})
            with urllib.request.urlopen(req, timeout=60) as f, open(part, "wb") as out:
                got = _read(f, out, progress)
        if got != SHA256:
            return "the download is not the tested file (its checksum differs); nothing was installed"
        for d in (new, new_fsr):
            shutil.rmtree(d, ignore_errors=True)
        _unpack(part, new, new_fsr)
        os.makedirs(new_fsr, exist_ok=True)
        remove(dest)
        os.rename(new_fsr, dest + "-fsr")
        os.rename(new, dest)
        with open(dest + ".stamp", "w", encoding="utf-8") as f:
            f.write(SHA256 + "\n")
        return ""
    except Cancelled:
        return "cancelled"
    except (OSError, ValueError, zipfile.BadZipFile) as e:
        return f"could not get the motion data files: {getattr(e, 'reason', None) or e}"
    finally:
        for p in (new, new_fsr):
            shutil.rmtree(p, ignore_errors=True)
        if not source and os.path.exists(part):
            os.unlink(part)


def remove(dest: str) -> None:
    if os.path.exists(dest + ".stamp"):
        os.unlink(dest + ".stamp")
    for d in (dest, dest + "-fsr"):
        shutil.rmtree(d, ignore_errors=True)
