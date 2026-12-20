"""Unit tests for tools/log2summary.py against a synthetic log built from docs/RECON_LOG_FORMAT.md.
Run: /usr/bin/python3 -m unittest discover -s tests/tools   (or python3 -m unittest tests/tools/test_log2summary.py)
"""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools"))
import log2summary as L  # noqa: E402

MS = 1_000_000


def synth():
    """Three frames: game thread submits on Q0 (waits acquire sem, signals S2 and timeline S9), present thread
    acquires/presents on Q1 waiting for S2. Q0 draws into swapchain image SC0.<i> and a swapchain-sized image I3."""
    L_ = []
    t = [1000]

    def add(tid, name, tag, rest, lvl="INFO", dt=MS):
        t[0] += dt
        L_.append("%d T%d/%s %s %s %s" % (t[0], tid, name, lvl, tag, rest))

    add(1, "main", "RECON", "enabled=1 cmds=0 cmdbuf=interesting frames=- hide_policy=1 hide_sparse=1 hide=- probes=-")
    add(1, "main", "INSTANCE", 'handle=0x1 app="Darktide" app_ver=1 engine="Stingray" engine_ver=2 api=1.3.0 flags=0x0 layers=- exts=VK_KHR_surface pnext=[]')
    add(1, "main", "PDEV", 'id=PD0 handle=0x2 name="AMD Radeon RX 9070 XT" type=DISCRETE vendor=0x1002 device=0x7550 api=1.4.0 driver_ver=1 driver_name=radv driver_info="Mesa 25.1" driver_id=3 pci=0000:03:00.0 uuid=x luid_valid=0 luid=-')
    add(1, "main", "DEVICE_CREATE", "pd=PD0 flags=0x0 queue_infos=2 exts=3 legacy_layers=0 features=1 pnext=[]")
    add(1, "main", "DEVICE_EXT", "name=VK_KHR_swapchain policy=ALLOW hidden=0")
    add(1, "main", "DEVICE_EXT", "name=VK_KHR_sparse_foo policy=HIDE hidden=1")
    add(1, "main", "DEVICE_EXT", "name=VK_EXT_odd policy=UNKNOWN hidden=0")
    add(1, "main", "DEVICE_FEATURE", "struct=VkPhysicalDeviceVulkan12Features member=timelineSemaphore origin=core:1.2 policy=ALLOW hidden=0")
    add(1, "main", "DEVICE_FEATURE", "struct=VkPhysicalDeviceFeatures member=sparseBinding origin=core:1.0 policy=HIDE hidden=1")
    add(1, "main", "HIDE", "kind=ext name=VK_KHR_sparse_foo where=device")
    add(1, "main", "HIDE_VIOLATION", "kind=ext name=VK_KHR_sparse_foo action=stripped", lvl="ERROR")
    add(1, "main", "QUEUE", "dev=D0 name=Q0 family=0 index=0 flags=0xf handle=0x10")
    add(1, "main", "QUEUE", "dev=D0 name=Q1 family=0 index=1 flags=0xf handle=0x11")
    add(1, "main", "SEM_CREATE", "name=S9 type=timeline")
    add(1, "main", "SWAPCHAIN_CREATE", "res=VK_SUCCESS sc=SC0 handle=0x20 flags=0x0 surface=0x1 min_images=3 format=B8G8R8A8_UNORM colourspace=SRGB_NONLINEAR extent=2560x1440 layers=1 usage=COLOR_ATTACHMENT present_mode=FIFO")
    add(1, "main", "SWAPCHAIN_IMAGES", "sc=SC0 count=3 images=SC0.0=0x1,SC0.1=0x2,SC0.2=0x3")
    add(1, "main", "IMAGE_CREATE", "name=I3 handle=0x30 reason=swapchain_extent format=R16G16B16A16_SFLOAT extent=2560x1440x1")
    cb = 0
    for f in range(3):
        cb += 1
        add(201, "present", "ACQUIRE", "sc=SC0 sem=S1:b timeout_ns=-1 idx=%d res=VK_SUCCESS dur_us=50 outstanding=%d frame=%d" % (f % 3, 1 + f % 2, f))
        add(200, "game", "CMDBUF", "cb=0x%x rec=%d draws=40 dispatches=2 copies=0 blits=0 clears=0 barriers=5 renderings=2 targets=SC0.%d:rt+to_present,I3:rt dropped=0 sc_touch=1" % (0x100 + cb, cb, f % 3))
        add(200, "game", "SUBMIT", "seq=%d api=vkQueueSubmit q=Q0 frame=%d batches=1 fence=-" % (f, f))
        add(200, "game", "BATCH", "seq=%d i=0 cbs=1 waits=S1:b/0x400 signals=S2:b,S9:t@%d cb_list=0x%x/r%d draws=40 dispatches=2 copies=0 blits=0 clears=0 barriers=5 renderings=2 targets=SC0.%d:rt+to_present,I3:rt" % (f, 10 * (f + 1), 0x100 + cb, cb, f % 3))
        add(200, "game", "FRAME_CMDBUFS", "frame=%d q=Q0 submits=%d cmdbufs=1 draws=40 dispatches=2 copies=0 blits=0 barriers=5" % (f, 1 + f % 2))
        add(201, "present", "PRESENT", "frame=%d q=Q1 waits=S2:b swapchains=SC0:%d results=- ids=- latency_us=%d outstanding=%d res=VK_SUCCESS dur_us=30 pnext=[]" % (f, f % 3, 4000 + 1000 * f, 1 + f % 2))
    add(1, "main", "STATS", "dt_ms=1000 frame=3 presents=3 fps=60.0 submits=3 acquires=3 cmdbufs=3 queues=Q0:3 threads=T200/game:3 outstanding=SC0:1")
    return L_


def display_lines():
    """Display-refresh records (docs/RECON_LOG_FORMAT.md, Presentation): surface queries, refresh, pacing."""
    return [
        "2000 T1/main INFO SURFACE_CAPS pd=PD0 surface=0x1 api=caps res=SUCCESS current_extent=2560x1440 min_extent=1x1 max_extent=16384x16384 min_images=3 max_images=0",
        "2001 T1/main INFO SURFACE_PRESENT_MODES pd=PD0 surface=0x1 res=SUCCESS count=3 modes=IMMEDIATE_KHR,MAILBOX_KHR,FIFO_KHR",
        "2002 T1/main INFO DISPLAY_REFRESH sc=SC0 refresh_ns=6944444 hz=144.000 res=SUCCESS",
        "2003 T1/main INFO PRESENT_TIMING sc=SC0 why=periodic present_mode=FIFO_KHR extent=2560x1440 presents=1440 samples=1024 median_ms=7.100 p5_ms=6.900 p95_ms=7.300 p99_ms=8.000 hz=140.8 refresh_ns=6944444",
        "2004 T1/main INFO PRESENT_TIMING sc=SC0 why=destroy present_mode=FIFO_KHR extent=2560x1440 presents=2880 samples=1024 median_ms=6.944 p5_ms=6.900 p95_ms=7.000 p99_ms=7.500 hz=144.0 refresh_ns=6944444",
        "2005 T1/main INFO DISPLAY_REFRESH sc=SC1 refresh_ns=unavailable reason=display_timing_not_enabled",
        "2006 T1/main INFO PRESENT_TIMING sc=SC1 why=periodic present_mode=MAILBOX_KHR extent=2560x1440 presents=900 samples=899 median_ms=4.000 p5_ms=3.500 p95_ms=5.000 p99_ms=9.000 hz=250.0 refresh_ns=unavailable",
    ]


class ParseTests(unittest.TestCase):
    def test_parse_line(self):
        r = L.parse_line('123 T7/game INFO INSTANCE app="My Game" api=1.3.0')
        self.assertEqual((r.ns, r.tid, r.thread, r.level, r.tag), (123, "T7", "game", "INFO", "INSTANCE"))
        self.assertEqual(r.get("app"), "My Game")
        self.assertEqual(r.get("api"), "1.3.0")

    def test_garbage_is_skipped(self):
        recs, bad = L.parse_log(["not a record", "", "5 T1/a INFO X k=v"])
        self.assertEqual((len(recs), bad), (1, 1))

    def test_thread_name_with_spaces(self):
        r = L.parse_line("9 T3/Render Thread 2 INFO SUBMIT seq=1 q=Q0 frame=4")
        self.assertEqual((r.thread, r.level, r.tag, r.get("seq")), ("Render Thread 2", "INFO", "SUBMIT", "1"))
        r = L.parse_line("9 T3/ INFO SUBMIT seq=1")
        self.assertEqual((r.thread, r.tag), ("", "SUBMIT"))

    def test_unparsable_lines_counted_and_sampled(self):
        samples = []
        recs, bad = L.parse_log(["junk %d" % i for i in range(9)] + ["5 T1/a INFO X k=v"], samples)
        self.assertEqual((len(recs), bad, len(samples)), (1, 9, L.BAD_SAMPLES))
        md = L.render("x.log", recs + L.parse_log(synth())[0], bad, samples)
        self.assertIn("9 unparsable line(s)", md)
        self.assertIn("`junk 0`", md)

    def test_semaphore_tokens(self):
        self.assertEqual(L.parse_sem("S3:b"), ("S3", "b", None, None))
        self.assertEqual(L.parse_sem("S3:t@120/0x1000"), ("S3", "t", 120, "0x1000"))
        self.assertEqual(L.parse_sem("S3:?"), ("S3", "?", None, None))
        self.assertIsNone(L.parse_sem("-"))

    def test_split_list(self):
        self.assertEqual(L.split_list("-"), ([], 0))
        self.assertEqual(L.split_list("a,b,+3"), (["a", "b"], 3))


class SummaryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        recs, bad = L.parse_log(synth())
        cls.S = L.Summary(recs)
        cls.md = L.render("synthetic.log", recs, bad)

    def test_thread_roles(self):
        self.assertEqual(L.thread_role(self.S.threads["T201"]["tags"]), "present, acquire")
        self.assertEqual(L.thread_role(self.S.threads["T200"]["tags"]), "submit")

    def test_semaphore_graph_links_submit_to_present(self):
        e = self.S.edges[("submit Q0", "PRESENT Q1")]
        self.assertEqual(e["count"], 3)
        self.assertEqual(list(e["sems"]), ["S2"])
        self.assertIn(("ACQUIRE SC0", "submit Q0"), self.S.edges)
        self.assertIn("submit Q0 | PRESENT Q1 | 3 | binary", self.md)

    def test_frame_aggregates_preferred(self):
        self.assertTrue(self.S.have_frame_agg)
        self.assertEqual([self.S.qframes["Q0"][f]["submits"] for f in range(3)], [1, 2, 1])
        self.assertIn("FRAME_CMDBUFS aggregates", self.md)

    def test_fallback_to_submit_lines(self):
        recs, _ = L.parse_log([l for l in synth() if " FRAME_CMDBUFS " not in l])
        S = L.Summary(recs)
        self.assertFalse(S.have_frame_agg)
        self.assertEqual({f: v["submits"] for f, v in S.qframes["Q0"].items()}, {0: 1, 1: 1, 2: 1})

    def test_swapchain_writers(self):
        self.assertIn("| Q0 | 3 | 3 | 3 |", self.md)

    def test_latency_and_flight(self):
        self.assertIn("acquire-to-present latency (us): n=3 min=4000 p50=5000 p95=6000 max=6000", self.md)
        self.assertIn("outstanding at present", self.md)

    def test_swapchain_info(self):
        self.assertIn("SC0: B8G8R8A8_UNORM", self.md)
        self.assertIn("extent=2560x1440", self.md)
        self.assertIn("SC0 has 3 images", self.md)

    def test_display_section(self):
        recs, bad = L.parse_log(synth() + display_lines())
        md = L.render("display.log", recs, bad)
        self.assertIn("### Display refresh and present pacing", md)
        # The last PRESENT_TIMING of a swapchain wins (why=destroy covers the end of the run).
        self.assertIn("| SC0 | 2560x1440 | FIFO_KHR | 144.0 | 6.944 / 6.900 / 7.000 / 7.500 | 2880 | 6944444 (144.000 Hz) | destroy |", md)
        self.assertIn("| SC1 | 2560x1440 | MAILBOX_KHR | 250.0 | 4.000 / 3.500 / 5.000 / 9.000 | 900 | unavailable | periodic |", md)
        self.assertIn("surface 0x1 on PD0: present modes IMMEDIATE_KHR,MAILBOX_KHR,FIFO_KHR", md)
        self.assertIn("current_extent=2560x1440 min_images=3 max_images=0", md)
        self.assertIn("MAILBOX/IMMEDIATE", md)

    def test_display_section_absent(self):
        self.assertIn("No PRESENT_TIMING records", self.md)

    def test_hide_classification(self):
        self.assertIn("HIDE (1): VK_KHR_sparse_foo **(hidden)**", self.md)
        self.assertIn("UNKNOWN (1): VK_EXT_odd", self.md)
        self.assertIn("hidden features requested: VkPhysicalDeviceFeatures.sparseBinding", self.md)
        self.assertIn("HIDE_VIOLATION", self.md)

    def test_interleaving_frame(self):
        self.assertIn("Frame 1:", self.md)
        self.assertRegex(self.md, r"- \+0\.000 ms ACQUIRE SC0 T201")

    def test_queue_table(self):
        self.assertIn("| Q0 | D0 | 0 | 0 | 0xf | 3 | 0 | T200 |", self.md)


class IntegrityTests(unittest.TestCase):
    def render(self, extra, keep=lambda l: True):
        recs, bad = L.parse_log([l for l in synth() if keep(l)] + extra)
        return L.render("x.log", recs, bad)

    def test_truncated_and_dropped(self):
        md = self.render(["99999999 T1/main WARN LOG_TRUNCATED max_mb=1024",
                          "99999999 T1/main WARN LOG_DROPPED n=17",
                          "LOG_DROPPED 5"])
        self.assertIn("LOG_TRUNCATED", md)
        self.assertIn("22 lines were dropped", md)

    def test_no_submit_lines_after_frame_n(self):
        extra = ["9999999999 T200/game INFO FRAME_CMDBUFS frame=%d q=Q0 submits=2 cmdbufs=3 draws=9 dispatches=0 "
                 "copies=0 blits=0 barriers=1" % f for f in (3, 4, 5)]
        md = self.render(extra)
        self.assertIn("stop after frame 2", md)
        self.assertIn("up to 5", md)
        self.assertIn("| Q0 | 6 |", md)  # frames counted from FRAME_CMDBUFS, not SUBMIT

    def test_clean_log_has_no_integrity_section(self):
        self.assertNotIn("Log integrity", self.render([]))


def mirror_log():
    """A mirror-mode log: a clean start, two MIRROR_STATS lines, verify results, a mismatch, a degrade and a leak."""
    t = [5000]

    def ln(tag, rest, lvl="INFO", tid=7, name="game"):
        t[0] += MS
        return "%d T%d/%s %s %s %s" % (t[0], tid, name, lvl, tag, rest)

    return [
        ln("MIRROR_TOPOLOGY", "topology=SameShared same_physical=1 bda_replay_b=unknown vm_isolated=unknown vm_basis=none conflict=0 app_bda=1 "
           "b_exec=record_only b_exec_forced=auto host_rung=shadow hostptr=yes/VK_SUCCESS"),
        ln("MIRROR_ICD", "path=/usr/lib/libvulkan_radeon.so iface=5 selected=1:0 b_bdf=0000:0a:00.0 match=ok"),
        ln("MIRROR_DIRTY", "backend=uffd_async requested=auto as_requested=1 flavour=usermode page_size=4096 kernel=6.8.0 tried=uffd_async:ok"),
        ln("MIRROR_DIRTY", "soft_dirty was requested explicitly and is racy: a write between scan and clear is lost", lvl="WARN"),
        ln("MIRROR_BUDGET", "src=budget pct=50 same_device=0 hide_rebar=0 rebar_types_hidden=0 heaps=3"),
        ln("MIRROR_STATS", "why=periodic dt_ms=1000 up_ms=1000 b_state=healthy b_exec=full record_only=0 a_submits=100 b_submits=100 drops_total=3 "
           "drop_shared_host_dst=2 drop_missing_on_B=1 pnext_stripped=1 arena_hwm=4096 b_lag_p50_us=40 b_lag_p99_us=900 b_lag_max_us=2000 "
           "degrade_events=0 b_failures=0 dirty_backend=uffd_async dirty_pages_per_submit=3.5 dirty_bytes_per_submit=14336 dirty_pages_total=350 "
           "dirty_bytes_total=1433600 budget_pct=50 shadow_gpu_writes=2 verify=1 verify_ok=64 verify_twin_bytes=1000 verify_mismatch=0 verify_skipped=0"),
        ln("MIRROR_STATS", "why=destroy dt_ms=1000 up_ms=2000 b_state=degraded b_exec=full record_only=0 a_submits=250 b_submits=180 drops_total=5 "
           "drop_shared_host_dst=4 drop_missing_on_B=1 pnext_stripped=1 arena_hwm=8192 b_lag_p50_us=30 b_lag_p99_us=700 b_lag_max_us=3000000 "
           "degrade_events=1 b_failures=1 dirty_backend=uffd_async dirty_pages_per_submit=2.0 dirty_bytes_per_submit=8192 dirty_pages_total=700 "
           "dirty_bytes_total=2867200 budget_pct=50 shadow_gpu_writes=5 shadow_gpu_writes_xfer=4 shadow_gpu_writes_image=1 shadow_gpu_writes_xfb=0 "
           "shadow_storage_binds_ro=7 shadow_storage_binds_rw=2 shadow_storage_binds_unknown=1 shadow_uav_binds=4 shadow_storage_rw_transitions=1 "
           "bda_writes=unobservable verify=1 verify_ok=128 verify_twin_bytes=4000 verify_mismatch=1 verify_skipped=2"),
        ln("MIRROR_DROPS", "why=destroy total=5 pairs=2 more=0 vkCmdCopyBuffer:shared_host_dst=4 vkAcquireNextImageKHR:missing_on_B=1"),
        ln("MIRROR_GPU_WRITE_DETECTOR", "Shader writes through buffer device addresses (vkd3d-proton root descriptors and raw-VA views) are invisible to the "
           "layer; shadow_gpu_writes=0 does not prove the GPU never wrote upload-class memory."),
        ln("MIRROR_ASSERT", "shadow_gpu_write alloc=3 type=1 size=65536 name=ring cmd=vkCmdCopyBuffer rung=shadow reclassified=0", lvl="ERROR"),
        ln("MIRROR_UPLOAD_GPU_WRITE", "alloc=6 type=1 size=4096 name=- cmd=vkCmdBlitImage rung=dmabuf reclassified=0", lvl="WARN"),
        ln("MIRROR_SHADOW_STORAGE_BIND", "alloc=8 type=1 size=1048576 name=heap desc=storage_buffer rw=unknown", lvl="WARN"),
        ln("MIRROR_SHADOW_UAV_BIND", "alloc=8 type=1 size=1048576 name=heap desc=storage_buffer binding=2 rw=unknown cmd=vkUpdateDescriptorSets rung=shadow "
           "reclassified=0 (a shader may write upload-class memory)", lvl="WARN"),
        ln("MIRROR_REFLECT", "mutable_binding layout=4 binding=0 rw=1"),
        ln("MIRROR_SHADOW_GPU_WRITE_TOTAL", "total=5 xfer=4 image=1 xfb=0 storage_binds_ro=7 storage_binds_rw=2 storage_binds_unknown=1 uav_binds=4 "
           "rw_transitions=1 cmds=vkCmdCopyBuffer:4,vkCmdBlitImage:1"),
        ln("MIRROR_REFLECT", "modules=12 inline_stages=0 words=9000 us_total=25 us_max=4 failed=0"),
        ln("MIRROR_PNEXT_STRIPPED", "stype=VK_STRUCTURE_TYPE_FOO in=vkCreateBuffer", lvl="WARN"),
        ln("VERIFY_OK", "n=64 why=periodic total_pages=64 twin_bytes=1000 mismatches=0 skipped=0 redirects=3 sample=64"),
        ln("VERIFY_OK", "n=10 why=destroy total_pages=74 twin_bytes=1000 mismatches=1 skipped=0 redirects=3 sample=64"),
        ln("VERIFY_MISMATCH", "kind=shadow alloc=4 type=1 offset=8192 a=0102030405060708 b=0102030405060709 last_copy_after_submit=7 last_submit=9 "
           "gpu_writes=0 buf=0x0", lvl="ERROR"),
        ln("MIRROR_B_DEGRADED", "reason=b_lag_timeout what=vkWaitForFences object=fence:0x55 vk=VK_TIMEOUT b_lag_ms=3000", lvl="ERROR"),
        ln("MIRROR_ASSERT", "buffer memory requirements differ between A and B", lvl="ERROR"),
        ln("MIRROR_LEAK", "type=VK_OBJECT_TYPE_BUFFER live=2", lvl="ERROR"),
        ln("MIRROR_LEAK", "total=2", lvl="ERROR"),
    ]


