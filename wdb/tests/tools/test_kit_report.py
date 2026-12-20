"""Unit tests for tools/kit_report.py with small synthetic runs and archives, hostile ones included.
Run: /usr/bin/python3 -m unittest discover -s tests/tools   (or python3 -m unittest tests/tools/test_kit_report.py)
"""
import io
import json
import os
import sys
import tarfile
import tempfile
import unittest
import zipfile

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import kit_report as K  # noqa: E402

HEADER = """WDB Stage %(stage)s summary
run_dir: /home/u/wdb-logs/%(base)s
kit: wdb abc1234 built 2026-01-02T03:04:05Z vulkan-headers v1.4.365
started: 2026-01-02T03:10:00Z
gpu_mode: single (auto; discrete AMD GPUs detected: 1)
igpu present: 0000:74:00.0 (vram 2147483648, by bridge)
gpu_a: 0000:03:00.0 (WDB_GPU_A in every launch line of this kit)
display: wayland:wayland-0 x11::0
"""

RECON = """===== system =====
$ uname -a
Linux Test-PC 7.2.9-1-TEST #1 SMP x86_64 GNU/Linux
--- /etc/os-release
PRETTY_NAME="Test Linux"
XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=KDE

===== gpus (lspci -nnk) =====
03:00.0 VGA compatible controller [0300]: AMD Navi 48 [1002:7550] (rev c0)
74:00.0 VGA compatible controller [0300]: AMD Raphael [1002:13c0] (rev cb)

===== sysfs PCI display devices and their upstream bridges =====
--- 0000:03:00.0  vendor=0x1002 device=0x7550 class=0x030000
  boot_vga: 1
  current_link_speed: 32.0 GT/s PCIe
  max_link_speed: 32.0 GT/s PCIe
  current_link_width: 8
  max_link_width: 16
  driver: amdgpu
--- 0000:74:00.0  vendor=0x1002 device=0x13c0 class=0x030000
  boot_vga: 0
  current_link_speed: 16.0 GT/s PCIe
  max_link_speed: 16.0 GT/s PCIe
  current_link_width: 16
  max_link_width: 16

===== done =====
"""


def ll(tid, proc, level, tag, rest, ns=1000):
    return "%d T%d/%s %s %s %s" % (ns, tid, proc, level, tag, rest)


def afr_stats(frames_b=180, handovers=180, nbytes=20480, p50=128, p99=749, **kw):
    f = dict(why="destroy", state="on", off_reason="none", pattern="ab", exec="both", frame=360, frames=360, frames_a=180,
             frames_b=frames_b, owner_forced_a=0, swapchains=0, handovers=handovers, handover_fail=0,
             handover_bytes=handovers * nbytes, handover_wait_us_avg=66, handover_copy_us_avg=1, handover_us_p50=p50,
             handover_us_p99=p99, handover_us_max=p99, a_cbs_exec=0, a_cbs_skipped=0, b_cbs_exec=0, b_cbs_skipped=0, cbs_both=0,
             cbs_b_incomplete=0, verify_ok=handovers, verify_mismatch=0)
    f.update(kw)
    return " ".join("%s=%s" % kv for kv in f.items())


def mirror_stats(**kw):
    f = dict(why="destroy", b_state="healthy", b_exec="full", a_submits=100, b_submits=100, drops_total=0, drop_missing_on_B=0,
             b_failures=0, degrade_events=0, device_lost_a=0, device_lost_b=0)
    f.update(kw)
    return " ".join("%s=%s" % kv for kv in f.items())


def topo(b_exec="full", rung="dmabuf"):
    return "topology=SameShared same_physical=1 b_exec=%s host_rung=%s" % (b_exec, rung)


def make_run(parent, stage="1", base=None, rows=(), files=None, finished=True, summary=True, host="Test-PC"):
    base = base or "stage%s-%s-20260102-031000" % (stage, host)
    d = os.path.join(parent, base)
    os.makedirs(d, exist_ok=True)
    if summary:
        text = HEADER % {"stage": stage, "base": base} + "step                   status   exit  secs   note\n"
        for r in rows:
            text += "%-22s %-8s %-5s %-6s %s\n" % (r[0], r[1], r[2], r[3], r[4] if len(r) > 4 else "")
        text += "\nRADV-sensitive outcomes:\n  x\nfinished: 2026-01-02T03:11:00Z\n" if finished else ""
        write(d, "summary.txt", text)
    write(d, "recon/recon.txt", RECON)
    for name, content in (files or {}).items():
        write(d, name, content)
    return d


