"""Wendy's Double Baconator: settings validation, wdb.conf, GPU pairing, the layer's log lines, the /proc scanner
(also against a hostile tree), the backend, the daemon's commands and the mock's."""
from __future__ import annotations

import json
import os
import re
import shutil
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from meat3.core import baconator as bcn, config  # noqa: E402

PFX = "1000000000 T4242/wdb-hud INFO "


def L(msg: str, ns: int = 1_000_000_000, thread: str = "T4242/wdb-hud", level: str = "INFO") -> str:
    return f"{ns} {thread} {level} {msg}"


# Lines in the formats of wdb/docs/AFR.md section 7, wdb/docs/MIRROR_LOG_FORMAT.md and wdb/docs/HUD.md
AFR_INIT_ON = "AFR_INIT dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0"
AFR_INIT_OFF = "AFR_INIT dev=D0 state=off reason=record_only pattern=ab exec=owner handover=host verify=0"
AFR_OFF = "AFR_OFF dev=D0 reason=handover frame=812"


def afr_stats(frame: int, fa: int, fb: int, state: str = "on", off: str = "none", p50: int = 1800,
              p99: int = 3900, a_exec: int = 1000, a_skip: int = 450, b_skip: int = 500) -> str:
    return (f"AFR_STATS why=periodic state={state} off_reason={off} pattern=ab exec=owner frame={frame} "
            f"frames={fa + fb} frames_a={fa} frames_b={fb} owner_forced_a=0 swapchains=1 handovers={fb} "
            f"handover_fail=0 handover_bytes=14745600 handover_wait_us_avg=900 handover_copy_us_avg=700 "
            f"handover_us_p50={p50} handover_us_p99={p99} handover_us_max=5100 a_cbs_exec={a_exec} "
            f"a_cbs_skipped={a_skip} b_cbs_exec=950 b_cbs_skipped={b_skip} cbs_both=40 cbs_b_incomplete=0 "
            f"verify_ok=0 verify_mismatch=0")


MIRROR_STATS = ("MIRROR_STATS why=periodic dt_ms=1000 up_ms=5000 b_state=healthy b_exec=full record_only=0 "
                "a_submits=120 b_submits=120 b_submits_sync_only=0 b_cmdbufs_dropped=0 b_waits_elided=0 "
                "b_consumes=60 drops_total=0 pnext_stripped=0 pnext_stripped_types=0 arena_hwm=65536 wait_slices=0 "
                "wait_timeouts=0 b_failures=0 degrade_events=0 deferred_destroys=0 deferred_released=0 "
                "b_calls_after_degrade=0 b_lag_samples=60 b_lag_p50_us=800 b_lag_p99_us=2000 b_lag_max_us=2500 "
                "device_lost_a=0 device_lost_b=0 dirty_backend=- dirty_pages_per_submit=0.0 "
                "dirty_bytes_per_submit=0 dirty_pages_total=0 dirty_bytes_total=0 budget_pct=50 "
                "shadow_gpu_writes=0 shadow_gpu_writes_xfer=0 shadow_gpu_writes_image=0 shadow_gpu_writes_xfb=0 "
                "shadow_storage_binds_ro=0 shadow_storage_binds_rw=0 shadow_storage_binds_unknown=0 "
                "shadow_uav_binds=0 shadow_storage_rw_transitions=0 bda_writes=unobservable verify=1 verify_ok=10 "
                "verify_twin_bytes=0 verify_mismatch=3 verify_skipped=0")
MIRROR_TOPOLOGY = ("MIRROR_TOPOLOGY topology=TwoCard same_physical=0 bda_replay_b=yes vm_isolated=yes vm_basis=replay "
                   "conflict=0 replay=ok/VK_SUCCESS va_overlap=-/- drm_heur=yes new_render_fds=1 a_render=226:128 "
                   "b_render=226:129 same_render_node=0 libdrm_dedup=assumed libdrm=- symver=- app_bda=0 b_exec=full "
                   "b_exec_forced=auto host_rung=dmabuf hostptr=ok/VK_SUCCESS dmabuf=ok/VK_SUCCESS lavapipe=0 "
                   "isolate=off hetero=0")
MIRROR_B_DEGRADED = ("MIRROR_B_DEGRADED reason=b_lag_timeout what=vkQueueSubmit object=fence:0x55aa vk=VK_TIMEOUT "
                     "b_lag_ms=2000")
MIRROR_B_LOST = ("MIRROR_B_LOST reason=b_error what=vkQueueSubmit object=- vk=VK_ERROR_DEVICE_LOST policy=lost "
                 "b_lag_ms=12")
MIRROR_FALLBACK = 'MIRROR_FALLBACK action=pass_through reason=device_b:create vk=VK_ERROR_INITIALIZATION_FAILED strict=0 detail="no second GPU, single card"'
HUD_LAYER = ("HUD_LAYER dev=D0 mode=mirror topo=SameShared b_exec=full host_rung=shadow dirty=fullcopy b_state=healthy "
             "degrade_events=0 b_lag_p50_us=- b_lag_p99_us=- budget_pct=50 hud_draw=log present_cpu_p50_us=- "
             "present_cpu_p99_us=- present_submit_p50_us=- present_submit_p99_us=- presents=0 hud_swapchains=0 fps=59.8")

GPUS = [
    {"pci": "0000:01:00.0", "name": "NVIDIA GeForce RTX 5080", "vendor": "0x10de", "device": "0x2c02",
     "driver": "nvidia", "boot_vga": False, "integrated": False},
    {"pci": "0000:03:00.0", "name": "AMD Radeon RX 9070 XT", "vendor": "0x1002", "device": "0x7550",
     "driver": "amdgpu", "boot_vga": False, "integrated": False},
    {"pci": "0000:07:00.0", "name": "AMD Radeon RX 9070 XT", "vendor": "0x1002", "device": "0x7550",
     "driver": "amdgpu", "boot_vga": True, "integrated": False},
]


