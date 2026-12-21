"""User-supplied NVIDIA DLL handling. NVIDIA's DLLs are never shipped; the user provides them.

Qt-free, stdlib only. `inspect` checks that a file is a 64-bit PE with an allowed name and reads its version;
`import_files` copies the valid ones into the data directory and keeps an index.json beside them.
"""
from __future__ import annotations

import hashlib
import json
import os
import struct
import tempfile
from pathlib import Path
from typing import Optional

ALLOWED = ("nvngx_dlss.dll", "_nvngx.dll", "nvngx_dlssg.dll", "nvngx_dlssd.dll")
# What each file is for, and whether meat3 needs it: (short purpose, required for "Use DLSS").
PURPOSE = {
    "nvngx_dlss.dll": ("DLSS upscaling. Required for \"Use DLSS\", and so for motion vectors and Reflex.", True),
    "_nvngx.dll": ("NVIDIA's NGX core: loads the file above. Required for motion vectors.", True),
    "nvngx_dlssd.dll": ("DLSS Ray Reconstruction. Optional: only for games that offer that setting.", False),
    "nvngx_dlssg.dll": ("NVIDIA's own frame generation. Optional: meat3's frame generation does not use it.", False),
}
WHERE = ("nvngx_dlss.dll is in the folder of any game that supports DLSS (search the game's files); version 310.7.0 is the tested one, "
         "older than 310 does not work. _nvngx.dll (with the underscore) is part of NVIDIA's graphics driver: open the Windows driver "
         "you downloaded from NVIDIA with an archive program and take it from the Display.Driver folder. The other files are optional.")
TESTED = {"nvngx_dlss.dll": "310.7.0.0"}
MAX_SIZE = 200 * 1024 * 1024
_FFI_SIG = bytes.fromhex("BD04EFFE")
_CHUNK = 1 << 20


def dlss_dir(data_dir: Optional[str] = None) -> str:
    if data_dir is None:
        from meat3.core import framegen
        data_dir = framegen.data_dir()
    return os.path.join(str(data_dir), "dlss")


def _version(data: bytes) -> str:
    i = data.find(_FFI_SIG)
    while i >= 0:
        if i + 16 <= len(data):
            ms, ls = struct.unpack_from("<II", data, i + 8)
            return f"{ms >> 16}.{ms & 0xFFFF}.{ls >> 16}.{ls & 0xFFFF}"
        i = data.find(_FFI_SIG, i + 1)
    return ""


def inspect(path) -> dict:
    p = Path(path)
    name = p.name.lower()
    out = {"name": name, "ok": False, "problem": "", "version": "", "sha256": "", "size": 0}
    if name not in ALLOWED:
        out["problem"] = f"{p.name}: not one of {', '.join(ALLOWED)}"
        return out
    try:
        size = p.stat().st_size
    except OSError as e:
        out["problem"] = f"cannot read {p.name}: {e.strerror or e}"
        return out
    out["size"] = size
    if size <= 0:
        out["problem"] = f"{p.name} is empty"
        return out
    if size >= MAX_SIZE:
        out["problem"] = f"{p.name} is too large ({size} bytes)"
        return out
    try:
        data = p.read_bytes()
    except OSError as e:
        out["problem"] = f"cannot read {p.name}: {e.strerror or e}"
        return out
    out["sha256"] = hashlib.sha256(data).hexdigest()
    if data[:2] != b"MZ" or len(data) < 0x40:
        out["problem"] = f"{p.name} is not a Windows executable (no MZ header)"
        return out
    off = struct.unpack_from("<I", data, 0x3C)[0]
    if off + 6 > len(data) or data[off:off + 4] != b"PE\0\0":
        out["problem"] = f"{p.name} has no PE signature"
        return out
    machine = struct.unpack_from("<H", data, off + 4)[0]
    if machine != 0x8664:
        out["problem"] = f"{p.name} is not a 64-bit x86 DLL (machine 0x{machine:x})"
        return out
    out["ok"] = True
    out["version"] = _version(data)
    return out


def _atomic_write(dest: str, writer) -> None:
    d = os.path.dirname(dest)
    fd, tmp = tempfile.mkstemp(dir=d, prefix=".tmp-")
    try:
        with os.fdopen(fd, "wb") as f:
            writer(f)
        os.chmod(tmp, 0o644)
        os.replace(tmp, dest)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise


def import_files(paths, dest_dir) -> list:
    results = []
    os.makedirs(dest_dir, exist_ok=True)
    for path in paths:
        r = inspect(path)
        if r["ok"]:
            def w(f, src=path):
                with open(src, "rb") as s:
                    while True:
                        b = s.read(_CHUNK)
                        if not b:
                            break
                        f.write(b)
            try:
                _atomic_write(os.path.join(dest_dir, r["name"]), w)
            except OSError as e:
                r["ok"] = False
                r["problem"] = f"cannot copy {r['name']}: {e.strerror or e}"
        results.append(r)
    index = {r["name"]: {"version": r["version"], "sha256": r["sha256"], "size": r["size"]}
             for r in installed(dest_dir)}
    _atomic_write(os.path.join(dest_dir, "index.json"),
                  lambda f: f.write(json.dumps(index, indent=2, sort_keys=True).encode()))
    return results


def installed(dest_dir) -> list:
    return [inspect(os.path.join(dest_dir, n)) for n in ALLOWED if os.path.isfile(os.path.join(dest_dir, n))]
