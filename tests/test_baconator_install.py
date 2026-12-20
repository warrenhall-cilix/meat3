"""packaging/baconator.sh: which machines get the layer installed without asking."""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "packaging" / "baconator.sh"


@unittest.skipUnless(shutil.which("bash"), "needs bash")
class AmdGpuCountTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="meat3-bcn-drm-")
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def card(self, name: str, device: str, vendor: str = "0x1002", cls: str = "0x030000") -> None:
        d = Path(self.tmp) / name / "device"
        d.mkdir(parents=True)
        for f, v in (("vendor", vendor), ("device", device), ("class", cls)):
            (d / f).write_text(v + "\n")

    def count(self) -> int:
        out = subprocess.run(["bash", "-c", f'. "{SCRIPT}"; bcn_amd_gpu_count'], capture_output=True, text=True,
                             env={**os.environ, "MEAT3_BCN_DRM": self.tmp}, check=True).stdout
        return int(out.strip())

    def test_integrated_gpu_does_not_count(self):
        # a Ryzen 9000 desktop with its iGPU on and one Radeon card: one discrete GPU, so no automatic install
        self.card("card0", "0x13c0")
        self.card("card1", "0x7550")
        (Path(self.tmp) / "card1-DP-1").mkdir()
        self.assertEqual(self.count(), 1)
        self.card("card2", "0x7550")
        self.assertEqual(self.count(), 2)

    def test_other_vendors_and_classes(self):
        self.card("card0", "0x2684", vendor="0x10de")
        self.card("card1", "0x7550", cls="0x040300")         # the card's HDMI audio function
        self.card("card2", "0x7550")
        self.card("card3", "0x164E")                          # an iGPU id written in capitals still counts as one
        self.assertEqual(self.count(), 1)


@unittest.skipUnless(shutil.which("bash") and shutil.which("tar"), "needs bash and tar")
class LocalLayerTest(unittest.TestCase):
    """Rung 0: MEAT3_BCN_SO / MEAT3_BCN_KIT (the owner's update to a branch that is not a release)."""
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="meat3-bcn-local-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.so = self.tmp / "libVkLayer_wdb_afr.so"
        self.so.write_bytes(b"\x7fELF" + b"\0" * 60)

    def local(self, **env) -> subprocess.CompletedProcess:
        e = {k: v for k, v in os.environ.items() if not k.startswith("MEAT3_BCN_")}
        return subprocess.run(["bash", "-c", f'. "{SCRIPT}"; bcn_local && echo "SO=$BCN_SO KIND=$BCN_KIND"'],
                              capture_output=True, text=True, env={**e, **env})

    def test_library(self):
        r = self.local(MEAT3_BCN_SO=str(self.so))
        self.assertIn(f"SO={self.so} KIND=given", r.stdout)
        (self.tmp / "text").write_text("not elf")
        self.assertNotEqual(self.local(MEAT3_BCN_SO=str(self.tmp / "text")).returncode, 0)
        self.assertNotEqual(self.local().returncode, 0)            # nothing given: the next rung

    def test_kit(self):
        d = self.tmp / "wdb-v1-x86_64" / "lib"
        d.mkdir(parents=True)
        shutil.copy(self.so, d)
        kit = self.tmp / "wdb-v1-x86_64.tar.gz"
        subprocess.run(["tar", "-czf", str(kit), "-C", str(self.tmp), "wdb-v1-x86_64"], check=True)
        r = self.local(MEAT3_BCN_KIT=str(kit))
        self.assertIn("KIND=kit", r.stdout, r.stdout + r.stderr)
        Path(str(kit) + ".sha256").write_text("0" * 64 + "  wdb-v1-x86_64.tar.gz\n")
        r = self.local(MEAT3_BCN_KIT=str(kit))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("does not match", r.stdout)