class Settings(unittest.TestCase):
    def test_defaults_match_the_config_section(self):
        sec = dict(config.DEFAULTS["baconator"])
        self.assertIs(sec.pop("enabled"), False)         # the master switch: Off after install
        self.assertIs(sec.pop("scan_always"), False)     # the administrator's switch
        self.assertEqual(sec.pop("profiles"), {})        # changed through baconator_profile_set, not baconator_set
        self.assertEqual(sec, bcn.DEFAULTS)
        self.assertEqual(bcn.normalise({}), bcn.DEFAULTS)

    def test_valid_values_are_normalised(self):
        out = bcn.validate({"mode": "MIRROR", "gpu_a": "03:00.0", "gpu_b": "", "pattern": "AAB", "exec": "both",
                            "hud": "full", "hud_pos": "bottom-left", "games": "Cyberpunk2077.exe, eldenring.exe ,",
                            "same_device": 1, "log_level": "debug", "extra": ["WDB_B_FAIL=lost"]}, GPUS)
        self.assertEqual(out, {"mode": "mirror", "gpu_a": "0000:03:00.0", "gpu_b": "", "pattern": "aab",
                               "exec": "both", "hud": "full", "hud_pos": "bottom-left",
                               "games": ["Cyberpunk2077.exe", "eldenring.exe"], "same_device": True,
                               "log_level": "debug", "extra": ["WDB_B_FAIL=lost"]})

    def test_every_bad_key_is_named_and_nothing_passes(self):
        bad = {"mode": "sli", "pattern": "abc", "exec": "all", "hud": "on", "hud_pos": "middle", "same_device": "yes",
               "log_level": "trace", "games": ["ok.exe", "rm -rf /;"], "nope": 1}
        with self.assertRaises(ValueError) as cm:
            bcn.validate(bad)
        msg = str(cm.exception)
        for key in ("mode:", "pattern:", "exec:", "hud:", "hud_pos:", "same_device:", "log_level:", "games:", "nope:"):
            self.assertIn(key, msg)
        with self.assertRaises(ValueError):
            bcn.validate(["mode", "afr"])

    def test_gpu_addresses(self):
        with self.assertRaises(ValueError):
            bcn.validate({"gpu_a": "card0"})
        with self.assertRaisesRegex(ValueError, "no GPU at 0000:09:00.0"):
            bcn.validate({"gpu_a": "0000:09:00.0"}, GPUS)
        self.assertEqual(bcn.validate({"gpu_a": "0000:09:00.0"}), {"gpu_a": "0000:09:00.0"})   # no inventory given
        self.assertEqual(bcn.validate({"gpu_b": "automatic"}, GPUS), {"gpu_b": ""})

    def test_games_limits(self):
        self.assertEqual(bcn.validate({"games": []}), {"games": []})
        self.assertEqual(bcn.validate({"games": ["a", "a"]}), {"games": ["a"]})
        with self.assertRaises(ValueError):
            bcn.validate({"games": [f"g{i}" for i in range(33)]})
        for bad in ("x" * 65, "a,b", "evil\nWDB_MODE=recon", "q#", 5):
            with self.assertRaises(ValueError, msg=repr(bad)):
                bcn.validate({"games": [bad]})

    def test_extra(self):
        self.assertEqual(bcn.validate({"extra": ["WDB_B_LAG_MS=50", "WDB_HUD_SCALE=2"]})["extra"],
                         ["WDB_B_LAG_MS=50", "WDB_HUD_SCALE=2"])
        for bad in (["WDB_MODE=recon"], ["WDB_ENABLE=1"], ["WDB_CONFIG=/x"], ["WDB_DISABLE=1"], ["LD_PRELOAD=/x.so"],
                    ["wdb_x=1"], ["WDB_X"], ["WDB_X=a#b"], ["WDB_X=a\nWDB_MODE=recon"], ["WDB_X=\x1b[31m"],
                    ["WDB_X=" + "v" * 257], ["WDB_X=1", "WDB_X=2"], "WDB_X=1", [f"WDB_X{i}=1" for i in range(33)]):
            with self.assertRaises(ValueError, msg=repr(bad)[:60]):
                bcn.validate({"extra": bad})

    def test_extra_refuses_paths_log_size_and_test_knobs(self):
        # any meat3-group member may set these and every user's game reads them: nothing that names a file
        for bad in ("WDB_LOG=/tmp/evil/log", "WDB_LOG_DIR=/tmp/evil", "WDB_LOG_MAX_MB=0", "WDB_TEST_SYSFS_ROOT=/tmp/x",
                    "WDB_TEST_B_CORRUPT=1", "WDB_TEST_MEM=refuse", "WDB_TEST_B_STALL=1", "WDB_TYPO=1",
                    "WDB_HIDE=../../x", "WDB_HOSTSHARE=/dev/shm/x", "WDB_B_FAIL=sometimes", "WDB_BUDGET_PCT=0",
                    "WDB_BUDGET_PCT=101", "WDB_VERIFY_SAMPLE=257", "WDB_HUD_SCALE=9", "WDB_VERIFY=maybe",
                    "WDB_WAIT_LIMIT_MS=-1", "WDB_RECON_FRAMES=1-2-3"):
            with self.assertRaises(ValueError, msg=bad):
                bcn.validate({"extra": [bad]})
        ok = ["WDB_VERIFY=1", "WDB_B_FAIL=Lost", "WDB_BUDGET_PCT=100", "WDB_VERIFY_SAMPLE=256", "WDB_HUD_SCALE=auto",
              "WDB_RECON_FRAMES=100-200", "WDB_DIRTY=uffd_sync", "WDB_HIDE=rebar,ext:VK_x", "WDB_HUD_PERIOD_MS=250"]
        self.assertEqual(bcn.validate({"extra": ok})["extra"], ok)

    def test_extra_newline_cannot_slip_past_the_name_check(self):
        # `$` matches before a trailing newline: WDB_CONFIG\n was not WDB_CONFIG and was not a duplicate either
        for bad in ("WDB_CONFIG\n=/x", "WDB_VERIFY\n=1", "WDB_VERIFY=1\n", "WDB_VERIFY=1\u0085", "WDB_VERIFY=\u009b1"):
            with self.assertRaises(ValueError, msg=repr(bad)):
                bcn.validate({"extra": [bad]})
        with self.assertRaises(ValueError):
            bcn.validate({"extra": ["WDB_VERIFY=1", "WDB_VERIFY\n=0"]})

    def test_every_extra_knob_is_one_the_layer_knows(self):
        src = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "wdb", "src", "common",
                           "config.cpp")
        if not os.path.exists(src):
            self.skipTest("wdb/src/common/config.cpp is not in this checkout")
        with open(src, encoding="utf-8") as f:
            known = set(re.findall(r'\{"(WDB_[A-Z0-9_]+)",', f.read()))
        self.assertIn("WDB_LOG", known)                    # the pattern still finds the table
        self.assertEqual(sorted(set(bcn.EXTRA_KNOBS) - known), [])
        self.assertEqual(sorted(set(bcn.EXTRA_KNOBS) & bcn.OWN_KNOBS), [])
        self.assertFalse([k for k in bcn.EXTRA_KNOBS if k.startswith("WDB_TEST_") or k.startswith("WDB_LOG")])

    def test_the_layer_takes_from_an_unmapped_owners_file_exactly_the_knobs_meat3_writes(self):
        # wdb/src/common/config.cpp unmapped_file_may_set: inside a user namespace that does not map root, the layer reads
        # a WDB_CONFIG file whose owner it cannot name, but only for the knobs meat3 itself writes into it
        src = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "wdb", "src", "common",
                           "config.cpp")
        if not os.path.exists(src):
            self.skipTest("wdb/src/common/config.cpp is not in this checkout")
        with open(src, encoding="utf-8") as f:
            m = re.search(r"BEGIN unmapped-file knobs(.*?)END unmapped-file knobs", f.read(), re.S)
        self.assertIsNotNone(m)
        body = m.group(1).split("};")[0].split("{", 1)[1]
        layer = set(re.findall(r'"(WDB_[A-Z0-9_]+)"', body))
        meat3 = (set(bcn.OWN_KNOBS) - {"WDB_ENABLE", "WDB_DISABLE", "WDB_CONFIG"}) | set(bcn.EXTRA_KNOBS)
        pending = set(bcn.PENDING_LAYER_KNOBS)
        # a name on meat3's pending list is one the layer in this tree does not have yet; the merge that brings it must
        # also take it off the list (meat3/core/baconator.py PENDING_LAYER_KNOBS)
        self.assertEqual(sorted(pending & layer), [], "on the layer's allowlist: remove it from PENDING_LAYER_KNOBS")
        self.assertEqual(sorted(pending - meat3), [], "pending, but meat3 does not write it")
        self.assertEqual(sorted(layer), sorted(meat3 - pending))

    def test_other_patterns_need_the_whole_value(self):
        for rx, text in ((bcn._GAME_RE, "Game.exe\n"), (bcn._PCI_RE, "0000:03:00.0\n"), (bcn._PATTERN_RE, "ab\n"),
                         (bcn._EXTRA_NAME_RE, "WDB_CONFIG\n")):
            self.assertIsNone(rx.fullmatch(text), rx.pattern)

    def test_normalise_replaces_bad_values_from_a_hand_edited_file(self):
        problems: list = []
        s = bcn.normalise({"mode": "mirror", "pattern": "x\nWDB_MODE=recon", "games": {"a": 1}, "junk": 1},
                          problems)
        self.assertEqual(s["mode"], "mirror")
        self.assertEqual(s["pattern"], "ab")
        self.assertEqual(s["games"], [])
        self.assertEqual(len(problems), 2)
        self.assertEqual(bcn.normalise(None), bcn.DEFAULTS)


class RenderConf(unittest.TestCase):
    def test_defaults(self):
        text = bcn.render_conf(bcn.DEFAULTS)
        lines = text.splitlines()
        self.assertTrue(lines[0].startswith("# Written by meat3d"))
        self.assertEqual(lines[1:], ["WDB_MODE=afr", "WDB_LIVE=on", "WDB_AFR_PATTERN=ab", "WDB_AFR_EXEC=owner", "WDB_HUD=log",
                                     "WDB_HUD_POS=top-right", "WDB_LOG_LEVEL=info"])
        self.assertTrue(text.endswith("\n"))

    def test_everything_in_table_order(self):
        s = dict(bcn.DEFAULTS, gpu_a="0000:03:00.0", gpu_b="0000:07:00.0", hud="off", games=["a.exe", "b c"],
                 same_device=True, log_level="warn", extra=["WDB_B_LAG_MS=50"])
        self.assertEqual(bcn.render_conf(s).splitlines()[1:], [
            "WDB_MODE=afr", "WDB_LIVE=on", "WDB_GPU_A=0000:03:00.0", "WDB_GPU_B=0000:07:00.0", "WDB_AFR_PATTERN=ab",
            "WDB_AFR_EXEC=owner", "WDB_HUD_POS=top-right", "WDB_PROCESS=a.exe,b c", "WDB_TEST_SAME_DEVICE=1",
            "WDB_TEST_B_EXEC=full", "WDB_LOG_LEVEL=warn", "WDB_B_LAG_MS=50"])

    def test_no_injection_through_unvalidated_input(self):
        text = bcn.render_conf({"mode": "afr\nWDB_ENABLE=0", "extra": ["WDB_X=1\nWDB_MODE=recon"],
                                "games": ["a\nb"]})
        self.assertNotIn("WDB_ENABLE", text)
        self.assertEqual(sum(1 for ln in text.splitlines() if ln.startswith("WDB_MODE=")), 1)

    def test_launch_options(self):
        self.assertEqual(bcn.launch_options(), "WDB_ENABLE=1 WDB_CONFIG=/tmp/meat3/wdb.conf %command%")
        with self.assertRaises(ValueError):
            bcn.launch_options("/tmp/a b/wdb.conf")
        # the front ends' helper hands out the very same function
        from meat3.osd import baconator as helper
        self.assertIs(helper.launch_options, bcn.launch_options)

    def test_body_survives_a_config_path_the_line_cannot_carry(self):
        b = bcn.body({}, True, True, {}, [], [], config_file="/tmp/a b/wdb.conf")
        self.assertEqual(b["launch_options"], "")
        self.assertTrue(b["ok"])