class MirrorTests(unittest.TestCase):
    def render(self, lines):
        recs, bad = L.parse_log(lines)
        return L.render("mirror.log", recs, bad)

    def test_section_absent_without_mirror_lines(self):
        self.assertNotIn("### Mirror", L.render("x", *L.parse_log(synth())))

    def test_mirror_section_contents(self):
        md = self.render(mirror_log())
        self.assertIn("### Mirror", md)
        self.assertIn("Topology: `SameShared` b_exec=record_only", md)
        self.assertIn("ICD for B: `/usr/lib/libvulkan_radeon.so`", md)
        self.assertIn("Dirty backend: **uffd_async**", md)
        self.assertIn("soft_dirty was requested explicitly", md)
        self.assertIn("Budget (last of 1): src=budget pct=50", md)
        self.assertIn("MIRROR_STATS: 2 lines; b_state=degraded", md)
        self.assertIn("Drops by command (last MIRROR_DROPS, why=destroy, total=5): vkCmdCopyBuffer:shared_host_dst=4, "
                      "vkAcquireNextImageKHR:missing_on_B=1", md)

    def test_presentation_drops_apart(self):
        """MIRROR_STATS drop_present_* / drops_unexpected (appended) and MIRROR_DROPS present_pairs= (appended): the presentation
        drops are by design in mirror mode, shown in the table and marked per pair, not listed as drop reasons."""
        st = ("5100 T7/game INFO MIRROR_STATS why=destroy dt_ms=1 up_ms=1 b_state=healthy b_exec=full record_only=0 a_submits=300 "
              "b_submits=300 drops_total=1510 drop_missing_on_B=910 drop_scope_suppressed=600 verify=0 live=on drop_present_image=904 "
              "drop_present_scope=600 drops_unexpected=6 bda_replay_paired=0 bda_replay_refused=0 bda_replay_oom=0")
        dr = ("5101 T7/game INFO MIRROR_DROPS why=destroy total=1510 pairs=3 more=0 vkCmdBeginRendering:missing_on_B=300 "
              "vkCmdDraw:scope_suppressed=600 vkCmdCopyBuffer:missing_on_B=610 "
              "present_pairs=vkCmdBeginRendering:missing_on_B:300,vkCmdDraw:scope_suppressed:600,vkCmdCopyBuffer:missing_on_B:604")
        md = self.render([st, dr])
        self.assertIn("drops unexpected (not presentation, not after a degrade)", md)
        self.assertIn("Drops by reason (final): missing_on_B=910, scope_suppressed=600", md)
        self.assertNotIn("present_image=904,", md)
        self.assertIn("vkCmdBeginRendering:missing_on_B=300 (presentation), vkCmdDraw:scope_suppressed=600 (presentation), "
                      "vkCmdCopyBuffer:missing_on_B=610 (604 presentation)", md)

    def test_drops_after_degrade_appended(self):
        """MIRROR_STATS drops_after_degrade (appended, kit-f): shown as its own row; drops_unexpected stays 0 after a degrade."""
        st = ("5100 T7/game INFO MIRROR_STATS why=destroy dt_ms=1 up_ms=1 b_state=degraded b_exec=full record_only=0 a_submits=30 "
              "b_submits=10 drops_total=16 drop_b_not_active=16 degrade_events=1 verify=0 live=on drop_present_image=0 "
              "drop_present_scope=0 drops_unexpected=0 bda_replay_paired=0 bda_replay_refused=0 bda_replay_oom=0 upload_dmabuf_allocs=0 "
              "upload_dmabuf_mib=0.0 upload_hostptr_allocs=0 upload_hostptr_mib=0.0 upload_hostptr_relaxed=0 upload_shadow_allocs=0 "
              "upload_shadow_mib=0.0 drops_after_degrade=16")
        md = self.render([st])
        self.assertIn("drops: B not active after its degrade (expected)", md)
        self.assertRegex(md, r"drops unexpected \(not presentation, not after a degrade\)\s*\|\s*0\b")
        self.assertRegex(md, r"drops: B not active after its degrade \(expected\)\s*\|\s*16\b")

    def test_sparse_decision_and_counters(self):
        """Ruling 61: the MIRROR_SPARSE decision line and the sparse_* counters at the end of MIRROR_STATS."""
        sp = "5000 T7/game INFO MIRROR_SPARSE knob=mirror shown=0 reason=mismatch same_physical=0 detail=feature:sparseResidency2Samples"
        st = ("5100 T7/game INFO MIRROR_STATS why=destroy dt_ms=1 up_ms=1 b_state=healthy b_exec=full record_only=0 a_submits=30 "
              "b_submits=30 drops_total=0 verify=0 live=on sparse=shown sparse_bind_calls=5 sparse_binds=8 sparse_binds_a=8 sparse_binds_b=8 "
              "sparse_unbinds_b=2 sparse_skipped_record_only=0 sparse_skipped_b_out_of_use=0 sparse_refused_shared_memory=0 "
              "sparse_refused_queue_family=0 sparse_missing_on_b=0 sparse_b_failures=0 sparse_a_failures=0 sparse_images=2 sparse_buffers=2 "
              "sparse_reqs_differ=0 sparse_excluded_transfer=2")
        md = self.render([sp, st])
        self.assertIn("- Sparse: shown=0 reason=mismatch knob=mirror same_physical=0 detail=feature:sparseResidency2Samples (hidden: a "
                      "Direct3D 12 game", md)
        self.assertRegex(md, r"sparse: binds on A\s*\|\s*8\b")
        self.assertRegex(md, r"sparse: binds on B\s*\|\s*8\b")
        self.assertRegex(md, r"sparse: B failures \(expect 0\)\s*\|\s*0\b")

    def test_vsync_line_and_stats_field(self):
        """Ruling 55: MIRROR_VSYNC (one per swapchain creation) in the swapchain list beside the recon's present_mode; MIRROR_STATS
        vsync_present_rewrites (appended) in the table."""
        vs = ("5000 T7/game INFO MIRROR_VSYNC sc=0xaaaa01 res=0 knob=off requested=fifo used=immediate why=forced "
              "supported=immediate,mailbox,fifo,fifo_relaxed list=none")
        st = ("5100 T7/game INFO MIRROR_STATS why=destroy dt_ms=1 up_ms=1 b_state=healthy b_exec=full record_only=0 a_submits=30 "
              "b_submits=30 drops_total=0 verify=0 live=on drops_unexpected=0 drops_after_degrade=0 vsync=off vsync_present_rewrites=3")
        md = self.render([vs, st])
        self.assertIn("- MIRROR_VSYNC 0xaaaa01: knob=off requested=fifo used=immediate why=forced "
                      "supported=immediate,mailbox,fifo,fifo_relaxed", md)
        self.assertNotIn("No swapchain created.", md)
        self.assertRegex(md, r"vsync: per-present mode switches overridden \(WDB_VSYNC\)\s*\|\s*3\b")

    def test_mirror_mem_and_live_appended_fields(self):
        """MIRROR_MEM: the pre-mortem class fields, then host_rung_used (w3-kitrun-fixes); MIRROR_STATS ends with live= (WDB_LIVE)."""
        mem = ("5100 T7/game INFO MIRROR_MEM why=destroy backend=uffd_async dt_ms=10 passes=4 shadow_allocs=0 shared_allocs=631 rung_fallbacks=0 "
               "rebar_shared=1 rebar_shadowed=2 rebar_fallbacks=3 rebar_other=0 host_shared=4 host_shadowed=5 host_fallbacks=0 host_other=1 "
               "shadows_created=7 shadow_created_mib=12 shadow_mib_hwm=9 init_zero_b_us=40 init_zero_b_us_max=52 dmabuf_allocs=631 "
               "hostptr_allocs=0 host_rung_used=dmabuf")
        st = ("5200 T7/game INFO MIRROR_STATS why=destroy dt_ms=1000 up_ms=2000 b_state=degraded b_exec=full record_only=0 a_submits=600 "
              "b_submits=500 degrade_events=1 b_failures=0 live=off")
        md = self.render([mem, st])
        self.assertIn("MIRROR_MEM (last, why=destroy): host_rung_used=dmabuf dmabuf_allocs=631 hostptr_allocs=0 shared=631 shadow=0 "
                      "rung_fallbacks=0; rebar shared/shadowed/fallbacks/other 1/2/3/0; host 4/5/0/1; shadows created 7 (12 MiB, high water 9 MiB)", md)
        self.assertIn("MIRROR_STATS: 1 lines; b_state=degraded b_exec=full live=off", md)

    def test_stats_final_and_max(self):
        md = self.render(mirror_log())
        self.assertIn("| A submits | 250 | 250 |", md)
        self.assertIn("| dirty pages / submit | 2 | 3.5 |", md)  # final 2.0, max 3.5
        # MIRROR_STATS dirty_bytes_* carry the bytes the twin-diff write-back sent (WP11a), not the dirty pages' bytes
        self.assertIn("| diff bytes / submit | 8192 | 14336 |", md)
        self.assertIn("| diff bytes total | 2867200 | 2867200 |", md)
        self.assertNotIn("dirty bytes", md)
        self.assertIn("| B lag max (us) | 3000000 | 3000000 |", md)
        self.assertIn("| shadow GPU writes | 5 | 5 |", md)
        self.assertIn("| storage binds read-only | 7 | 7 |", md)
        self.assertIn("| storage binds unknown | 1 | 1 |", md)
        self.assertIn("| possible GPU writes (UAV binds) | 4 | 4 |", md)
        self.assertIn("| storage rw transitions at bind | 1 | 1 |", md)
        self.assertIn("| arena high-water (bytes) | 8192 | 8192 |", md)
        self.assertIn("shared_host_dst=4", md)
        self.assertIn("missing_on_B=1", md)

    def test_events(self):
        md = self.render(mirror_log())
        self.assertIn("**B degraded**: reason=b_lag_timeout what=vkWaitForFences object=fence:0x55", md)
        self.assertIn("2 VERIFY_OK lines (n=74)", md)
        self.assertIn("**1 VERIFY_MISMATCH**", md)
        self.assertIn("shadow alloc=4 offset=8192 a=0102030405060708 b=0102030405060709", md)
        self.assertIn("GPU-write detector: definite writes total=5 (xfer=4 image=1 xfb=0) cmds=vkCmdCopyBuffer:4,vkCmdBlitImage:1", md)
        self.assertIn("storage descriptors ro=7 rw=2 unknown=1, possible writes (UAV) 4, rw transitions at bind 1", md)
        self.assertIn("**shadowed** alloc=3 size=65536 name=ring cmd=vkCmdCopyBuffer rung=shadow reclassified=0", md)
        self.assertIn("upload alloc=6 size=4096 name=- cmd=vkCmdBlitImage rung=dmabuf reclassified=0", md)
        self.assertIn("UAV bind: alloc=8 size=1048576 name=heap desc=storage_buffer binding=2 rw=unknown", md)
        self.assertIn("mutable heap binding layout=4 binding=0 rw=1", md)
        self.assertIn("reflection: modules=12 inline_stages=0 us_total=25 us_max=4 failed=0", md)
        self.assertIn("writes through buffer device addresses are not observable", md)
        self.assertIn("VK_STRUCTURE_TYPE_FOO in vkCreateBuffer", md)
        self.assertIn("**MIRROR_ASSERT** (2)", md)  # shadow_gpu_write + requirements
        self.assertIn("**MIRROR_LEAK**: type=VK_OBJECT_TYPE_BUFFER live=2; total=2", md)

    def test_no_leak_line_when_clean(self):
        lines = [x for x in mirror_log() if "MIRROR_LEAK" not in x]
        md = self.render(lines)
        self.assertIn("No MIRROR_LEAK.", md)
        self.assertNotIn("**MIRROR_LEAK**", md)


