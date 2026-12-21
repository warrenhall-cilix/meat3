"""Frame generation launch builders and preflight (meat3.core.framegen)."""
from __future__ import annotations

import os
import struct
import tempfile
import unittest
from unittest import mock

from meat3.core import framegen as fg
from tests.test_dlss_import import fake_pe

A, B, IG = "0000:03:00.0", "0000:07:00.0", "0000:0f:00.0"


def gpu(pci, connectors=0, integrated=False):
    return {"pci": pci, "name": "PCI display device [10de:2684]", "vendor": "0x10de", "device": "0x2684",
            "driver": "nvidia", "boot_vga": False, "integrated": integrated, "connectors": connectors}


def S(**kw):
    s = fg.defaults()
    s.update(kw)
    return s


class EnvTest(unittest.TestCase):
    def test_identical_cards_and_frame_cap(self):
        s = fg.defaults()
        e = fg.game_env(s, "a", "b", layer_dir="/l", fps_cap=82, gpu_uuid="07", dxvk_config="dxgi.maxFrameRate=60")
        self.assertEqual(e["DXVK_CONFIG"], "dxgi.maxFrameRate=82;d3d9.maxFrameRate=82;dxgi.maxFrameRate=60")
        self.assertEqual(e["DXVK_FILTER_DEVICE_UUID"], "07")
        self.assertNotIn("DXVK_CONFIG", fg.game_env(s, "a", "b", layer_dir="/l"))
        s["dlss"] = {"enabled": True}
        self.assertNotIn("DXVK_FILTER_DEVICE_UUID", fg.game_env(s, "a", "b", layer_dir="/l", gpu_uuid="07"))

    def test_plain(self):
        self.assertEqual(fg.game_env(S(), B, A, layer_dir="/l"), {
            "DRI_PRIME": "pci-0000_03_00_0", "MESA_VK_WSI_PRESENT_MODE": "mailbox", "VK_LAYER_PATH": "/l",
            "VK_INSTANCE_LAYERS": "VK_LAYER_WDB_afr_tw", "WDB_TW_LAYER": "1", "WDB_TW_EXPORT": "1"})

    def test_filter(self):
        e = fg.game_env(S(), B, A, layer_dir="/l", gpu_name_filter="RTX")
        self.assertEqual((e["VKD3D_FILTER_DEVICE_NAME"], e["DXVK_FILTER_DEVICE_NAME"]), ("RTX", "RTX"))

    def test_dlss_mv_reflex(self):
        s = S(dlss={"enabled": True}, use_mv=True, reflex=True)
        self.assertEqual(fg.game_env(s, B, A, layer_dir="/l", rocr_index=1, lll_dir="/lll"), {
            "DRI_PRIME": "pci-0000_03_00_0", "MESA_VK_WSI_PRESENT_MODE": "mailbox", "VK_LAYER_PATH": "/l",
            "VK_INSTANCE_LAYERS": "VK_LAYER_WDB_afr_tw", "WDB_TW_LAYER": "1", "WDB_TW_EXPORT": "1",
            "PROTON_FORCE_NVAPI": "1", "DXVK_NVAPI_GPU_ARCH": "AD100", "SHOW_ALL_GPUS": "1",
            "ROCR_VISIBLE_DEVICES": "1", "WDB_TW_MV": "1", "D4R_WDB_TAP": "1",
            "LOW_LATENCY_LAYER": "1", "LOW_LATENCY_LAYER_REFLEX": "1",
            "VK_ADD_IMPLICIT_LAYER_PATH": "/lll/share/vulkan/implicit_layer.d"})

    def test_reflex_without_lll_dir(self):
        e = fg.game_env(S(dlss={"enabled": True}, reflex=True), B, A, layer_dir="/l")
        self.assertEqual((e["LOW_LATENCY_LAYER"], e["LOW_LATENCY_LAYER_REFLEX"]), ("1", "1"))
        self.assertNotIn("VK_ADD_IMPLICIT_LAYER_PATH", e)
        self.assertNotIn("ROCR_VISIBLE_DEVICES", e)

    def test_env_vars_dropped_for_viewer_cover_env(self):
        s = S(dlss={"enabled": True}, use_mv=True, reflex=True)
        e = fg.game_env(s, B, A, layer_dir="/l", gpu_name_filter="x", lll_dir="/x")
        for k in ("VK_LAYER_PATH", "VK_INSTANCE_LAYERS", "WDB_TW_LAYER", "WDB_TW_EXPORT", "WDB_TW_MV", "DRI_PRIME",
                  "VKD3D_FILTER_DEVICE_NAME", "DXVK_FILTER_DEVICE_NAME", "VK_ADD_IMPLICIT_LAYER_PATH",
                  "LOW_LATENCY_LAYER", "LOW_LATENCY_LAYER_REFLEX"):
            self.assertIn(k, fg.VIEWER_ENV_DROP)
            self.assertIn(k, e)


