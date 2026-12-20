"""scripts/run_translate_hw.sh's sparse_hide control for d3d12_tiled (ruling 61) passes only on the game's refusal: device creation
at feature level 12_0 failing with E_INVALIDARG (hr 0x80070057, exit 3). On the owner's PC on 2026-11-20 a device filter that matched
no GPU made the program fail with hr 0x887a0002 (DXGI_ERROR_NOT_FOUND, exit 3), which the control first took for the expected refusal.
A fake Proton and a fake wine print the program's result line with the hr given in FAKE_HR.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import shutil
import stat
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "..", "..", "scripts", "run_translate_hw.sh")

FAKE_WINE = """#!/usr/bin/env bash
echo "D3D12_TILED result=fail frames=0 readbacks=0 reason=create_device_fl_c000_hr_${FAKE_HR}"
exit 3
"""


def put(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)


@unittest.skipUnless(shutil.which("bash"), "bash")
class TranslateHwSparseControl(unittest.TestCase):
    def run_control(self, hr):
        with tempfile.TemporaryDirectory() as t:
            steam = os.path.join(t, "steam")
            pd = os.path.join(steam, "steamapps", "common", "Proton - Experimental")
            put(os.path.join(pd, "proton"), "import os\nos.makedirs(os.environ['STEAM_COMPAT_DATA_PATH'] + '/pfx/drive_c/windows/system32', exist_ok=True)\n")
            put(os.path.join(pd, "files", "bin", "wine"), FAKE_WINE)
            put(os.path.join(pd, "files", "bin", "wineserver"), "#!/usr/bin/env bash\nexit 0\n")
            put(os.path.join(pd, "version"), "1 fake\n")
            bin_ = os.path.join(t, "bin")
            for tool in ("clang++", "lld-link", "llvm-lib"):
                put(os.path.join(bin_, tool), "#!/usr/bin/env bash\nexit 0\n")
            if not shutil.which("timeout"):
                put(os.path.join(bin_, "timeout"), '#!/usr/bin/env bash\nwhile [ "${1:-}" = -k ]; do shift 2; done\nshift\nexec "$@"\n')
            layer = os.path.join(t, "layer.so")
            with open(layer, "w") as f:
                f.write("x")
            out = os.path.join(t, "out")
            env = dict(os.environ, PATH=bin_ + os.pathsep + os.environ["PATH"], FAKE_HR=hr)
            p = subprocess.run(["bash", SCRIPT, "--layer", layer, "--out", out, "--steam", steam, "--protons", "exp",
                                "--programs", "d3d12_tiled", "--configs", "sparse_hide", "--frames", "1", "--timeout", "20"],
                               cwd=t, env=env, capture_output=True, text=True, timeout=120)
            with open(os.path.join(out, "summary.txt")) as f:
                return p.returncode, f.read(), p.stdout + p.stderr

    def test_e_invalidarg_is_the_expected_refusal(self):
        rc, summary, log = self.run_control("0x80070057")
        self.assertIn("d3d12_tiled sparse_hide PASS (expected refusal) rc=3", summary, log)
        self.assertEqual(rc, 0, summary + log)

    def test_no_adapter_is_not_the_expected_refusal(self):
        rc, summary, log = self.run_control("0x887a0002")
        self.assertIn("d3d12_tiled sparse_hide FAIL (control: refused with another hr than 0x80070057: create_device_fl_c000_hr_0x887a0002)",
                      summary, log)
        self.assertEqual(rc, 1, summary + log)


if __name__ == "__main__":
    unittest.main()