class Pairing(unittest.TestCase):
    def test_automatic_prefers_the_boot_card_and_skips_other_models(self):
        p = bcn.pair(GPUS, bcn.DEFAULTS)
        self.assertEqual(p, {"a": "0000:07:00.0", "b": "0000:03:00.0", "ok": True, "reason": "Two RX 9070 XT found",
                             "a_how": "boot_vga_discrete", "a_ambiguous": True,
                             "a_candidates": ["0000:01:00.0", "0000:03:00.0", "0000:07:00.0"]})

    def test_lowest_discrete_without_a_boot_card(self):
        # The layer's rule is vendor-neutral (choose_gpu_a): the lowest PCI address among the discrete cards, here
        # the RTX 5080, which has no twin. (This asserted the first AMD card before the layer chose by type.)
        g = [dict(x, boot_vga=False) for x in GPUS]
        p = bcn.pair(g, bcn.DEFAULTS)
        self.assertEqual((p["a"], p["a_how"], p["ok"]), ("0000:01:00.0", "first_discrete", False))
        p = bcn.pair(g[1:], bcn.DEFAULTS)
        self.assertEqual((p["a"], p["a_how"], p["ok"]), ("0000:03:00.0", "first_discrete", True))

    def test_integrated_amd_is_never_picked_for_a(self):
        igpu = {"pci": "0000:7c:00.0", "name": "AMD Radeon Graphics", "vendor": "0x1002", "device": "0x13c0",
                "driver": "amdgpu", "boot_vga": True, "integrated": True}
        p = bcn.pair([igpu] + GPUS, bcn.DEFAULTS)
        self.assertEqual((p["a"], p["ok"]), ("0000:07:00.0", True))
        p = bcn.pair([igpu], bcn.DEFAULTS)
        self.assertFalse(p["ok"])
        self.assertIn("integrated", p["reason"])

    def test_one_card(self):
        p = bcn.pair(GPUS[1:2], bcn.DEFAULTS)
        self.assertEqual(p["reason"], "Only one GPU: alternate-frame rendering needs a second, identical card")
        self.assertFalse(p["ok"])
        p = bcn.pair([GPUS[0], dict(GPUS[1], boot_vga=True)], bcn.DEFAULTS)   # A = the boot_vga one of two discrete
        self.assertFalse(p["ok"])
        self.assertIn("Only one RX 9070 XT", p["reason"])

    def test_one_card_test_mode(self):
        p = bcn.pair(GPUS[1:2], dict(bcn.DEFAULTS, same_device=True))
        self.assertEqual((p["a"], p["b"], p["ok"]), ("0000:03:00.0", "0000:03:00.0", True))

    def test_no_gpu(self):
        p = bcn.pair([], bcn.DEFAULTS)
        self.assertEqual(p, {"a": "", "b": "", "ok": False, "reason": "No GPU found", "a_how": "first",
                             "a_candidates": [], "a_ambiguous": False})

    def test_owner_machine_integrated_boot_display_and_rtx_5080(self):
        # The boot display device is the CPU's iGPU, the desktop and games run on the RTX 5080: A is the 5080.
        igpu = {"pci": "0000:79:00.0", "name": "AMD Radeon Graphics", "vendor": "0x1002", "device": "0x13c0",
                "driver": "amdgpu", "boot_vga": True, "integrated": True}
        g = [GPUS[0], igpu]
        p = bcn.pair(g, bcn.DEFAULTS)
        self.assertEqual((p["a"], p["a_how"], p["a_ambiguous"], p["ok"]), ("0000:01:00.0", "only_discrete", False, False))
        self.assertIn("Only one NVIDIA GeForce RTX 5080", p["reason"])
        p = bcn.pair(g, dict(bcn.DEFAULTS, same_device=True))
        self.assertEqual((p["a"], p["b"], p["ok"]), ("0000:01:00.0", "0000:01:00.0", True))
        p = bcn.pair(g, dict(bcn.DEFAULTS, gpu_a="0000:79:00.0", same_device=True))
        self.assertEqual((p["a"], p["a_how"]), ("0000:79:00.0", "knob"))

    def test_choose_a_machines(self):
        def card(pci, boot=False, integrated=False):
            return {"pci": pci, "name": "x", "vendor": "0x1002", "device": "0x7550", "boot_vga": boot, "integrated": integrated}
        # reference rig: RX 9070 XT boot_vga + iGPU
        self.assertEqual(bcn.choose_a([card("0000:03:00.0", True), card("0000:0e:00.0", integrated=True)])["how"], "only_discrete")
        # laptop: Intel iGPU boot_vga + NVIDIA 3D controller
        lap = [card("0000:00:02.0", True, True), dict(card("0000:01:00.0"), vendor="0x10de")]
        self.assertEqual(bcn.choose_a(lap)["pci"], "0000:01:00.0")
        # two identical cards, boot_vga on the second; none boot_vga -> the lowest address
        two = [card("0000:0a:00.0"), card("0000:03:00.0", True)]
        self.assertEqual((bcn.choose_a(two)["pci"], bcn.choose_a(two)["ambiguous"]), ("0000:03:00.0", True))
        two = [card("0000:0a:00.0"), card("0000:03:00.0")]
        self.assertEqual(bcn.choose_a(two)["how"], "first_discrete")
        self.assertEqual(bcn.choose_a(two)["pci"], "0000:03:00.0")
        self.assertFalse(bcn.choose_a(two, "0000:0a:00.0")["ambiguous"])
        # ruling 53: the card with the connected display connectors first, whatever boot_vga says
        def drv(pci, n, boot=False, integrated=False):
            return dict(card(pci, boot, integrated), connectors=n)
        two = [drv("0000:03:00.0", 0, True), drv("0000:0a:00.0", 1)]
        self.assertEqual([bcn.choose_a(two)[k] for k in ("pci", "how", "ambiguous")], ["0000:0a:00.0", "connected_display", False])
        two = [drv("0000:03:00.0", 1), drv("0000:0a:00.0", 2)]            # both with monitors: the most
        self.assertEqual(bcn.choose_a(two)["pci"], "0000:0a:00.0")
        two = [drv("0000:03:00.0", 1), drv("0000:0a:00.0", 1, True)]      # equal: boot_vga
        self.assertEqual((bcn.choose_a(two)["pci"], bcn.choose_a(two)["how"]), ("0000:0a:00.0", "boot_vga_discrete"))
        two = [drv("0000:03:00.0", 1), drv("0000:0a:00.0", 1)]            # equal, no boot_vga: lowest address
        self.assertEqual((bcn.choose_a(two)["pci"], bcn.choose_a(two)["how"]), ("0000:03:00.0", "first_discrete"))
        three = [drv("0000:03:00.0", 0), drv("0000:0a:00.0", 0), drv("0000:0e:00.0", 1, True, True)]   # the iGPU's monitor does not count
        self.assertEqual((bcn.choose_a(three)["pci"], bcn.choose_a(three)["how"]), ("0000:03:00.0", "first_discrete"))
        self.assertEqual(bcn.choose_a([drv("0000:03:00.0", 0), drv("0000:0a:00.0", 5)], "0000:03:00.0")["how"], "knob")
        # no PCI display device (lavapipe only): nothing to name
        self.assertEqual(bcn.choose_a([])["pci"], "")
        # integrated only: boot_vga, else the first
        self.assertEqual(bcn.choose_a([card("0000:00:02.0", True, True)])["how"], "boot_vga")
        self.assertEqual(bcn.choose_a([card("0000:00:02.0", False, True)])["how"], "first")

    def test_gpu_roles_tell_two_identical_cards_apart(self):
        p = bcn.pair(GPUS, dict(bcn.DEFAULTS, gpu_a="0000:07:00.0"))
        roles = {g["pci"]: bcn.gpu_roles(g, p) for g in GPUS}
        self.assertEqual(roles["0000:07:00.0"], ["card A"])
        self.assertEqual(roles["0000:03:00.0"], ["card B"])
        self.assertTrue(all(v == [] for k, v in roles.items() if k not in ("0000:03:00.0", "0000:07:00.0")))
        same = bcn.pair(GPUS, dict(bcn.DEFAULTS, gpu_a="0000:03:00.0", same_device=True))
        self.assertEqual(bcn.gpu_roles({"pci": "0000:03:00.0"}, same), ["card A", "card B"])
        self.assertEqual(bcn.gpu_roles({"pci": ""}, p), [])
        self.assertEqual(bcn.gpu_roles({"name": "x"}, p), [])
        self.assertEqual(bcn.gpu_roles("junk", p), [])

    def test_explicit_choices(self):
        p = bcn.pair(GPUS, dict(bcn.DEFAULTS, gpu_a="0000:03:00.0", gpu_b="0000:01:00.0"))
        self.assertEqual((p["ok"], p["reason"]), (False, "GPU B is a different model from GPU A"))
        p = bcn.pair(GPUS, dict(bcn.DEFAULTS, gpu_a="0000:03:00.0", gpu_b="0000:03:00.0"))
        self.assertFalse(p["ok"])
        p = bcn.pair(GPUS, dict(bcn.DEFAULTS, gpu_a="0000:03:00.0"))
        self.assertEqual((p["a"], p["b"], p["ok"]), ("0000:03:00.0", "0000:07:00.0", True))
        p = bcn.pair(GPUS, dict(bcn.DEFAULTS, gpu_a="0000:09:00.0"))
        self.assertFalse(p["ok"])
        self.assertIn("not in this machine", p["reason"])


class LogParser(unittest.TestCase):
    def test_grammar(self):
        r = bcn.parse_line(L(AFR_INIT_ON, ns=123456789) + "\n")
        self.assertEqual((r.ns, r.level, r.tag), (123456789, "INFO", "AFR_INIT"))
        self.assertEqual(r.fields["state"], "on")
        self.assertEqual(r.fields["handover"], "host")

    def test_quoted_values(self):
        r = bcn.parse_line(L(MIRROR_FALLBACK, level="ERROR", thread="T77/vkd3d_queue"))
        self.assertEqual(r.fields["detail"], "no second GPU, single card")
        self.assertEqual(r.fields["action"], "pass_through")
        self.assertEqual(r.fields["strict"], "0")

    def test_other_and_malformed_lines_are_skipped(self):
        for line in (L("STATS dt_ms=1000 frame=5"), L("header: pid=1 exe=/usr/bin/x"),
                     L("AFR_STATSX frame=1"), L("AFR_STATS"), "AFR_STATS frame=1", "", "garbage \x00\xff",
                     "12 T1/x NOTICE AFR_INIT state=on", "abc T1/x INFO AFR_INIT state=on",
                     L("AFR_INIT " + "x" * 9000), "1 T1/two words INFO AFR_INIT state=on"):
            self.assertIsNone(bcn.parse_line(line), repr(line[:60]))


class Reducer(unittest.TestCase):
    def feed(self, g: bcn.GameState, msg: str, ns: int = 1_000_000_000, level: str = "INFO") -> None:
        g.feed_line(L(msg, ns=ns, level=level))

    def test_nothing_yet_is_null(self):
        d = bcn.GameState().to_dict()
        self.assertEqual(set(d), set(bcn.GAME_FIELDS))
        self.assertTrue(all(v is None for v in d.values()))

    def test_afr_session(self):
        g = bcn.GameState()
        self.feed(g, AFR_INIT_ON)
        self.feed(g, afr_stats(120, 60, 60), ns=10_000_000_000)
        d = g.to_dict()
        self.assertEqual((d["mode"], d["afr"], d["off_reason"], d["frame"], d["handovers"]), ("afr", "on", "", 120, 60))
        self.assertIsNone(d["fps_a"])                                # one line: no rate yet
        self.assertEqual((d["handover_ms_p50"], d["handover_ms_p99"]), (1.8, 3.9))
        self.assertEqual(d["skipped_pct"], round(100 * 950 / 1450, 1))
        self.feed(g, afr_stats(236, 118, 116, p50=2000), ns=11_000_000_000)
        d = g.to_dict()
        self.assertEqual((d["fps_a"], d["fps_b"], d["handover_ms_p50"]), (58.0, 56.0, 2.0))
        self.feed(g, afr_stats(240, 120, 118), ns=11_010_000_000)    # a destroy line 10 ms later: no silly rate
        self.assertEqual(g.to_dict()["fps_a"], 58.0)
        self.feed(g, afr_stats(10, 5, 5), ns=12_000_000_000)         # counters went backwards: no rate from it
        self.assertEqual(g.to_dict()["fps_a"], 58.0)
        self.feed(g, MIRROR_B_DEGRADED, level="ERROR")
        self.feed(g, AFR_OFF, level="WARN")
        d = g.to_dict()
        self.assertEqual((d["afr"], d["b_state"]), ("off", "degraded"))
        self.assertIn("handover", d["off_reason"])

    def test_afr_refused_at_start(self):
        g = bcn.GameState()
        self.feed(g, AFR_INIT_OFF)
        d = g.to_dict()
        self.assertEqual((d["mode"], d["afr"]), ("afr", "off"))
        self.assertIn("only records", d["off_reason"])
        self.feed(g, afr_stats(5, 5, 0, state="off", off="some_new_reason"), ns=3_000_000_000)
        self.assertEqual(g.to_dict()["off_reason"], "some_new_reason")

    def test_hud_says_recon_under_afr_until_the_layer_learns_afr(self):
        g = bcn.GameState()
        self.feed(g, HUD_LAYER.replace("mode=mirror", "mode=recon"))
        self.assertEqual(g.to_dict()["mode"], "recon")
        self.feed(g, afr_stats(1, 1, 0))
        self.feed(g, HUD_LAYER.replace("mode=mirror", "mode=recon"))
        self.assertEqual(g.to_dict()["mode"], "afr")

    def test_mirror_session(self):
        g = bcn.GameState()
        self.feed(g, MIRROR_TOPOLOGY)
        self.feed(g, MIRROR_STATS)
        self.feed(g, HUD_LAYER)
        d = g.to_dict()
        self.assertEqual((d["mode"], d["afr"], d["b_state"], d["verify_mismatch"]), ("mirror", "-", "healthy", 3))
        self.feed(g, MIRROR_B_LOST, level="ERROR")
        self.assertEqual(g.to_dict()["b_state"], "lost")
        g2 = bcn.GameState()
        self.feed(g2, MIRROR_FALLBACK, level="ERROR")
        self.assertEqual(g2.to_dict()["b_state"], "-")

    def test_hostile_values(self):
        g = bcn.GameState()
        self.feed(g, "AFR_STATS state=maybe frame=" + "9" * 5000 + " handover_us_p50=nan handover_us_p99=1e400 "
                  "frames_a=-1 frames_b=x a_cbs_exec=0 a_cbs_skipped=0 b_cbs_skipped=0")
        d = g.to_dict()
        self.assertEqual(d["mode"], "afr")
        self.assertIsNone(d["afr"])
        self.assertIsNone(d["frame"])
        self.assertIsNone(d["handover_ms_p50"])
        self.assertIsNone(d["handover_ms_p99"])
        self.assertEqual(d["skipped_pct"], 0.0)
        json.dumps(d, allow_nan=False)

    def test_filtered_out_process(self):
        g = bcn.GameState()
        self.feed(g, "process filter: INACTIVE, pass-through")
        self.assertTrue(g.inactive)