DEP_KEYS = ("frame dt_us work submits submits_off cbs cb_render cb_mixed cb_xfer cb_empty cb_unknown cb_both both_query both_ts "
            "both_event both_readback cb_incomplete cb_resubmit w_render w_repl e_read_img e_read_buf e_rmw_img e_rmw_buf e_uav_img "
            "e_uav_buf e_over_img e_over_buf e_unk_img e_unk_buf e_units e_wq e_rq p_wq e_late_early tail_pm old_odd old_even "
            "old_odd_img old_even_img win_prev mem_repl draws dispatches uav_cmds bda_cmds bindless_binds push_reads push_tmpl "
            "open_reads queries timestamps query_copies readback_bytes readback_cmds fif fif_block mirror_rec_us dep_rec_us rec_cmds "
            "submit_us submit_b_us present_us dep_us dropped_ev unresolved").split()
DEP_DEFAULTS = dict(dt_us=16000, work=100, cbs=4, cb_render=3, cb_xfer=1, draws=90, dispatches=10, e_wq="0,0,0,0", e_rq="0,0,0,0,0",
                    p_wq="0,0,0,0", tail_pm="-", fif="-", fif_block="-", dep_rec_us=50, dep_us=100, mirror_rec_us=3000)
DEP_INIT = ("AFR_DEP_INIT dev=D0 state=on reason=none mode=mirror b_exec=record_only level=1 buffers=1 top=24 period_s=60 "
            "pos=cmd_ordinal fif=app_waits buf_bytes=lower_bound blind=descriptor_reads,bda_reads,bda_writes,buffer_uav_writes,unbarriered_uav")


def dep_log(frames, init=True, extra=(), **per_frame):
    """`frames` AFR_DEP lines (keys in the layer's order, defaults DEP_DEFAULTS); a per-frame value may be a function of the frame."""
    out = []
    t = [5000]

    def ln(text):
        t[0] += 1000
        out.append("%d T7/game INFO %s" % (t[0], text))

    if init:
        ln(DEP_INIT)
    for f in range(frames):
        kv = []
        for k in DEP_KEYS:
            v = per_frame.get(k, DEP_DEFAULTS.get(k, 0))
            v = v(f) if callable(v) else v
            kv.append("%s=%s" % (k, f if k == "frame" else v))
        ln("AFR_DEP dev=D0 " + " ".join(kv))
    for e in extra:
        ln(e)
    return out


class DepTests(unittest.TestCase):
    MB = 1000 * 1000

    def md(self, lines, link=10.0):
        recs, bad = L.parse_log(lines)
        return L.render("dep.log", recs, bad, link_gbytes_s=link)

    def test_section_absent_without_dep_lines(self):
        self.assertNotIn("AFR dependency recon", self.md(synth()))
        self.assertNotIn("AFR dependency recon", self.md(mirror_log()))

    def test_section_with_only_totals_from_a_capped_log(self):
        lines = dep_log(0, extra=(
            "AFR_DEP_TOTAL dev=D0 why=destroy frames=400 empty_frames=0 obs_p50=0 obs_p95=0 obs_img_p95=0 pos_img_p95=0 dt_p50_us=16000 "
            "dt_p95_us=17000 fif_p50=2 fif_max=3 fif_block_n=0 fif_block_p50=- fif_block_max=- layer_us_p50=900 dep_cost_us_p50=150 "
            "cb_render=1200 cb_mixed=0 cb_both=12 top_rows=0",))
        md = self.md(lines)
        self.assertIn("### AFR dependency recon", md)
        self.assertIn("figures from the last AFR_DEP_TOTAL (why=destroy, 400 frames)", md)
        self.assertIn("| frame time (us) | 16000 | 17000 | - |", md)
        self.assertIn("**Verdict: pure AFR**", md)
        self.assertIn("frames in flight undetermined (not GPU-bound)", md)

    def test_init_off(self):
        md = self.md(["1 T1/main INFO AFR_DEP_INIT dev=D0 state=off reason=mode mode=recon"])
        self.assertIn("D0: recon off (reason=mode mode=recon)", md)
        self.assertNotIn("Verdict", md)

    def test_frame_end_detection(self):
        lines = dep_log(10, extra=(
            "AFR_DEP_FEND dev=D0 why=change state=found sem=0xabc shape=pre value_minus_frame=1 run=8 sig_tid=7 waiter_tid=9 waits=8 "
            "waits_seq=8 waiters=1 candidates=2",
            "AFR_DEP_FEND dev=D1 why=destroy state=none candidates=0"))
        md = self.md(lines)
        self.assertIn("Frame end (D0): timeline 0xabc, shape=pre, value - frame = 1, run 8 frames, signalled by thread 7, waited for by "
                      "thread 9 (8 successive of 8 waits, 1 waiting threads), 2 candidate(s).", md)
        self.assertIn("Frame end (D1): no frame-end semaphore found (0 candidate(s)).", md)
        # A log with nothing but the frame-end line still gets the section.
        self.assertIn("### AFR dependency recon", self.md(["1 T1/main INFO AFR_DEP_FEND dev=D0 why=destroy state=none candidates=0"]))

    def test_percentiles_and_empty_frames(self):
        lines = dep_log(10, work=lambda f: 0 if f in (3, 7) else 100, e_read_img=lambda f: 1000 * f, dt_us=lambda f: 16000 + f)
        md = self.md(lines)
        self.assertIn("8 with work, 2 empty", md)
        # Frames with work: 0,1,2,4,5,6,8,9 -> e_read_img 0..9000 without 3000/7000; nearest-rank p50 = index round(3.5) = 4 -> 5000.
        self.assertIn("| observed dependency, images (bytes) | 5000 | 9000 | 9000 |", md)
        self.assertIn("| observed dependency, buffers (bytes, a lower bound) | 0 | 0 | 0 |", md)
        self.assertIn("| frames in flight (upper bound, from the application's waits) | - | - | - |", md)  # '-' is missing, not 0
        self.assertIn("| recon cost: recording + tracker (us) | 150 | 150 | 150 |", md)
        self.assertIn("Positions are command ordinals in the frame, not GPU time", md)
        self.assertIn("**Visibility.**", md)
        self.assertIn("**Verdict: insufficient data**", md)

    def verdict(self, md):
        line = [l for l in md.splitlines() if l.startswith("**Verdict:")]
        self.assertEqual(len(line), 1, md)
        return line[0][len("**Verdict: "):-2]

    def test_verdict_pure(self):
        md = self.md(dep_log(400))
        self.assertEqual(self.verdict(md), "pure AFR")
        self.assertIn("S_best = 2.00, S_worst = 2.00", md)

    def test_verdict_transfers(self):
        # 2 MB written in q0, read in q3: lag = (1/4 - 3/4) t < 0, x = 2e6 / 1e4 = 200 us: P = t / 2.
        md = self.md(dep_log(400, e_read_img=2 * self.MB, e_wq="%d,0,0,0" % (2 * self.MB), e_rq="0,0,0,%d,0" % (2 * self.MB)))
        self.assertEqual(self.verdict(md), "AFR with transfers")
        self.assertIn("S_best = 2.00, S_worst = 2.00", md)
        self.assertIn("x_obs = 200.0 us", md)

    def test_verdict_pending_audit(self):
        # As above plus 50 MB possible written in q3: lag_pos = t, x_pos = 5.2e7 / 1e4 = 5200: P = 21200, S_worst = 0.75.
        md = self.md(dep_log(400, e_read_img=2 * self.MB, e_wq="%d,0,0,0" % (2 * self.MB), e_rq="0,0,0,%d,0" % (2 * self.MB),
                             e_unk_img=50 * self.MB, p_wq="0,0,0,%d" % (50 * self.MB)))
        self.assertEqual(self.verdict(md), "AFR with transfers, pending the audit (D8): the possible-dependency bytes decide")
        self.assertIn("S_best = 2.00, S_worst = 0.75", md)

    def test_verdict_tail(self):
        # 20 MB written in q3, read in q0: P = t + 2000 = 18000, S = 0.89; tail 200 pm: S_tail = 1 / (0.4 + 0.2) = 1.67.
        md = self.md(dep_log(400, e_read_img=20 * self.MB, e_wq="0,0,0,%d" % (20 * self.MB), e_rq="%d,0,0,0,0" % (20 * self.MB),
                             tail_pm=200))
        self.assertEqual(self.verdict(md), "fixed temporal tail")
        self.assertIn("S_best = 0.89, S_worst = 0.89 (good >= 1.6); S_tail = 1.67 (good >= 1.4)", md)

    def test_verdict_no_go(self):
        # As the tail case with tail 900 pm: S_tail = 1 / (0.05 + 0.9) = 1.05.
        md = self.md(dep_log(400, e_read_img=20 * self.MB, e_wq="0,0,0,%d" % (20 * self.MB), e_rq="%d,0,0,0,0" % (20 * self.MB),
                             tail_pm=900))
        self.assertEqual(self.verdict(md), "no-go on this data")
        self.assertIn("S_tail = 1.05", md)

    def test_verdict_frames_in_flight(self):
        md = self.md(dep_log(400, fif=1, fif_block=1))
        self.assertEqual(self.verdict(md), "no-go: the application keeps fewer than 2 frames in flight")
        # Below 100 blocking samples the depth is undetermined and the verdict continues (critique item 6).
        md = self.md(dep_log(400, fif=1, fif_block=lambda f: 1 if f < 50 else "-"))
        self.assertEqual(self.verdict(md), "pure AFR")
        self.assertIn("frames in flight undetermined (not GPU-bound)", md)
        # fif alone (non-blocking completions) never makes a no-go.
        self.assertEqual(self.verdict(self.md(dep_log(400, fif=1))), "pure AFR")

    def test_verdict_insufficient(self):
        self.assertEqual(self.verdict(self.md(dep_log(299))), "insufficient data")

    def test_link_changes_a_borderline_verdict(self):
        # 80 MB written in q1, read in q1: lag = t / 4 = 4000. At 10 GB/s x = 8000: P = 12000, S = 1.33 -> no-go;
        # at 25 GB/s x = 3200: P = 8000, S = 2.00 -> transfers.
        kw = dict(e_read_img=80 * self.MB, e_wq="0,%d,0,0" % (80 * self.MB), e_rq="0,%d,0,0,0" % (80 * self.MB))
        self.assertEqual(self.verdict(self.md(dep_log(400, **kw))), "no-go on this data")
        md = self.md(dep_log(400, **kw), link=25.0)
        self.assertEqual(self.verdict(md), "AFR with transfers")
        self.assertIn("link = 25.0 GB/s (--link-gbytes-s)", md)

    def test_buffers_are_not_in_the_verdict(self):
        md = self.md(dep_log(400, e_read_buf=50 * self.MB, e_wq="0,0,0,%d" % (50 * self.MB), e_rq="%d,0,0,0,0" % (50 * self.MB)))
        self.assertIn("caveat: buffer dependencies observed (p95 50000000 bytes, a lower bound) are not in the verdict", md)

    def test_cost_and_cb_both_caveats(self):
        md = self.md(dep_log(400, dep_rec_us=400, dep_us=300, cb_both=1))
        self.assertIn("recon cost p50 = 700 us = 4.38 % of the frame time (budget 3.0 %: **over**)", md)
        self.assertIn("Share of render command buffers Stage 2a would run on both devices: 33.3 % (400 of 1200)", md)
        self.assertIn("caveat: 33.3 % of render command buffers run on both devices", md)
        md = self.md(dep_log(400))
        self.assertIn("(budget 3.0 %: within)", md)
        self.assertNotIn("caveat: ", md)

    def test_top_table_and_truncation(self):
        tops = (
            "AFR_DEP_TOTAL dev=D0 why=periodic frames=200 top_rows=1",
            "AFR_DEP_TOP dev=D0 why=periodic rank=1 kind=img id=3 name=\"old\" fmt=R8G8B8A8_UNORM extent=64x64x1 mips=1 layers=1 "
            "samples=1 usage=0x17 bytes=16384 live=1 class=transient frames_w=1 e_read=0 e_rmw=0 e_uav=0 e_over=1 e_unk=0 old_odd=0 "
            "old_even=0 edge_bytes=0 wq=0,0,0,0 rq=0,0,0,0,0 first_w=1 last_w=1",
            "AFR_DEP_TOTAL dev=D0 why=destroy frames=400 top_rows=3",
            "AFR_DEP_TOP dev=D0 why=destroy rank=1 kind=img id=812 name=\"TAA History\" fmt=R16G16B16A16_SFLOAT extent=2560x1440x1 "
            "mips=1 layers=1 samples=1 usage=0x8f bytes=29491200 live=1 class=persistent frames_w=399 e_read=398 e_rmw=0 e_uav=0 "
            "e_over=0 e_unk=0 old_odd=0 old_even=0 edge_bytes=11737497600 wq=0,0,0,398 rq=398,0,0,0,0 first_w=1 last_w=399",
            "AFR_DEP_TOP dev=D0 why=destroy rank=2 kind=buf id=4 name=- fmt=- extent=- mips=0 layers=0 samples=0 usage=0x0 "
            "bytes=1048576 live=0 class=unknown frames_w=300 e_read=0 e_rmw=0 e_uav=0 e_over=0 e_unk=300 old_odd=0 old_even=0 "
            "edge_bytes=1228800 wq=0,0,0,0 rq=0,0,0,0,0 first_w=5 last_w=305",
        )
        md = self.md(dep_log(400, extra=tops))
        self.assertIn("AFR_DEP_TOP why=destroy, 2 rows", md)
        self.assertIn("| 1 | img | TAA History | R16G16B16A16_SFLOAT | 2560x1440x1 | 29491200 | persistent | 399 | 398 |", md)
        self.assertIn("| 2 | buf | - | - | - | 1048576 | unknown | 300 |", md)
        self.assertNotIn("| old |", md)
        self.assertIn("**The table is truncated**: 2 of 3 rows reached the log.", md)

    def test_visibility_paragraph_always(self):
        md = self.md(dep_log(5, uav_cmds=25, bda_cmds=50))
        self.assertIn("In this run 25.0 % of draws and dispatches could write through descriptors and 50.0 % could access "
                      "device addresses", md)

    def test_cli_link_option(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "layer-mirror-1.log"), "w") as f:
                f.write("\n".join(dep_log(400, e_read_img=80 * self.MB, e_wq="0,%d,0,0" % (80 * self.MB),
                                          e_rq="0,%d,0,0,0" % (80 * self.MB))) + "\n")
            out = os.path.join(d, "out.md")
            self.assertEqual(L.main([d, "-o", out, "--link-gbytes-s", "25"]), 0)
            with open(out) as f:
                text = f.read()
            self.assertIn("**Verdict: AFR with transfers**", text)
            self.assertNotIn("No Vulkan activity logged", text)