class CapTest(unittest.TestCase):
    def test_values(self):
        for hz, kw, want in ((165, {}, 82), (59.94, {}, 29), (143.97, {}, 71), (120, {"mult": 4}, 30),
                             (120, {"cap_to_refresh": False}, 0), (0, {}, 0), (-5, {}, 0), (None, {}, 0),
                             (120, {"generator": "amd", "mult": 4}, 60), (1, {"mult": 25}, 1)):
            self.assertEqual(fg.fps_cap(S(**kw), hz), want, (hz, kw))

    def test_game_env(self):
        e = fg.game_env(S(), B, A, layer_dir="/l", fps_cap=71)
        self.assertEqual((e["DXVK_FRAME_RATE"], e["VKD3D_FRAME_RATE"]), ("71", "71"))
        e = fg.game_env(S(), B, A, layer_dir="/l")
        self.assertNotIn("DXVK_FRAME_RATE", e)
        self.assertNotIn("VKD3D_FRAME_RATE", e)

    def test_osd_file(self):
        self.assertEqual(fg.fg_osd_file(), "/tmp/meat3-fg-%d/osd.txt" % os.getuid())
        self.assertEqual(fg.FG_OSD_ROWS, (("Generated fps", 1), ("Shown fps", 2)))

    def test_osd_argv(self):
        self.assertEqual(fg.helper_argv("/p/GE", helper_dir="/h", osd_file="/tmp/m/osd.txt")[-3:],
                         ["--osd-file", "Z:\\tmp\\m\\osd.txt", "--hud-mask"])
        self.assertNotIn("--osd-file", fg.helper_argv("/p/GE", helper_dir="/h"))
        self.assertEqual(fg.viewer_argv(S(), B, viewer="/v", osd_file="/tmp/m/osd.txt")[-2:], ["--osd-file", "/tmp/m/osd.txt"])
        self.assertNotIn("--osd-file", fg.viewer_argv(S(), B, viewer="/v"))