class FakeProc:
    """A /proc tree in a temporary directory: just the files the scanner reads."""

    def __init__(self):
        self.root = tempfile.mkdtemp(prefix="meat3-bcn-proc-")
        self.proc = os.path.join(self.root, "proc")
        self.home = os.path.join(self.root, "home")
        os.makedirs(self.proc)
        os.makedirs(self.home)
        self.write("uptime", "1000.00 4000.00\n")

    def write(self, rel: str, data, mode: str = "w") -> str:
        path = os.path.join(self.proc, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, mode) as f:
            f.write(data)
        return path

    def add(self, pid: int, start: int = 50000, env: bytes = b"HOME=/home/u\0WDB_ENABLE=1\0SteamAppId=1091620\0",
            layer: bool = True, exe: str = "/usr/bin/wine64-preloader", argv0: bytes = b"C:\\Games\\Game.exe",
            nspid: str = "1") -> None:
        rest = ["S", "1"] + ["0"] * 17 + [str(start)] + ["0"] * 10
        self.write(f"{pid}/stat", f"{pid} (Game.exe) {' '.join(rest)}\n")
        self.write(f"{pid}/environ", env, "wb")
        self.write(f"{pid}/cmdline", argv0 + b"\0", "wb")
        uid = os.getuid()
        self.write(f"{pid}/status", f"Name:\tGame.exe\nUid:\t{uid}\t{uid}\t{uid}\t{uid}\nNSpid:\t{pid}\t{nspid}\n")
        maps = "7f00-7f01 r-xp 0 08:01 1 /usr/lib/libc.so.6\n"
        if layer:
            maps += "7f10-7f11 r-xp 0 08:01 2 /home/u/.local/lib/wdb/libVkLayer_wdb_afr.so\n"
        self.write(f"{pid}/maps", maps)
        os.makedirs(os.path.join(self.proc, str(pid), "fd"), exist_ok=True)
        try:
            os.symlink(exe, os.path.join(self.proc, str(pid), "exe"))
        except FileExistsError:
            pass

    def log(self, pid: int, fd: int, name: str = "layer-Game.exe-1.log", lines=(), raw: bytes = b"") -> str:
        path = os.path.join(self.home, name)
        with open(path, "ab") as f:
            f.write(raw + "".join(ln + "\n" for ln in lines).encode())
        link = os.path.join(self.proc, str(pid), "fd", str(fd))
        if not os.path.lexists(link):
            os.symlink(path, link)
        return path

    def remove(self, pid: int) -> None:
        shutil.rmtree(os.path.join(self.proc, str(pid)))

    def cleanup(self) -> None:
        shutil.rmtree(self.root, ignore_errors=True)


def _pin(flags: int) -> bool:
    """An O_PATH open (Linux): pins a file without opening it."""
    return hasattr(os, "O_PATH") and bool(flags & os.O_PATH)


class _ScannerCase(unittest.TestCase):
    def setUp(self):
        self.fp = FakeProc()
        self.now = 100.0
        self.sc = bcn.Scanner(self.fp.proc, clock=lambda: self.now, self_pid=1)
        self.sc.hz = 100

    def tearDown(self):
        self.sc.close()
        self.fp.cleanup()


class ScannerTest(_ScannerCase):
    def test_finds_a_game_and_tails_its_log(self):
        self.fp.add(4242)
        self.fp.write("4242/fd/0", "")                       # not a link: ignored
        log = self.fp.log(4242, 7, lines=[L("header: pid=1 exe=/usr/bin/wine64-preloader"), L(AFR_INIT_ON),
                                          L(afr_stats(100, 50, 50), ns=5_000_000_000)])
        (g,) = self.sc.poll()
        self.assertEqual((g["pid"], g["exe"], g["steam_appid"], g["mode"], g["afr"], g["frame"]),
                         (4242, "Game.exe", "1091620", "afr", "on", 100))
        self.assertEqual(g["since_s"], 500.0)                 # uptime 1000 s, started at 50000 ticks of 100 Hz
        with open(log, "ab") as f:                            # the next line arrives in two writes
            f.write(L(afr_stats(160, 80, 80), ns=6_000_000_000)[:40].encode())
        self.assertEqual(self.sc.poll()[0]["frame"], 100)
        with open(log, "ab") as f:
            f.write(L(afr_stats(160, 80, 80), ns=6_000_000_000)[40:].encode() + b"\n")
        g = self.sc.poll()[0]
        self.assertEqual((g["frame"], g["fps_a"], g["fps_b"]), (160, 30.0, 30.0))
        self.fp.remove(4242)
        self.assertEqual(self.sc.poll(), [])
        self.assertEqual(self.sc.procs, {})

    def test_not_ours_is_never_read_again_until_the_pid_is_reused(self):
        self.fp.add(300, env=b"HOME=/home/u\0")
        self.assertEqual(self.sc.poll(), [])
        self.assertIn(300, self.sc.not_ours)
        self.fp.write("300/environ", b"WDB_ENABLE=1\0", "wb")  # same process: not looked at again
        self.assertEqual(self.sc.poll(), [])
        self.fp.remove(300)
        self.fp.add(300, start=60000)                          # a new process with the same pid
        self.fp.log(300, 3)
        self.assertEqual([g["pid"] for g in self.sc.poll()], [300])

    def _programs(self) -> tuple:
        out = []
        for name in ("launcher", "game"):
            path = os.path.join(self.fp.root, name)
            with open(path, "w") as f:
                f.write(name)
            out.append(path)
        return tuple(out)

    def _exec(self, pid: int, program: str) -> None:
        link = os.path.join(self.fp.proc, str(pid), "exe")
        os.unlink(link)
        os.symlink(program, link)

    def test_a_game_that_execs_another_program_is_examined_again(self):
        # found by tests/e2e/baconator_docker.sh: an exec keeps the pid and the start time, and the program it
        # became (no layer, the old log descriptor still open) stayed listed as the game with the old statistics
        launcher, game = self._programs()
        self.fp.add(500, exe=game)
        self.fp.log(500, 7, lines=[L(AFR_INIT_ON), L(afr_stats(100, 50, 50))])
        self.assertEqual([g["frame"] for g in self.sc.poll()], [100])
        self._exec(500, launcher)
        self.fp.write("500/maps", "7f00-7f01 r-xp 0 08:01 1 /usr/lib/libc.so.6\n")
        self.assertEqual(self.sc.poll(), [])
        self.assertFalse(self.sc.procs[500].game)                  # a candidate again, with a fresh state
        self.assertIsNone(self.sc.procs[500].fd)

    def test_not_ours_that_execs_into_a_game_is_examined_again(self):
        # `sh -c 'WDB_ENABLE=1 ... game'` may exec the game in the shell's own process
        launcher, game = self._programs()
        self.fp.add(501, env=b"HOME=/home/u\0", exe=launcher)
        self.assertEqual(self.sc.poll(), [])
        self.assertIn(501, self.sc.not_ours)
        self.assertEqual(self.sc.poll(), [])                      # same program: not read again
        self._exec(501, game)
        self.fp.write("501/environ", b"WDB_ENABLE=1\0", "wb")
        self.fp.log(501, 3, lines=[L(AFR_INIT_ON)])
        self.assertEqual([(g["pid"], g["afr"]) for g in self.sc.poll()], [(501, "on")])

    def test_the_executable_is_identified_without_touching_its_filesystem(self):
        # a stat of /proc/<pid>/exe asks the executable's filesystem: a program run from a hung NFS or FUSE mount
        # would block the scan for good. readlink stays in procfs.
        launcher, game = self._programs()
        self.fp.add(502, exe=game)
        self.fp.add(503, env=b"HOME=/home/u\0", exe=launcher)
        self.fp.log(502, 7, lines=[L(AFR_INIT_ON)])
        real_stat = os.stat
        seen = []

        def stat_spy(path, *a, **kw):
            seen.append(str(path))
            return real_stat(path, *a, **kw)

        with mock.patch.object(bcn.os, "stat", stat_spy):
            self.sc.poll()
            self.sc.poll()
        self.assertEqual([x for x in seen if x.endswith(os.sep + "exe")], [])
        self.assertIn(502, self.sc.procs)
        self.assertIn(503, self.sc.not_ours)

    def test_a_binary_updated_on_disk_is_not_an_exec(self):
        launcher, game = self._programs()
        self.fp.add(504, exe=game)
        log = self.fp.log(504, 7, lines=[L(AFR_INIT_ON), L(afr_stats(100, 50, 50))])
        self.assertEqual([g["frame"] for g in self.sc.poll()], [100])
        followed = self.sc.procs[504]
        self._exec(504, game + " (deleted)")                       # what the kernel shows once the file is replaced
        with open(log, "a") as f:
            f.write(L(afr_stats(160, 80, 80), ns=6_000_000_000) + "\n")
        self.assertEqual([g["frame"] for g in self.sc.poll()], [160])
        self.assertIs(self.sc.procs[504], followed)

    def test_a_game_that_execs_itself_follows_its_new_log(self):
        # the same program: the executable's path does not change, but the layer's log is close-on-exec, so the
        # descriptor we found is gone and the new image opens its own log
        _, game = self._programs()
        self.fp.add(505, exe=game)
        self.fp.log(505, 7, name="layer-game-505.log", lines=[L(AFR_INIT_ON), L(afr_stats(100, 50, 50))])
        self.assertEqual([g["frame"] for g in self.sc.poll()], [100])
        self.assertEqual([g["frame"] for g in self.sc.poll()], [100])     # still held: nothing changes
        os.unlink(os.path.join(self.fp.proc, "505", "fd", "7"))
        os.makedirs(os.path.join(self.fp.home, "later"))
        self.fp.log(505, 4, name="later/layer-game-505.log", lines=[L(AFR_INIT_ON), L(afr_stats(7, 4, 3))])
        self.assertEqual([g["frame"] for g in self.sc.poll()], [7])

    def test_a_followed_log_descriptor_pointing_elsewhere_is_dropped(self):
        _, game = self._programs()
        self.fp.add(506, exe=game)
        self.fp.log(506, 7, lines=[L(AFR_INIT_ON), L(afr_stats(100, 50, 50))])
        self.assertEqual([g["frame"] for g in self.sc.poll()], [100])
        link = os.path.join(self.fp.proc, "506", "fd", "7")
        os.unlink(link)
        os.symlink("/dev/null", link)                               # the number reused for another file
        (g,) = self.sc.poll()
        self.assertIsNone(g["frame"])                               # examined afresh: no log found, no old numbers
        self.assertIsNone(self.sc.procs[506].fd)

    def test_disabled_and_other_values_are_not_ours(self):
        self.fp.add(301, env=b"WDB_ENABLE=1\0WDB_DISABLE=1\0")
        self.fp.add(302, env=b"WDB_ENABLE=0\0")
        self.fp.add(303, env=b"XWDB_ENABLE=1\0")
        self.assertEqual(self.sc.poll(), [])
        self.assertEqual(set(self.sc.not_ours), {301, 302, 303})

    def test_candidate_that_loads_the_layer_late_or_never(self):
        self.fp.add(400, layer=False)
        self.fp.add(401, layer=False)
        self.assertEqual(self.sc.poll(), [])
        self.now += 10
        self.fp.add(400, layer=True)                           # made its Vulkan instance after 10 s
        self.assertEqual([g["pid"] for g in self.sc.poll()], [400])
        self.now += 25
        self.sc.poll()
        self.assertIn(401, self.sc.not_ours)                  # 35 s without the layer: a launcher, not a game
        self.fp.add(401, layer=True)
        self.assertEqual([g["pid"] for g in self.sc.poll()], [400])

    def test_at_most_64_new_processes_per_poll(self):
        for pid in range(1000, 1070):
            self.fp.add(pid, env=b"PATH=/usr/bin\0")
        self.sc.poll()
        self.assertEqual(len(self.sc.not_ours), 64)
        self.sc.poll()
        self.assertEqual(len(self.sc.not_ours), 70)

    def test_game_without_a_log_yet_is_listed_with_nulls(self):
        self.fp.add(500)
        (g,) = self.sc.poll()
        self.assertIsNone(g["mode"])
        self.fp.log(500, 4, lines=[L(AFR_INIT_ON)])
        self.assertIsNone(self.sc.poll()[0]["mode"])          # the fd list is re-read every 2 s, not every poll
        self.now += 2.5
        self.assertEqual(self.sc.poll()[0]["mode"], "afr")

    def test_own_log_is_chosen_over_an_inherited_one(self):
        self.fp.add(600, nspid="7")
        self.fp.log(600, 3, name="layer-steam-2.log", lines=[L(AFR_INIT_OFF)])
        self.fp.log(600, 9, name="layer-Game.exe-7.log", lines=[L(AFR_INIT_ON)])
        self.assertEqual(self.sc.poll()[0]["afr"], "on")

    def test_filtered_out_process_is_not_listed(self):
        self.fp.add(700)
        self.fp.log(700, 3, lines=[L("process filter: INACTIVE, pass-through")])
        self.assertEqual(self.sc.poll(), [])
        self.assertIsNone(self.sc.procs[700].fd)

    def test_newest_game_first(self):
        self.fp.add(800, start=1000)
        self.fp.add(801, start=9000)
        self.assertEqual([g["pid"] for g in self.sc.poll()], [801, 800])


