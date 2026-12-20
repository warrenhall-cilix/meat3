"""scripts/run_translate_hw.sh leaves nothing in the caller's working directory (kit-f 2026-11-18: vkd3d-proton.cache, 2592 bytes):
a fake Proton and a fake wine that write a file into their working directory, run from an empty directory.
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
echo cache > vkd3d-proton.cache
echo "D3D11_TRI result=pass frames=1"
exit 0
"""


def put(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)


@unittest.skipUnless(shutil.which("bash"), "bash")
class TranslateHwCwd(unittest.TestCase):
    def test_nothing_is_left_in_the_callers_directory(self):
        with tempfile.TemporaryDirectory() as t:
            steam = os.path.join(t, "steam")
            pd = os.path.join(steam, "steamapps", "common", "Proton - Experimental")
            # the fake proton is a python script that, like the real one, drops a cache file into its working directory
            put(os.path.join(pd, "proton"), "import os\nopen('vkd3d-proton.cache', 'w').write('x')\nos.makedirs(os.environ['STEAM_COMPAT_DATA_PATH'] + '/pfx/drive_c/windows/system32', exist_ok=True)\n")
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
            cwd = os.path.join(t, "cwd")
            out = os.path.join(t, "out")
            os.makedirs(cwd)
            env = dict(os.environ, PATH=bin_ + os.pathsep + os.environ["PATH"])
            p = subprocess.run(["bash", SCRIPT, "--layer", layer, "--out", out, "--steam", steam, "--protons", "exp", "--programs", "d3d11",
                                "--configs", "plain", "--frames", "1", "--timeout", "20"], cwd=cwd, env=env, capture_output=True, text=True, timeout=120)
            self.assertEqual(os.listdir(cwd), [], p.stdout + p.stderr)
            self.assertTrue(os.path.exists(os.path.join(out, "runs", "exp", "d3d11", "plain", "vkd3d-proton.cache")), p.stdout + p.stderr)


if __name__ == "__main__":
    unittest.main()