@unittest.skipUnless(shutil.which("bash") and shutil.which("tar"), "needs bash and tar")
class GivenLayerStopsTest(unittest.TestCase):
    """A MEAT3_BCN_KIT / MEAT3_BCN_SO that is given and refused stops the layer install: no container, prebuilt or native build."""
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="meat3-bcn-given-"))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.so = self.tmp / "libVkLayer_wdb_afr.so"
        self.so.write_bytes(b"\x7fELF" + b"\0" * 60)
        self.kit = self.tmp / "wdb-v1-x86_64.tar.gz"
        d = self.tmp / "wdb-v1-x86_64" / "lib"
        d.mkdir(parents=True)
        shutil.copy(self.so, d)
        subprocess.run(["tar", "-czf", str(self.kit), "-C", str(self.tmp), "wdb-v1-x86_64"], check=True)

    def run_install(self, want="auto", **env):
        e = {k: v for k, v in os.environ.items() if not k.startswith("MEAT3_BCN_")}
        script = (f'SRC="{ROOT}"; GIT=(git -C "$SRC"); VER=x; NO_DEPS=1; . "{SCRIPT}"; '
                  'sudo() { "$@"; }; bcn_wanted() { return 0; }; bcn_tree_id() { echo t; }; '
                  'bcn_container_build() { echo FELL_THROUGH_CONTAINER; return 1; }; '
                  'bcn_prebuilt() { echo FELL_THROUGH_PREBUILT; return 1; }; '
                  'bcn_native() { echo FELL_THROUGH_NATIVE; return 1; }; '
                  f'bcn_install {want}; echo "RC=$?"')
        return subprocess.run(["bash", "-c", script], capture_output=True, text=True,
                              env={**e, "MEAT3_BCN_LIB_DIR": str(self.tmp / "lib"), "MEAT3_BCN_MANIFEST_DIR": str(self.tmp / "man"), **env})

    def assert_stopped(self, r, var):
        out = r.stdout + r.stderr
        self.assertIn("RC=1", out)
        self.assertNotIn("FELL_THROUGH", out)
        self.assertIn("NOT installed", out)
        self.assertIn(f"{var} was given", out)
        self.assertIn("no container build, no native build", out)

    def test_missing_kit_stops_even_in_auto_mode(self):
        for want in ("1", "auto"):
            self.assert_stopped(self.run_install(want, MEAT3_BCN_KIT=str(self.tmp / "typo.tar.gz")), "MEAT3_BCN_KIT")

    def test_bad_checksum_stops(self):
        Path(str(self.kit) + ".sha256").write_text("0" * 64 + "  kit\n")
        r = self.run_install("1", MEAT3_BCN_KIT=str(self.kit))
        self.assert_stopped(r, "MEAT3_BCN_KIT")
        self.assertIn("does not match", r.stdout)

    def test_kit_without_the_library_stops(self):
        empty = self.tmp / "empty.tar.gz"
        (self.tmp / "e").mkdir()
        (self.tmp / "e" / "x").write_text("x")
        subprocess.run(["tar", "-czf", str(empty), "-C", str(self.tmp), "e"], check=True)
        r = self.run_install("1", MEAT3_BCN_KIT=str(empty))
        self.assert_stopped(r, "MEAT3_BCN_KIT")
        self.assertIn("no usable", r.stdout)

    def test_bad_library_stops(self):
        (self.tmp / "text").write_text("not elf")
        self.assert_stopped(self.run_install("1", MEAT3_BCN_SO=str(self.tmp / "text")), "MEAT3_BCN_SO")

    def test_a_good_kit_installs_and_nothing_falls_through(self):
        r = self.run_install("1", MEAT3_BCN_KIT=str(self.kit))
        self.assertIn("RC=0", r.stdout, r.stdout + r.stderr)
        self.assertIn("installed (kit build)", r.stdout)
        self.assertNotIn("FELL_THROUGH", r.stdout)
        self.assertTrue((self.tmp / "lib" / "libVkLayer_wdb_afr.so").exists())

    def test_preflight_stops_before_anything_is_changed(self):
        e = {k: v for k, v in os.environ.items() if not k.startswith("MEAT3_BCN_")}
        def pre(**env):
            return subprocess.run(["bash", "-c", f'SRC="{ROOT}"; . "{SCRIPT}"; bcn_preflight 1; echo "RC=$?"'],
                                  capture_output=True, text=True, env={**e, **env})
        r = pre(MEAT3_BCN_KIT=str(self.tmp / "typo.tar.gz"))
        self.assertIn("RC=1", r.stdout)
        self.assertIn("no such file", r.stdout)
        self.assertIn("NOT installed", r.stdout)
        self.assertIn("RC=0", pre(MEAT3_BCN_KIT=str(self.kit)).stdout)
        self.assertIn("RC=0", pre().stdout)                       # nothing given: nothing to check


if __name__ == "__main__":
    unittest.main()