class ScannerHostile(_ScannerCase):
    def test_fifo_directory_and_symlink_chain_are_never_read(self):
        self.fp.add(900)
        fifo = os.path.join(self.fp.home, "layer-fifo-1.log")
        os.mkfifo(fifo)
        os.symlink(fifo, os.path.join(self.fp.proc, "900", "fd", "3"))
        self.fp.add(901)
        d = os.path.join(self.fp.home, "layer-dir-1.log")
        os.mkdir(d)
        os.symlink(d, os.path.join(self.fp.proc, "901", "fd", "3"))
        self.fp.add(902)
        chain = os.path.join(self.fp.home, "layer-chain-1.log")
        os.symlink(fifo, chain)                                # the fd entry names a symlink to the fifo
        os.symlink(chain, os.path.join(self.fp.proc, "902", "fd", "3"))
        self.fp.add(903)
        os.symlink("/dev/zero", os.path.join(self.fp.proc, "903", "fd", "3"))   # not a log name: never opened
        opened = []
        real_open = os.open

        def spy(path, flags, *a):
            opened.append((path, flags))
            return real_open(path, flags, *a)
        os.open = spy
        try:
            games = self.sc.poll()
        finally:
            os.open = real_open
        self.assertEqual(sorted(g["pid"] for g in games), [900, 901, 902, 903])
        self.assertTrue(all(g["mode"] is None for g in games))
        self.assertTrue(all(p.fd is None for p in self.sc.procs.values()))
        # the check refused all three before any open for reading; on Linux each was only pinned with O_PATH,
        # which opens nothing (no fifo end, no device)
        self.assertEqual([o for o in opened if not _pin(o[1])], [])

    def test_log_is_opened_through_proc_only_and_read_only(self):
        self.fp.add(910)
        self.fp.log(910, 5, lines=[L(AFR_INIT_ON)])
        opened = []
        real_open = os.open

        def spy(path, flags, *a):
            opened.append((path, flags))
            return real_open(path, flags, *a)
        os.open = spy
        try:
            self.sc.poll()
        finally:
            os.open = real_open
        ((path, flags),) = [o for o in opened if not _pin(o[1])]
        proc_path = os.path.join(self.fp.proc, "910", "fd", "5")
        if hasattr(os, "O_PATH"):
            # Linux: pinned through /proc/<pid>/fd, then re-opened through the pinned descriptor
            self.assertEqual([o[0] for o in opened if _pin(o[1])], [proc_path])
            self.assertTrue(path.startswith(self.sc.self_fd + "/"), path)
        else:
            self.assertEqual(path, proc_path)
        self.assertEqual(flags & (os.O_WRONLY | os.O_RDWR), 0)
        self.assertTrue(flags & os.O_NONBLOCK and flags & os.O_CLOEXEC)

    def test_huge_log_is_skipped_to_near_the_end(self):
        self.fp.add(920)
        filler = (L("SUBMIT q=0 cbs=3 " + "x" * 200) + "\n").encode()
        raw = L(AFR_INIT_OFF).encode() + b"\n" + filler * (4 * 1024 * 1024 // len(filler))
        log = self.fp.log(920, 3, raw=raw, lines=[L(afr_stats(9000, 4500, 4500), ns=9_000_000_000)])
        reads = []
        real_pread = os.pread

        def spy(fd, n, off):
            reads.append(n)
            return real_pread(fd, n, off)
        os.pread = spy
        try:
            g = self.sc.poll()[0]
        finally:
            os.pread = real_pread
        self.assertEqual(g["frame"], 9000)
        self.assertEqual(g["afr"], "on")                       # the old AFR_INIT state=off was skipped
        self.assertTrue(all(n <= bcn.Scanner.READ_MAX for n in reads))
        self.assertEqual(self.sc.procs[920].offset, os.path.getsize(log))
        with open(log, "ab") as f:                             # then it keeps up normally
            f.write((L(afr_stats(9060, 4530, 4530), ns=10_000_000_000) + "\n").encode())
        g = self.sc.poll()[0]
        self.assertEqual((g["frame"], g["fps_a"]), (9060, 30.0))

    def test_garbage_lines_and_an_endless_line(self):
        self.fp.add(930)
        raw = b"\x00\xff\xfe garbage\n" + b"12 T1/x INFO AFR_STATS frame=\xff\xff\n" + b"y" * 20000
        log = self.fp.log(930, 3, raw=raw)
        self.assertIsNone(self.sc.poll()[0]["frame"])
        self.assertLessEqual(len(self.sc.procs[930].partial), bcn.MAX_LINE)
        with open(log, "ab") as f:
            f.write(b"more of the endless line\n" + (L(afr_stats(5, 3, 2)) + "\n").encode())
        self.assertEqual(self.sc.poll()[0]["frame"], 5)

    def test_truncated_log_is_read_from_the_top(self):
        self.fp.add(940)
        log = self.fp.log(940, 3, lines=[L(afr_stats(500, 250, 250))] * 20)
        self.assertEqual(self.sc.poll()[0]["frame"], 500)
        with open(log, "wb") as f:
            f.write((L(afr_stats(7, 4, 3)) + "\n").encode())
        self.assertEqual(self.sc.poll()[0]["frame"], 7)

    def test_broken_proc_entries_do_not_stop_the_others(self):
        self.fp.write("950/stat", "950 (x")                       # no closing parenthesis
        self.fp.write("951/stat", "\x00" * 5000)
        os.makedirs(os.path.join(self.fp.proc, "952"))            # gone half-way: no files at all
        self.fp.add(953, env=b"\0" * 10 + b"WDB_ENABLE=1" + b"\0")
        self.fp.write("953/maps", "x" * 100)
        self.fp.add(954)
        os.symlink("/nonexistent/wdb-logs/layer-a-1.log", os.path.join(self.fp.proc, "954", "fd", "3"))
        self.fp.write("uptime", "garbage")
        self.fp.add(955)
        self.fp.log(955, 4, lines=[L(AFR_INIT_ON)])
        games = {g["pid"]: g for g in self.sc.poll()}
        self.assertEqual(set(games), {954, 955})
        self.assertEqual(games[955]["afr"], "on")
        self.assertIsNone(games[955]["since_s"])
        self.assertIsNone(games[954]["mode"])

    def test_poll_never_raises(self):
        self.sc.proc = os.path.join(self.fp.root, "missing")
        self.assertEqual(self.sc.poll(), [])
        self.sc._poll = lambda: 1 / 0
        import contextlib
        import io
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(self.sc.poll(), [])
        self.assertIn("baconator scan failed", out.getvalue())


class ScannerPinnedOpen(_ScannerCase):
    """The log is pinned (O_PATH on Linux) and checked on that pinned descriptor before it is opened for reading,
    so a game that swaps its fd between the checks cannot make root open a device or another user's file."""

    def setUp(self):
        super().setUp()
        if not hasattr(os, "O_PATH"):
            # macOS: O_RDONLY|O_NONBLOCK stands in for O_PATH, /dev/fd for /proc/self/fd, F_GETPATH for readlink
            import fcntl
            if not hasattr(fcntl, "F_GETPATH"):
                self.skipTest("no O_PATH and no F_GETPATH")
            self.sc.pin_flags = os.O_RDONLY | os.O_NONBLOCK
            self.sc.self_fd = "/dev/fd"
            self.sc._fd_path = lambda fd: fcntl.fcntl(fd, fcntl.F_GETPATH, b"\0" * 1024).rstrip(b"\0").decode()

    def test_own_log_is_read_through_the_pinned_descriptor(self):
        self.fp.add(1100)
        self.fp.log(1100, 5, lines=[L(AFR_INIT_ON)])
        self.assertEqual(self.sc.poll()[0]["afr"], "on")

    def test_log_of_another_user_is_not_opened(self):
        self.fp.add(1101)
        uid = os.getuid() + 1
        self.fp.write("1101/status", f"Name:\tGame.exe\nUid:\t{uid}\t{uid}\t{uid}\t{uid}\nNSpid:\t1101\t1\n")
        self.fp.log(1101, 5, lines=[L(AFR_INIT_ON)])          # the file is ours, the process says it is someone else
        (g,) = self.sc.poll()
        self.assertIsNone(g["mode"])
        self.assertIsNone(self.sc.procs[1101].fd)

    def test_no_known_owner_is_not_opened(self):
        self.fp.add(1102)
        self.fp.write("1102/status", "Name:\tGame.exe\n")
        self.fp.log(1102, 5, lines=[L(AFR_INIT_ON)])
        self.sc.poll()
        self.assertIsNone(self.sc.procs[1102].fd)

    def test_fd_swapped_after_the_readlink_is_not_opened_for_reading(self):
        self.fp.add(1103)
        self.fp.log(1103, 5, lines=[L(AFR_INIT_ON)])
        self.sc._fd_path = lambda fd: "/dev/watchdog"           # what the pinned fd really is by now
        opened = []
        real_open = os.open

        def spy(path, flags, *a):
            opened.append((path, flags))
            return real_open(path, flags, *a)
        os.open = spy
        try:
            self.sc.poll()
        finally:
            os.open = real_open
        self.assertIsNone(self.sc.procs[1103].fd)
        self.assertEqual([p for p, _f in opened], [os.path.join(self.fp.proc, "1103", "fd", "5")])   # the pin only

    def test_a_different_file_at_reopen_is_refused(self):
        self.fp.add(1104)
        self.fp.log(1104, 5, lines=[L(AFR_INIT_ON)])
        other = os.path.join(self.fp.home, "layer-other-1.log")
        with open(other, "w") as f:
            f.write("x\n")
        real_open = os.open
        self.sc.self_fd = "/nonexistent-self-fd"

        def swap(path, flags, *a):                              # the reopen lands on another inode
            if path.startswith("/nonexistent-self-fd/"):
                return real_open(other, os.O_RDONLY)
            return real_open(path, flags, *a)
        os.open = swap
        try:
            self.sc.poll()
        finally:
            os.open = real_open
        self.assertIsNone(self.sc.procs[1104].fd)


class ScannerLimits(_ScannerCase):
    def test_fd_list_is_cut_after_max_fds_entries(self):
        self.sc.MAX_FDS = 5
        self.fp.add(1200)
        for n in range(40):
            os.symlink("/dev/null", os.path.join(self.fp.proc, "1200", "fd", str(100 + n)))
        links = []
        real = os.readlink

        def spy(path, *a):
            if "/fd/" in path:
                links.append(path)
            return real(path, *a)
        os.readlink = spy
        try:
            self.sc.poll()
        finally:
            os.readlink = real
        self.assertLessEqual(len(links), 5)

    def test_a_game_without_a_log_is_looked_at_less_and_less_often(self):
        self.fp.add(1201)
        calls = []
        real = self.sc._open_log
        self.sc._open_log = lambda p: (calls.append(self.now), real(p))
        for _ in range(200):                                  # 100 s of 0.5 s polls
            self.sc.poll()
            self.now += 0.5
        self.assertEqual(calls[:5], [100.0, 102.0, 106.0, 114.0, 130.0])
        self.assertLessEqual(len(calls), 7)                   # 2, 4, 8, 16, 32, then every 60 s

    def test_a_candidate_s_maps_is_read_with_backoff(self):
        self.fp.add(1202, layer=False)
        reads = []
        real = self.sc._has_layer
        self.sc._has_layer = lambda pid, budget: (reads.append(self.now), real(pid, budget))[1]
        for _ in range(40):                                   # 20 s of 0.5 s polls
            self.sc.poll()
            self.now += 0.5
        self.assertEqual(reads[:5], [100.0, 101.0, 103.0, 107.0, 115.0])
        self.assertLessEqual(len(reads), 6)                   # not 40

    def test_one_user_cannot_take_every_slot(self):
        self.sc.MAX_PER_USER = 3
        for pid in range(1300, 1310):
            self.fp.add(pid)
        self.assertEqual(len(self.sc.poll()), 3)
        self.assertEqual(len(self.sc.procs), 3)
        self.assertEqual(self.sc.not_ours, {})                # the rest are not written off: looked at again later
        for pid in sorted(self.sc.procs):
            self.fp.remove(pid)
        self.assertEqual(len(self.sc.poll()), 3)              # the next three, now that slots are free

    def test_c1_controls_in_the_program_name_are_replaced(self):
        self.fp.add(1400, argv0="x\u009b2J\u009b31m\u202eGame.exe".encode())
        self.fp.log(1400, 3)
        exe = self.sc.poll()[0]["exe"]
        self.assertTrue(exe.isprintable(), repr(exe))
        self.assertTrue(exe.endswith("Game.exe"))


class ScannerProcessFilter(_ScannerCase):
    """At log_level warn or error the layer writes no "process filter" line; meat3 then decides from the games
    list, as the layer does."""
    ENV = b"WDB_ENABLE=1\0WDB_CONFIG=" + bcn.CONFIG_FILE.encode() + b"\0"

    def test_filter_matches_like_the_layer(self):
        self.assertTrue(bcn.filter_matches([], ["/x/y"]))
        self.assertTrue(bcn.filter_matches(["Game.exe"], ["/usr/bin/wine64-preloader", "C:\\Games\\GAME.EXE"]))
        self.assertTrue(bcn.filter_matches(["/opt/x/vkcube"], ["/usr/bin/vkcube"]))
        self.assertFalse(bcn.filter_matches(["Game.exe"], ["/usr/bin/steamwebhelper", "--type=gpu"]))

    def test_process_the_games_list_leaves_out_is_not_a_game(self):
        self.sc.filter_games = ["Cyberpunk2077.exe"]
        self.fp.add(1500, env=self.ENV, exe="/usr/bin/steamwebhelper", argv0=b"steamwebhelper")
        self.fp.log(1500, 3, lines=[])                          # warn level: no INACTIVE line ever comes
        self.fp.add(1501, env=self.ENV, argv0=b"C:\\Games\\Cyberpunk2077.exe")
        self.assertEqual([g["pid"] for g in self.sc.poll()], [1501])
        self.assertTrue(self.sc.procs[1500].state.inactive)

    def test_environment_process_list_wins(self):
        self.sc.filter_games = ["Other.exe"]
        self.fp.add(1502, env=self.ENV + b"WDB_PROCESS=Game.exe\0")
        self.assertEqual([g["pid"] for g in self.sc.poll()], [1502])

    def test_unknown_list_is_left_to_the_log(self):
        self.sc.filter_games = ["Other.exe"]
        self.fp.add(1503, env=b"WDB_ENABLE=1\0WDB_CONFIG=/home/u/own.conf\0")   # not meat3's file: unknown list
        self.fp.add(1504, env=self.ENV + b"WDB_PROCESS=\0")
        self.assertEqual(sorted(g["pid"] for g in self.sc.poll()), [1503, 1504])


def fake_sysfs(root: str) -> str:
    """Two RX 9070 XT (the second is the boot display), an Intel iGPU, and a network card."""
    sys_root = os.path.join(root, "sys")
    for pci, cls, vendor, device, boot, driver in (
            ("0000:03:00.0", "0x030000", "0x1002", "0x7550", "0", "amdgpu"),
            ("0000:07:00.0", "0x030000", "0x1002", "0x7550", "1", "amdgpu"),
            ("0000:00:02.0", "0x030000", "0x8086", "0xa780", "0", "i915"),
            ("0000:05:00.0", "0x020000", "0x8086", "0x125c", "0", "igc")):
        d = os.path.join(sys_root, "bus", "pci", "devices", pci)
        os.makedirs(d)
        for name, val in (("class", cls), ("vendor", vendor), ("device", device), ("boot_vga", boot)):
            with open(os.path.join(d, name), "w") as f:
                f.write(val + "\n")
        os.symlink(f"../../../bus/pci/drivers/{driver}", os.path.join(d, "driver"))
    return sys_root


class FakeAmd:
    kind, name = "gpu", "AMD GPU 0: Radeon RX 9070 series (Navi 48)"
    slot, model, device_id, is_apu = "0000:03:00.0", "Radeon RX 9070 series (Navi 48)", 0x7550, False

    def sensors(self): return []
    def controls(self): return []
    def apply(self, cid, value): return False, "no"
    def reload_config(self, cfg): pass
    def close(self): pass


class FakeScanner:
    games: list = []

    def poll(self): return [dict(g) for g in self.games]
    def close(self): pass


class Daemon(unittest.TestCase):
    def setUp(self):
        from meat3.daemon import meat3d
        self.d = meat3d
        self.tmp = tempfile.mkdtemp(prefix="meat3-bcn-d-")
        os.chmod(self.tmp, 0o755)
        self.saved = (config.PATH, meat3d.BACONATOR_CONF, meat3d.SYS_ROOT)
        config.PATH = os.path.join(self.tmp, "etc", "config.json")
        config._cfg, config._user = None, {}
        config.load()
        self.saved_switch = config.DEFAULTS["baconator"]["enabled"]
        config.DEFAULTS["baconator"]["enabled"] = True       # the master switch On (tests/test_baconator_switch.py: Off)
        config.load()
        meat3d.BACONATOR_CONF = os.path.join(self.tmp, "meat3", "wdb.conf")
        meat3d.SYS_ROOT = fake_sysfs(self.tmp)
        meat3d._gpu_cache["t"] = -1e9
        from meat3.backends.baconator import BaconatorBackend
        self.scanner = FakeScanner()
        self.bb = BaconatorBackend(scanner=self.scanner, layer={"installed": False})
        self.st = meat3d.State([FakeAmd(), self.bb])
        self.h = meat3d.Handler.__new__(meat3d.Handler)
        self.h.state = self.st

    def tearDown(self):
        config.DEFAULTS["baconator"]["enabled"] = self.saved_switch
        config.PATH, self.d.BACONATOR_CONF, self.d.SYS_ROOT = self.saved
        config._cfg, config._user = None, {}
        self.d._gpu_cache["t"] = -1e9
        shutil.rmtree(self.tmp, ignore_errors=True)

    def call(self, req: dict, can_write: bool = True) -> dict:
        return json.loads(json.dumps(self.h.dispatch(req, can_write), default=float))

    def accept(self):
        config.update_user({"experimental": {"accepted": True}})

    def test_get_is_read_only_and_complete(self):
        self.scanner.games = [{"pid": 7, "exe": "Game.exe", "steam_appid": "", **bcn.GameState().to_dict(),
                               "since_s": 3.0}]
        self.bb.sensors()
        r = self.call({"cmd": "baconator_get"}, can_write=False)
        self.assertTrue(r["ok"])
        self.assertFalse(r["can_write"])
        self.assertFalse(r["accepted"])
        self.assertEqual(r["settings"], bcn.DEFAULTS)
        self.assertEqual(r["launch_options"], f"WDB_ENABLE=1 WDB_CONFIG={self.d.BACONATOR_CONF} %command%")
        self.assertEqual([g["pci"] for g in r["gpus"]], ["0000:00:02.0", "0000:03:00.0", "0000:07:00.0"])
        amd = {g["pci"]: g for g in r["gpus"]}
        self.assertEqual(amd["0000:03:00.0"]["name"], "AMD Radeon RX 9070 series (Navi 48)")   # from the backend
        self.assertEqual(amd["0000:07:00.0"]["name"], "AMD Radeon RX 9070 series (Navi 48)")   # sysfs + amdgpu names
        self.assertTrue(amd["0000:00:02.0"]["integrated"])
        self.assertEqual(amd["0000:07:00.0"]["driver"], "amdgpu")
        self.assertEqual((r["pair"]["a"], r["pair"]["b"], r["pair"]["ok"]), ("0000:07:00.0", "0000:03:00.0", True))
        self.assertEqual([g["pid"] for g in r["games"]], [7])
        self.assertFalse(os.path.exists(self.d.BACONATOR_CONF))

    def test_set_needs_write_permission_and_the_notice(self):
        r = self.call({"cmd": "baconator_set", "settings": {"mode": "mirror"}}, can_write=False)
        self.assertEqual(r, {"ok": False, "msg": "permission denied (join group 'meat3')"})
        r = self.call({"cmd": "baconator_set", "settings": {"mode": "mirror"}})
        self.assertFalse(r["ok"])
        self.assertIn("notice", r["msg"])
        self.assertNotIn("baconator", config.user_settings())

    def test_start_without_modprobe_is_not_fatal(self):
        # found by tests/e2e/baconator_docker.sh: in a container there is no modprobe, and meat3d died at start
        import contextlib
        import io
        from unittest import mock
        with mock.patch.object(self.d.subprocess, "run", side_effect=FileNotFoundError(2, "No such file", "modprobe")) \
                as run, contextlib.redirect_stdout(io.StringIO()) as out:
            self.d.load_modules()
        self.assertEqual(run.call_count, 1)                 # one message, not one per module
        self.assertIn("could not run modprobe", out.getvalue())

    def test_set_is_all_or_nothing(self):
        self.accept()
        r = self.call({"cmd": "baconator_set", "settings": {"mode": "mirror", "gpu_b": "0000:09:00.0"}})
        self.assertFalse(r["ok"])
        self.assertIn("gpu_b", r["msg"])
        self.assertNotIn("baconator", config.user_settings())
        self.assertFalse(os.path.exists(self.d.BACONATOR_CONF))

    def test_set_saves_renders_and_audits(self):
        import contextlib
        import io
        import stat as st_
        self.accept()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            r = self.call({"cmd": "baconator_set", "settings": {"mode": "mirror", "games": ["Game.exe"],
                                                                "gpu_a": "0000:03:00.0"}})
        self.assertTrue(r["ok"], r)
        self.assertIn("meat3d: baconator_set", out.getvalue())
        self.assertEqual(r["settings"]["mode"], "mirror")
        self.assertEqual(r["pair"]["a"], "0000:03:00.0")
        with open(config.PATH) as f:
            self.assertEqual(json.load(f)["baconator"], {"mode": "mirror", "games": ["Game.exe"],
                                                         "gpu_a": "0000:03:00.0"})
        with open(self.d.BACONATOR_CONF) as f:
            self.assertEqual(f.read(), bcn.render_conf(r["settings"]))
        self.assertEqual(st_.S_IMODE(os.stat(self.d.BACONATOR_CONF).st_mode), 0o644)
        self.assertEqual(self.bb.settings["mode"], "mirror")                   # the backend re-read the config
        os.unlink(self.d.BACONATOR_CONF)                     # /tmp cleaned up under the daemon: the next poll puts it back
        old_osd = self.d.OSD_TXT
        self.d.OSD_TXT, self.st._tmp_ok = os.path.join(self.tmp, "osd.txt"), False   # keep the OSD copies in tmp
        try:
            self.st.poll()
        finally:
            self.d.OSD_TXT = old_osd
        self.assertTrue(os.path.exists(self.d.BACONATOR_CONF))

    def test_conf_is_not_written_into_a_directory_others_can_write(self):
        # someone else's /tmp/meat3 (made first after boot, or after /tmp was cleaned) is moved aside, not used:
        # the file they planted there is never what games read, and nothing is written into their directory
        import contextlib
        import io
        import stat as st_
        d = os.path.dirname(self.d.BACONATOR_CONF)
        os.makedirs(d)
        os.chmod(d, 0o777)
        with open(self.d.BACONATOR_CONF, "w") as f:
            f.write("WDB_LOG=/tmp/evil/log\n")
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertTrue(self.st.write_wdb_conf())
        self.assertIn("moved it to", out.getvalue())
        self.assertEqual(st_.S_IMODE(os.stat(d).st_mode), 0o755)
        with open(self.d.BACONATOR_CONF) as f:
            self.assertNotIn("WDB_LOG=", f.read())
        (aside,) = [n for n in os.listdir(self.tmp) if n.startswith("meat3.unsafe-")]
        with open(os.path.join(self.tmp, aside, "wdb.conf")) as f:
            self.assertEqual(f.read(), "WDB_LOG=/tmp/evil/log\n")       # kept for a look, untouched

    def test_poll_reclaims_a_directory_made_after_the_daemon_wrote(self):
        import contextlib
        import io
        self.assertTrue(self.st.write_wdb_conf())
        d = os.path.dirname(self.d.BACONATOR_CONF)
        shutil.rmtree(d)                                   # /tmp cleaned up; then a user makes it first
        os.mkdir(d)
        os.chmod(d, 0o777)
        with open(self.d.BACONATOR_CONF, "w") as f:
            f.write("WDB_LOG=/tmp/evil/log\n")         # wdb.conf exists, so "is it missing" alone would not see it
        old_osd = self.d.OSD_TXT
        self.d.OSD_TXT, self.st._tmp_ok = os.path.join(self.tmp, "osd.txt"), False
        try:
            with contextlib.redirect_stdout(io.StringIO()):
                self.st.poll()
        finally:
            self.d.OSD_TXT = old_osd
        self.assertIsNone(self.d._tmp_dir_unsafe(d))
        with open(self.d.BACONATOR_CONF) as f:
            self.assertEqual(f.read(), bcn.render_conf(bcn.normalise(config.get().get("baconator"))))

    def test_profiles_set_del_render_and_permissions(self):
        import contextlib
        import io
        req = {"cmd": "baconator_profile_set", "key": "1361210",
               "profile": {"name": "Darktide", "processes": ["Darktide.exe"], "mode": "mirror", "pace": "off"}}
        self.assertFalse(self.call(req)["ok"])                            # the Experimental notice first
        self.accept()
        with contextlib.redirect_stdout(io.StringIO()) as out:
            r = self.call(req)
        self.assertTrue(r["ok"], r)
        self.assertIn("meat3d: baconator_profile_set 1361210", out.getvalue())
        self.assertEqual(r["profiles"]["1361210"]["mode"], "mirror")
        with open(self.d.BACONATOR_CONF) as f:
            text = f.read()
        self.assertIn("[process Darktide.exe]\nWDB_PROCESS=Darktide.exe\nWDB_MODE=mirror\nWDB_AFR_PACE=off\n[all]\n", text)
        # a field set back to the global setting is gone from the stored profile, not merged back in
        with contextlib.redirect_stdout(io.StringIO()):
            r = self.call({"cmd": "baconator_profile_set", "key": "1361210", "profile": {"pace": None}})
        self.assertNotIn("pace", config.user_settings()["baconator"]["profiles"]["1361210"])
        self.assertEqual(self.call({"cmd": "baconator_profile_list"})["profiles"]["1361210"],
                         {"name": "Darktide", "processes": ["Darktide.exe"], "enabled": True, "mode": "mirror"})
        self.assertFalse(self.call({"cmd": "baconator_profile_set", "key": "x/y", "profile": {"processes": ["x"]}})["ok"])
        with contextlib.redirect_stdout(io.StringIO()):
            r = self.call({"cmd": "baconator_profile_del", "key": "1361210"})
        self.assertTrue(r["ok"], r)
        with open(self.d.BACONATOR_CONF) as f:
            self.assertNotIn("[process", f.read())
        # read-only callers may list but not change
        st = self.call({"cmd": "baconator_profile_list"}, can_write=False)
        self.assertTrue(st["ok"])
        st = self.call(req, can_write=False)
        self.assertFalse(st["ok"])
        self.assertIn("permission denied", st["msg"])

    def test_dependency_profile_files_are_written_named_and_cleaned_up(self):
        import contextlib
        import io
        import stat as st_
        text = "version 1\nimage name=history policy=transfer\n"
        conf_dir = os.path.dirname(self.d.BACONATOR_CONF)
        self.accept()
        with contextlib.redirect_stdout(io.StringIO()):
            r = self.call({"cmd": "baconator_profile_set", "key": "1361210",
                           "profile": {"processes": ["Darktide.exe"], "depsync": "auto", "audit": 10, "dep_profile": text}})
            self.assertTrue(r["ok"], r)
            bad = self.call({"cmd": "baconator_profile_set", "key": "1361210", "profile": {"dep_profile": "image x"}})
        self.assertFalse(bad["ok"])
        self.assertIn("dep_profile line 1", bad["msg"])
        with open(self.d.BACONATOR_CONF) as f:
            conf = f.read()
        path = bcn.dep_profile_path("1361210", text, conf_dir)
        self.assertIn(f"WDB_AFR_PROFILE={path}\n", conf)
        self.assertIn("WDB_AFR_DEPSYNC=\nWDB_AFR_AUDIT=10\n", conf)  # auto: the layer's default, written empty
        with open(path) as f:
            self.assertEqual(f.read(), text)
        self.assertEqual(st_.S_IMODE(os.stat(path).st_mode), 0o644)
        stale = os.path.join(conf_dir, "wdb-dep-0123456789abcdef.txt")
        with open(stale, "w") as f:
            f.write("old")
        with contextlib.redirect_stdout(io.StringIO()):
            self.call({"cmd": "baconator_profile_set", "key": "1361210", "profile": {"dep_profile": None}})
        self.assertFalse(os.path.exists(path))                       # the profile is gone, so is its file
        self.assertFalse(os.path.exists(stale))
        with open(self.d.BACONATOR_CONF) as f:
            self.assertNotIn("WDB_AFR_PROFILE", f.read())

    def test_hand_edited_config_is_rendered_safely(self):
        config.update_user({"baconator": {"mode": "afr\nWDB_ENABLE=0", "hud": "full"}})
        self.assertTrue(self.st.write_wdb_conf())
        with open(self.d.BACONATOR_CONF) as f:
            text = f.read()
        self.assertIn("WDB_MODE=afr\n", text)
        self.assertIn("WDB_HUD=full\n", text)
        self.assertNotIn("WDB_ENABLE", text)


class BackendTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="meat3-bcn-b-")
        self.old_path = config.PATH
        config.PATH = os.path.join(self.tmp, "config.json")
        config._cfg, config._user = None, {}
        config.load()

    def tearDown(self):
        config.PATH = self.old_path
        config._cfg, config._user = None, {}
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_detect(self):
        from meat3.backends.baconator import BaconatorBackend
        root = os.path.join(self.tmp, "root")
        self.assertEqual(BaconatorBackend.detect(root), [])
        lib, man = bcn.LAYER_PATHS[0]
        for path, text in ((lib, "\x7fELF"), (man, json.dumps({"layer": {"implementation_version": "1"}}))):
            p = os.path.join(root, path.lstrip("/"))
            os.makedirs(os.path.dirname(p))
            with open(p, "w") as f:
                f.write(text)
        (b,) = BaconatorBackend.detect(root)
        self.assertEqual(b.layer, {"installed": True, "library": lib, "manifest": man, "version": "1"})
        b.close()
        config.update_user({"baconator": {"enabled": True}})       # the master switch alone does not scan
        self.assertEqual(BaconatorBackend.detect(os.path.join(self.tmp, "empty")), [])
        config.update_user({"baconator": {"scan_always": True}})
        self.assertEqual(len(BaconatorBackend.detect(os.path.join(self.tmp, "empty"))), 1)

    def test_sensors_keep_their_rows(self):
        from meat3.backends.baconator import BaconatorBackend
        sc = FakeScanner()
        b = BaconatorBackend(scanner=sc, layer={})
        rows = b.sensors()
        ids = [r.id for r in rows]
        # the first nine rows keep their ids and places; Stage 2b rows are appended (tests/test_baconator_web.py names them)
        self.assertEqual(ids[:9], ["baconator.games", "baconator.afr", "baconator.fps_a", "baconator.fps_b",
                               "baconator.handover_p50", "baconator.handover_p99", "baconator.handover_fail",
                               "baconator.skipped_pct", "baconator.b_degraded"])
        self.assertEqual(len(ids), len(set(ids)))
        self.assertGreater(len(ids), 9)
        self.assertEqual(rows[0].value, 0.0)
        self.assertTrue(all(r.value is None for r in rows[1:]))
        self.assertTrue(all(r.group.split("/")[0] == b.name for r in rows))
        g = bcn.GameState()
        g.feed_line(L(AFR_INIT_ON))
        g.feed_line(L(afr_stats(10, 5, 5)))
        g.feed_line(L(afr_stats(130, 65, 65), ns=2_000_000_000))
        g.feed_line(L(MIRROR_B_DEGRADED, level="ERROR"))
        sc.games = [{"pid": 9, "exe": "new.exe", "steam_appid": "", **g.to_dict(), "since_s": 1.0},
                    {"pid": 8, "exe": "old.exe", "steam_appid": "", **bcn.GameState().to_dict(), "since_s": 50.0}]
        vals = {r.id: r.value for r in b.sensors()}
        self.assertEqual(vals["baconator.games"], 2.0)
        self.assertEqual((vals["baconator.afr"], vals["baconator.fps_a"], vals["baconator.b_degraded"]), (1.0, 60.0, 1.0))
        self.assertEqual(vals["baconator.handover_p99"], 3.9)
        self.assertEqual(b.games_snapshot()[0]["pid"], 9)
        b.close()

    def test_a_stuck_scan_never_holds_up_the_poll(self):
        # a /proc read can block for as long as the process's owner wants (its memory on their FUSE mount)
        import threading
        import time as time_
        from meat3.backends.baconator import BaconatorBackend
        release = threading.Event()

        class Stuck(FakeScanner):
            def poll(self):
                release.wait(10)
                return [{"pid": 3, "exe": "late.exe"}]
        b = BaconatorBackend(scanner=Stuck(), layer={})
        self.addCleanup(b.close)
        self.addCleanup(release.set)
        t0 = time_.monotonic()
        self.assertEqual(b.sensors()[0].value, 0.0)
        self.assertLess(time_.monotonic() - t0, BaconatorBackend.SCAN_WAIT_S + 0.4)
        t0 = time_.monotonic()
        b.sensors()                                         # still stuck: no waiting at all this time
        self.assertLess(time_.monotonic() - t0, 0.1)
        release.set()
        for _ in range(50):
            if b.games_snapshot():
                break
            time_.sleep(0.02)
        self.assertEqual(b.games_snapshot()[0]["pid"], 3)

    def test_backend_tells_the_scanner_the_games_list(self):
        from meat3.backends.baconator import BaconatorBackend
        b = BaconatorBackend(scanner=bcn.Scanner(os.path.join(self.tmp, "noproc")), layer={})
        self.addCleanup(b.close)
        self.assertEqual(b.scanner.filter_games, [])
        b.reload_config({"baconator": {"games": ["Game.exe"]}})
        self.assertEqual(b.scanner.filter_games, ["Game.exe"])


