"""scripts/run_translate_hw.sh --pair runs a real pair: never the chaos test mode (round 2, 2026-11-22: it exported WDB_TEST_CHAOS=1,
banned on the test machine). A fake wine records the environment each run gets.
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
env > env.txt
echo "D3D11_TRI result=pass frames=1"
exit 0
"""


def put(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)


@unittest.skipUnless(shutil.which("bash"), "bash")
class TranslateHwPair(unittest.TestCase):
    def run_pair(self, extra_env):
        t = self.t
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
        env = dict(os.environ, PATH=bin_ + os.pathsep + os.environ["PATH"], **extra_env)
        p = subprocess.run(["bash", SCRIPT, "--layer", layer, "--out", out, "--steam", steam, "--protons", "exp", "--programs", "d3d11",
                            "--configs", "afr_owner", "--frames", "1", "--timeout", "20", "--gpu", "0000:03:00.0", "--pair", "0000:07:00.0"],
                           cwd=t, env=env, capture_output=True, text=True, timeout=120)
        envf = os.path.join(out, "runs", "exp", "d3d11", "afr_owner", "env.txt")
        self.assertTrue(os.path.exists(envf), p.stdout + p.stderr)
        with open(envf) as f:
            seen = dict(l.split("=", 1) for l in f.read().splitlines() if "=" in l)
        return p, seen

    def setUp(self):
        self._td = tempfile.TemporaryDirectory()
        self.t = self._td.name

    def tearDown(self):
        self._td.cleanup()

    def test_pair_is_not_chaos(self):
        p, seen = self.run_pair({})
        self.assertNotIn("WDB_TEST_CHAOS", seen, p.stdout + p.stderr)
        self.assertNotIn("WDB_TEST_SAME_DEVICE", seen)
        self.assertEqual(seen.get("WDB_GPU_B"), "0000:07:00.0")
        self.assertEqual(seen.get("WDB_GPU_A"), "0000:03:00.0")

    def test_inherited_chaos_is_removed_under_pair(self):
        p, seen = self.run_pair({"WDB_TEST_CHAOS": "1"})
        self.assertNotIn("WDB_TEST_CHAOS", seen)
        self.assertIn("WDB_TEST_CHAOS=1 from the environment removed", p.stderr)


if __name__ == "__main__":
    unittest.main()