class CliTests(unittest.TestCase):
    def test_directory_input_and_output_file(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "layer-Darktide.exe-42.log"), "w") as f:
                f.write("\n".join(synth()) + "\n")
            with open(os.path.join(d, "layer-launcher-7.log"), "w") as f:
                f.write("5 T1/a INFO RECON enabled=1\n")
            out = os.path.join(d, "out.md")
            self.assertEqual(L.main([d, "-o", out]), 0)
            with open(out) as f:
                text = f.read()
            self.assertIn("# WDB recon summary", text)
            self.assertIn("Threads and roles", text)
            self.assertIn("No Vulkan activity logged", text)

    def test_no_logs(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(L.main([d]), 1)


class AfrSectionTests(unittest.TestCase):
    """The '### AFR' section on the layer's own final lines (fixtures/afr_lines_lavapipe.log: the why=destroy AFR_STATS / AFR_PACE /
    AFR_LAT / AFR_GATE / AFR_RESULTS lines and AFR_INIT of a real afr bench run, owner ab at depth 2 on lavapipe, bench 18.4)."""

    def md(self):
        p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "afr_lines_lavapipe.log")
        with open(p) as f:
            recs, bad = L.parse_log(f)
        self.assertEqual(bad, 0)
        return L.render("afr.log", recs, bad)

    def test_section_from_real_lines(self):
        md = self.md()
        self.assertIn("### AFR", md)
        self.assertIn("AFR_STATS (last, why=destroy): state=on frames=60 (a 30, b 30)", md)
        self.assertIn("Pacer (last AFR_PACE per device;", md)
        self.assertIn("| D0 | auto |", md)
        self.assertIn("Frame age (last AFR_LAT per device;", md)
        self.assertIn("| D0 | 60 | 29 / 30 |", md)
        self.assertIn("- AFR_GATE D0: mode=off", md)
        self.assertIn("- AFR_RESULTS", md)

    def test_pacer_hr_fields_at_destroy(self):
        """The why=destroy AFR_PACE line reads I_us=0 after the swapchain's reset; hr_* (2026-11-18) carry the learnt estimator."""
        line = ("770000000000 T1/wdb_smoke INFO AFR_PACE why=destroy dev=D0 mode=auto I_us=0 svc_a_us=0 svc_b_us=0 samples_a=0 samples_b=0 "
                "c_app_us=0 gpu_bound=0 releases=300 held=219 late=0 hold_us_p50=1000 hold_us_p99=6250 ft_us_p50=6250 ft_us_p95=8000 "
                "ft_us_p99=8250 alt_pm=79 hr_I_us=6222 hr_svc_a_us=12445 hr_svc_b_us=11526 hr_samples_a=148 hr_samples_b=150 hr_c_app_us=6087\n")
        md = self.md_of([line])
        self.assertIn("| D0 | auto | 0 | 0 / 0 | 0 / 0 | 6222 | 12445 / 11526 | 148 / 150 | 6087 | 300 |", md)

    def test_afr_stats_live_field(self):
        """AFR_STATS ends with live= (w4-toggle-layer), after the pre-mortem handover fields."""
        line = ("770000000000 T1/wdb_smoke INFO AFR_STATS why=destroy state=off off=live_off pattern=ab exec=owner frames=600 frames_a=476 "
                "frames_b=124 handovers=124 handover_fail=0 depth=2 presents_deferred_b=124 presents_deferred_a=0 presents_stale=0 late_results=0 "
                "stage2a_held_us_p50=0 stage2a_held_us_p99=0 stage2a_held_us_max=0 live=off\n")
        self.assertIn("late_results=0 live=off", self.md_of([line]))

    def test_bufw_line_ruling_60(self):
        """Ruling 60: AFR_BUFW after AFR_STATS (the owner / both split and the buffer-write share), AFR_BOTH_REASON listed."""
        md = self.md_of([
            "1000 T1/wdb_smoke INFO AFR_BOTH_REASON dev=D0 reason=buf_storage cmd=vkCmdDispatch object=0x10 name=-",
            "1001 T1/wdb_smoke INFO AFR_BUFW why=destroy bufwrite=both frames=30 cbs_submitted=60 cbs_render=60 cbs_owner_only=30 cbs_both=30 "
            "bufw_both=30 bufw_only=30 bufw_storage=30 bufw_unreflected=0 bufw_bda=0 bufw_xfer=0 owner_only_pct=50.0 render_per_frame=2.0 "
            "owner_only_per_frame=1.0"])
        self.assertIn("- AFR_BUFW (last, why=destroy, WDB_AFR_BUFWRITE=both): render command buffers 60 (2.0 per frame), on the owner only 30 "
                      "(50.0%, 1.0 per frame), on both devices 30; for a GPU buffer write 30, for that alone 30 (storage 30, unreflected 0, "
                      "bda 0, xfer 0)", md)
        self.assertIn("- AFR_BOTH_REASON (why render command buffers run on both devices, first command): buf_storage (vkCmdDispatch)", md)

    def test_pacer_without_hr_fields(self):
        self.assertIn("| D0 | auto |", self.md())
        self.assertIn("hr I_us", self.md())

    def test_p6_sync_and_audit_lines(self):
        # the P6 AFR_DEP_INIT (tracking= form, second cut's depsync= currency= then the audit's audit=), AFR_DEP_SYNC_TOTAL with the
        # second cut's appended counters, and AFR_AUDIT_STATS
        md = self.md_of([
            "1000 T1/wdb_smoke INFO AFR_DEP_INIT dev=D0 tracking=1 transfers=1 wait=cpu sync=present reason=ok depsync=auto "
            "currency=written audit=4",
            "1001 T1/wdb_smoke INFO AFR_DEP_SYNC_TOTAL dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=110592000 bytes_per_sync=3686400 "
            "us_avg=472 us_max=2800 fails=0 skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 skip_cap=0 skip_current=0 "
            "syncs_none=0 diverged=0 candidates=3 promotions=1 promo_refused=0 learning=1 dropped=0",
            "1002 T1/wdb_smoke INFO AFR_AUDIT_STATS why=destroy every=4 audits=7 ok=7 mismatch=0 tolerated=0 incomplete=0 skipped_busy=0 "
            "claim_broken=0 images_compared=7 readback_bytes=1 audit_us_avg=1002"])
        self.assertIn("- P6 D0: tracking=1 transfers=1 reason=ok depsync=auto currency=written audit=4", md)
        self.assertIn("- AFR_DEP_SYNC_TOTAL D0: tracked=1 syncs=30 bytes=110592000 us avg/max=472 / 2800 fails=0; skip current=0 none=0 "
                      "diverged=0; auto candidates=3 promotions=1 refused=0 learning=1 dropped=0", md)
        self.assertIn("- AFR_AUDIT_STATS: every=4 audits=7 ok=7 mismatch=0", md)
        self.assertNotIn("recon off (reason=ok", md)      # the P6 line of the same name is not the recon's

    def test_p6_rule_measure_presented_fields(self):
        # rulings 41, 43, 44: AFR_DEP_INIT rule= rule_knob= measure= presented= and the fields appended to AFR_DEP_SYNC_TOTAL;
        # ruling 42's bda_replay_x probe line
        md = self.md_of([
            "999 T1/wdb_smoke INFO MIRROR_TOPOLOGY topology=TwoCard b_exec=record_only",
            "999 T1/wdb_smoke INFO MIRROR_ICD_DIAG probe name=bda_replay_x result=no vk=VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS "
            "a_addr=0xe000000000 b_addr=0x0 b_plain_addr=0x0 a_driver=4:NVIDIA b_driver=3:radv note=\"refused\"",
            "1000 T1/wdb_smoke INFO AFR_DEP_INIT dev=D0 tracking=1 transfers=0 wait=cpu sync=present reason=mirror depsync=auto "
            "currency=written audit=0 rule=conservative rule_knob=auto measure=1 presented=skip",
            "1001 T1/wdb_smoke INFO AFR_DEP_SYNC_TOTAL dev=D0 tracked=0 refused=0 syncs=0 images=0 bytes=0 bytes_per_sync=0 "
            "us_avg=0 us_max=0 fails=0 skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 skip_cap=0 skip_current=0 "
            "syncs_none=0 diverged=0 candidates=4 promotions=0 promo_refused=0 learning=0 dropped=1 rule=conservative blind=1 "
            "blind_frame=2 sel_reads=0 sel_conservative=3 measure=1 would_owner_changes=29 would_syncs=28 would_images=84 "
            "would_bytes=1000 presented_skipped=3 presented_saved_syncs=28 presented_bytes_saved=2048 presented_mb_saved=0.0"])
        self.assertIn("rule=conservative (knob auto) measure=1 presented=skip", md)
        self.assertIn("  - rule=conservative blind=1 (frame 2); selected on a seen read 0, by the conservative rule 3; presented images "
                      "skipped 3 (28 syncs, 0.0 MB saved)", md)
        self.assertIn("  - measure only: would sync at 28 of 29 owner changes, 84 images, 1000 bytes", md)
        self.assertNotIn("proof (rule=exact)", md)  # a layer before ruling 56: no proof fields, no line
        self.assertIn("- Cross-driver replay probe (bda_replay_x): result=no vk=VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS", md)

    def test_p6_proof_fields(self):
        # ruling 56: proof_left / proof_promoted appended to AFR_DEP_SYNC_TOTAL
        md = self.md_of([
            "1001 T1/wdb_smoke INFO AFR_DEP_SYNC_TOTAL dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=0 bytes_per_sync=0 "
            "us_avg=0 us_max=0 fails=0 skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 skip_cap=0 skip_current=0 "
            "syncs_none=0 diverged=0 candidates=4 promotions=1 promo_refused=0 learning=2 dropped=1 rule=exact blind=0 "
            "blind_frame=-1 sel_reads=1 sel_conservative=0 measure=0 would_owner_changes=0 would_syncs=0 would_images=0 "
            "would_bytes=0 presented_skipped=0 presented_saved_syncs=0 presented_bytes_saved=0 presented_mb_saved=0.0 "
            "dir_ab_syncs=15 dir_ab_images=15 dir_ab_us_out_avg=1 dir_ab_us_host_avg=0 dir_ab_us_in_avg=1 dir_ba_syncs=15 "
            "dir_ba_images=15 dir_ba_us_out_avg=1 dir_ba_us_host_avg=0 dir_ba_us_in_avg=1 proof_left=1 proof_promoted=1"])
        self.assertIn("  - rule=exact blind=0", md)
        self.assertIn("  - proof (rule=exact): images left out 1, promoted after the proof broke 1", md)

    def test_p6_overlap_fields(self):
        # ruling 57: AFR_DEP_INIT wait_knob= wait_why= and the overlapped copy's fields appended to AFR_DEP_SYNC_TOTAL
        md = self.md_of([
            "1000 T1/wdb_smoke INFO AFR_DEP_INIT dev=D0 tracking=1 transfers=1 wait=gpu sync=present reason=ok depsync=auto "
            "currency=written audit=0 rule=exact rule_knob=auto measure=0 presented=skip wait_knob=gpu wait_why=none",
            "1001 T1/wdb_smoke INFO AFR_DEP_SYNC_TOTAL dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=0 bytes_per_sync=0 "
            "us_avg=0 us_max=0 fails=0 skip_same_owner=0 skip_no_images=0 skip_layout=0 overflow=0 skip_cap=0 skip_current=0 "
            "syncs_none=0 diverged=0 candidates=4 promotions=1 promo_refused=0 learning=2 dropped=1 rule=exact blind=0 "
            "blind_frame=-1 sel_reads=1 sel_conservative=0 measure=0 would_owner_changes=0 would_syncs=0 would_images=0 "
            "would_bytes=0 presented_skipped=0 presented_saved_syncs=0 presented_bytes_saved=0 presented_mb_saved=0.0 "
            "dir_ab_syncs=15 dir_ab_images=15 dir_ab_us_out_avg=1 dir_ab_us_host_avg=0 dir_ab_us_in_avg=1 dir_ba_syncs=15 "
            "dir_ba_images=15 dir_ba_us_out_avg=1 dir_ba_us_host_avg=0 dir_ba_us_in_avg=1 proof_left=0 proof_promoted=0 "
            "wait=gpu wait_knob=gpu wait_why=none overlapped=30 ov_jobs=30 present_us_avg=53 backpressure=11 backpressure_us=2269 "
            "second_queue_waits=0 second_queue_wait_us=0 ahead_n=26 ahead_us_avg=665 ahead_us_max=2478 unsignalled=0 "
            "fallback_syncs=0 drains=1 drain_us=2900"])
        # ruling 67 (72322b6) reworded both lines (auto may choose gpu; at= appended); the test follows the tool's text
        self.assertIn("  - copy wait=gpu (knob gpu, why: none) at=- (knob -)", md)
        self.assertIn("  - wait=gpu (asked gpu or auto, why not: none): overlapped 30 of 30 syncs, present part avg 53 us, back-pressure 11 "
                      "(2269 us), second-queue waits 0 (0 us), submits ahead of the copy 26 (avg 665 us, max 2478 us), unsignalled 0, "
                      "cpu fallbacks 0, drains 1 (2900 us)", md)

    def test_p6_overlap_fields_absent_under_cpu(self):
        # the default (cpu): the AFR_DEP_INIT line has no wait_knob, and the totals' wait_knob=cpu shows no overlap line
        md = self.md_of([
            "1000 T1/wdb_smoke INFO AFR_DEP_INIT dev=D0 tracking=1 transfers=1 wait=cpu sync=present reason=ok depsync=auto "
            "currency=written audit=0 rule=exact rule_knob=auto measure=0 presented=skip",
            "1001 T1/wdb_smoke INFO AFR_DEP_SYNC_TOTAL dev=D0 tracked=1 refused=0 syncs=30 images=30 bytes=0 bytes_per_sync=0 "
            "us_avg=0 us_max=0 fails=0 rule=exact proof_left=0 proof_promoted=0 wait=cpu wait_knob=cpu wait_why=none overlapped=0"])
        self.assertNotIn("copy wait=", md)
        self.assertNotIn("overlapped", md)

    def test_appended_pace_and_gate_fields(self):
        # fields later lanes append to AFR_PACE (hr_*, the image policy's) and AFR_GATE (the P8 token site) are read by name
        md = self.md_of([
            "1000 T1/wdb_smoke INFO AFR_PACE why=destroy dev=D0 mode=auto I_us=6000 svc_a_us=1 svc_b_us=2 releases=10 held=1 late=0 "
            "img_n=10 img_ft_us_p50=6000 img_ft_us_p99=7000 img_alt_pm=50 hr_I_us=5800 hr_svc_a_us=3 hr_svc_b_us=4 hr_samples_a=5 "
            "hr_samples_b=6 hr_c_app_us=7 img_ft_us_p95=6500 img_ft_us_max=7100 bimg_iv_us=12000 img_held_a=4",
            "1001 T1/wdb_smoke INFO AFR_GATE why=destroy dev=D0 mode=low site=token decisions=9 gated=3 token_waits=12 token_held=3 "
            "token_warmup=2 token_L=1 fend=found fend_cand=1 fend_waiter=other fend_waits=40"])
        self.assertIn("- AFR_PACE D0 images: frame time us p95 / max=6500 / 7100, B image interval us=12000, "
                      "A frames held to B's image=4", md)
        self.assertIn("- AFR_PACE D0 at the last hard reset: I_us=5800 svc a / b us=3 / 4 samples a / b=5 / 6 c_app_us=7", md)
        self.assertIn("  - token site: waits=12 held=3 warmup=2 lead L=1; frame-end detection found (candidates 1, waiter other, "
                      "waits 40)", md)
        self.assertNotIn("token site", self.md())       # an older line without the fields: no extra line

    def test_two_card_fields_rulings_48_50_53(self):
        """Fields appended by rulings 48 (MIRROR_STATS upload_*, host_rung_basis), 50 (AFR_XFER two_phys / *_blocks,
        AFR_XFER_BLOCKS, AFR_INIT present_queue_why), 53 (MIRROR_GPU_SELECT how=connected_display connectors=) and the
        on-screen timing's wait_* fields."""
        lines = [
            '100 T1/main INFO MIRROR_GPU_SELECT how=connected_display a=0 bdf=0000:03:00.0 name="AMD Radeon RX 9070 XT" type=discrete '
            'candidates=0000:03:00.0,0000:07:00.0 connectors=0000:03:00.0:1,0000:07:00.0:0',
            "110 T1/main INFO MIRROR_MEM_INIT host_rung_ceiling=hostptr host_rung_basis=hostptr_probe b_exec=full",
            "120 T1/main INFO MIRROR_TOPOLOGY topology=TwoCard b_exec=full host_rung=hostptr",
            "130 T1/main INFO AFR_INIT state=on exec=owner pattern=ab depth=2 pace=auto present_queue=own present_queue_why=auto_radv_nonblocking",
            "140 T1/main INFO AFR_XFER dev=D1 rung=hostptr basis=hostptr_selftest cap=auto handle=dma_buf export_mem=cached foreign=1 "
            "host_align=4096 dmabuf=ok hostptr=ok dedicated=00 two_phys=1 dmabuf_blocks=1 hostptr_blocks=0",
            "141 T1/main WARN AFR_XFER_BLOCKS dev=D1 rung=dmabuf skipped=1",
            "150 T1/main INFO AFR_SCREEN why=destroy dev=D1 sc=0x1 src=present_wait present_mode=immediate released=300 reported=298 "
            "missed=2 int_us_p50=5750 int_us_p95=6750 int_us_p99=11550 alt_pm=164 age_a_us_p50=17250 age_b_us_p50=12000 "
            "wait_timeouts=0 wait_errors=1 wait_err=-4 wait_retired=0",
            "160 T1/main INFO MIRROR_STATS why=destroy dt_ms=1 up_ms=1 b_state=healthy b_exec=full record_only=0 a_submits=3 b_submits=3 "
            "live=on upload_dmabuf_allocs=0 upload_dmabuf_mib=0.0 upload_hostptr_allocs=4 upload_hostptr_mib=32.0 upload_hostptr_relaxed=4 "
            "upload_shadow_allocs=2 upload_shadow_mib=68.0",
        ]
        md = self.md_of(lines)
        self.assertIn("- Device A: how=connected_display bdf=0000:03:00.0 type=discrete candidates=0000:03:00.0,0000:07:00.0 "
                      "connectors=0000:03:00.0:1,0000:07:00.0:0", md)
        self.assertIn("- Host rung ceiling: hostptr (basis hostptr_probe)", md)
        self.assertIn("- Upload memory (process): dma-buf 0 (0.0 MiB), host pointer 4 (32.0 MiB, relaxed 4), shadowed 2 (68.0 MiB)", md)
        self.assertIn("present_queue=own (auto_radv_nonblocking)", md)
        self.assertIn("- AFR_XFER D1: rung=hostptr basis=hostptr_selftest cap=auto handle=dma_buf export_mem=cached dmabuf=ok hostptr=ok "
                      "two_phys=1 blocks dmabuf/hostptr=1 / 0", md)
        self.assertIn("- AFR_XFER_BLOCKS D1: rung=dmabuf skipped=1", md)
        self.assertIn("interval us p50/p95/p99=5750 / 6750 / 11550 alt_pm=164 age a/b us p50=17250 / 12000; "
                      "wait timeouts=0 errors=1 err=-4 retired=0", md)

    def test_handover_split_and_lost_at_deadline(self):
        """AFR_STATS handover_split ... handover_xfer_us_avg (AFR.md 12.9) and AFR_SCREEN wait_lost_timeouts (AFR.md 19), lane
        w7-handover; a line without them prints as before."""
        lines = [
            "130 T1/main INFO AFR_INIT state=on exec=owner pattern=ab depth=2 pace=auto present_queue=own",
            "150 T1/main INFO AFR_SCREEN why=destroy dev=D1 sc=0x1 src=present_wait present_mode=fifo released=300 reported=295 "
            "missed=5 int_us_p50=13250 int_us_p95=13500 int_us_p99=14000 alt_pm=30 age_a_us_p50=30000 age_b_us_p50=31000 "
            "wait_timeouts=0 wait_errors=0 wait_err=0 wait_retired=0 wait_lost_timeouts=7",
            "160 T1/main INFO AFR_STATS why=destroy state=on frames=120 frames_a=60 frames_b=60 handovers=60 handover_fail=0 "
            "handover_us_p50=2048 transport=hostptr depth=2 handover_split=60 handover_ts=60 handover_us_avg=2210 "
            "handover_queued_us_avg=12 handover_b_render_us_avg=1760 handover_b_copyout_us_avg=410 handover_after_b_us_avg=28 "
            "handover_copyin_us_avg=495 handover_xfer_us_avg=933",
        ]
        md = self.md_of(lines)
        self.assertIn("wait timeouts=0 errors=0 err=0 retired=0 lost_at_deadline=7", md)
        self.assertIn("- AFR handover split (deferred handovers 60, with B's timestamps 60; averages us): total 2210 = queued 12 + "
                      "B still rendering 1760 + B copy-out 410 + fence to copy-in submit 28; then A's copy-in 495; the transfer itself 933", md)
        old = self.md_of([lines[0], lines[1].replace(" wait_lost_timeouts=7", ""), lines[2].split(" handover_split=")[0]])
        self.assertNotIn("lost_at_deadline", old)
        self.assertNotIn("handover split", old)

    def test_screen_judder_ruling_59(self):
        """AFR_SCREEN's judder fields (ruling 59, AFR.md 19.5) print on their own line; an older line prints none."""
        base = ("150 T1/main INFO AFR_SCREEN why=destroy dev=D1 sc=0x1 src=present_wait present_mode=immediate released=300 reported=300 "
                "missed=0 int_us_p50=5750 int_us_p95=6250 int_us_p99=11587 alt_pm=170 age_a_us_p50=17250 age_b_us_p50=12250 "
                "wait_timeouts=0 wait_errors=0 wait_err=0 wait_retired=0 wait_lost_timeouts=0")
        jd = (" anim_n=298 anim_err_us_p50=500 anim_err_us_p95=4750 anim_err_us_p99=11350 anim_pm_p50=87 anim_pm_p95=834 lat_a_n=149 "
              "lat_a_us_p50=17250 lat_a_us_p95=17500 lat_b_n=150 lat_b_us_p50=17750 lat_b_us_p95=18250 lat_ab_diff_us=832 start_alt_pm=179")
        init = "130 T1/main INFO AFR_INIT state=on exec=owner pattern=ab depth=2 pace=auto present_queue=own"
        md = self.md_of([init, base + jd])
        self.assertIn("- AFR_SCREEN D1 judder (src=present_wait): frames 298, animation error us p50/p95/p99=500 / 4750 / 11350 (per mille "
                      "of the mean interval p50/p95 87 / 834), start-to-screen latency ms A p50/p95 17.25 / 17.50 B p50/p95 17.75 / 18.25, "
                      "|mean A - mean B| 832 us, start alternation 179 per mille", md)
        self.assertNotIn("judder", self.md_of([init, base]))

    def test_pack_stats_ruling_58(self):
        """AFR_XFER_PACK_STATS (WDB_AFR_XFER_PACK, ruling 58): the ratio and the GPU legs per client; absent: nothing printed."""
        lines = [
            "130 T1/main INFO AFR_INIT state=on exec=owner pattern=ab depth=2 pace=auto present_queue=own",
            "160 T1/main INFO AFR_STATS why=destroy state=on frames=120 frames_a=60 frames_b=60 handovers=60 handover_fail=0 transport=hostptr",
            "161 T1/main INFO AFR_XFER_PACK_STATS why=destroy pack=auto pack_handover_n=60 pack_handover_packed=58 "
            "pack_handover_raw_bytes=884736000 pack_handover_sent_bytes=496336896 pack_handover_ratio=0.561 pack_handover_out_us_avg=210 "
            "pack_handover_in_us_avg=190 pack_handover_ts=60/60 pack_handover_raw_why=backoff:2 pack_dep_n=0 pack_dep_packed=0 "
            "pack_dep_raw_bytes=0 pack_dep_sent_bytes=0 pack_dep_ratio=0.000 pack_dep_out_us_avg=0 pack_dep_in_us_avg=0 pack_dep_ts=0/0 "
            "pack_dep_raw_why=-",
        ]
        md = self.md_of(lines)
        self.assertIn("- AFR packed transfers, handover (WDB_AFR_XFER_PACK=auto): 58 of 60 packed, raw 884736000 bytes, sent 496336896, "
                      "ratio 0.561; GPU legs avg us out 210 / in 190 (timestamps 60/60); went raw: backoff:2", md)
        self.assertNotIn("packed transfers, dep", md)
        self.assertNotIn("packed transfers", self.md_of(lines[:2]))

    def test_phase_fields_ruling_51(self):
        """AFR_PACE_INIT phase= / phase_mode= and the phase_* statistics appended to AFR_PACE (WDB_AFR_PHASE, ruling 51)."""
        lines = [
            "130 T1/main INFO AFR_INIT state=on exec=owner pattern=ab depth=2 pace=auto present_queue=own",
            "131 T1/main INFO AFR_PACE_INIT dev=D1 mode=auto alternating=1 force=0 alpha_pm=125 warmup=8 max_interval_us=50000 "
            "policy=release phase=half phase_site=acquire phase_mover=early phase_mode=space",
            "150 T1/main INFO AFR_PACE why=destroy dev=D1 mode=auto releases=300 held=120 late=2 phase=half phase_target_pm=500 "
            "phase_pm_p50=275 phase_samples=290 phase_holds=140 phase_holds_a=70 phase_holds_b=70 phase_held_us=91000 "
            "phase_hold_us_max=2100 phase_w_in_band=40 phase_w_in_flight=3 phase_w_not_owner=0 phase_w_not_bound=0 "
            "phase_w_pattern=0 phase_w_warmup=8 phase_w_gate=1",
        ]
        md = self.md_of(lines)
        self.assertIn("- AFR_PACE_INIT D1 phase offset: phase=half site=acquire mover=early mode=space", md)
        self.assertIn("- AFR_PACE D1 phase offset: phase=half target_pm=500 phase_pm_p50=275 samples=290 holds=140 (a 70, b 70) "
                      "held_us=91000 hold_us_max=2100; not held: in_band 40 in_flight 3 not_owner 0 not_bound 0 pattern 0 warmup 8 gate 1", md)
        off = self.md_of(lines[:1] + ["150 T1/main INFO AFR_PACE why=destroy dev=D1 mode=auto releases=300 held=120 late=2 phase=off"])
        self.assertNotIn("phase offset", off)   # knob off: AFR_PACE carries phase=off only

    def test_section_absent_without_afr_lines(self):
        self.assertNotIn("### AFR\n", self.md_of(synth()))

    def md_of(self, lines):
        recs, bad = L.parse_log(lines)
        return L.render("x.log", recs, bad)

    def test_anchor_lines_section(self):
        # ruling 68 package L: the game-session lines (fixture: a lavapipe run of bench 32.6, afr_gamelike --gl-split late under
        # WDB_AFR_REPORT=1; its AFR_DEP_XQ line is hand-made in the layer's format, lavapipe has no second queue)
        p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "anchor_lines_lavapipe.log")
        with open(p) as f:
            md = self.md_of(f.read().splitlines())
        self.assertIn("### Where the copy-in could land (ruling 68 package L)", md)
        self.assertRegex(md, r"- AFR_DEP_SKEL D0 owner a: 3 submits \(3 with a token, 0 without\), 3 command buffers \(at most 1 per submit\), "
                             r"stable 996 permille over 300 frames; \d+ line\(s\), 2 fingerprint\(s\) seen, 1 change line\(s\)")
        self.assertRegex(md, r"- AFR_DEP_JOBPOS: 11 sampled job\(s\); landed \(flush_at/submits\) 0/3, 1/3; by touch_tracked 11; ")
        self.assertIn("  - 2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x14:f0x0:t0 ord 2: resting layout(s) 2; first tracked use at submit 1 (median", md)
        self.assertIn("(clock cpu): 3 submits at ", md)
        self.assertIn("- AFR_DEP_XQ queue 0xaaaaea6a1b00: 1 submit(s) in sampled frames, at main submit 0, may touch 0 (none), CPU wait max 12 us", md)
        self.assertRegex(md, r"- AFR_DEP_PAIR D0 2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x14:f0x0:t0 ords 2,3: pair \(qualification; ")
        self.assertIn("| 2d:R8G8B8A8_UNORM:128x72x1:m1:l1:s1:u0x14:f0x0:t0 2 | 1 | 1 | 3 |", md)
        # without the lines: no section
        self.assertNotIn("Where the copy-in could land", self.md_of(["1000 T1/wdb_smoke INFO AFR_INIT dev=D0 state=on"]))

    def test_afr_only_log_is_summarised(self):
        p = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "afr_lines_lavapipe.log")
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "s.md")
            self.assertEqual(L.main([p, "-o", out]), 0)
            with open(out) as f:
                self.assertIn("### AFR", f.read())