class ArgsTest(unittest.TestCase):
    def test_game_args(self):
        self.assertEqual(fg.game_args(S()), [])
        self.assertEqual(fg.game_args(S(dlss={"enabled": True})), ["-graphicsadapter=0"])

    def test_viewer_plain(self):
        self.assertEqual(fg.viewer_argv(S(), B, viewer="/v"),
                         ["/v", "--pci", B, "--display", "0", "--fg", "me", "--fg-mult", "2",
                          "--fg-quality", "2", "--mv", "off"])

    def test_osd_moves_to_the_viewer_with_the_generated_rows(self):
        self.assertEqual(fg.osd_on_viewer({}, "/tmp/o"), ({}, {}))
        v, g = fg.osd_on_viewer({"MANGOHUD": "1", "MANGOHUD_CONFIG": "fps,frametime"}, "/tmp/o")
        self.assertEqual(g, {"DISABLE_MANGOHUD": "1"})
        self.assertEqual(v["MANGOHUD_CONFIG"], "legacy_layout=0,fps,frametime,custom_text=Generated fps,exec=sed -n '1s/[^0-9]*//p' /tmp/o,"
                                               "custom_text=Shown fps,exec=sed -n '2s/[^0-9]*//p' /tmp/o")
        self.assertNotIn(":", v["MANGOHUD_CONFIG"])
        self.assertIn("read_cfg", fg.osd_on_viewer({"MANGOHUD": "1"}, "/tmp/o")[0]["MANGOHUD_CONFIG"])
        self.assertEqual(fg.osd_on_viewer({"MANGOHUD": "1", "MANGOHUD_CONFIGFILE": "/c"}, "/tmp/o")[0],
                         {"MANGOHUD": "1", "MANGOHUD_CONFIGFILE": "/c"})

    def test_a_game_without_motion_vectors_gets_the_builtin_generator(self):
        s = dict(fg.defaults(), generator="amd", mult=25, use_mv=True, reflex=True, dlss={"enabled": True})
        n = fg.without_motion(s)
        self.assertEqual((n["generator"], n["mult"], n["use_mv"], n["reflex"], n["dlss"]), ("builtin", 2, False, False, {"enabled": False}))
        self.assertEqual(fg.fps_cap(n, 165), 82)                   # not 165 / 25
        self.assertEqual(fg.without_motion(dict(s, generator="builtin"))["mult"], 25)
        self.assertEqual(s["dlss"], {"enabled": True})
        self.assertEqual(fg.game_args(n), [])                      # -graphicsadapter is for Unreal games

    def test_viewer_is_unlocked_only_when_the_cap_is_off(self):
        s = fg.defaults()
        self.assertNotIn("--unlocked", fg.viewer_argv(s, "0000:03:00.0", viewer="/v"))
        self.assertIn("--unlocked", fg.viewer_argv(dict(s, cap_to_refresh=False), "0000:03:00.0", viewer="/v"))

    def test_viewer_follow_and_warp(self):
        s = S(mult=4, quality=1, use_mv=True, warp=True)
        self.assertEqual(fg.viewer_argv(s, B, viewer="/v", display=1, follow_title="Game"),
                         ["/v", "--pci", B, "--display", "1", "--fg", "me", "--fg-mult", "4",
                          "--fg-quality", "1", "--mv", "on", "--follow-title", "Game", "--fg-warp"])


class CardsTest(unittest.TestCase):
    def test_auto(self):
        self.assertEqual(fg.choose_cards(S(), [gpu(A), gpu(B, 2), gpu(IG, 0, True)]), (B, A, []))

    def test_explicit(self):
        self.assertEqual(fg.choose_cards(S(fg_pci=A, game_pci=B), [gpu(A), gpu(B, 2)]), (A, B, []))

    def test_explicit_fg_only(self):
        self.assertEqual(fg.choose_cards(S(fg_pci=A), [gpu(A), gpu(B, 2)]), (A, B, []))

    def test_single_card(self):
        fgp, gp, pr = fg.choose_cards(S(), [gpu(A, 1), gpu(IG, 0, True)])
        self.assertEqual(gp, "")
        self.assertTrue(pr)

    def test_same_card_twice(self):
        _, _, pr = fg.choose_cards(S(fg_pci=A, game_pci=A), [gpu(A), gpu(B)])
        self.assertTrue(any("same" in p for p in pr))

    def test_unknown_address(self):
        fgp, gp, pr = fg.choose_cards(S(fg_pci="0000:99:00.0"), [gpu(A), gpu(B, 1)])
        self.assertTrue(any("0000:99:00.0" in p for p in pr))
        self.assertEqual(fgp, "")


class PreflightTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        r = self.tmp.name
        self.viewer = os.path.join(r, "viewer")
        open(self.viewer, "w").close()
        os.chmod(self.viewer, 0o755)
        self.layers = os.path.join(r, "layers")
        os.mkdir(self.layers)
        with open(os.path.join(self.layers, "l.json"), "w") as f:
            f.write("{}")
        self.dlss = os.path.join(r, "dlss")
        os.mkdir(self.dlss)
        self.gpus = [gpu(A), gpu(B, 2)]

    def run_pf(self, s=None, **kw):
        a = dict(gpus=self.gpus, viewer=self.viewer, layer_dir=self.layers, dlss_dir=self.dlss,
                 which=lambda n: "/usr/bin/" + n)
        a.update(kw)
        return fg.preflight(s if s is not None else S(enabled=True), **a)

    def test_ready(self):
        self.assertEqual(self.run_pf(), [])

    def test_ready_with_dlss(self):
        with open(os.path.join(self.dlss, "nvngx_dlss.dll"), "wb") as f:
            f.write(fake_pe((3, 8, 10, 0)))
        self.assertEqual(self.run_pf(S(enabled=True, dlss={"enabled": True})), [])

    def test_each_missing(self):
        self.assertTrue(self.run_pf(S()))
        self.assertTrue(self.run_pf(gpus=[gpu(A)]))
        self.assertTrue(self.run_pf(viewer=os.path.join(self.tmp.name, "nope")))
        os.chmod(self.viewer, 0o644)
        self.assertTrue(self.run_pf())
        os.chmod(self.viewer, 0o755)
        self.assertTrue(self.run_pf(layer_dir=self.dlss))
        self.assertEqual(self.run_pf(which=lambda n: None), [])   # no X11 tools needed
        self.assertEqual(len(self.run_pf(S(enabled=True, dlss={"enabled": True}))), 1)

    def test_invalid_dlss_dll(self):
        with open(os.path.join(self.dlss, "nvngx_dlss.dll"), "wb") as f:
            f.write(b"junk")
        self.assertEqual(len(self.run_pf(S(enabled=True, dlss={"enabled": True}))), 1)