def write(d, rel, content):
    p = os.path.join(d, *rel.split("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "w") as f:
        f.write(content)


def make_targz(path, members):
    """members: list of (name, bytes|TarInfo-callable). Names are used verbatim."""
    with tarfile.open(path, "w:gz") as tf:
        for name, data in members:
            if isinstance(data, tarfile.TarInfo):
                tf.addfile(data)
                continue
            ti = tarfile.TarInfo(name)
            ti.size = len(data)
            tf.addfile(ti, io.BytesIO(data))


def tinfo(name, type_, linkname=""):
    ti = tarfile.TarInfo(name)
    ti.type = type_
    ti.linkname = linkname
    return ti


def run_main(args):
    out, err = io.StringIO(), io.StringIO()
    old = sys.stdout, sys.stderr
    sys.stdout, sys.stderr = out, err
    try:
        rc = K.main(args)
    finally:
        sys.stdout, sys.stderr = old
    return rc, out.getvalue(), err.getvalue()


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="kr_test_")
        self.addCleanup(__import__("shutil").rmtree, self.tmp, True)

    def build(self, rundir):
        errs = []
        runs = K.load_inputs([rundir], 64, self.tmp, errs)
        self.assertEqual(errs, [])
        self.assertEqual(len(runs), 1)
        return runs[0]


class SummaryAndVerdicts(Base):
    def test_all_ok_is_pass_and_machine_is_read(self):
        d = make_run(self.tmp, rows=[("recon", "ok", 0, 1), ("install", "ok", 0, 0), ("smoke_plain", "ok", 0, 2, "SMOKE_RESULT pass=3 fail=0 skip=0;")],
                     files={"step-smoke_plain.log": "SMOKE scenario=a result=pass reason=- dur_ms=1 val_errors=0\nSMOKE_RESULT pass=3 fail=0 skip=0\n"
                                                    'DIAG device name="AMD Radeon RX 9070 XT (RADV GFX1201)" type=2\n'
                                                    'DIAG driver name="radv" info="Mesa 26.2.4-arch1.1"\n'})
        r = self.build(d)
        self.assertEqual(r.verdict, "PASS")
        self.assertEqual(r.kit["version"], "abc1234")
        self.assertEqual(r.stage, "stage1")
        self.assertEqual(r.machine["kernel"], "7.2.9-1-TEST")
        self.assertEqual(r.machine["os"], "Test Linux")
        self.assertEqual(r.machine["vulkan_devices"], ["AMD Radeon RX 9070 XT (RADV GFX1201)"])
        self.assertIn("Mesa 26.2.4", r.machine["driver"])
        g = {x["bdf"]: x for x in r.machine["gpus"]}
        self.assertTrue(g["0000:03:00.0"]["link_downgraded"])
        self.assertFalse(g["0000:74:00.0"]["link_downgraded"])
        self.assertEqual(g["0000:03:00.0"]["role"], "A (WDB_GPU_A)")
        text = K.render_run(r)
        self.assertIn("WIDTH DOWNGRADED", text)
        self.assertIn("**Verdict: PASS", text)

    def test_failed_step_gives_reason_and_fail(self):
        d = make_run(self.tmp, rows=[("recon", "ok", 0, 1), ("smoke_plain", "FAIL", 1, 2, "x")],
                     files={"step-smoke_plain.log": "  mismatch: round0 timestamps not monotonic\n"
                                                    'SMOKE scenario=queries result=fail reason="queries: 4 of 47 checks mismatched" dur_ms=1 val_errors=0\n'
                                                    "SMOKE_RESULT pass=14 fail=1 skip=1\n"})
        r = self.build(d)
        self.assertEqual(r.verdict, "FAIL")
        s = r.steps[1]
        self.assertEqual(s.verdict, "FAIL")
        self.assertIn("queries", s.reasons[0])
        self.assertIn("not monotonic", s.reasons[0])
        self.assertIn("FAIL: 1 of 2 steps failed (smoke_plain)", r.verdict_line)

    def test_timeout_and_skipped(self):
        d = make_run(self.tmp, rows=[("a", "TIMEOUT", 124, 180), ("b", "SKIPPED", 77, 0)],
                     files={"step-b.log": "SKIP: no display\n"})
        r = self.build(d)
        self.assertEqual([s.verdict for s in r.steps], ["TIMEOUT", "SKIPPED"])
        self.assertIn("no display", r.steps[1].reasons[0])
        self.assertEqual(r.verdict, "FAIL")

    def test_unknown_step_is_tolerated(self):
        d = make_run(self.tmp, stage="3", rows=[("brand_new_step", "ok", 0, 1, "whatever"), ("another", "weird", 3, 1)])
        r = self.build(d)
        self.assertEqual(r.stage, "stage3")
        self.assertEqual(r.steps[0].verdict, "OK")
        self.assertEqual(r.steps[1].verdict, "UNKNOWN")
        self.assertEqual(r.verdict, "FAIL")
        K.render_run(r)

    def test_incomplete_run_without_summary_uses_console_and_step_logs(self):
        d = make_run(self.tmp, summary=False,
                     files={"stage1-console.log": "[1/3] recon                  ok       (exit 0, 1s) \n[2/3] install                FAIL     (exit 1, 0s) boom\n",
                            "step-vkcheck.log": "partial\n"})
        r = self.build(d)
        self.assertEqual(r.verdict, "FAIL")
        names = [s.name for s in r.steps]
        self.assertEqual(names, ["recon", "install", "vkcheck"])
        self.assertEqual(r.steps[2].verdict, "INCOMPLETE")
        d2 = make_run(self.tmp, base="stage1-Other-20260102-040000", rows=[("recon", "ok", 0, 1)], finished=False)
        r2 = self.build(d2)
        self.assertEqual(r2.verdict, "INCOMPLETE")
        self.assertIn("finished", r2.verdict_line)

    def test_signal_exit_and_mangohud(self):
        d = make_run(self.tmp, rows=[("vkcheck_host", "FAIL", 134, 0, "log line")],
                     files={"step-vkcheck_host.log": "run_stage1.sh: line 232: 69106 Aborted   (core dumped) vkcheck\n[2026] [MANGOHUD] [info] x\n"})
        s = self.build(d).steps[0]
        self.assertTrue(any("SIGABRT" in x for x in s.signals))
        self.assertTrue(any("MangoHud" in x for x in s.reasons))
        self.assertEqual(len(s.signals), 1)

    def test_signal_in_ok_step_warns(self):
        d = make_run(self.tmp, rows=[("recon", "ok", 0, 1)], files={"step-recon.log": "collect_recon.sh: line 282: 68377 Aborted   vulkaninfo\n"})
        r = self.build(d)
        self.assertEqual(r.steps[0].verdict, "WARN")
        self.assertEqual(r.verdict, "PASS WITH WARNINGS")


class Nvidia(Base):
    """The driver fact, the NVIDIA facts, the Xid shout and the differences from the RADV reference."""

    NV_FACTS = ("gpu_vendor=nvidia\ngpu_driver=nvidia\ngpu_driver_source=vkcheck\ngpu_driver_id=4\ngpu_driver_name=NVIDIA\n"
                "gpu_driver_version=580.95.05\ngpu_kernel_driver=nvidia\nnvidia_kernel_modules=open\n")

    def nv_run(self, rows, extra=None):
        files = {"facts.txt": self.NV_FACTS}
        files.update(extra or {})
        return make_run(self.tmp, stage="2", base="stage2-Nv-PC-20260102-031000", rows=rows, files=files)

    def test_driver_and_vendor_are_named_from_the_facts(self):
        r = self.build(self.nv_run([("recon", "ok", 0, 1)]))
        self.assertEqual((r.drv["vendor"], r.drv["driver"], r.drv["version"], r.drv["nvidia_modules"]), ("nvidia", "nvidia", "580.95.05", "open"))
        self.assertIn("NVIDIA, driver nvidia 580.95.05", K.driver_line(r.drv))
        self.assertIn("**GPU and driver: NVIDIA, driver nvidia 580.95.05", K.render_run(r))

    def test_old_archive_without_a_fact_falls_back_to_the_logs(self):
        d = make_run(self.tmp, rows=[("smoke_plain", "ok", 0, 2)],
                     files={"step-smoke_plain.log": 'DIAG device name="AMD Radeon RX 9070 XT (RADV GFX1201)" type=2\nDIAG driver name="radv" info="Mesa 26.2.4"\n'})
        r = self.build(d)
        self.assertEqual((r.drv["vendor"], r.drv["driver"]), ("amd", "radv"))
        self.assertIn("no driver fact", K.driver_line(r.drv))

    def test_skips_for_the_driver_are_expected_other_differences_are_review(self):
        rows = [("smoke_afr_iso_both", "SKIPPED", 77, 0, "single-card isolation of device B is RADV specific; on this driver (nvidia) ..."),
                ("smoke_afr_tp_dmabuf", "SKIPPED", 77, 1, "the dmabuf rung is unavailable on this driver (nvidia)"),
                ("smoke_afr_xfer", "FAIL", 1, 3, "FAIL: the xfer variant was not on"),
                ("recon", "ok", 0, 1)]
        r = self.build(self.nv_run(rows, {"step-smoke_afr_xfer.log": "FAIL: the xfer variant was not on\n"}))
        diff, same, none, missing = K.radv_differences(r)
        kinds = {x["step"]: x["kind"] for x in diff}
        self.assertEqual(kinds["smoke_afr_iso_both"], "expected on this driver")
        self.assertEqual(kinds["smoke_afr_tp_dmabuf"], "expected on this driver")
        self.assertEqual(kinds["smoke_afr_xfer"], "REVIEW")
        self.assertEqual(same, 1)
        self.assertIn("layer_knobs", missing)
        text = K.render_run(r)
        self.assertIn("## Differences from the RADV reference run", text)
        self.assertIn("this run is on **nvidia**".lower(), text.lower())

    def test_isolation_off_by_default_is_expected_on_every_driver(self):
        # Ruling 62 (2026-11-20): without --with-isolation the kits skip the isolation steps with kit_iso_off_reason.
        why = ("the one-card isolation mode (WDB_TEST_ISOLATE=got) is off by default (ruling 62: it reset two machines on 2026-11-20); "
               "start the kit with --with-isolation to run it, attended, on a machine whose owner agrees")
        for nv in (True, False):
            rows = [("smoke_mirror_iso", "SKIPPED", 77, 0, why), ("smoke_afr_iso_both", "SKIPPED", 77, 0, why),
                    ("smoke_afr_iso_owner", "SKIPPED", 77, 0, why), ("recon", "ok", 0, 1)]
            files = {"step-%s.log" % n: "SKIP: %s\n" % why for n in ("smoke_mirror_iso", "smoke_afr_iso_both", "smoke_afr_iso_owner")}
            files["knobs.txt"] = "WDB_AFR_REPORT\n"  # the Stage 2b section (with its isolation block) is shown when a kit fact exists
            d = self.nv_run(rows, files) if nv else make_run(self.tmp, stage="2", base="stage2-Radv-PC-20260103-010000", rows=rows, files=files)
            r = self.build(d)
            kinds = {x["step"]: x["kind"] for x in K.radv_differences(r)[0]}
            for n in ("smoke_mirror_iso", "smoke_afr_iso_both", "smoke_afr_iso_owner"):
                self.assertEqual(kinds.get(n), "expected: isolation off (ruling 62)", (nv, n))
            self.assertNotIn(r.verdict, ("FAIL",))
            text = K.render_run(r)
            self.assertIn("**Not run, as intended**", text)

    def test_a_skip_the_machine_explains_is_not_review(self):
        rows = [("chaos_report", "SKIPPED", 77, 0, "fewer than two display devices the chaos check supports (1)"),
                ("smoke_mirror", "FAIL", 1, 0, "FAIL: broken")]
        r = self.build(make_run(self.tmp, stage="1", base="stage1-Nv-PC-20260102-031000", rows=rows,
                                files={"facts.txt": self.NV_FACTS, "step-smoke_mirror.log": "FAIL: broken\n"}))
        kinds = {x["step"]: x["kind"] for x in K.radv_differences(r)[0]}
        self.assertEqual(kinds.get("chaos_report"), "skipped on this machine")
        self.assertEqual(kinds.get("smoke_mirror"), "REVIEW")

    def test_the_cross_driver_chaos_skip_is_expected_on_this_driver(self):
        why = ("cross-driver pair: needs the chaos exec work (A 0000:01:00.0 is nvidia, B 0000:79:00.0 is amd; "
               "the layer's chaos mode accepts only a B on A's own driver today)")
        rows = [("chaos_report", "SKIPPED", 77, 0, why), ("smoke_mirror", "FAIL", 1, 0, "FAIL: broken")]
        r = self.build(make_run(self.tmp, stage="1", base="stage1-Nv-PC-20260102-031000", rows=rows,
                                files={"facts.txt": self.NV_FACTS, "step-smoke_mirror.log": "FAIL: broken\n"}))
        kinds = {x["step"]: x["kind"] for x in K.radv_differences(r)[0]}
        self.assertEqual(kinds.get("chaos_report"), "expected on this driver")
        self.assertEqual(kinds.get("smoke_mirror"), "REVIEW")

    def test_an_xid_in_the_summary_is_shouted_and_blocks_a_plain_pass(self):
        d = self.nv_run([("recon", "ok", 0, 1)])
        with open(os.path.join(d, "summary.txt"), "a") as f:
            f.write("!!! NVIDIA Xid during this run (1 line(s), journalctl -k): the driver reported a GPU fault.\n")
        r = self.build(d)
        self.assertEqual(r.verdict, "PASS WITH WARNINGS")
        self.assertIn("NVIDIA Xid reported", r.verdict_line)
        self.assertIn("!!! NVIDIA Xid during this run", K.render_run(r))

    def test_stage0_has_no_reference(self):
        r = self.build(make_run(self.tmp, stage="0", base="stage0-Nv-PC-20260102-031000", rows=[("recon", "ok", 0, 1)], files={"facts.txt": self.NV_FACTS}))
        self.assertIn("no RADV reference for stage0", K.render_run(r))


class Findings(Base):
    def run_with_log(self, lines, step="smoke_mirror", extra_files=None, row=("smoke_mirror", "ok", 0, 1)):
        files = {"%s/layer-wdb_smoke-1.log" % step.replace("_", "-"): "\n".join(lines) + "\n"}
        files.update(extra_files or {})
        return self.build(make_run(self.tmp, rows=[row], files=files))

    def test_reclassified_assert_expected_other_unexplained(self):
        r = self.run_with_log([
            ll(1, "wdb_smoke", "ERROR", "MIRROR_ASSERT", "shadow_gpu_write alloc=1 type=2 size=8 name=- cmd=vkCmdFillBuffer rung=shadow reclassified=1"),
            ll(1, "wdb_smoke", "ERROR", "MIRROR_ASSERT", "shadow_gpu_write alloc=2 type=2 size=8 name=- cmd=vkCmdFillBuffer rung=shadow reclassified=0"),
        ])
        fs = r.steps[0].findings
        self.assertEqual(sorted(bool(f.rule) for f in fs), [False, True])
        self.assertEqual(r.steps[0].verdict, "WARN")

    def test_mem_shadow_assert_and_fullcopy_wb_expected(self):
        lines = [ll(1, "mem_shadow", "INFO", "MIRROR_DIRTY", "backend=fullcopy requested=fullcopy"),
                 ll(1, "mem_shadow", "ERROR", "MIRROR_ASSERT", "shadow_gpu_write alloc=2 type=2 size=8 name=- cmd=vkCmdCopyBuffer rung=shadow reclassified=0"),
                 ll(1, "mem_shadow", "ERROR", "MIRROR_WB", "fallback=all_pages cand_mib=1")]
        d = make_run(self.tmp, rows=[("shadow_uffd", "ok", 0, 3)], files={"shadow_uffd/host/fullcopy-default.log": "\n".join(lines) + "\n"})
        r = self.build(d)
        s = r.steps[0]
        self.assertTrue(s.findings and all(f.rule for f in s.findings), [f.as_dict() for f in s.findings])
        self.assertEqual(s.verdict, "OK")
        # the same WB line under another backend is not excused
        lines[0] = ll(1, "mem_shadow", "INFO", "MIRROR_DIRTY", "backend=uffd_async requested=auto")
        d2 = make_run(self.tmp, base="stage1-Other-20260102-050000", rows=[("shadow_uffd", "ok", 0, 3)],
                      files={"shadow_uffd/host/x.log": "\n".join(lines) + "\n"})
        self.assertEqual(self.build(d2).steps[0].verdict, "WARN")

    def test_afr_off_degraded_and_errors_are_listed(self):
        r = self.run_with_log([
            ll(1, "wdb_smoke", "WARN", "AFR_OFF", "dev=D0 reason=handover frame=12"),
            ll(1, "wdb_smoke", "ERROR", "MIRROR_B_DEGRADED", "reason=timeout what=wait object=S3 vk=VK_TIMEOUT b_lag_ms=3000"),
            ll(1, "wdb_smoke", "ERROR", "SOMETHING_ELSE", "boom 1"),
            ll(1, "wdb_smoke", "ERROR", "SOMETHING_ELSE", "boom 2"),
        ])
        tags = {f.tag: f for f in r.steps[0].findings}
        self.assertEqual(set(tags), {"AFR_OFF", "MIRROR_B_DEGRADED", "SOMETHING_ELSE"})
        self.assertEqual(tags["SOMETHING_ELSE"].count, 2)
        self.assertTrue(all(not f.rule for f in tags.values()))
        self.assertEqual(r.steps[0].verdict, "WARN")
        self.assertEqual(r.steps[0].mirror, None)

    def test_isolation_stub_is_expected_fail_by_detection_not_date(self):
        stub = ll(1, "wdb_smoke", "ERROR", "MIRROR_ISOLATE",
                  'mode=got result=fallback reason=no_slot slots=0 detail="scan_got not implemented (stub): see docs/WP12_GOT_CORE.md"')
        log = "isolation fell back (reason=no_slot: GOT core is the stub)\nICD_BRINGUP FAIL WDB_GPU_A matches no physical device vk=0\n" \
              "FAIL: icd_bringup (iso) printed no result line (exit 1)\n"
        r = self.run_with_log([stub], step="smoke_mirror_iso", row=("smoke_mirror_iso", "FAIL", 1, 1),
                              extra_files={"step-smoke_mirror_iso.log": log, "smoke-iso/layer-wdb_smoke-2.log": stub + "\n"})
        s = r.steps[0]
        self.assertEqual(s.verdict, "KNOWN-ISSUE")
        self.assertEqual(r.verdict, "PASS WITH WARNINGS")
        self.assertIn("iso_icd_bringup_vk0", s.rules_hit)
        self.assertIn("matches no physical device vk=0", s.reasons[0])
        # without the stub evidence the same exit is a plain failure
        d = make_run(self.tmp, base="stage1-Other-20260102-060000", rows=[("smoke_mirror_iso", "FAIL", 1, 1)],
                     files={"step-smoke_mirror_iso.log": "FAIL: something else broke\n"})
        self.assertEqual(self.build(d).steps[0].verdict, "FAIL")

    def test_iso_other_icd_failure_stays_fail(self):
        for icd, code in (("ICD_BRINGUP FAIL vkCreateDevice returned VK_ERROR_DEVICE_LOST", 3),
                          ("ICD_BRINGUP FAIL WDB_GPU_A matches no physical device vk=0", 3)):
            log = "isolation fell back (reason=no_slot: GOT core is the stub)\n%s\nFAIL: icd_bringup (iso) printed no result line (exit %d)\n" % (icd, code)
            d = make_run(self.tmp, base="stage1-X-2026010%d-060000" % code, rows=[("smoke_mirror_iso", "FAIL", 1 if code == 1 else code, 1)],
                         files={"step-smoke_mirror_iso.log": log})
            self.assertEqual(self.build(d).steps[0].verdict, "FAIL")

    def test_unknown_status_fails_closed(self):
        d = make_run(self.tmp, stage="3", rows=[("game_run", "CRASHED", 139, 4), ("foo", "BROKEN", 2, 1)])
        r = self.build(d)
        self.assertEqual(r.verdict, "FAIL")
        self.assertNotIn("PASS", r.verdict_line.split(":")[0].replace("FAIL", ""))

    def test_iso_stub_does_not_hide_a_real_failure(self):
        log = "isolation fell back (reason=no_slot: GOT core is the stub)\nFAIL: MIRROR_ISOLATE bad thing\n"
        d = make_run(self.tmp, rows=[("smoke_mirror_iso", "FAIL", 1, 1)], files={"step-smoke_mirror_iso.log": log})
        self.assertEqual(self.build(d).steps[0].verdict, "FAIL")

    def test_chaos_fallback_expected_and_manual_run_afr_off(self):
        chaos = ll(1, "wdb_smoke", "ERROR", "MIRROR_FALLBACK", 'action=pass_through reason=chaos_report_only strict=0 detail="x"')
        d = make_run(self.tmp, stage="2", rows=[("chaos_report", "ok", 0, 1)],
                     files={"chaos_report/layer-wdb_smoke-3.log": chaos + "\n",
                            "d1-afr/layer-Darktide.exe-9.log": ll(1, "Darktide.exe", "WARN", "AFR_OFF", "dev=D0 reason=record_only frame=0") + "\n"})
        r = self.build(d)
        self.assertEqual(r.steps[0].verdict, "OK")
        self.assertEqual(r.steps[1].name, "manual:d1-afr")
        self.assertTrue(all(f.rule == "afr_off_one_card_game" for f in r.steps[1].findings))


class Details(Base):
    def test_mirror_details(self):
        lines = [ll(1, "vkcube", "INFO", "MIRROR_TOPOLOGY", topo("full", "shadow")),
                 ll(1, "vkcube", "INFO", "MIRROR_MEM_INIT", "host_rung_ceiling=shadow b_exec=full"),
                 ll(1, "vkcube", "INFO", "MIRROR_DIRTY", "backend=uffd_async"),
                 ll(1, "vkcube", "INFO", "MIRROR_STATS", mirror_stats(drops_total=7, drop_missing_on_B=5, drop_scope_suppressed=2))]
        d = make_run(self.tmp, rows=[("vkcube_mirror", "ok", 0, 8)], files={"vkcube-mirror/layer-vkcube-4.log": "\n".join(lines) + "\n"})
        m = self.build(d).steps[0].mirror
        self.assertEqual(m["topology"], {"SameShared": 1})
        self.assertIn("yes", m["b_executed"])
        self.assertEqual(m["host_rung"], {"shadow": 1})
        self.assertEqual(m["drops_by_reason"], {"missing_on_B": 5, "scope_suppressed": 2})
        self.assertEqual(m["degrade_events"], 0)

    def test_presentation_drops_apart(self):
        """drop_present_image / drop_present_scope (appended) are not drop reasons; drops_unexpected is what the report flags, and a
        log without the split (an older layer) counts every drop as unexpected."""
        new = [ll(1, "vkcube", "INFO", "MIRROR_TOPOLOGY", topo("full", "shadow")),
               ll(1, "vkcube", "INFO", "MIRROR_STATS", mirror_stats(drops_total=1504, drop_missing_on_B=904, drop_scope_suppressed=600,
                                                                   drop_present_image=904, drop_present_scope=600, drops_unexpected=0))]
        old = [ll(2, "vkcube", "INFO", "MIRROR_TOPOLOGY", topo("full", "shadow")),
               ll(2, "vkcube", "INFO", "MIRROR_STATS", mirror_stats(drops_total=7, drop_missing_on_B=7))]
        d = make_run(self.tmp, rows=[("vkcube_mirror", "ok", 0, 8)],
                     files={"vkcube-mirror/layer-vkcube-4.log": "\n".join(new) + "\n", "vkcube-mirror/layer-vkcube-5.log": "\n".join(old) + "\n"})
        r = self.build(d)
        m = r.steps[0].mirror
        self.assertEqual(m["drops_by_reason"], {"missing_on_B": 911, "scope_suppressed": 600})
        self.assertEqual(m["drops_present"], 1504)
        self.assertEqual(m["drops_unexpected"], 7)
        self.assertEqual(r.steps[0].metrics()["mirror.drops_unexpected"], 7)
        self.assertNotIn("mirror.drops_total", r.steps[0].metrics())

    def test_drops_after_degrade_apart(self):
        """drops_after_degrade (appended, kit-f): after the chaos_shared_queue_wait degrade the b_not_active drops are expected; the
        layer leaves them out of drops_unexpected, the report shows them apart and flags nothing."""
        st = ll(1, "wdb_smoke", "INFO", "MIRROR_STATS", mirror_stats(drops_total=16, drop_b_not_active=16, drop_present_image=0, drop_present_scope=0,
                                                                     drops_unexpected=0, degrade_events=1, drops_after_degrade=16))
        d = make_run(self.tmp, rows=[("vkcube_mirror", "ok", 0, 8)], files={"vkcube-mirror/layer-wdb_smoke-4.log": st + "\n"})
        r = self.build(d)
        m = r.steps[0].mirror
        self.assertEqual(m["drops_unexpected"], 0)
        self.assertEqual(m["drops_after_degrade"], 16)
        self.assertEqual(m["drops_by_reason"], {"b_not_active": 16})
        self.assertEqual(r.steps[0].metrics()["mirror.drops_unexpected"], 0)
        self.assertEqual(r.steps[0].metrics()["mirror.drops_after_degrade"], 16)

    def test_host_rung_used_and_live_appended(self):
        """MIRROR_MEM host_rung_used (appended after the pre-mortem fields) and MIRROR_STATS live= (appended last) are read."""
        mem = ("why=destroy backend=uffd_async rebar_shared=0 rebar_shadowed=0 rebar_fallbacks=0 rebar_other=0 host_shared=3 "
               "host_shadowed=0 host_fallbacks=0 host_other=0 shadows_created=0 shadow_created_mib=0 shadow_mib_hwm=0 "
               "init_zero_b_us=0 init_zero_b_us_max=0 dmabuf_allocs=3 hostptr_allocs=0 host_rung_used=dmabuf")
        lines = [ll(1, "vkcube", "INFO", "MIRROR_TOPOLOGY", topo("full", "dmabuf")),
                 ll(1, "vkcube", "INFO", "MIRROR_MEM", mem),
                 ll(1, "vkcube", "INFO", "MIRROR_STATS", mirror_stats(live="off"))]
        d = make_run(self.tmp, rows=[("vkcube_mirror", "ok", 0, 8)], files={"vkcube-mirror/layer-vkcube-4.log": "\n".join(lines) + "\n"})
        r = self.build(d)
        m = r.steps[0].mirror
        self.assertEqual(m["host_rung_used"], {"dmabuf": 1})
        self.assertEqual(m["live"], {"off": 1})
        text = K.render_run(r)
        self.assertIn("dmabuf (ceiling -; used dmabuf)", text)
        self.assertIn("; WDB_LIVE switch: off", text)

    def test_premortem_memory_classes_budget_tolerated(self):
        mem = ("why=destroy backend=uffd_async rebar_shared=1 rebar_shadowed=2 rebar_fallbacks=3 rebar_other=0 host_shared=4 "
               "host_shadowed=5 host_fallbacks=0 host_other=1 shadows_created=7 shadow_created_mib=12 shadow_mib_hwm=9 "
               "init_zero_b_us=40 init_zero_b_us_max=52")
        lines = [ll(1, "vkcube", "INFO", "MIRROR_ICD_TOLERATED", "diff=heap0_size rule=heap_size_within_20_permille"),
                 ll(1, "vkcube", "INFO", "MIRROR_TOPOLOGY", topo("full", "shadow")),
                 ll(1, "vkcube", "INFO", "MIRROR_BUDGET", "src=budget pct=100 same_device=0 hide_rebar=0 rebar_types_hidden=0 heaps=2 pct_host=50"),
                 ll(1, "vkcube", "INFO", "MIRROR_MEM", mem.replace("why=destroy", "why=periodic").replace("rebar_shared=1", "rebar_shared=0")),
                 ll(1, "vkcube", "INFO", "MIRROR_MEM", mem),
                 ll(1, "vkcube", "INFO", "MIRROR_STATS", mirror_stats())]
        d = make_run(self.tmp, rows=[("vkcube_mirror", "ok", 0, 8)], files={"vkcube-mirror/layer-vkcube-4.log": "\n".join(lines) + "\n"})
        r = self.build(d)
        m = r.steps[0].mirror
        self.assertEqual((m["mem_classes"]["rebar_shared"], m["mem_classes"]["host_shadowed"], m["mem_classes"]["shadow_mib_hwm"]), (1, 5, 9))
        self.assertEqual(m["pct_host"], ["50"])
        self.assertEqual(m["tolerated"], ["heap0_size"])
        text = K.render_run(r)
        self.assertIn("rebar shared/shadowed/fallbacks/other 1/2/3/0; host 4/5/0/1; shadows created 7 (12 MiB, high water 9 MiB)", text)
        self.assertIn("host-heap budget pct_host=50", text)
        self.assertIn("identity differences tolerated: heap0_size", text)

    def test_premortem_handover_parts(self):
        d = self.afr_run(1_000_000)
        log = os.path.join(d, "vkcube-afr", "layer-vkcube-4.log")
        with open(log) as fh:
            body = fh.read()
        body = body.replace(" AFR_STATS ", " AFR_STATS handover_diag_us_p50=195000 handover_diag_us_p99=196000 handover_diag_us_max=200000 "
                                           "handover_host_leg_us_p50=900 handover_host_leg_us_p99=1100 handover_host_leg_us_max=1500 ", 1)
        with open(log, "w") as fh:
            fh.write(body)
        r = self.build(d)
        a = r.steps[0].afr
        self.assertEqual((a["handover_diag_us_p50"], a["handover_host_leg_us_max"], a["stage2a_held_us_p50"]), (195000, 1500, None))
        self.assertIn("diagnostics left out of the handover p50/p99/max 195000 / 196000 / 200000 us; host leg p50/p99/max 900 / 1100 / 1500 us",
                      K.render_run(r))

    def test_handover_split_legs(self):
        """AFR.md 12.9: the deferred handover's legs (lane w7-handover), read from AFR_STATS and printed with the handover parts."""
        d = self.afr_run(1_000_000)
        log = os.path.join(d, "vkcube-afr", "layer-vkcube-4.log")
        with open(log) as fh:
            body = fh.read()
        body = body.replace(" AFR_STATS ", " AFR_STATS handover_split=60 handover_ts=60 handover_us_avg=2210 handover_queued_us_avg=12 "
                                           "handover_b_render_us_avg=1760 handover_b_copyout_us_avg=410 handover_after_b_us_avg=28 "
                                           "handover_copyin_us_avg=495 handover_xfer_us_avg=933 ", 1)
        with open(log, "w") as fh:
            fh.write(body)
        r = self.build(d)
        a = r.steps[0].afr
        self.assertEqual((a["handover_split"], a["handover_ts"], a["handover_b_render_us_avg"], a["handover_xfer_us_avg"]), (60, 60, 1760, 933))
        self.assertIn("legs (avg us over 60 handovers, B timestamps on 60): total 2210 = queued 12 + B still rendering 1760 + "
                      "B copy-out 410 + fence to copy-in 28; A copy-in 495; transfer itself 933", K.render_run(r))
        self.assertEqual(K.handover_split([{"handover_split": "10", "handover_ts": "10", "handover_us_avg": "100"},
                                           {"handover_split": "30", "handover_ts": "30", "handover_us_avg": "200"}])["handover_us_avg"], 175)

    def test_pack_stats_ruling_58(self):
        """Ruling 58: AFR_XFER_PACK_STATS summed over the processes, the ratio printed with the handover parts; absent: nothing."""
        d = self.afr_run(1_000_000)
        log = os.path.join(d, "vkcube-afr", "layer-vkcube-4.log")
        with open(log) as fh:
            body = fh.read()
        body += ll(1, "vkcube", "INFO", "AFR_XFER_PACK_STATS",
                   "why=destroy pack=auto pack_handover_n=100 pack_handover_packed=90 pack_handover_raw_bytes=1000 pack_handover_sent_bytes=600 "
                   "pack_handover_ratio=0.600 pack_handover_out_us_avg=200 pack_handover_in_us_avg=300 pack_handover_ts=100/50 "
                   "pack_handover_raw_why=backoff:10 pack_dep_n=0 pack_dep_packed=0 pack_dep_raw_bytes=0 pack_dep_sent_bytes=0 pack_dep_ratio=0.000 "
                   "pack_dep_out_us_avg=0 pack_dep_in_us_avg=0 pack_dep_ts=0/0 pack_dep_raw_why=-") + "\n"
        with open(log, "w") as fh:
            fh.write(body)
        r = self.build(d)
        p = r.steps[0].afr["pack"]
        self.assertEqual((p["handover"]["n"], p["handover"]["ratio"], p["handover"]["in_us_avg"], p["handover"]["raw_why"]),
                         (100, 0.6, 300, {"backoff": 10}))
        self.assertIn("packed transfers (WDB_AFR_XFER_PACK=auto): handover ratio 0.600 (packed 90/100; GPU out/in avg 200/300 us; "
                      "raw why backoff:10)", K.render_run(r))
        s = K.pack_summary([{"pack": "auto", "pack_dep_n": "10", "pack_dep_raw_bytes": "100", "pack_dep_sent_bytes": "50", "pack_dep_ts": "10/10",
                             "pack_dep_out_us_avg": "100"},
                            {"pack": "auto", "pack_dep_n": "30", "pack_dep_raw_bytes": "300", "pack_dep_sent_bytes": "100", "pack_dep_ts": "30/30",
                             "pack_dep_out_us_avg": "200"}])
        self.assertEqual((s["dep"]["ratio"], s["dep"]["out_us_avg"]), (0.375, 175))

    def test_bufw_ruling_60(self):
        """Ruling 60: AFR_BUFW summed over the processes and printed under the AFR steps; absent (older layer): nothing."""
        d = self.afr_run(1_000_000)
        log = os.path.join(d, "vkcube-afr", "layer-vkcube-4.log")
        with open(log) as fh:
            body = fh.read()
        body += ll(1, "vkcube", "INFO", "AFR_BUFW",
                   "why=destroy bufwrite=both frames=100 cbs_submitted=400 cbs_render=300 cbs_owner_only=200 cbs_both=100 bufw_both=80 "
                   "bufw_only=60 bufw_storage=70 bufw_unreflected=0 bufw_bda=10 bufw_xfer=5 owner_only_pct=66.6 render_per_frame=3.0 "
                   "owner_only_per_frame=2.0") + "\n"
        with open(log, "w") as fh:
            fh.write(body)
        r = self.build(d)
        b = r.steps[0].afr["bufw"]
        self.assertEqual((b["cbs_render"], b["cbs_owner_only"], b["bufw_both"], b["bufw_only"], b["owner_only_pct"], b["render_per_frame"]),
                         (300, 200, 80, 60, 66.7, 3.0))
        self.assertIn("buffer writes (WDB_AFR_BUFWRITE=both): 300 render command buffers (3.0 per frame), 200 on the owner only (66.7%), "
                      "100 on both devices; 80 of them for a GPU buffer write, 60 for that alone (storage 70, unreflected 0, bda 10, xfer 5)",
                      K.render_run(r))
        self.assertEqual(K.bufw_summary([]), {})
        self.assertEqual(K.bufw_cell({}), "")

    def test_premortem_fields_absent_older_layer(self):
        r = self.build(self.afr_run(1_000_000))
        self.assertIsNone(r.steps[0].afr["handover_diag_us_p50"])
        self.assertIsNone(r.steps[0].afr["handover_split"])
        self.assertEqual(r.steps[0].afr["pack"], {})
        self.assertEqual(r.steps[0].afr["bufw"], {})
        self.assertNotIn("buffer writes (WDB_AFR_BUFWRITE", K.render_run(r))
        self.assertNotIn("packed transfers", K.render_run(r))
        self.assertNotIn("legs (avg us", K.render_run(r))
        self.assertNotIn("handover parts", K.render_run(r))

    def afr_run(self, nbytes, p50=256, p99=1024, handovers=300, extent="500x500", rows=None, verify="", frame_us=()):
        lines = [ll(1, "vkcube", "INFO", "AFR_INIT", "dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=%s" % (1 if verify else 0)),
                 ll(1, "vkcube", "INFO", "AFR_SWAPCHAIN", "sc=0x1 images=3 format=X extent=%s layers=1" % extent),
                 ll(1, "vkcube", "INFO", "AFR_STATS", afr_stats(handovers=handovers, nbytes=nbytes, p50=p50, p99=p99))]
        if verify:
            lines.append(ll(1, "vkcube", "INFO", "AFR_VERIFY", "frame=3 sc=0x1 idx=1 result=%s bytes=1 first_diff=-" % verify))
        for i, us in enumerate(frame_us):
            lines.append(ll(1, "vkcube", "DEBUG", "AFR_FRAME", "frame=%d owner=b sc=0x1 idx=0 wait_us=1 copy_us=2 total_us=%d px0=0 pxc=0 uniform=0" % (i, us)))
        return make_run(self.tmp, stage="2", rows=rows or [("vkcube_afr", "ok", 0, 8)], files={"vkcube-afr/layer-vkcube-4.log": "\n".join(lines) + "\n"})

    def test_two_card_fields_rulings_48_50_53(self):
        """MIRROR_STATS upload_*, MIRROR_MEM_INIT host_rung_basis, MIRROR_GPU_SELECT how=, AFR_INIT present_queue_why,
        AFR_XFER two_phys / *_blocks, AFR_XFER_BLOCKS and AFR_SCREEN (with wait_*) reach the AFR step's lines."""
        lines = [ll(1, "vkcube", "INFO", "MIRROR_GPU_SELECT", "how=connected_display a=0 bdf=0000:03:00.0 type=discrete connectors=0000:03:00.0:1"),
                 ll(1, "vkcube", "INFO", "MIRROR_MEM_INIT", "host_rung_ceiling=hostptr host_rung_basis=hostptr_probe b_exec=full"),
                 ll(1, "vkcube", "INFO", "MIRROR_TOPOLOGY", topo("full", "hostptr")),
                 ll(1, "vkcube", "INFO", "AFR_INIT", "dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0 "
                                                     "present_queue=own present_queue_why=auto_radv_nonblocking"),
                 ll(1, "vkcube", "INFO", "AFR_XFER", "dev=D0 rung=hostptr basis=hostptr_selftest cap=auto two_phys=1 dmabuf_blocks=1 hostptr_blocks=0"),
                 ll(1, "vkcube", "WARN", "AFR_XFER_BLOCKS", "dev=D0 rung=dmabuf skipped=1"),
                 ll(1, "vkcube", "INFO", "AFR_STATS", afr_stats()),
                 ll(1, "vkcube", "INFO", "MIRROR_VSYNC", "sc=0xaa01 res=0 knob=off requested=fifo used=immediate why=forced "
                                                         "supported=immediate,fifo list=none"),
                 ll(1, "vkcube", "INFO", "AFR_SCREEN", "why=destroy dev=D0 sc=0x1 src=present_wait present_mode=fifo released=300 reported=299 "
                                                       "missed=1 int_us_p50=5750 int_us_p95=6750 int_us_p99=11550 alt_pm=164 age_a_us_p50=17250 "
                                                       "age_b_us_p50=12000 wait_timeouts=0 wait_errors=1 wait_err=-4 wait_retired=0"),
                 ll(1, "vkcube", "INFO", "MIRROR_STATS", mirror_stats() + " upload_dmabuf_allocs=0 upload_dmabuf_mib=0.0 upload_hostptr_allocs=4 "
                                                         "upload_hostptr_mib=32.0 upload_hostptr_relaxed=4 upload_shadow_allocs=2 upload_shadow_mib=68.0")]
        d = make_run(self.tmp, stage="2", rows=[("vkcube_afr", "ok", 0, 8)], files={"vkcube-afr/layer-vkcube-4.log": "\n".join(lines) + "\n"})
        r = self.build(d)
        m, a = r.steps[0].mirror, r.steps[0].afr
        self.assertEqual(m["host_rung_basis"], {"hostptr_probe": 1})
        self.assertEqual(m["gpu_a_how"], {"connected_display": 1})
        self.assertEqual(m["upload"]["upload_hostptr_allocs"], 4)
        self.assertEqual(a["present_queue"], {"own (auto_radv_nonblocking)": 1})
        self.assertEqual(a["xfer_route"], {"rung=hostptr two_phys=1 dmabuf_blocks=1 hostptr_blocks=0": 1})
        self.assertEqual(a["xfer_blocks"], {"dmabuf skipped=1": 1})
        self.assertEqual(a["screen"]["alt_pm"], 164)
        self.assertEqual(a["screen"]["wait_errors"], 1)
        self.assertEqual(a["vsync"], {"off fifo->immediate forced (surface: immediate,fifo)": 1})   # ruling 55
        text = K.render_run(r)
        self.assertIn("present mode (MIRROR_VSYNC, knob requested->used why): off fifo->immediate forced (surface: immediate,fifo)", text)
        self.assertIn("present queue: own (auto_radv_nonblocking)", text)
        self.assertIn("passed over / forced (AFR_XFER_BLOCKS): dmabuf skipped=1", text)
        self.assertIn("alternation 164 per mille, interval us p50 / p95 / p99 5750 / 6750 / 11550", text)
        self.assertIn("present waits: timeouts 0 errors 1 (err -4) retired 0", text)
        self.assertNotIn("judder", text)  # an AFR_SCREEN line without ruling 59's fields
        self.assertIn("upload allocations: dma-buf 0 (0.0 MiB), host pointer 4 (32.0 MiB, relaxed 4), shadowed 2 (68.0 MiB)", text)

    def test_screen_judder_ruling_59(self):
        """AFR_SCREEN's judder fields (ruling 59, AFR.md 19.5): the worst process's figures on their own line."""
        jd = (" anim_n=298 anim_err_us_p50={a} anim_err_us_p95=4750 anim_err_us_p99=11350 anim_pm_p50=87 anim_pm_p95=834 lat_a_n=149 "
              "lat_a_us_p50=17250 lat_a_us_p95=17500 lat_b_n=150 lat_b_us_p50=17750 lat_b_us_p95=18250 lat_ab_diff_us=832 start_alt_pm=179")
        scr = ("why=destroy dev=D0 sc=0x1 src=present_wait present_mode=immediate released=300 reported=300 missed=0 int_us_p50=5750 "
               "int_us_p95=6250 int_us_p99=11587 alt_pm=170 age_a_us_p50=17250 age_b_us_p50=12250 wait_timeouts=0 wait_errors=0 wait_err=0 "
               "wait_retired=0")
        files = {}
        for pid, a in ((4, 500), (5, 700)):
            lines = [ll(pid, "vkcube", "INFO", "MIRROR_TOPOLOGY", topo("full", "hostptr")),
                     ll(pid, "vkcube", "INFO", "AFR_INIT", "dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0"),
                     ll(pid, "vkcube", "INFO", "AFR_STATS", afr_stats()),
                     ll(pid, "vkcube", "INFO", "AFR_SCREEN", scr + jd.format(a=a))]
            files["vkcube-afr/layer-vkcube-%d.log" % pid] = "\n".join(lines) + "\n"
        r = self.build(make_run(self.tmp, stage="2", rows=[("vkcube_afr", "ok", 0, 8)], files=files))
        self.assertEqual(r.steps[0].afr["screen"]["judder"]["anim_err_us_p50"], 700)
        self.assertIn("judder (worst of the processes; start = the previous present's return): animation error us p50 / p95 / p99 700 / 4750 / "
                      "11350 (per mille of the mean interval p50 / p95 87 / 834), start-to-screen latency us A p50 / p95 17250 / 17500, B p50 / "
                      "p95 17750 / 18250, |mean A - mean B| 832 us, start alternation 179 per mille", K.render_run(r))

    def test_afr_speed_from_frame_total_us_not_bucket_edges(self):
        # p50 = p99 = 855: one histogram bucket; the real per-frame totals say 400-600 us
        r = self.build(self.afr_run(1_000_000, p50=855, p99=855, frame_us=(400, 500, 600)))
        a = r.steps[0].afr
        self.assertEqual(a["frame_total_us_p50"], 500)
        self.assertEqual(a["mb_per_s_frame"], 2000.0)
        md = K.render_run(r)
        self.assertNotIn("MB/s at p50", md)
        self.assertIn("2000.0 (median of 3 AFR_FRAME)", md)

    def test_afr_numbers_and_rates(self):
        r = self.build(self.afr_run(1_000_000))
        a = r.steps[0].afr
        self.assertEqual(a["state"], "on")
        self.assertEqual(a["bytes_per_frame"], 1_000_000)
        self.assertEqual(a["mb_per_frame"], 1.0)
        # no MB/s: the handover percentiles are log2 bucket edges of the whole handover, not a transfer time (AFR.md section 13)
        self.assertNotIn("mb_per_s_p50", a)
        self.assertIsNone(a["mb_per_s_frame"])  # no AFR_FRAME lines: no speed
        self.assertEqual(a["handovers"], 300)
        self.assertIn("smaller than 1280x720", a["frame_warning"])
        self.assertTrue(r.steps[0].caveats)

    def test_tiny_frame_warns_plainly(self):
        r = self.build(self.afr_run(20480, extent="2560x2"))
        s = r.steps[0]
        self.assertIn("too small to mean anything", s.afr["frame_warning"])
        text = K.render_run(r)
        self.assertIn("too small to mean anything", text)
        self.assertIn("degenerate swapchain extent(s) 2560x2", text)

    def test_big_frame_no_warning(self):
        r = self.build(self.afr_run(14_745_600, p50=2000, p99=3000, extent="2560x1440"))
        self.assertNotIn("frame_warning", r.steps[0].afr)
        self.assertEqual(r.steps[0].caveats, [])

    def test_verify_mismatch_and_handover_failures_warn(self):
        r = self.build(self.afr_run(1_000_000, verify="mismatch"))
        self.assertEqual(r.steps[0].afr["verify_lines"], {"mismatch": 1})
        self.assertTrue(r.steps[0].afr["verify_bad"])

    def test_afr_off_state_is_reported(self):
        lines = [ll(1, "vkcube", "INFO", "AFR_INIT", "dev=D0 state=off reason=record_only pattern=ab exec=owner handover=host verify=0"),
                 ll(1, "vkcube", "INFO", "AFR_STATS", afr_stats(handovers=0, state="off", off_reason="record_only", frames_b=0))]
        d = make_run(self.tmp, stage="2", rows=[("vkcube_afr", "ok", 0, 8)], files={"vkcube-afr/layer-vkcube-4.log": "\n".join(lines) + "\n"})
        s = self.build(d).steps[0]
        self.assertEqual(s.afr["state"], "off")
        self.assertEqual(s.afr["off_reasons"], {"record_only": 1})
        self.assertEqual(s.verdict, "WARN")

    def test_shadow_matrix_condensed(self):
        rows = ("host requested=uffd_async exit=0 mode=default backend=uffd_async result=PASS gpu_lost=- scan_us=125 diff_us=163 init_zero_us_max=0\n"
                "host requested=fullcopy exit=0 mode=dirty_init backend=fullcopy result=PASS scan_us=0 diff_us=35847 init_zero_us_max=17747\n"
                "pv requested=uffd_sync exit=134 mode=gpu_half backend=- result=FAIL(exit_134,no_result_line) scan_us=0 diff_us=0 init_zero_us_max=0\n")
        d = make_run(self.tmp, rows=[("shadow_uffd", "FAIL", 1, 18)], files={"shadow_uffd/results.txt": rows, "step-shadow_uffd.log": rows + "FAIL /src/x.cpp:1: nope\n"})
        s = self.build(d).steps[0]
        self.assertEqual((s.shadow["pass"], s.shadow["fail"], s.shadow["total"]), (2, 1, 3))
        self.assertEqual(s.shadow["worst"]["diff_us_max"]["value"], 35847)
        self.assertEqual(s.shadow["by_config"]["pv uffd_sync"], [0, 1])
        self.assertTrue(any("SIGABRT" in x for x in s.signals))
        text = K.render_run(self.build(d))
        self.assertIn("2 pass, 1 fail", text)


class Compare(Base):
    def test_status_and_counter_changes(self):
        a = self.afr_like("stage2-Test-PC-20260102-030000", p99=1000, handovers=300, fail_row=True)
        b = self.afr_like("stage2-Test-PC-20260102-040000", p99=2500, handovers=310, fail_row=False)
        ra, rb = self.build(a), self.build(b)
        c = K.compare_runs(ra, rb, 25.0)
        self.assertEqual([x["step"] for x in c["status_changes"]], ["smoke"])
        moved = {(m["step"], m["metric"]) for m in c["moved"]}
        self.assertIn(("vkcube_afr", "afr.handover_us_p99"), moved)       # 1000 -> 2500
        self.assertNotIn(("vkcube_afr", "afr.handovers"), moved)          # 300 -> 310 is inside the tolerance
        self.assertNotIn(("vkcube_afr", "afr.handover_us_p50"), moved)    # unchanged
        text = K.render_compare(ra, rb, c)
        self.assertIn("Steps that changed status", text)

    def afr_like(self, base, p99, handovers, fail_row):
        lines = [ll(1, "vkcube", "INFO", "AFR_INIT", "dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0"),
                 ll(1, "vkcube", "INFO", "AFR_STATS", afr_stats(handovers=handovers, nbytes=1_000_000, p99=p99, p50=256))]
        rows = [("smoke", "FAIL" if fail_row else "ok", 1 if fail_row else 0, 1), ("vkcube_afr", "ok", 0, 8)]
        return make_run(self.tmp, stage="2", base=base, rows=rows, files={"vkcube-afr/layer-vkcube-4.log": "\n".join(lines) + "\n"})

    def test_compare_cli_needs_same_stage(self):
        a = make_run(self.tmp, stage="1", rows=[("recon", "ok", 0, 1)])
        b = make_run(self.tmp, stage="2", rows=[("recon", "ok", 0, 1)])
        rc, out, err = run_main(["--compare", a, b])
        self.assertEqual(rc, 2)
        self.assertIn("same stage", err)
        rc, out, err = run_main(["--compare", a])
        self.assertEqual(rc, 2)


class Hostile(Base):
    def extract(self, members, name="x.tar.gz", max_mb=8):
        p = os.path.join(self.tmp, "in_" + name)
        make_targz(p, members)
        self.n = getattr(self, "n", 0) + 1
        dest = os.path.join(self.tmp, "out%d_%s" % (self.n, name))
        os.makedirs(dest)
        K.extract_archive(p, dest, max_mb << 20)
        return dest

    def assertRefused(self, members, **kw):
        outside = os.path.join(self.tmp, "ESCAPED")
        with self.assertRaises(K.ArchiveRefused):
            self.extract(members, **kw)
        self.assertFalse(os.path.exists(outside))

    def test_good_archive_round_trip(self):
        dest = self.extract([("run/", tinfo("run", tarfile.DIRTYPE)), ("run/summary.txt", b"hello")])
        self.assertTrue(os.path.isfile(os.path.join(dest, "run", "summary.txt")))
        self.assertEqual(oct(os.stat(os.path.join(dest, "run", "summary.txt")).st_mode & 0o777), "0o600")

    def test_absolute_path(self):
        self.assertRefused([("/etc/kr_test_evil", b"x")])

    def test_dotdot(self):
        self.assertRefused([("run/../../ESCAPED", b"x")])
        self.assertRefused([("../ESCAPED", b"x")])

    def test_symlink_hardlink_devices_fifo(self):
        self.assertRefused([("l", tinfo("l", tarfile.SYMTYPE, "/etc/passwd"))])
        self.assertRefused([("h", tinfo("h", tarfile.LNKTYPE, "run/summary.txt"))])
        self.assertRefused([("c", tinfo("c", tarfile.CHRTYPE))])
        self.assertRefused([("b", tinfo("b", tarfile.BLKTYPE))])
        self.assertRefused([("f", tinfo("f", tarfile.FIFOTYPE))])

    def test_symlink_then_write_through_it(self):
        self.assertRefused([("d", tinfo("d", tarfile.SYMTYPE, self.tmp)), ("d/ESCAPED", b"x")])
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "ESCAPED")))

    def test_backslash_and_nul_names(self):
        self.assertRefused([("a\\..\\ESCAPED", b"x")])
        self.assertRefused([("C:evil", b"x")])

    def test_size_cap(self):
        with self.assertRaises(K.ArchiveRefused):
            p = os.path.join(self.tmp, "big.tar.gz")
            make_targz(p, [("a", b"0" * (3 << 20)), ("b", b"0" * (3 << 20))])
            dest = os.path.join(self.tmp, "o")
            os.makedirs(dest)
            K.extract_archive(p, dest, 4 << 20)

    def test_member_count_cap(self):
        old = K.MAX_MEMBERS
        K.MAX_MEMBERS = 5
        try:
            self.assertRefused([("f%d" % i, b"x") for i in range(10)])
        finally:
            K.MAX_MEMBERS = old

    def test_truncated_and_garbage_archives(self):
        p = os.path.join(self.tmp, "t.tar.gz")
        make_targz(p, [("run/summary.txt", b"x" * 100000)])
        with open(p, "rb") as f:
            data = f.read()
        with open(p, "wb") as f:
            f.write(data[: len(data) // 2])
        with self.assertRaises(K.ArchiveRefused):
            K.extract_archive(p, os.path.join(self.tmp, "o1"), 1 << 20) if os.makedirs(os.path.join(self.tmp, "o1")) is None else None
        g = os.path.join(self.tmp, "garbage.tar.gz")
        with open(g, "wb") as f:
            f.write(os.urandom(2048))
        os.makedirs(os.path.join(self.tmp, "o2"))
        with self.assertRaises(K.ArchiveRefused):
            K.extract_archive(g, os.path.join(self.tmp, "o2"), 1 << 20)

    def test_zip_hostile(self):
        for name, setup in (("../ESCAPED", None), ("/abs/ESCAPED", None)):
            p = os.path.join(self.tmp, "z.zip")
            with zipfile.ZipFile(p, "w") as zf:
                zf.writestr(name, "x")
            dest = os.path.join(self.tmp, "zo")
            os.makedirs(dest, exist_ok=True)
            with self.assertRaises(K.ArchiveRefused):
                K.extract_archive(p, dest, 1 << 20)
        p = os.path.join(self.tmp, "zl.zip")
        with zipfile.ZipFile(p, "w") as zf:
            zi = zipfile.ZipInfo("link")
            zi.external_attr = (0o120777 << 16)
            zf.writestr(zi, "/etc/passwd")
        os.makedirs(os.path.join(self.tmp, "zo2"))
        with self.assertRaises(K.ArchiveRefused):
            K.extract_archive(p, os.path.join(self.tmp, "zo2"), 1 << 20)

    def test_zip_damaged_is_refused_not_a_traceback(self):
        good = os.path.join(self.tmp, "g.zip")
        with zipfile.ZipFile(good, "w") as zf:
            zf.writestr("a", "hello world" * 10)
        raw = bytearray(open(good, "rb").read())
        i = raw.index(b"hello")
        raw[i] ^= 0xFF
        bad_crc = os.path.join(self.tmp, "crc.zip")
        open(bad_crc, "wb").write(bytes(raw))
        raw2 = bytearray(open(good, "rb").read())
        raw2[raw2.index(b"PK\x03\x04") + 8] = 99
        raw2[raw2.index(b"PK\x01\x02") + 10] = 99
        bad_m = os.path.join(self.tmp, "meth.zip")
        open(bad_m, "wb").write(bytes(raw2))
        conflict = os.path.join(self.tmp, "conf.zip")
        with zipfile.ZipFile(conflict, "w") as zf:
            zf.writestr("a", "x")
            zf.writestr("a/summary.txt", "y")
        d = make_run(self.tmp, rows=[("recon", "ok", 0, 1)])
        for p in (bad_crc, bad_m, conflict):
            rc, out, err = run_main([p, d])
            self.assertEqual(rc, 3, p)
            self.assertIn("REFUSED", err + "")
            self.assertIn("Verdict", out)

    def test_symlinked_recon_dir_is_not_read(self):
        sec = os.path.join(self.tmp, "sec")
        os.makedirs(sec)
        open(os.path.join(sec, "recon.txt"), "w").write("== system ==\n$ uname -a\nLinux SECRETHOST 9.9-SECRET #1\n")
        d = make_run(self.tmp, rows=[("recon", "ok", 0, 1)])
        import shutil
        shutil.rmtree(os.path.join(d, "recon"), True)
        os.symlink(sec, os.path.join(d, "recon"))
        self.assertNotIn("SECRET", K.render_run(self.build(d)))

    def test_compare_drops_reported_on_any_change(self):
        self.assertIn("drop", K.ZERO_SENSITIVE)

    def test_zip_good(self):
        p = os.path.join(self.tmp, "ok.zip")
        with zipfile.ZipFile(p, "w") as zf:
            zf.writestr("stage1-X-1-2/summary.txt", HEADER % {"stage": "1", "base": "b"} + "step status exit secs note\nrecon ok 0 1\n")
        errs = []
        runs = K.load_inputs([p], 8, self.tmp, errs)
        self.assertEqual(errs, [])
        self.assertEqual(runs[0].steps[0].name, "recon")

    def test_symlink_inside_unpacked_dir_is_not_followed(self):
        secret = os.path.join(self.tmp, "secret.txt")
        with open(secret, "w") as f:
            f.write("TOP-SECRET-CONTENT\n")
        d = make_run(self.tmp, rows=[("recon", "ok", 0, 1)])
        os.symlink(secret, os.path.join(d, "step-recon.log"))
        os.symlink(secret, os.path.join(d, "notes.txt"))
        os.symlink(self.tmp, os.path.join(d, "recon-link"))
        runs = K.load_inputs([d], 8, self.tmp, [])
        text = K.render_run(runs[0])
        self.assertNotIn("TOP-SECRET", text)
        self.assertEqual(runs[0].user_notes, [])

    def test_garbage_logs_do_not_crash(self):
        junk = "\x00\xff garbage \n" + "A" * 200000 + "\n" + ll(1, "p", "ERROR", "MIRROR_ASSERT", "x" * 100) + "\n12 T1/a INFO MIRROR_STATS b_state=\n"
        d = make_run(self.tmp, rows=[("smoke_mirror", "ok", 0, 1)],
                     files={"smoke-mirror/layer-wdb_smoke-1.log": junk, "step-smoke_mirror.log": junk, "recon/recon.txt": "\x00\x01 not a recon\n"})
        r = self.build(d)
        self.assertIn(r.steps[0].verdict, ("OK", "WARN"))
        K.render_run(r)

    def test_cli_refuses_hostile_but_reports_the_rest(self):
        bad = os.path.join(self.tmp, "bad.tar.gz")
        make_targz(bad, [("../ESCAPED", b"x")])
        good = make_run(self.tmp, rows=[("recon", "ok", 0, 1)])
        rc, out, err = run_main([bad, good])
        self.assertEqual(rc, 3)
        self.assertIn("REFUSED", err)
        self.assertIn("Kit report: stage1-Test-PC", out)
        self.assertIn("Inputs that were not read", out)
        self.assertFalse(os.path.exists(os.path.join(self.tmp, "ESCAPED")))


class Cli(Base):
    def test_archive_input_json_and_out_file(self):
        d = make_run(self.tmp, rows=[("recon", "ok", 0, 1), ("smoke_plain", "FAIL", 1, 2)], files={"step-smoke_plain.log": "FAIL: no SMOKE_RESULT line (exit 1)\n"})
        arch = os.path.join(self.tmp, "run.tar.gz")
        with tarfile.open(arch, "w:gz") as tf:
            tf.add(d, arcname=os.path.basename(d))
        outp = os.path.join(self.tmp, "report.json")
        rc, out, err = run_main(["--json", "--out", outp, arch])
        self.assertEqual(rc, 0, err)
        with open(outp) as fh:
            data = json.load(fh)
        self.assertEqual(data["runs"][0]["verdict"], "FAIL")
        self.assertEqual(data["runs"][0]["steps"][1]["verdict"], "FAIL")
        rc, out, err = run_main([arch])
        self.assertEqual(rc, 0)
        self.assertIn("## Known-noise rules", out)
        for rule in K.RULES:
            self.assertIn(rule, out)

    def test_directory_of_runs_and_missing_input(self):
        make_run(self.tmp, stage="1", rows=[("recon", "ok", 0, 1)])
        make_run(self.tmp, stage="2", rows=[("recon", "ok", 0, 1)])
        rc, out, err = run_main([self.tmp])
        self.assertEqual(rc, 0)
        self.assertEqual(out.count("# Kit report:"), 2)
        rc, out, err = run_main([os.path.join(self.tmp, "nope")])
        self.assertEqual(rc, 3)


def w2_stats(**kw):
    """An AFR_STATS line with the Stage 2b fields (deferred present, transport, xfer variant)."""
    f = dict(depth=2, pt="on", presents_stage2a=0, presents_inline=3, presents_deferred_b=180, presents_deferred_a=180, presents_stale=0,
             present_blocked=0, depth_overflow=0, depth_hist="10/5/2/1", late_results=1, acquire_polls=2, drains=1, drain_us_max=300,
             pt_wait_b_us_p50=200, pt_wait_b_us_p99=900, pt_wait_b_us_max=1500, release_lat_us_p50=300, release_lat_us_p99=1100,
             release_lat_us_max=2000, app_present_us_p50=50, app_present_us_p99=120, app_present_us_max=400, b_submit_watch_trips=0,
             bwatch_full=0, pt_present_errors=0, presents_not_deferrable=0, aq_wait_app_us_p99=30, aq_wait_app_us_max=90,
             aq_wait_pt_us_p99=40, aq_wait_pt_us_max=100, transport="dmabuf", transport_cap="dmabuf", xfer_channels=1, xfer_channel_fail=0,
             xfer_fallbacks=0, xfer_bytes=1000, xfer_host_us_avg=70, xfer_misuse=0, xfer="on", xfer_cbs=4, xfer_empty=0, xfer_bad=0,
             xfer_partial=0, xfer_cmds=20, a_cbs_xfer=2, b_cbs_xfer=2, cbs_xfer_partial=0, cbs_xfer_full=2, cbs_xfer_lost=0)
    f.update(kw)
    return " ".join("%s=%s" % kv for kv in f.items())


def w2_log(exec_="owner", pt_left=0, late_by="present", **kw):
    lines = [ll(1, "wdb_smoke", "INFO", "AFR_INIT", "dev=D0 state=on reason=none pattern=ab exec=%s handover=host verify=0" % exec_),
             ll(1, "wdb_smoke", "INFO", "AFR_PRESENT_THREAD", "dev=D0 state=started depth=2"),
             ll(1, "wdb_smoke", "INFO", "AFR_LATE_RESULT", "sc=0x1 frame=5 result=VK_SUBOPTIMAL_KHR delivered_by=%s frame_now=6" % late_by),
             ll(1, "wdb_smoke", "INFO", "AFR_STATS", afr_stats(exec=exec_, verify_ok=0, **{k: v for k, v in kw.items() if k in ("nbytes", "p50")}) + " " + w2_stats(
                 **{k: v for k, v in kw.items() if k not in ("nbytes", "p50")})),
             ll(1, "wdb_smoke", "INFO", "AFR_PACE", "why=destroy dev=D0 mode=auto I_us=6900 svc_a_us=4000 svc_b_us=4200 releases=360 releases_a=180 "
                "releases_b=180 held=20 late=2 runts=0 hold_us_p50=250 hold_us_p99=1200 ft_us_p50=6900 ft_us_p95=7500 ft_us_p99=9000 alt_pm=120"),
             ll(1, "wdb_smoke", "INFO", "AFR_LAT", "why=destroy dev=D0 frames=360 rec_a=180 rec_b=180 unready=0 k2rel_a_us_p50=9000 k2rel_a_us_p99=12000 "
                "k2rel_b_us_p50=10000 k2rel_b_us_p99=14000 added_a_us_p50=100 added_a_us_p99=300 added_b_us_p50=900 added_b_us_p99=1500 ahead_avg_pm=1100"),
             ll(1, "wdb_smoke", "INFO", "AFR_PRESENT_THREAD", "dev=D0 state=stopped records_left=%d waited_ms=1" % pt_left)]
    return "\n".join(lines) + "\n"


class Stage2b(Base):
    """The steps run_stage2.sh / run_stage3.sh gained with kit_afr_steps.sh: their directories, sections and verdicts."""

    def rows(self):
        return [("recon", "ok", 0, 1), ("layer_knobs", "ok", 0, 1), ("present_probe", "ok", 0, 90, "PRESENT_PROBE_VERDICT=own_queue_ok;"),
                ("window_check", "ok", 0, 3), ("smoke_afr_deferred_d2", "ok", 0, 5), ("smoke_afr_deferred_d0", "ok", 0, 5),
                ("smoke_afr_tp_hostptr", "ok", 0, 9), ("smoke_afr_xfer", "ok", 0, 4), ("smoke_afr_pq_own", "ok", 0, 4)]

    def files(self, **over):
        f = {"knobs.txt": "WDB_AFR_DEPTH\nWDB_AFR_TRANSPORT\nWDB_AFR_XFER\nWDB_TEST_ISOLATE\n",
             "present-probe/stdout.txt": "PRESENT_PROBE_SUMMARY=surface=xcb 2560x1440; family 1 present ok\nPRESENT_PROBE_VERDICT=own_queue_ok\n"
                                         "PRESENT_PROBE_VERDICT_REASON=family 1: present ok\n",
             "window-check/stdout.txt": "SMOKE_EXTENT scenario=afr_fullsize surface_kind=xcb requested=2560x1440 window=2560x1440 surface=2560x1440 match=1\n",
             "smoke-afr-deferred-d2/layer-wdb_smoke-1.log": w2_log(),
             "smoke-afr-deferred-d0/layer-wdb_smoke-1.log": w2_log(depth=0, pt="off"),
             "smoke-afr-tp-hostptr/layer-wdb_smoke-1.log": w2_log("both", transport="hostptr"),
             "smoke-afr-tp-hostptr-full/layer-wdb_smoke-1.log": w2_log(transport="hostptr", nbytes=14745600, p50=3000),
             "smoke-afr-xfer/layer-wdb_smoke-1.log": w2_log(),
             "smoke-afr-pq-own/layer-wdb_smoke-1.log": w2_log(),
             "iso-afr-both.verdict": "yes exec=both: B executed in its own VM\n"}
        f.update(over)
        return f

    def test_new_steps_sections_and_sub_rows(self):
        r = self.build(make_run(self.tmp, "2", rows=self.rows(), files=self.files()))
        self.assertEqual(r.verdict, "PASS")
        names = [s.name for s in r.steps]
        self.assertIn("smoke_afr_tp_hostptr [full-size run]", names)          # its own row, not a "manual:" run
        self.assertFalse([n for n in names if n.startswith("manual:")])
        self.assertIn("all 9 steps passed", r.verdict_line)                   # sub rows are not counted as steps
        text = K.render_run(r)
        self.assertIn("## Stage 2b", text)
        self.assertIn("**Present probe (ruling 22): `own_queue_ok`**", text)
        self.assertIn("ruling 22 holds on this driver", text)
        self.assertIn("WDB_AFR_REPORT **NOT listed**", text)
        self.assertIn("### Deferred present and the present queue", text)
        self.assertIn("| smoke_afr_deferred_d2 | 2 | on | 180 / 180 / 3 |", text)
        self.assertIn("| smoke_afr_deferred_d0 | 0 | off |", text)
        self.assertIn("10/5/2/1", text)                                        # records queued
        self.assertIn("1 (present 1)", text)                                   # late results
        self.assertIn("### Transport rungs", text)
        self.assertIn("| smoke_afr_tp_hostptr [full-size run] | OK | hostptr |", text)
        self.assertIn("### xfer variant", text)
        self.assertIn("### Pacer (AFR_PACE) and latency (AFR_LAT) lines", text)
        self.assertIn("auto: 360 releases", text)
        self.assertIn("no hr_* fields (older layer", text)
        self.assertNotIn("MB/s at p50", text)   # never a speed from a bucket edge; only exact times (none in this fixture)
        self.assertIn("| <= 3000 / <= 749 | - |", text)
        self.assertIn("handover us p50 / p99 (bucket edge)", text)
        self.assertIn("not a transfer speed", text)
        self.assertNotIn("images p95", text)                                   # no image-policy fields on these lines

    def test_p6_sync_and_audit_totals(self):
        log = w2_log() + ll(1, "wdb_smoke", "INFO", "AFR_DEP_SYNC_TOTAL", "dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=3686400 "
                            "bytes_per_sync=122880 us_avg=924 us_max=924 fails=0 skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 "
                            "skip_cap=0 skip_current=29 syncs_none=29 diverged=0 candidates=2 promotions=1 promo_refused=0 learning=0 "
                            "dropped=0") + "\n" + ll(1, "wdb_smoke", "INFO", "AFR_AUDIT_STATS", "why=destroy every=4 audits=7 ok=0 mismatch=7 "
                                                     "tolerated=0 incomplete=0 skipped_busy=0 claim_broken=0 images_compared=7") + "\n"
        rows = [r for r in self.rows() if r[0] != "smoke_afr_deferred_d2"] + [("smoke_afr_deferred_d2", "ok", 0, 5)]
        r = self.build(make_run(self.tmp, "2", rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
        text = K.render_run(r)
        self.assertIn("smoke_afr_deferred_d2 dependency sync (AFR_DEP_SYNC_TOTAL): tracked 1, syncs 30, bytes 3686400, fails 0, max 924 us; "
                      "current skipped 29", text)
        self.assertIn("auto: candidates 2, promotions 1 (refused 0)", text)
        self.assertIn("dependency audit (AFR_AUDIT_STATS): 7 audits, 0 ok, 7 mismatch", text)
        self.assertNotIn("dependency selection:", text)   # an older layer: no rule= field

    def test_p6_rule_and_measure_fields(self):
        # rulings 41, 43, 44: the fields appended to AFR_DEP_SYNC_TOTAL are summed and shown
        log = w2_log() + ll(1, "wdb_smoke", "INFO", "AFR_DEP_SYNC_TOTAL", "dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=3686400 "
                            "bytes_per_sync=122880 us_avg=924 us_max=924 fails=0 skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 "
                            "skip_cap=0 skip_current=29 syncs_none=29 diverged=0 candidates=2 promotions=1 promo_refused=0 learning=0 "
                            "dropped=0 rule=conservative blind=1 blind_frame=2 sel_reads=0 sel_conservative=1 measure=1 "
                            "would_owner_changes=29 would_syncs=28 would_images=56 would_bytes=4096 presented_skipped=3 "
                            "presented_saved_syncs=28 presented_bytes_saved=8192 presented_mb_saved=0.0") + "\n"
        rows = [r for r in self.rows() if r[0] != "smoke_afr_deferred_d2"] + [("smoke_afr_deferred_d2", "ok", 0, 5)]
        r = self.build(make_run(self.tmp, "2", rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
        text = K.render_run(r)
        self.assertIn("dependency selection: rule conservative, 1 process(es) blind to descriptor reads; selected on a seen read 0, by "
                      "the conservative rule 1; presented images skipped 3 (28 syncs, 8192 bytes saved)", text)
        self.assertIn("measure only (would sync): 28 of 29 owner changes, 56 images, 4096 bytes", text)
        self.assertNotIn("dependency proof", text)  # a layer before ruling 56: no proof fields

    def test_p6_proof_fields(self):
        # ruling 56: proof_left / proof_promoted appended to AFR_DEP_SYNC_TOTAL are summed and shown
        log = w2_log() + ll(1, "wdb_smoke", "INFO", "AFR_DEP_SYNC_TOTAL", "dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=3686400 "
                            "bytes_per_sync=122880 us_avg=924 us_max=924 fails=0 skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 "
                            "skip_cap=0 skip_current=0 syncs_none=0 diverged=0 candidates=2 promotions=1 promo_refused=0 learning=2 "
                            "dropped=1 rule=exact blind=0 blind_frame=-1 sel_reads=1 sel_conservative=0 measure=0 "
                            "would_owner_changes=0 would_syncs=0 would_images=0 would_bytes=0 presented_skipped=0 "
                            "presented_saved_syncs=0 presented_bytes_saved=0 presented_mb_saved=0.0 proof_left=2 proof_promoted=1") + "\n"
        rows = [r for r in self.rows() if r[0] != "smoke_afr_deferred_d2"] + [("smoke_afr_deferred_d2", "ok", 0, 5)]
        r = self.build(make_run(self.tmp, "2", rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
        text = K.render_run(r)
        self.assertIn("dependency selection: rule exact", text)
        self.assertIn("dependency proof (rule exact): 2 image(s) left out, 1 promoted after the proof broke", text)

    def test_p6_overlap_fields(self):
        # ruling 57: the overlapped copy's fields appended to AFR_DEP_SYNC_TOTAL are summed and shown (only when gpu was asked)
        base = ("dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=3686400 bytes_per_sync=122880 us_avg=924 us_max=924 fails=0 "
                "skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 skip_cap=0 skip_current=0 syncs_none=0 diverged=0 "
                "candidates=2 promotions=1 promo_refused=0 learning=2 dropped=1 rule=exact blind=0 blind_frame=-1 sel_reads=1 "
                "sel_conservative=0 measure=0 would_owner_changes=0 would_syncs=0 would_images=0 would_bytes=0 presented_skipped=0 "
                "presented_saved_syncs=0 presented_bytes_saved=0 presented_mb_saved=0.0 proof_left=0 proof_promoted=0 ")
        log = w2_log() + ll(1, "wdb_smoke", "INFO", "AFR_DEP_SYNC_TOTAL", base + "wait=gpu wait_knob=gpu wait_why=none overlapped=30 "
                            "ov_jobs=30 present_us_avg=41 backpressure=3 backpressure_us=900 second_queue_waits=2 second_queue_wait_us=10 "
                            "ahead_n=20 ahead_us_avg=600 ahead_us_max=900 unsignalled=0 fallback_syncs=0 drains=1 drain_us=10") + "\n"
        rows = [r for r in self.rows() if r[0] != "smoke_afr_deferred_d2"] + [("smoke_afr_deferred_d2", "ok", 0, 5)]
        r = self.build(make_run(self.tmp, "2", rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
        text = K.render_run(r)
        self.assertIn("dependency copy waited on the GPU (wait gpu): 30 of 30 syncs overlapped, present part up to 41 us on average, "
                      "back-pressure 3, second-queue waits 2, submits ahead of the copy 20, unsignalled 0, syncs that fell back to cpu 0", text)
        # cpu (the default): no such line
        log = w2_log() + ll(1, "wdb_smoke", "INFO", "AFR_DEP_SYNC_TOTAL", base + "wait=cpu wait_knob=cpu wait_why=none overlapped=0") + "\n"
        r = self.build(make_run(self.tmp, "3", rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
        self.assertNotIn("dependency copy waited on the GPU", K.render_run(r))
        # ruling 67 review R7: wait_why=auto_two_devices / auto_same_device (why auto chose) is not a fallback reason
        for why in ("auto_two_devices", "auto_same_device", "auto_radv_pair", "auto_unverified_driver"):  # ruling 67a: the last two
            log = w2_log() + ll(1, "wdb_smoke", "INFO", "AFR_DEP_SYNC_TOTAL", base + "wait=gpu wait_knob=auto wait_why=%s overlapped=30 ov_jobs=30 "
                                "present_us_avg=41 backpressure=3 backpressure_us=900 second_queue_waits=2 second_queue_wait_us=10 ahead_n=20 "
                                "ahead_us_avg=600 ahead_us_max=900 unsignalled=0 fallback_syncs=0 drains=1 drain_us=10" % why) + "\n"
            r = self.build(make_run(self.tmp, "4" + why[5], rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
            text = K.render_run(r)
            self.assertIn("syncs that fell back to cpu 0", text)
            self.assertNotIn(why, text)
            self.assertNotIn("fell back: ", text)
        log = w2_log() + ll(1, "wdb_smoke", "INFO", "AFR_DEP_SYNC_TOTAL", base + "wait=cpu wait_knob=auto wait_why=no_feature overlapped=0") + "\n"
        r = self.build(make_run(self.tmp, "5", rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
        self.assertIn("(fell back: no_feature)", K.render_run(r))

    def test_appended_pace_and_gate_fields(self):
        log = w2_log().replace("alt_pm=120", "alt_pm=120 img_ft_us_p95=7600 img_ft_us_max=9900 bimg_iv_us=13800 img_held_a=170") + ll(
            1, "wdb_smoke", "INFO", "AFR_GATE", "why=destroy dev=D0 mode=low site=token decisions=300 gated=90 token_waits=350 "
            "token_held=90 token_warmup=4 token_L=1 fend=found fend_cand=1 fend_waiter=other fend_waits=400") + "\n"
        rows = [r for r in self.rows() if r[0] != "smoke_afr_deferred_d2"] + [("smoke_afr_deferred_d2", "ok", 0, 5)]
        r = self.build(make_run(self.tmp, "2", rows=rows, files=self.files(**{"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": log})))
        text = K.render_run(r)
        self.assertIn("images p95 / max 7600 / 9900 us, B image interval 13800 us, A held to B's image 170", text)
        self.assertIn("gate site token, 90 gated, token waits / held 350 / 90, frame end found", text)
        self.assertIn("**Answer: a D3D12 game CAN run AFR on this one card**", text)
        full = [s for s in r.steps if s.name.endswith("[full-size run]")][0]
        self.assertEqual(full.afr["mb_per_frame"], 14.746)
        self.assertEqual(full.w2["transport"], ["hostptr"])

    def test_window_mismatch_is_a_loud_caveat(self):
        wc = "SMOKE_EXTENT scenario=afr_fullsize surface_kind=xcb requested=2560x1440 window=2560x2 surface=2560x2 match=0 MISMATCH (the swapchain is not the size that was asked for)\n"
        r = self.build(make_run(self.tmp, "2", rows=self.rows(), files=self.files(**{
            "window-check/stdout.txt": wc, "smoke-afr-deferred-d2/stdout.txt": wc})))
        text = K.render_run(r)
        self.assertIn("**WARNING: the surface did not give the requested size**", text)
        d2 = [s for s in r.steps if s.name == "smoke_afr_deferred_d2"][0]
        self.assertTrue([c for c in d2.caveats if "DID NOT GIVE THE REQUESTED SIZE" in c])

    def test_present_thread_trouble_in_an_ok_step_warns(self):
        r = self.build(make_run(self.tmp, "2", rows=self.rows(), files=self.files(**{
            "smoke-afr-deferred-d2/layer-wdb_smoke-1.log": w2_log(pt_left=2, b_submit_watch_trips=1)})))
        s = [x for x in r.steps if x.name == "smoke_afr_deferred_d2"][0]
        self.assertEqual(s.verdict, "WARN")
        self.assertIn("records_left=2", s.reasons[0])
        self.assertEqual(r.verdict, "PASS WITH WARNINGS")

    def test_isolation_no_and_skipped_steps(self):
        rows = self.rows() + [("smoke_afr_pq_app", "SKIPPED", 77, 0, ""), ("smoke_afr_iso_both", "FAIL", 1, 5, "FAIL: isolation fell back")]
        r = self.build(make_run(self.tmp, "2", rows=rows, files=self.files(**{
            "iso-afr-both.verdict": "no exec=both: isolation result=fallback reason=no_slot in layer-wdb_smoke-1.log;\n",
            "step-smoke_afr_pq_app.log": "SKIP: this layer does not list WDB_AFR_PRESENT_QUEUE in its knob list\n",
            "step-smoke_afr_iso_both.log": "FAIL: isolation fell back\n"})))
        self.assertEqual(r.verdict, "FAIL")
        text = K.render_run(r)
        self.assertIn("**Answer: a D3D12 game can NOT be shown to run AFR on this one card by this run**", text)
        self.assertIn("does not list WDB_AFR_PRESENT_QUEUE", text)

    def test_old_run_without_the_new_files_renders_no_stage2b_section(self):
        r = self.build(make_run(self.tmp, "2", rows=[("recon", "ok", 0, 1), ("vkcheck", "ok", 0, 1)], files={}))
        self.assertNotIn("## Stage 2b", K.render_run(r))

    def test_json_carries_the_stage2b_numbers(self):
        r = self.build(make_run(self.tmp, "2", rows=self.rows(), files=self.files()))
        d = r.as_dict()
        st = {s["name"]: s for s in d["steps"]}
        self.assertEqual(st["smoke_afr_deferred_d2"]["stage2b"]["depth"], ["2"])
        self.assertEqual(st["smoke_afr_deferred_d2"]["stage2b"]["depth_hist"], [10, 5, 2, 1])


REAL = "/private/tmp/claude-501/-Users-user-Desktop-ClaudeCode-meat3/60397887-f38c-47ba-a0a4-15b40ba3b43e/scratchpad"


@unittest.skipUnless(os.path.isdir(os.path.join(REAL, "tester-run2")), "real run directories are not on this machine")

def dtable(mode, gates):
    t = "\n=== Decision table (2026-01-02T03:11:00Z, kit wdb abc1234, mode %s) ===\n" % mode
    t += "%-34s %-8s %s\n" % ("gate", "result", "detail")
    for g, r, d in gates:
        t += "%-34s %-8s %s\n" % (g, r, d)
    return t


GOOD_GATES = [("AFR alive on two cards (first)", "PASS", "vkcheck_afr=ok afr_alive=ok frames_b=300 handovers=300"),
              ("cards on CPU lanes, Gen5 x8", "PASS", "slot links"), ("B's slot: P2P or >= x8 (DESIGN)", "PASS", "p2p verdict=p2p"),
              ("transfer route and speed", "PASS", "layer route c"), ("AFR verified exact (exec=both)", "PASS", "ok"),
              ("AFR exec=owner ab, b, a", "PASS", "ok"), ("kernel log clean", "PASS", "0 trouble line(s)")]


class DecisionTable(Base):
    """kit_report's headline verdict follows run_stage3.sh's decision table on a two-card run."""

    def run3(self, mode, gates, rows=(("inventory", "ok", 0, 1), ("afr_alive", "ok", 0, 6))):
        d = make_run(self.tmp, stage="3", rows=list(rows))
        with open(os.path.join(d, "summary.txt"), "a") as f:
            f.write(dtable(mode, gates))
        return self.build(d)

    def test_gate_fail_beats_ok_steps(self):
        g = list(GOOD_GATES)
        g[1] = ("cards on CPU lanes, Gen5 x8", "FAIL", "A: lanes=cpu loaded=16 16")
        r = self.run3("dual", g)
        self.assertEqual(r.verdict, "FAIL")
        self.assertIn("cards on CPU lanes, Gen5 x8", r.verdict_line)
        md = K.render_run(r)
        self.assertIn("Decision table (mode dual", md)

    def test_all_gates_pass(self):
        self.assertEqual(self.run3("dual", GOOD_GATES).verdict, "PASS")

    def test_core_gate_not_run_is_incomplete(self):
        g = list(GOOD_GATES)
        g[0] = ("AFR alive on two cards (first)", "NOT RUN", "vkcheck_afr=- afr_alive=-")
        self.assertEqual(self.run3("dual", g).verdict, "INCOMPLETE")

    def test_rehearsal_says_two_card_gates_not_run(self):
        r = self.run3("rehearse", GOOD_GATES)
        self.assertEqual(r.verdict, "PASS")
        self.assertIn("two-card gates NOT RUN", r.verdict_line)

    CHAOS_GATES = [("AFR alive on the pair (first)", "r:PASS", "vkcheck_afr=ok afr_alive=ok"),
                   ("pair brought up (rung 1)", "r:PASS", "vkcheck_mirror=ok"),
                   ("AFR exec=both, tolerant verify", "r:WARN", "B degraded"),
                   ("transport, each rung forced", "UNAVAILABLE", "dmabuf=unavailable on this pair"),
                   ("address replay (rung 7)", "SKIPPED", "cross-driver pair"),
                   ("speed-up and handover timing", "SKIPPED", "no claim"),
                   ("kernel log clean", "r:PASS", "0 trouble line(s)")]

    def run_chaos(self, gates, extra="", rows=(("inventory", "ok", 0, 1), ("afr_alive", "ok", 0, 6))):
        d = make_run(self.tmp, stage="3", rows=list(rows))
        with open(os.path.join(d, "summary.txt"), "a") as f:
            f.write(extra + dtable("chaos", gates))
            f.write("\nOn two identical cards (the second column set: what each gate above needs at the weekend):\n"
                    "%-34s %s\n%-34s %s\n" % ("gate", "on identical cards", "kernel log clean", "same"))
        return self.build(d)

    def test_chaos_pair_is_a_rehearsal_never_a_pass(self):
        r = self.run_chaos(self.CHAOS_GATES)
        self.assertEqual(r.verdict, "REHEARSAL ON A MISMATCHED PAIR")
        self.assertTrue(r.verdict_line.startswith("REHEARSAL ON A MISMATCHED PAIR: 4 of 7 two-card gates exercised"), r.verdict_line)
        self.assertIn("never a PASS", r.verdict_line)
        self.assertIn("warnings: AFR exec=both, tolerant verify", r.verdict_line)
        md = K.render_run(r)
        self.assertIn("Decision table (mode chaos", md)
        self.assertIn("second column set", md)

    def test_chaos_gate_fail_and_step_fail_are_named_but_the_verdict_stays_a_rehearsal(self):
        g = list(self.CHAOS_GATES)
        g[1] = ("pair brought up (rung 1)", "r:FAIL", "hetero=0")
        r = self.run_chaos(g, rows=(("inventory", "ok", 0, 1), ("vkcheck_mirror", "FAIL", 1, 3, "FAIL: hetero=0")))
        self.assertEqual(r.verdict, "REHEARSAL ON A MISMATCHED PAIR")
        self.assertIn("1 gate(s) r:FAIL (pair brought up (rung 1))", r.verdict_line)
        self.assertIn("1 step(s) FAIL (vkcheck_mirror)", r.verdict_line)

    def test_chaos_mode_skipped_as_a_whole_is_0_exercised(self):
        gates = [(g, "NOT RUN", "no layer step ran") for g, _, _ in self.CHAOS_GATES]
        r = self.run_chaos(gates, extra="CHAOS MODE SKIPPED: this kit's layer does not know chaos exec\n",
                           rows=(("inventory", "ok", 0, 1), ("chaos_knobs", "SKIPPED", 77, 4, "no chaos knobs")))
        self.assertTrue(r.verdict_line.startswith("REHEARSAL ON A MISMATCHED PAIR: 0 of 7 two-card gates exercised"), r.verdict_line)
        self.assertIn("chaos mode skipped as a whole: this kit's layer does not know chaos exec", r.verdict_line)

    def test_gpu_b_is_named(self):
        d = make_run(self.tmp, stage="3", rows=[("inventory", "ok", 0, 1)])
        p = os.path.join(d, "summary.txt")
        with open(p) as f:
            t = f.read()
        with open(p, "w") as f:
            f.write(t.replace("display: wayland", "gpu_b: 0000:74:00.0 (the other discrete card)\ndisplay: wayland", 1))
        g = {x["bdf"]: x for x in self.build(d).machine["gpus"]}
        self.assertEqual(g["0000:74:00.0"]["role"], "B (WDB_GPU_B)")

    def test_crashed_step_is_a_failure(self):
        r = self.run3("dual", GOOD_GATES, rows=(("inventory", "ok", 0, 1), ("probe_p2p", "CRASHED", 255, 40, "the machine hung or rebooted")))
        self.assertEqual(r.verdict, "FAIL")
        self.assertIn("probe_p2p", r.verdict_line)


class Stage0SummaryShape(Base):
    """Stage 0 writes its Display block straight after the step table (no blank line): the table ends at the first non-row."""

    def test_real_stage0_summary_reads_finished(self):
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "stage0_summary_nvidia_join.txt")) as f:
            header, rows, stage = K.parse_summary(f.read())
        self.assertEqual(stage, "stage0")
        self.assertEqual(len(rows), 9)
        self.assertEqual(rows[-1]["name"], "p2p_bench")
        self.assertIn("finished", header)
        self.assertTrue(header["finished"].startswith("2026-11-18T11:38:03Z"))

    def test_stage0_run_with_display_block_and_no_blank_line_is_not_incomplete(self):
        d = make_run(self.tmp, stage="0", base="stage0-Nv-PC-20260102-031000", rows=[("recon", "ok", 0, 1), ("install", "ok", 0, 1)], finished=False)
        with open(os.path.join(d, "summary.txt"), "a") as f:
            f.write("Display (desktop's view, ...):\n  session: XDG_SESSION_TYPE=tty\nfinished: 2026-01-02T03:11:00Z\n")
        r = self.build(d)
        self.assertNotIn("INCOMPLETE", r.verdict)

    def test_run_stage0_writes_a_blank_line_before_the_display_block(self):
        with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "scripts", "run_stage0.sh")) as f:
            txt = f.read()
        self.assertRegex(txt, r'\{\n  echo ""\n  echo "Display \(desktop')


class RealRuns(unittest.TestCase):
    def test_real_runs(self):
        runs = []
        for d in ("tester-run2", "tester-stage1"):
            errs = []
            runs += K.load_inputs([os.path.join(REAL, d)], 512, tempfile.gettempdir(), errs)
            self.assertEqual(errs, [])
        verdicts = {r.label: r.verdict for r in runs}
        self.assertEqual(verdicts["stage2-tester-pc-20261117-132858"], "PASS")
        self.assertEqual(verdicts["stage1-tester-pc-20261117-133056"], "PASS WITH WARNINGS")
        self.assertEqual(verdicts["stage1-tester-pc-20261117-125000"], "FAIL")


class NvidiaLines(Base):
    """Lines the layer gained with the first NVIDIA run (2026-11-18): the pacer's hr_* fields and the bda_replay probe's answers."""

    def run_with(self, pace_extra="", probe=None, basis="replay"):
        lines = w2_log().rstrip("\n").split("\n")
        lines = [l + pace_extra if " AFR_PACE " in l else l for l in lines]
        if probe:
            lines.insert(0, ll(1, "wdb_smoke", "INFO", "MIRROR_ICD_DIAG", "probe name=bda_replay " + probe))
            lines.insert(1, ll(1, "wdb_smoke", "INFO", "MIRROR_TOPOLOGY", "topology=SameShared same_physical=1 bda_replay_b=no vm_isolated=no "
                                                                         "vm_basis=" + basis + " b_exec=full host_rung=dmabuf"))
        return self.build(make_run(self.tmp, "2", rows=[("smoke_afr_deferred_d2", "ok", 0, 5)],
                                   files={"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": "\n".join(lines) + "\n"}))

    def test_pacer_hr_fields(self):
        r = self.run_with(" hr_I_us=6222 hr_svc_a_us=12445 hr_svc_b_us=11526 hr_samples_a=148 hr_samples_b=150 hr_c_app_us=6087")
        pa = r.steps[0].w2["pace"]
        self.assertTrue(pa["has_hr"])
        self.assertEqual((pa["hr_I_us"], pa["hr_svc_a_us"], pa["hr_samples_b"]), (6222, 12445, 150))
        self.assertIn("learnt at the last reset (hr_*): I 6222 us, service A / B 12445 / 11526 us, samples A / B 148 / 150", K.render_run(r))
        self.assertNotIn("images on screen (img_*)", K.render_run(r))

    def test_pacer_phase_fields_ruling_51(self):
        """AFR_PACE_INIT phase= / phase_mode= and AFR_PACE phase_* (WDB_AFR_PHASE, ruling 51) reach the pacer cell."""
        lines = w2_log().rstrip("\n").split("\n")
        lines = [l + (" phase=half phase_target_pm=500 phase_pm_p50=275 phase_samples=290 phase_holds=140 phase_holds_a=70 "
                      "phase_holds_b=70 phase_held_us=91000 phase_hold_us_max=2100 phase_w_in_band=40") if " AFR_PACE " in l else l
                 for l in lines]
        lines.insert(1, ll(1, "wdb_smoke", "INFO", "AFR_PACE_INIT", "dev=D0 mode=auto alternating=1 force=0 alpha_pm=125 warmup=8 "
                                                                   "max_interval_us=50000 policy=release phase=half phase_site=acquire "
                                                                   "phase_mover=early phase_mode=space"))
        r = self.build(make_run(self.tmp, "2", rows=[("smoke_afr_deferred_d2", "ok", 0, 5)],
                                files={"smoke-afr-deferred-d2/layer-wdb_smoke-1.log": "\n".join(lines) + "\n"}))
        ph = r.steps[0].w2["pace"]["phase"]
        self.assertEqual((ph["knob"], ph["mode"], ph["pm_p50"], ph["phase_holds"], ph["phase_held_us"]), (["half"], ["space"], [275], 140, 91000))
        self.assertIn("phase offset (ruling 51): phase=half mode=space mover=early, phase_pm_p50 275, 290 samples, phase_holds 140 "
                      "(A 70, B 70), phase_held_us 91000, longest hold 2100 us", K.render_run(r))
        self.assertIsNone(self.run_with().steps[0].w2["pace"]["phase"])   # a layer without the fields: nothing

    def test_pacer_img_fields(self):
        r = self.run_with(" img_n=300 img_ft_us_p50=13800 img_ft_us_p99=15000 img_alt_pm=1400 hr_I_us=6222")
        self.assertIn("images on screen (img_*): 300, interval p50 / p99 13800 / 15000 us, img_alt_pm 1400", K.render_run(r))

    def test_nvidia_shared_va_space_confirmed(self):
        note = ('note="opaque=0xe000000000 a_addr=0xe000000000 b_addr=0x0 b_plain_addr=0x0 buf_opaque=0xe000000000 confirm: A\'s block '
                'freed, B replay=VK_SUCCESS b_addr=0xe000000000 (A\'s live block held the range: one shared VA space)"')
        r = self.run_with(probe="result=no/VK_ERROR_OUT_OF_DEVICE_MEMORY vk=-2 " + note)
        rp = r.steps[0].mirror["replay"]
        self.assertEqual((rp["lines"], rp["confirmed_shared"], rp["cached"]), (1, 1, 0))
        text = K.render_run(r)
        self.assertIn("## Address space of devices A and B (the bda_replay probe)", text)
        self.assertIn("MIRROR_TOPOLOGY vm_basis: replay;", text)
        self.assertIn("confirmed by the probe (the NVIDIA answer", text)

    def test_nvidia_shared_by_driver_rule(self):
        # ruling 32: NVIDIA proprietary with one physical device is not probed; the note also says "one shared VA space"
        r = self.run_with(probe='result=no/not_probed vk=0 note="not probed: NVIDIA proprietary driver, one physical device => one shared '
                                'VA space (driver rule, ruling 32)"', basis="driver_rule")
        rp = r.steps[0].mirror["replay"]
        self.assertEqual((rp["lines"], rp["confirmed_shared"], rp["driver_rule"]), (1, 0, 1))
        text = K.render_run(r)
        self.assertIn("MIRROR_TOPOLOGY vm_basis: driver_rule;", text)
        self.assertIn("by driver rule (ruling 32", text)
        self.assertNotIn("confirmed by the probe", text)

    def test_radv_answer_and_cached(self):
        r = self.run_with(probe='result=no/VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS vk=-1000257000 note="cached from this process\'s first probe: x"')
        rp = r.steps[0].mirror["replay"]
        self.assertEqual(rp["cached"], 1)
        self.assertIn("the RADV answer", K.render_run(r))

    def test_no_probe_no_section(self):
        self.assertNotIn("Address space of devices A and B", K.render_run(self.run_with()))


class TestForcedBExec(unittest.TestCase):
    """Topology under AFR says when B's execution was forced by WDB_TEST_B_EXEC (MIRROR_TOPOLOGY b_exec_forced)."""

    @staticmethod
    def log(forced):
        import collections
        return {"path": "layer-x.log", "proc": "x", "topology": {"topology": "SameShared", "b_exec": "full", "b_exec_forced": forced},
                "mem_init": None, "dirty": None, "mirror_stats": None, "afr_init": [], "afr_stats": None, "afr_off": [], "swapchains": [],
                "verify": collections.Counter(), "verify_bad": [], "findings": [], "warn": collections.Counter(), "degraded": [], "lines": 0,
                "hud_extents": [], "pt": [], "pace": None, "lat": None, "late": collections.Counter(), "xfer": None, "replay_probes": []}

    def test_forced_is_said(self):
        m = K.analyse_mirror([self.log("full"), self.log("full")])
        self.assertEqual(m["b_exec_forced"], {"full": 2})
        self.assertIn("FORCED: b_exec=full set by the kit's test knob WDB_TEST_B_EXEC in 2 of 2 processes", K.forced_note(m))

    def test_layer_choice_is_not_forced(self):
        m = K.analyse_mirror([self.log("auto")])
        self.assertEqual(m["b_exec_forced"], {})
        self.assertEqual(K.forced_note(m), "")


# Directories each kit step writes (derived from scripts/run_stage*.sh, kit_afr_steps.sh and run_chaos.sh; a recorded listing). Every
# one must belong to its step, not fall through to "manual:<dir> (game / manual run directory)".
KIT_STEP_DIRS = {
    "2": {"vkcheck": ["vkcheck"], "present_probe": ["present-probe"], "smoke_afr_both": ["smoke-afr-both"],
          "smoke_afr_owner_ab": ["smoke-afr-owner-ab"], "smoke_afr_present_both": ["smoke-afr-present-both"],
          "smoke_afr_fullsize_b": ["smoke-afr-fullsize-b"], "smoke_afr_deferred_d2": ["smoke-afr-deferred-d2"],
          "smoke_afr_xfer": ["smoke-afr-xfer"], "smoke_afr_gpuload": ["smoke-afr-gpuload"],
          "smoke_afr_tp_dmabuf": ["smoke-afr-tp-dmabuf", "smoke-afr-tp-dmabuf-full"],
          "smoke_afr_pq_own": ["smoke-afr-pq-own"], "smoke_afr_iso_both": ["smoke-afr-iso-both"],
          "smoke_mirror_iso": ["smoke-iso", "icd_bringup-iso", "smoke-iso-fullcopy"], "vkcube_afr": ["vkcube-afr"],
          "xfer_probe": ["xfer-probe"], "xfer_select": ["xfer-select"], "xfer_bench": ["xfer-bench-cached", "xfer-bench-wc"],
          "dep_recon": ["dep-recon-mirror", "dep-recon-owner-ab"], "layer_knobs": ["layer-knobs"]},
    "3": {"vkcheck_mirror": ["vkcheck-mirror"], "vkcheck_afr": ["vkcheck-afr"], "vkcube_mirror": ["vkcube-mirror"],
          "afr_alive": ["smoke-afr-alive"], "chaos_knobs": ["layer-knobs"], "smoke_mirror": ["smoke-mirror"],
          "smoke_afr_both": ["smoke-afr-both"], "chaos_ladder": ["chaos-ladder"], "present_probe": ["present-probe"]},
    "1": {"icd_bringup": ["icd_bringup"], "shadow_uffd": ["shadow_uffd"], "smoke_mirror": ["smoke-mirror"],
          "vkcube_mirror": ["vkcube-mirror"], "chaos_report": ["chaos_report"], "hud_pv": ["hud-pv", "hud-fdinfo-smoke"],
          "hud_fixtures": ["hud-fixtures"], "vkcheck_host": ["vkcheck-host", "vkcheck-abort"]},
    "0": {"uffd_host": ["uffd-host"], "uffd_pv": ["uffd-pv"], "vkcheck_host": ["vkcheck-host"], "vkcheck_pv": ["vkcheck-pv"]},
}


class KitStepDirectories(Base):
    def test_no_kit_step_directory_falls_through_to_manual(self):
        line = ll(1, "wdb_smoke", "INFO", "MIRROR_STATS", mirror_stats())
        for stage, steps in KIT_STEP_DIRS.items():
            rows = [(n, "ok", 0, 1) for n in steps]
            files = {"%s/layer-wdb_smoke-1.log" % d: line + "\n" for ds in steps.values() for d in ds}
            r = self.build(make_run(self.tmp, stage=stage, rows=rows, files=files))
            self.assertEqual([x.name for x in r.steps if x.manual], [], "stage %s" % stage)

    def test_the_directories_get_their_step_names(self):
        line = ll(1, "wdb_smoke", "INFO", "MIRROR_STATS", mirror_stats())
        r = self.build(make_run(self.tmp, stage="2", rows=[("dep_recon", "ok", 0, 1), ("layer_knobs", "ok", 0, 1)],
                                files={"dep-recon-mirror/layer-wdb_smoke-1.log": line + "\n", "dep-recon-owner-ab/layer-wdb_smoke-2.log": line + "\n"}))
        self.assertIn("dep_recon [mirror]", [x.name for x in r.steps])
        self.assertIn("dep_recon [owner ab]", [x.name for x in r.steps])
        r = self.build(make_run(self.tmp, stage="3", rows=[("afr_alive", "ok", 0, 1), ("chaos_knobs", "ok", 0, 1)],
                                files={"smoke-afr-alive/layer-wdb_smoke-1.log": line + "\n", "layer-knobs/layer-vkcheck-1.log": line + "\n"}))
        names = [x.name for x in r.steps]
        self.assertEqual([n for n in names if n.startswith("manual")], [])
        alive = [x for x in r.steps if x.name == "afr_alive"][0]
        self.assertEqual(alive.dirs, ["smoke-afr-alive"])


class ChaosSharedQueueWait(Base):
    DEG = ll(1, "wdb_smoke", "WARN", "MIRROR_B_DEGRADED", "reason=chaos_shared_queue_wait what=vkQueueSubmit object=semaphore:0x1 vk=VK_ERROR_FEATURE_NOT_PRESENT b_lag_ms=0")

    n = 0

    def run_ladder(self, files, step="chaos_ladder"):
        ChaosSharedQueueWait.n += 1
        return self.build(make_run(self.tmp, stage="3", base="stage3-Test-PC-2026010%d-031000" % ChaosSharedQueueWait.n, rows=[(step, "ok", 0, 1)], files=files))

    def test_once_in_the_mirror_step_is_expected(self):
        r = self.run_ladder({"chaos-ladder/chaos-h-1/c2/layer-wdb_smoke-2.log": self.DEG + "\n"})
        fs = [f for f in r.steps[0].findings if f.tag == "MIRROR_B_DEGRADED"]
        self.assertEqual([f.rule for f in fs], ["chaos_shared_queue_wait"])
        self.assertEqual(r.steps[0].metrics()["findings.unexplained"], 0)

    def test_one_per_process_in_the_run_and_the_verify_pass(self):
        r = self.run_ladder({"chaos-ladder/chaos-h-1/c2/layer-wdb_smoke-2.log": self.DEG + "\n",
                             "chaos-ladder/chaos-h-1/c2/verify/layer-wdb_smoke-3.log": self.DEG + "\n"})
        self.assertEqual(r.steps[0].metrics()["findings.unexplained"], 0)

    def test_more_than_the_documented_count_stays_flagged(self):
        r = self.run_ladder({"chaos-ladder/chaos-h-1/c2/layer-wdb_smoke-2.log": self.DEG + "\n" + self.DEG + "\n"})
        self.assertEqual(r.steps[0].metrics()["findings.expected"], 1)
        self.assertEqual(r.steps[0].metrics()["findings.unexplained"], 1)

    def stats(self, **kw):
        return ll(2, "wdb_smoke", "INFO", "MIRROR_STATS", mirror_stats(degrade_events=1, drops_total=16, drops_unexpected=16, drop_b_not_active=16, **kw))

    def test_the_expected_degrade_and_the_drops_after_it_are_no_warning(self):
        """kit-f 2026-11-18: chaos_ladder WARN 'B degraded (2 event(s)) on a step that reported ok', mirror.drops_unexpected 32."""
        files = {}
        for i, d in enumerate(("c2", "c2/verify")):
            files["chaos-ladder/chaos-h-1/%s/layer-wdb_smoke-%d.log" % (d, 2 + i)] = (
                ll(1, "wdb_smoke", "INFO", "MIRROR_TOPOLOGY", topo()) + "\n" + self.DEG + "\n" + self.stats() + "\n")
        r = self.run_ladder(files)
        st = r.steps[0]
        self.assertEqual(st.status, "ok", st.reasons)
        self.assertEqual(st.verdict, "OK")
        self.assertEqual(st.reasons, [])
        self.assertEqual(st.mirror["degrade_events_expected"], 2)
        self.assertEqual(st.mirror["drops_unexpected"], 0)
        self.assertEqual(st.metrics()["mirror.drops_unexpected"], 0)
        self.assertNotIn("chaos_ladder", " ".join(w for w in getattr(r, "warnings", []) if "degraded" in w))

    def test_a_second_degrade_or_other_drops_still_warn(self):
        f = "chaos-ladder/chaos-h-1/c2/layer-wdb_smoke-2.log"
        r = self.run_ladder({f: ll(1, "wdb_smoke", "INFO", "MIRROR_TOPOLOGY", topo()) + "\n" + self.DEG + "\n" + self.DEG + "\n" + self.stats() + "\n"})
        self.assertEqual(r.steps[0].verdict, "WARN")
        other = ll(2, "wdb_smoke", "INFO", "MIRROR_STATS", mirror_stats(degrade_events=1, drops_total=20, drops_unexpected=20, drop_b_not_active=16))
        r = self.run_ladder({f: ll(1, "wdb_smoke", "INFO", "MIRROR_TOPOLOGY", topo()) + "\n" + self.DEG + "\n" + other + "\n"})
        self.assertEqual(r.steps[0].verdict, "OK")
        self.assertEqual(r.steps[0].mirror["drops_unexpected"], 4)   # 20 minus the 16 after the degrade

    def test_other_steps_and_other_reasons_stay_flagged(self):
        r = self.run_ladder({"chaos-ladder/chaos-h-1/c3/layer-wdb_smoke-2.log": self.DEG + "\n"})
        self.assertEqual(r.steps[0].metrics()["findings.unexplained"], 1)
        other = ll(1, "wdb_smoke", "WARN", "MIRROR_B_DEGRADED", "reason=chaos_b_error what=vkAllocateDescriptorSets")
        r = self.run_ladder({"chaos-ladder/chaos-h-1/c2/layer-wdb_smoke-2.log": other + "\n"})
        self.assertEqual(r.steps[0].metrics()["findings.unexplained"], 1)


class StandaloneChaosArchive(Base):
    """kit-f 2026-11-18: a run_chaos.sh archive read as a stage run gave 'INCOMPLETE: 0 of 11 steps ok', 35 'manual:' rows and the
    expected degrade UNEXPLAINED. It is refused in one line instead."""

    def make_archive(self):
        d = os.path.join(self.tmp, "chaos-tester-pc-20261118-103058")
        os.makedirs(os.path.join(d, "c2", "smoke"))
        with open(os.path.join(d, "summary.txt"), "w") as f:
            f.write("WDB chaos summary (a mismatched pair; docs/CHAOS_EXEC.md)\nstep verdict secs reason\nc2_mirror yes 1 shared_queue_wait degrades=1\n")
        with open(os.path.join(d, "c2", "smoke", "layer-wdb_smoke-1.log"), "w") as f:
            f.write(ChaosSharedQueueWait.DEG + "\n")
        return d

    def test_refused_in_one_line(self):
        errors = []
        runs = K.load_inputs([self.make_archive()], 100, self.tmp, errors)
        self.assertEqual(runs, [])
        self.assertEqual(len(errors), 1)
        self.assertIn("REFUSED: a standalone run_chaos.sh archive", errors[0])
        self.assertNotIn("\n", errors[0])

    def test_main_says_nothing_to_report(self):
        import contextlib
        import io
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = K.main([self.make_archive()])
        self.assertEqual(rc, 3)
        self.assertIn("run_chaos.sh archive", err.getvalue())

    def test_a_stage3_run_with_the_ladder_inside_is_still_read(self):
        r = make_run(self.tmp, stage="3", base="stage3-Test-PC-20260109-031000", rows=[("chaos_ladder", "ok", 0, 1)],
                     files={"chaos-ladder/chaos-x/summary.txt": "WDB chaos summary\n", "chaos-ladder/chaos-x/c2/layer-wdb_smoke-2.log": ChaosSharedQueueWait.DEG + "\n"})
        errors = []
        self.assertEqual(len(K.load_inputs([r], 100, self.tmp, errors)), 1)
        self.assertEqual(errors, [])


class CompareWithoutStatistics(Base):
    def mirror_run(self, base, procs, no_stats):
        files = {}
        for i, a in enumerate(procs):
            files["smoke-mirror/layer-wdb_smoke-%d.log" % (10 + i)] = (
                ll(1, "wdb_smoke", "INFO", "MIRROR_TOPOLOGY", topo()) + "\n" + ll(2, "wdb_smoke", "INFO", "MIRROR_STATS", mirror_stats(a_submits=a, b_submits=a)) + "\n")
        for i in range(no_stats):
            files["smoke-mirror/layer-wdb_smoke-%d.log" % (50 + i)] = ll(1, "wdb_smoke", "INFO", "MIRROR_TOPOLOGY", topo()) + "\n"
        return self.build(make_run(self.tmp, stage="1", base=base, rows=[("smoke_mirror", "ok", 0, 1)], files=files))

    def test_a_process_without_statistics_is_not_a_minus_100_percent(self):
        a = self.mirror_run("stage1-Test-PC-20260102-030000", [100, 823553], 0)
        b = self.mirror_run("stage1-Test-PC-20260102-040000", [100], 1)
        c = K.compare_runs(a, b, 25.0)
        self.assertNotIn("mirror.a_submits", [m["metric"] for m in c["moved"]])
        text = K.render_compare(a, b, c)
        self.assertIn("1 processes without statistics", text)
        self.assertNotIn("-100%", text)

    def test_equal_process_sets_still_compare(self):
        a = self.mirror_run("stage1-Test-PC-20260102-030000", [100, 1000], 0)
        b = self.mirror_run("stage1-Test-PC-20260102-040000", [100, 2000], 0)
        c = K.compare_runs(a, b, 25.0)
        self.assertIn("mirror.a_submits", [m["metric"] for m in c["moved"]])


class HandoverBucketEdge(Base):
    def test_equal_percentiles_are_printed_once(self):
        a = dict(handover_us_p50=1652, handover_us_p99=1652, handover_us_max=1652)
        self.assertEqual(K.handover_cell(a), "1652 (bucket edge)")
        self.assertEqual(K.handover_cell(a, "<= "), "<= 1652 (bucket edge)")
        a = dict(handover_us_p50=256, handover_us_p99=749, handover_us_max=749)
        self.assertEqual(K.handover_cell(a), "256 / 749 / 749")
        self.assertEqual(K.handover_cell(a, "<= "), "<= 256 / <= 749")

    def test_in_the_report(self):
        lines = [ll(1, "vkcube", "INFO", "AFR_INIT", "dev=D0 state=on reason=none pattern=ab exec=owner handover=host verify=0"),
                 ll(1, "vkcube", "INFO", "AFR_STATS", afr_stats(p50=1652, p99=1652))]
        r = self.build(make_run(self.tmp, stage="2", rows=[("vkcube_afr", "ok", 0, 8)], files={"vkcube-afr/layer-vkcube-4.log": "\n".join(lines) + "\n"}))
        text = K.render_run(r)
        self.assertIn("1652 (bucket edge)", text)
        self.assertNotIn("1652 / 1652", text)


class DeviceInUse(Base):
    def test_the_igpu_is_not_listed_as_the_gpu_in_use(self):
        log = ('device 0: name="AMD Radeon RX 9070 XT (RADV GFX1201)" vendor=0x1002 device=0x7550 type=2 apiVersion=1.4.0\n'
               'device 0: pci=0000:03:00.0\n'
               'device 1: name="AMD Ryzen iGPU (RADV RAPHAEL_MENDOCINO)" vendor=0x1002 device=0x13c0 type=1 apiVersion=1.4.0\n'
               'device 1: pci=0000:74:00.0\n')
        r = self.build(make_run(self.tmp, stage="0", rows=[("vkcheck_host", "ok", 0, 1)], files={"step-vkcheck_host.log": log}))
        text = K.render_run(r)
        line = [l for l in text.split("\n") if "GPU in use (Vulkan)" in l][0]
        self.assertIn("RX 9070 XT", line)
        self.assertNotIn("iGPU", line)


FIX_2616904 = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "kit_twocard_2616904", "stage3-tester-pc-20261122-201138")


class TwoCard2616904(unittest.TestCase):
    """The first two-card run (kit 2616904, two RX 9070 XT, 2026-11-23), trimmed (fixtures/kit_twocard_2616904/README.txt): it read
    INCOMPLETE ("console announced 38 steps, 37 found") and its PCI table showed each card's x16 endpoint link."""

    def setUp(self):
        self.run_ = K.build_run(FIX_2616904, "2616904", "fixture")

    def test_a_step_skipped_by_wdb_stage3_skip_is_counted_as_skipped(self):
        names = [s.name for s in self.run_.steps if not s.manual and not s.sub]
        self.assertEqual(len(names), 38)
        self.assertIn("probe_p2p", names)
        p2p = [s for s in self.run_.steps if s.name == "probe_p2p"][0]
        self.assertEqual(p2p.verdict, "SKIPPED")
        v = self.run_.verdict_line
        self.assertNotIn("INCOMPLETE", v)
        self.assertNotIn("found", v)
        self.assertTrue(v.startswith("PASS WITH WARNINGS: 37 of 38 steps ok; 1 skipped: probe_p2p"), v)
        self.assertIn("NOT RUN on purpose (WDB_STAGE3_SKIP=probe_p2p): B's slot: P2P or >= x8 (DESIGN), transfer route and speed", v)

    def test_a_core_gate_not_run_without_a_skip_is_still_incomplete(self):
        for s in self.run_.steps:
            if s.name == "probe_p2p":
                s.note = "p2p_bench not in the kit"
        self.run_.compute_verdict()
        self.assertTrue(self.run_.verdict_line.startswith("INCOMPLETE"), self.run_.verdict_line)

    def test_full_size_legs_per_process(self):
        # TWO_CARD_DAY row 11 reads afr_fullsize's legs; the step's average over three processes (total 2159) is none of them.
        text = K.render_run(self.run_)
        self.assertIn("> smoke_afr_big_owner handover legs, afr_fullsize: legs (avg us over 60 handovers, B timestamps on 60): total 752 = "
                      "queued 5 + B still rendering 164 + B copy-out 545 + fence to copy-in 35; A copy-in 611; transfer itself 1193", text)
        self.assertIn("> smoke_afr_big_owner handover legs, afr_gpuload: legs (avg us over 60 handovers, B timestamps on 60): total 5042 ", text)
        self.assertIn("> smoke_afr_big_owner handover legs, afr_gamelike: ", text)

    def test_pci_table_shows_the_slot_link(self):
        gp = {g["bdf"]: g for g in self.run_.machine["gpus"]}
        a, b = gp["0000:03:00.0"], gp["0000:07:00.0"]
        self.assertTrue(a["link"].startswith("slot x8 @ 32.0 GT/s (max x8 @ 32.0 GT/s) at port 0000:00:01.1"), a["link"])
        self.assertIn("(endpoint link x16 @ 32.0 GT/s (max x16 @ 32.0 GT/s), internal to the card's own switch)", a["link"])
        self.assertTrue(b["link"].startswith("slot x8 @ 32.0 GT/s (max x8 @ 32.0 GT/s) at port 0000:00:01.3"), b["link"])
        self.assertFalse(a["link_downgraded"])
        self.assertEqual(gp["0000:77:00.0"]["link"], "x16 @ 16.0 GT/s (max x16 @ 16.0 GT/s)")  # the iGPU has no slot line
        text = K.render_run(self.run_)
        self.assertIn("| A (WDB_GPU_A) | slot x8 @ 32.0 GT/s", text)


if __name__ == "__main__":
    unittest.main()