class LearnSectionTests(unittest.TestCase):
    """Rehearsal F4: the figures TWO_CARD_DAY rows 22 and 23 name, from a learn run and a play run (killed: no final lines)."""

    def md_of(self, lines):
        recs, bad = L.parse_log(lines)
        return L.render("x.log", recs, bad)

    def test_learn_run(self):
        md = self.md_of([
            "1 T1/g INFO AFR_LEARN_INIT dev=D0 state=on reason=ok frames=30 group=8 settle=6 baseline=30",
            "2 T1/g INFO AFR_LEARN state=baseline dev=D0 frame=40 frames=30 exact=1 diff_px=0 max_delta=0 px=9216 yardstick=exact",
            "3 T1/g INFO AFR_LEARN state=idle dev=D0 frame=400: every candidate so far is decided (new ones are tried as they appear)",
            "4 T1/g INFO AFR_LEARN_TABLE dev=D0 n=0 sig=a ord=0 result=needed bytes=2000000",
            "5 T1/g INFO AFR_LEARN_TABLE dev=D0 n=1 sig=b ord=0 result=not_needed bytes=1000000",
            "6 T1/g INFO AFR_LEARN_SUMMARY dev=D0 why=idle frame=400 candidates=2 needed=1 uncertain=0 not_needed=1 not_learnable=0 "
            "untested=0 bytes_needed=2000000 bytes_not_needed=1000000 trials=3 controls=1 controls_differ=0 profile=/p/g.profile",
        ])
        self.assertIn("### Learning, profile, own history", md)
        self.assertIn("candidates=2 needed=1 uncertain=0 not_needed=1 not_learnable=0 untested=0", md)
        self.assertIn("bytes_needed=2000000 (2.0 MB)", md)
        self.assertIn("table (last 2 lines): needed=1, not_needed=1", md)
        self.assertIn("baseline D0: frames=30 exact=1", md)

    def test_play_run_killed(self):
        per = ("AFR_DEP_SYNC_PERIOD dev=D0 frame=%d syncs=%d images=%d bytes=%d us_avg=1 promotions=0 profile_left=40 profile_left_bytes=1000000 "
               "profile_saved_syncs=9 profile_saved_bytes=9 profile_promoted=0 history=own own_images=2 own_bytes=3000000 own_saved_syncs=5 "
               "own_saved_bytes=6 syncs_none=%d")
        md = self.md_of([
            "1 T1/g INFO AFR_PROFILE state=ok path=/p/g.profile rules=48 recon=0 default=none errors=0 name_rules=0 transfer=1",
            "2 T1/g INFO AFR_DEP_IMAGE dev=D0 state=left_out sig=a ord=0 line=3 policy=discard audited=1 evidence=needed",
            "3 T1/g INFO " + per % (256, 10, 30, 30000000, 246),
            "4 T1/g INFO AFR_DEP_OWN dev=D0 image=0x1 state=own frame=300 sig=s ord=0 bytes=3000000 why=switch last=copied",
            "5 T1/g INFO AFR_AUDIT frame=61 result=ok images=3 compared=3 skipped=0 mismatched=0 own_history=1",
            "6 T1/g INFO AFR_AUDIT frame=122 result=mismatch images=3 compared=3 skipped=0 mismatched=1 own_history=0",
            "7 T1/g INFO " + per % (512, 20, 50, 50000000, 492),
            "8 T1/g WARN AFR_DEP_PROFILE_PROMOTED dev=D0 image=0x2 sig=h ord=1 frame=500 audit=mismatch: the profile left it out",
        ])
        self.assertIn("AFR_DEP_IMAGE state=left_out: 1 images", md)
        # (50-30) images over (20-10)+(492-246) = 256 changes of owner; per sync: 20 / 10
        self.assertIn("0.08 images, 0.1 MB per change of owner (256 changes)", md)
        self.assertIn("2.00 images, 2.0 MB per sync (10 syncs)", md)
        self.assertIn("own: images=2", md)
        self.assertIn("AFR_DEP_OWN state=own: 1 images", md)
        self.assertIn("**AFR_DEP_PROFILE_PROMOTED: 1**", md)
        self.assertIn("counted from 2 AFR_AUDIT lines): mismatch=1, ok=1; own_history=1", md)

    def test_own_pair_lines(self):
        """Review 4 P5: own_pairs prints AFR_DEP_OWNPAIR (package L keeps AFR_DEP_PAIR); ruling 68.10a adds reads=."""
        md = self.md_of([
            "1 T1/g INFO AFR_DEP_OWNPAIR dev=D0 state=pair frame=9 sig=s ords=2,3 writ_a=4/4,0/4 writ_b=0/4,4/4 why=switch reads=blind "
            "rd_a=0,0 rd_b=0,0",
            "2 T1/g INFO AFR_DEP_OWNPAIR dev=D0 state=refused frame=40 sig=t ords=0,1 writ_a=4/4,0/4 writ_b=0/4,4/4 why=third reads=seen "
            "rd_a=0,4 rd_b=4,0",
            "3 T1/g INFO AFR_DEP_OWNPAIR_TOTAL dev=D0 history=own_pairs own_pairs=1 own_pair_copies=591 own_pair_bytes=2097152 own_pair_idle=0 "
            "own_pair_refused=1 own_pair_broken=0 own_pair_dissolved=0 own_pair_fails=0 second_queue_waits=0 second_queue_wait_us=0 reuse_waits=0",
        ])
        self.assertIn("- AFR_DEP_OWNPAIR D0 s ords 2,3 at frame 9: pair (switch; reads blind; written by A 4/4,0/4, by B 0/4,4/4)", md)
        self.assertIn("- AFR_DEP_OWNPAIR D0 t ords 0,1 at frame 40: refused (third; reads seen;", md)
        self.assertIn("- AFR_DEP_OWNPAIR_TOTAL D0: history=own_pairs pairs=1 same-card copies=591 (2.1 MB) idle=0 refused=1", md)
        self.assertNotIn("Where the copy-in could land", md)  # not package L's AFR_DEP_PAIR

    def test_absent_without_learning_lines(self):
        self.assertNotIn("### Learning", self.md_of(synth()))


if __name__ == "__main__":
    unittest.main()