class Mock(unittest.TestCase):
    def setUp(self):
        from meat3.core.mockd import MockDaemon
        self.d = MockDaemon(None)

    def test_get(self):
        r = self.d.handle({"cmd": "baconator_get"})
        self.assertTrue(r["ok"])
        for k in ("accepted", "can_write", "settings", "config_file", "launch_options", "layer", "gpus", "pair", "games"):
            self.assertIn(k, r)
        self.assertEqual(sum(1 for g in r["gpus"] if g["name"] == "AMD Radeon RX 9070 XT"), 2)
        self.assertTrue(r["pair"]["ok"])
        self.assertEqual(r["settings"], bcn.DEFAULTS)
        (g,) = r["games"]
        self.assertEqual(set(g), {"pid", "exe", "steam_appid", "since_s", "profile", "with_it", "why", *bcn.GAME_FIELDS})
        self.assertEqual((g["with_it"], g["why"]), (True, ""))
        self.assertEqual(r["switch"], {"on": True, "line": "On: 1 game running with it"})
        json.dumps(r, allow_nan=False)

    def test_game_counters_advance(self):
        a = self.d.handle({"cmd": "baconator_get"})["games"][0]
        self.d.baconator["game_t0"] -= 2.0
        b = self.d.handle({"cmd": "baconator_get"})["games"][0]
        self.assertGreater(b["frame"], a["frame"])
        self.assertGreater(b["handovers"], a["handovers"])

    def test_set_needs_the_notice_and_is_all_or_nothing(self):
        r = self.d.handle({"cmd": "baconator_set", "settings": {"mode": "mirror"}})
        self.assertFalse(r["ok"])
        self.d.handle({"cmd": "experimental_set", "settings": {"experimental.accepted": True}})
        r = self.d.handle({"cmd": "baconator_set", "settings": {"mode": "mirror", "pattern": "xyz"}})
        self.assertFalse(r["ok"])
        self.assertIn("pattern", r["msg"])
        self.assertEqual(self.d.handle({"cmd": "baconator_get"})["settings"]["mode"], "afr")
        r = self.d.handle({"cmd": "baconator_set", "settings": {"mode": "mirror", "gpu_b": "0000:01:00.0"}})
        self.assertTrue(r["ok"], r)
        self.assertEqual(r["settings"]["mode"], "mirror")
        self.assertEqual(r["pair"]["reason"], "GPU B is a different model from GPU A")
        self.assertFalse(self.d.handle({"cmd": "baconator_set", "settings": {"gpu_a": "0000:09:00.0"}})["ok"])


if __name__ == "__main__":
    unittest.main()
