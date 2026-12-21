"""packaging/framegen.sh: who gets frame generation, the kit rungs, the stamp, failures that never stop the install."""
from __future__ import annotations

import hashlib
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "packaging" / "framegen.sh"
LINUX = ["twviewer", "fgbridge", "xpass", "fgh-above.js", "layers/libVkLayer_wdb_afr.so", "layers/VkLayer_wdb_afr_tw.json"]
WINDOWS = ["curfix.exe", "fghelper/fghelper.exe", "motion/d4r/nvngx.dll"]


def sha(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


@unittest.skipUnless(shutil.which("bash") and shutil.which("tar") and shutil.which("sha256sum"), "needs bash, tar and sha256sum")
class FramegenInstallTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="meat3-fg-inst-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.root = self.tmp / "root"
        self.amd = self.tmp / "amd"
        self.amd.mkdir()
        for n in ("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll"):
            (self.amd / n).write_bytes(n.encode())
        self.kit = self.make_kit(b"one")
        self.sys = self.tmp / "sys"
        self.downloads = []

    def make_kit(self, tag: bytes, name: str = "meat3-fg-1", drop: str = "") -> Path:
        d = self.tmp / "src" / name
        shutil.rmtree(d, ignore_errors=True)
        for f in LINUX + WINDOWS:
            if f == drop:
                continue
            p = d / f
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(tag + f.encode())
            if "/" not in f and not f.endswith(".js"):
                p.chmod(0o755)
        (d / "licenses").mkdir()
        (d / "licenses" / "LICENSE").write_text("licence")
        sums = "".join(f"{sha(d / f)}  {f}\n" for f in LINUX + WINDOWS if f != drop)
        (d / "SHA256SUMS").write_text(sums)
        kit = self.tmp / f"{name}-{tag.decode()}.tar.gz"
        subprocess.run(["tar", "-czf", str(kit), "-C", str(d.parent), name], check=True)
        return kit

    def gpu(self, slot: str, vendor="0x1002", device="0x7550"):
        d = self.sys / "bus" / "pci" / "devices" / slot
        d.mkdir(parents=True)
        for f, v in (("class", "0x030000"), ("vendor", vendor), ("device", device)):
            (d / f).write_text(v + "\n")

    def run_sh(self, body: str, **env) -> subprocess.CompletedProcess:
        e = {k: v for k, v in os.environ.items() if not k.startswith("MEAT3_FG")}
        e.update(MEAT3_FG_ROOT=str(self.root), MEAT3_FG_AMD_URL=str(self.amd), MEAT3_FG_SYS=str(self.sys), MEAT3_FG_ARCH="x86_64",
                 MEAT3_FG_KIT_URL=str(self.kit), MEAT3_FG_KIT_SHA256=sha(self.kit), LOG=str(self.tmp / "fetch.log"))
        e.update(env)
        amd = " ".join(f'"{n} {sha(self.amd / n)}"' for n in sorted(os.listdir(self.amd)))
        pre = f'''sudo() {{ "$@"; }}; SRC="{ROOT}"; NO_DEPS=1; DESKTOP=1; OWNER="$(id -un)"; GIT=(git -C "{ROOT}")
bcn_fetch() {{ echo "$1" >> "$LOG"; cp "$1" "$2"; }}
bcn_tree_id() {{ echo tree1; }}
. "{SCRIPT}"
FG_AMD_DLLS=({amd})
fg_deps() {{ :; }}
fg_native() {{ echo NATIVE-CALLED; return 1; }}
'''
        return subprocess.run(["bash", "-c", pre + body], capture_output=True, text=True, env=e)

    def fetched(self) -> list:
        p = self.tmp / "fetch.log"
        return p.read_text().split() if p.exists() else []

    def test_install_then_second_run_downloads_nothing(self):
        r = self.run_sh("fg_install 1 0; echo rc=$?")
        self.assertIn("rc=0", r.stdout, r.stdout + r.stderr)
        for f in LINUX + WINDOWS:
            self.assertTrue((self.root / f).is_file(), f)
        self.assertTrue(os.access(self.root / "twviewer", os.X_OK))
        self.assertFalse(os.access(self.root / "fgh-above.js", os.X_OK))
        self.assertTrue((self.root / "fghelper" / "amd_fidelityfx_loader_dx12.dll").is_file())
        self.assertTrue((self.root / "licenses" / "LICENSE").is_file())
        self.assertEqual((self.root / "STAMP").read_text().split(), [sha(self.kit), "kit"])
        self.assertEqual(len(self.fetched()), 3)
        os.unlink(self.tmp / "fetch.log")
        mtime = (self.root / "twviewer").stat().st_mtime_ns
        r = self.run_sh("fg_install auto 0; echo rc=$?")
        self.assertIn("rc=0", r.stdout)
        self.assertIn("installed, updating it", r.stdout)
        self.assertEqual(self.fetched(), [str(self.kit)])       # the kit is checked; AMD's DLLs are not fetched again
        self.assertEqual((self.root / "twviewer").stat().st_mtime_ns, mtime)
        self.assertIn("kept", (self.root / "STAMP").read_text())

    def test_new_kit_replaces_files(self):
        self.run_sh("fg_install 1 0")
        self.kit = self.make_kit(b"two")
        r = self.run_sh("fg_install auto 0; echo rc=$?")
        self.assertIn("rc=0", r.stdout)
        self.assertEqual((self.root / "twviewer").read_bytes(), b"twotwviewer")

    def test_failed_download_keeps_installed_set(self):
        self.run_sh("fg_install 1 0")
        r = self.run_sh("fg_install auto 0; echo rc=$?", MEAT3_FG_KIT_URL=str(self.tmp / "gone"))
        self.assertIn("rc=0", r.stdout)
        self.assertIn("keeping the programs that are installed", r.stdout)
        self.assertNotIn("NATIVE-CALLED", r.stdout)
        self.assertTrue((self.root / "twviewer").is_file())

    def test_wrong_checksum_is_refused(self):
        r = self.run_sh("fg_install 1 0; echo rc=$?", MEAT3_FG_KIT_SHA256="0" * 64)
        self.assertIn("checksum is wrong", r.stdout)
        self.assertIn("NATIVE-CALLED", r.stdout)                # next rung
        self.assertIn("rc=1", r.stdout)                         # asked for: reported as failed
        self.assertIn("NOT installed", r.stdout)
        r = self.run_sh("fg_install auto 0; echo rc=$?", MEAT3_FG_KIT_SHA256="0" * 64)
        self.assertEqual(r.stdout.strip().splitlines()[-1], "rc=0")    # not asked for: no machine with one card gets it

    def test_amd_download_failure_is_partial_not_fatal(self):
        os.unlink(self.amd / "amd_fidelityfx_loader_dx12.dll")
        r = self.run_sh('FG_AMD_DLLS=("amd_fidelityfx_loader_dx12.dll ' + "1" * 64 + '"); fg_install 1 0; echo rc=$?',
                        MEAT3_FG_PROGRAMS=str(self.kit))
        self.assertIn("could not be downloaded", r.stdout)
        self.assertIn("PARTLY", r.stdout)
        self.assertIn("rc=1", r.stdout)                 # reported; install.sh goes on and only its exit status says so

    def test_given_kit_and_its_sha_file(self):
        Path(str(self.kit) + ".sha256").write_text("0" * 64 + "  x\n")
        r = self.run_sh("fg_install 1 0; echo rc=$?", MEAT3_FG_PROGRAMS=str(self.kit))
        self.assertIn("does not match its .sha256", r.stdout)
        self.assertNotIn("NATIVE-CALLED", r.stdout)
        self.assertIn("rc=1", r.stdout)
        Path(str(self.kit) + ".sha256").write_text(sha(self.kit) + "  x\n")
        r = self.run_sh("fg_install 1 0; echo rc=$?", MEAT3_FG_PROGRAMS=str(self.kit))
        self.assertIn("rc=0", r.stdout, r.stdout)
        self.assertIn("given", (self.root / "STAMP").read_text())
        self.assertEqual(self.fetched(), [str(self.amd / n) for n in sorted(os.listdir(self.amd))])

    def test_incomplete_or_foreign_kit(self):
        bad = self.make_kit(b"bad", drop="fghelper/fghelper.exe")
        r = self.run_sh("fg_install 1 0; echo rc=$?", MEAT3_FG_PROGRAMS=str(bad))
        self.assertIn("has no fghelper/fghelper.exe", r.stdout)
        other = self.make_kit(b"oth", name="something")
        r = self.run_sh("fg_install 1 0; echo rc=$?", MEAT3_FG_PROGRAMS=str(other))
        self.assertIn("is not a frame generation kit", r.stdout)
        self.assertFalse((self.root / "twviewer").exists())

    def test_who_gets_it(self):
        r = self.run_sh("fg_wanted auto && echo YES || echo NO")
        self.assertIn("NO", r.stdout)
        self.gpu("0000:03:00.0")
        self.gpu("0000:7a:00.0", device="0x13c0")          # an iGPU does not count
        self.assertIn("NO", self.run_sh("fg_wanted auto && echo YES || echo NO").stdout)
        self.gpu("0000:07:00.0", vendor="0x10de", device="0x2c02")
        self.assertIn("YES", self.run_sh("fg_wanted auto && echo YES || echo NO").stdout)
        self.assertIn("NO", self.run_sh("DESKTOP=0; fg_wanted auto && echo YES || echo NO").stdout)
        self.assertIn("NO", self.run_sh("fg_wanted auto && echo YES || echo NO", MEAT3_FG_ARCH="aarch64").stdout)
        self.assertIn("NO", self.run_sh("fg_wanted 0 && echo YES || echo NO").stdout)

    def test_motion_flag_asks_for_it(self):
        r = self.run_sh('fg_install auto 1; echo rc=$?', MEAT3_FG_MOTION_ZIP=str(self.tmp / "nope.zip"))
        self.assertIn("installing it (asked for)", r.stdout)
        self.assertIn("motion data files", r.stdout)
        self.assertIn("rc=1", r.stdout)                         # the zip was not there: reported

    def test_uninstall(self):
        self.run_sh("fg_install 1 0")
        self.assertTrue(self.root.exists())
        self.run_sh("fg_uninstall nobody-here")
        self.assertFalse(self.root.exists())


if __name__ == "__main__":
    unittest.main()