def touch(path, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    open(path, "w").close()
    os.chmod(path, mode)


AMD_NAMES = ["fghelper.exe", "amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll"]


class AmdFilesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.h = os.path.join(self.tmp.name, "helper")
        self.pfx = os.path.join(self.tmp.name, "prefix")
        self.sys32 = os.path.join(self.pfx, "pfx", "drive_c", "windows", "system32")

    def present(self):
        return {r["name"]: r["present"] for r in fg.amd_files(self.h, self.pfx)}

    def test_all_missing(self):
        r = fg.amd_files(self.h, self.pfx)
        self.assertEqual([x["name"] for x in r], AMD_NAMES + ["amdxcffx64.dll"])
        self.assertFalse(any(x["present"] for x in r))
        self.assertTrue(all(x["purpose"] for x in r))
        self.assertTrue(all(len(x["purpose"]) <= 60 for x in r))

    def test_present_in_helper_dir(self):
        for n in AMD_NAMES + ["amdxcffx64.dll"]:
            touch(os.path.join(self.h, n))
        self.assertTrue(all(self.present().values()))

    def test_amdxcffx64_in_prefix(self):
        touch(os.path.join(self.sys32, "amdxcffx64.dll"))
        p = self.present()
        self.assertTrue(p["amdxcffx64.dll"])
        self.assertFalse(p["fghelper.exe"])


class AmdBuildersTest(unittest.TestCase):
    def test_find_proton(self):
        with tempfile.TemporaryDirectory() as t:
            def proton(name, text="", model=False):
                d = os.path.join(t, name)
                os.makedirs(os.path.join(d, "contrib"))
                with open(os.path.join(d, "proton"), "w") as f:
                    f.write(text)
                if model:
                    open(os.path.join(d, "contrib", "amdxcffx64.dll"), "w").close()
                return d
            plain, exp, mine = proton("Proton 11.0"), proton("Proton - Experimental", model=True), proton("mine", "PROTON_FSR4_UPGRADE")
            none = {"STEAM_COMPAT_CLIENT_INSTALL_PATH": t}
            self.assertEqual(fg.find_proton(none), "")
            # the game's own Proton has no FSR 4 model: not used (three starts by Steam ran without frames, 2026-12-19)
            self.assertEqual(fg.find_proton(dict(none, STEAM_COMPAT_TOOL_PATHS=f"{plain}::/nope")), "")
            self.assertEqual(fg.find_proton(dict(none, STEAM_COMPAT_TOOL_PATHS=f"{plain}:{exp}")), exp)
            self.assertEqual(fg.find_proton(dict(none, STEAM_COMPAT_TOOL_PATHS=exp, MEAT3_FG_PROTON=mine)), mine)
            proton("compatibilitytools.d/GE-Proton9-27", "PROTON_FSR4_UPGRADE")
            ge = proton("compatibilitytools.d/GE-Proton11-16", "PROTON_FSR4_UPGRADE")
            self.assertEqual(fg.find_proton(dict(none, STEAM_COMPAT_TOOL_PATHS=plain)), ge)

    def test_bridge_argv(self):
        self.assertEqual(fg.bridge_argv(A, bridge="/b/fgbridge"), ["/b/fgbridge", "--pci", A])

    def test_helper_argv(self):
        self.assertEqual(fg.helper_argv("/p/GE", helper_dir="/h"),
                         ["python3", "/p/GE/proton", "run", "/h/fghelper.exe", "--live", "--window", "0,0", "--hud-mask"])

    def test_helper_env(self):
        e = fg.helper_env(A, prefix_dir="/s/fghelper-prefix", base_env={"STEAM_COMPAT_CLIENT_INSTALL_PATH": "/steam"})
        self.assertEqual(e, {"STEAM_COMPAT_DATA_PATH": "/s/fghelper-prefix", "STEAM_COMPAT_CLIENT_INSTALL_PATH": "/steam",
                             "SteamAppId": "0", "SteamGameId": "0", "PROTONFIXES_DISABLE": "1",
                             "DRI_PRIME": "pci-0000_03_00_0", "FSR4_UPGRADE": "1", "MLFG_UPGRADE": "1",
                             "DISABLE_MANGOHUD": "1"})
        e = fg.helper_env(A, prefix_dir="/x", base_env={})
        self.assertEqual(e["STEAM_COMPAT_CLIENT_INSTALL_PATH"], os.path.expanduser("~/.local/share/Steam"))


class AmdPreflightTest(unittest.TestCase):
    run_pf = PreflightTest.run_pf

    def setUp(self):
        PreflightTest.setUp(self)
        r = self.tmp.name
        self.bridge = os.path.join(r, "fgbridge")
        touch(self.bridge, 0o755)
        self.hd = os.path.join(r, "helper")
        for n in AMD_NAMES + ["amdxcffx64.dll"]:
            touch(os.path.join(self.hd, n))
        self.pfx = os.path.join(r, "prefix")
        self.s = S(enabled=True, generator="amd", use_mv=True, dlss={"enabled": True})

    def amd(self, **kw):
        a = dict(bridge=self.bridge, helper_dir=self.hd, prefix_dir=self.pfx, proton_dir="/p/GE")
        a.update(kw)
        s = a.pop("s", self.s)
        return self.run_pf(s, **a)

    def test_ready_amd(self):
        from tests.test_dlss_import import fake_pe
        with open(os.path.join(self.dlss, "nvngx_dlss.dll"), "wb") as f:
            f.write(fake_pe())
        pr = self.amd()
        self.assertEqual(pr, [])

    def test_viewer_not_needed_for_amd(self):
        from tests.test_dlss_import import fake_pe
        with open(os.path.join(self.dlss, "nvngx_dlss.dll"), "wb") as f:
            f.write(fake_pe())
        os.unlink(self.viewer)
        self.assertEqual(self.amd(), [])

    def _others(self, **kw):
        from tests.test_dlss_import import fake_pe
        with open(os.path.join(self.dlss, "nvngx_dlss.dll"), "wb") as f:
            f.write(fake_pe())
        return self.amd(**kw)

    def test_bridge_missing(self):
        os.unlink(self.bridge)
        pr = self._others()
        self.assertEqual(len(pr), 1)
        self.assertEqual(pr[0], fg.INSTALL)           # one thing to do, not a path

    def test_bridge_not_executable(self):
        os.chmod(self.bridge, 0o644)
        self.assertEqual(len(self._others()), 1)

    def test_each_file_missing(self):
        for n in AMD_NAMES + ["amdxcffx64.dll"]:
            p = os.path.join(self.hd, n)
            os.rename(p, p + ".off")
            pr = self._others()
            self.assertEqual(len(pr), 1, n)
            self.assertEqual(pr[0], fg.GET_MODEL if n == "amdxcffx64.dll" else fg.INSTALL, n)
            os.rename(p + ".off", p)

    def test_amdxcffx64_from_prefix(self):
        os.unlink(os.path.join(self.hd, "amdxcffx64.dll"))
        touch(os.path.join(self.pfx, "pfx", "drive_c", "windows", "system32", "amdxcffx64.dll"))
        self.assertEqual(self._others(), [])

    def test_no_proton(self):
        pr = self._others(proton_dir="")
        self.assertEqual(len(pr), 1)
        self.assertIn("Proton", pr[0])

    def test_builtin_unchanged_when_amd_files_missing(self):
        self.assertEqual(self.run_pf(S(enabled=True), bridge="/nope", helper_dir="/nope", proton_dir=""), [])
        os.unlink(self.viewer)
        self.assertEqual(len(self.run_pf(S(enabled=True), bridge="/nope", helper_dir="/nope")), 1)


class HelperBaseEnvTest(unittest.TestCase):
    def test_game_settings_do_not_reach_the_helper(self):
        from meat3.core import framegen as core
        base = {"HOME": "/h", "DISPLAY": ":0", "PROTON_FORCE_NVAPI": "1", "DXVK_NVAPI_GPU_ARCH": "AD100", "VKD3D_DEBUG": "warn",
                "WINEDLLOVERRIDES": "x=d", "STEAM_COMPAT_DATA_PATH": "/game", "STEAM_COMPAT_CLIENT_INSTALL_PATH": "/steam",
                "ROCR_VISIBLE_DEVICES": "1", "MANGOHUD": "1", "MANGOHUD_CONFIG": "fps", "SHOW_ALL_GPUS": "1",
                "VK_INSTANCE_LAYERS": "VK_LAYER_WDB_afr_tw", "DRI_PRIME": "pci-0000_07_00_0", "D4R_WDB_TAP": "1",
                "WDB_TW_MV": "1", "SteamAppId": "1962700", "LD_PRELOAD": "overlay.so", "LOW_LATENCY_LAYER": "1"}
        out = core.helper_base_env(base)
        self.assertEqual(out, {"HOME": "/h", "DISPLAY": ":0", "STEAM_COMPAT_CLIENT_INSTALL_PATH": "/steam"})


class HudMaskSwitchTest(unittest.TestCase):
    def test_on_unless_switched_off(self):
        with mock.patch.dict(os.environ):
            os.environ.pop("MEAT3_FG_HUDMASK", None); os.environ.pop("MEAT3_FG_HUDDUMP", None)
            self.assertIn("--hud-mask", fg.helper_argv("/p"))
            os.environ["MEAT3_FG_HUDMASK"] = "0"
            self.assertNotIn("--hud-mask", fg.helper_argv("/p"))
            self.assertNotIn("--hud-dump", fg.helper_argv("/p"))
            os.environ["MEAT3_FG_HUDDUMP"] = "1"
            self.assertEqual(fg.helper_argv("/p", helper_dir="/h")[-2:], ["--hud-dump", "Z:\\h\\huddump.raw"])


class OsdOnHelperTest(unittest.TestCase):
    def test_moves_mangohud_without_its_log(self):
        helper, game = fg.osd_on_helper({"MANGOHUD": "1", "MANGOHUD_CONFIG": "fps,gpu_stats,output_folder=/x,autostart_log=20,log_interval=200"})
        self.assertEqual(helper, {"MANGOHUD": "1", "MANGOHUD_CONFIG": "fps,gpu_stats"})
        self.assertEqual(game, {"DISABLE_MANGOHUD": "1"})

    def test_config_file_is_kept(self):
        self.assertEqual(fg.osd_on_helper({"MANGOHUD": "1", "MANGOHUD_CONFIGFILE": "/c"})[0], {"MANGOHUD": "1", "MANGOHUD_CONFIGFILE": "/c"})

    def test_nothing_without_mangohud(self):
        for env in ({}, {"MANGOHUD": "0"}, {"MANGOHUD": "1", "DISABLE_MANGOHUD": "1"}):
            self.assertEqual(fg.osd_on_helper(env), ({}, {}))


if __name__ == "__main__":
    unittest.main()
