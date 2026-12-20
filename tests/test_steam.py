"""meat3.core.steam: the list of installed games, the launch option and the links. Nothing calls the real Steam."""
import os
import tempfile
import unittest
from unittest import mock

from meat3.core import steam


class SteamTest(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory()
        self.addCleanup(t.cleanup)
        self.root, self.lib = os.path.join(t.name, "Steam"), os.path.join(t.name, "Slow [1] Storage")
        for p in (self.root, self.lib):
            os.makedirs(os.path.join(p, "steamapps"))
        self.put(self.root, "libraryfolders.vdf", '"libraryfolders"\n{\n\t"0"\n\t{\n\t\t"path"\t\t"%s"\n\t}\n\t"1"\n\t{\n\t\t"path"\t\t"%s"\n\t}\n\t"2"\n\t{\n\t\t"path"\t\t"/gone"\n\t}\n}\n' % (self.root, self.lib))
        self.app(self.lib, "1962700", "Subnautica 2")
        self.app(self.root, "10", 'A \\"quoted\\" game')
        self.app(self.root, "4183110", "Steam Linux Runtime 4.0")
        self.app(self.root, "2805730", "Proton 9.0")
        self.put(self.root, "appmanifest_99.acf", "broken")

    def put(self, root, name, text):
        with open(os.path.join(root, "steamapps", name), "w") as f:
            f.write(text)

    def app(self, root, appid, name):
        self.put(root, f"appmanifest_{appid}.acf", f'"AppState"\n{{\n\t"appid"\t\t"{appid}"\n\t"name"\t\t"{name}"\n\t"UserConfig"\n\t{{\n\t\t"name"\t\t"x"\n\t}}\n}}\n')

    def test_games_of_all_libraries(self):
        self.assertEqual(steam.installed_games([self.root, "/nowhere"]),
                         [{"appid": "10", "name": 'A "quoted" game'}, {"appid": "1962700", "name": "Subnautica 2"}])

    def test_launch_option(self):
        with mock.patch("shutil.which", return_value="/usr/local/bin/meat3-fg"):
            self.assertEqual(steam.launch_option({}), ("meat3-fg %command%", ""))
        with mock.patch("shutil.which", return_value=None):
            self.assertIn("not installed", steam.launch_option({})[1])
        self.assertEqual(steam.launch_option({"MEAT3_FG_LAUNCH_OPTION": "/bin/sh %command%"}), ("/bin/sh %command%", ""))
        self.assertIn("missing", steam.launch_option({"MEAT3_FG_LAUNCH_OPTION": "/no/such %command%"})[1])

    def test_links(self):
        with mock.patch("shutil.which", return_value="/usr/bin/steam"), mock.patch("subprocess.Popen") as popen:
            self.assertEqual(steam.open_link("rungameid", "1962700"), "")
            self.assertEqual(popen.call_args.args[0], ["/usr/bin/steam", "steam://rungameid/1962700"])
            popen.reset_mock()
            for bad in (("uninstall", "10"), ("rungameid", "10/x"), ("rungameid", "")):
                self.assertTrue(steam.open_link(*bad))
            popen.assert_not_called()


if __name__ == "__main__":
    unittest.main()
