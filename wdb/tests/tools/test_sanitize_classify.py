"""Unit tests for scripts/sanitize/classify.py against report texts in the formats GCC 14's sanitizers print with the bench's
stack_trace_format ("    #%n %p %F %L {%m}") and with the default format.
Run: /usr/bin/python3 -m unittest discover -s tests/tools   (or python3 -m unittest tests/tools/test_sanitize_classify.py)
"""
import io
import os
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stdout

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "scripts", "sanitize"))
import classify as C  # noqa: E402

RULES = os.path.join(HERE, "..", "..", "scripts", "sanitize", "tsan-driver.supp")
LAYER = "/src/build-san-tsan/libVkLayer_wdb_afr.so"
LVP = "/lib/aarch64-linux-gnu/libvulkan_lvp.so"
TSAN = "/lib/aarch64-linux-gnu/libtsan.so.2"

# A driver race whose only layer frame is in the "Mutex created at" stack: not the layer's.
DRIVER_RACE = """==================
WARNING: ThreadSanitizer: data race (pid=2218)
  Write of size 1 at 0xffffb2862c90 by thread T14 (mutexes: write M0):
    #0 0xffffb7197b7c in pthread_mutex_destroy ../../../../src/libsanitizer/tsan/tsan_interceptors_posix.cpp:1332 {%(tsan)s}
    #1 0xffff8701a8e4 in lp_fence_destroy ../src/gallium/drivers/llvmpipe/lp_fence.c:130 {%(lvp)s}

  Previous atomic read of size 1 at 0xffffb2862c90 by thread T15:
    #0 0xffffb719accc in pthread_mutex_lock ../../../../src/libsanitizer/tsan/tsan_interceptors_posix.cpp:1341 {%(tsan)s}
    #1 0xffff86efb210 in mtx_lock ../src/c11/impl/threads_posix.c:178 {%(lvp)s}

  Mutex M0 (0xffffa42027d0) created at:
    #0 0xffffb719a69c in pthread_mutex_init ../../../../src/libsanitizer/tsan/tsan_interceptors_posix.cpp:1315 {%(tsan)s}
    #1 0xffff9b5492e4 in wdb_CreateInstance /src/src/layer/entry.cpp:281 {%(layer)s}

  Thread T14 (tid=2235, running) created by main thread at:
    #0 0xffffb719bbc0 in pthread_create ../../../../src/libsanitizer/tsan/tsan_interceptors_posix.cpp:1022 {%(tsan)s}
    #1 0xffff86efb2cc in thrd_create ../src/c11/impl/threads_posix.c:254 {%(lvp)s}

SUMMARY: ThreadSanitizer: data race ../src/gallium/drivers/llvmpipe/lp_fence.c:130 in lp_fence_destroy
==================
""" % {"tsan": TSAN, "lvp": LVP, "layer": LAYER}

# A race between a layer access and a driver access: the layer's, whatever the driver rules say.
LAYER_RACE = """==================
WARNING: ThreadSanitizer: data race (pid=10)
  Read of size 8 at 0x7b0400000010 by thread T3:
    #0 0xffff9b500000 in wdb::mirror::afr::handover_impl /src/src/layer/mirror/afr_present.cpp:460 {%(layer)s}
    #1 0xffff9b500100 in wdb::mirror::hw_vkQueuePresentKHR /src/src/layer/mirror/sync.cpp:1718 {%(layer)s}

  Previous write of size 8 at 0x7b0400000010 by thread T4:
    #0 0xffffb7190000 in memcpy ../../../../src/libsanitizer/tsan/tsan_interceptors_memintrinsics.cpp:27 {%(tsan)s}
    #1 0xffff8701a000 in lp_something ../src/gallium/drivers/llvmpipe/lp_rast.c:10 {%(lvp)s}

SUMMARY: ThreadSanitizer: data race /src/src/layer/mirror/afr_present.cpp:460 in wdb::mirror::afr::handover_impl
==================
""" % {"tsan": TSAN, "lvp": LVP, "layer": LAYER}

# A race whose previous access is older than TSan's history: its stack cannot be restored, and the current access is a
# lavapipe worker's. The missing access may be the layer's (a staging buffer written long before), so no driver rule may
# suppress it.
UNRESTORED_RACE = """==================
WARNING: ThreadSanitizer: data race (pid=12)
  Read of size 8 at 0x7b0400000010 by thread T5:
    #0 0xffff8701a000 in lp_rast_blit ../src/gallium/drivers/llvmpipe/lp_rast.c:10 {%(lvp)s}

  Previous write of size 8 at 0x7b0400000010 by main thread:
    [failed to restore the stack]

SUMMARY: ThreadSanitizer: data race ../src/gallium/drivers/llvmpipe/lp_rast.c:10 in lp_rast_blit
==================
""" % {"lvp": LVP}

# The same with an access section that has no frames at all.
EMPTY_ACCESS_RACE = """==================
WARNING: ThreadSanitizer: data race (pid=13)
  Read of size 8 at 0x7b0400000010 by thread T5:
    #0 0xffff8701a000 in lp_rast_blit ../src/gallium/drivers/llvmpipe/lp_rast.c:10 {%(lvp)s}

  Previous write of size 8 at 0x7b0400000010 by thread T1:

SUMMARY: ThreadSanitizer: data race ../src/gallium/drivers/llvmpipe/lp_rast.c:10 in lp_rast_blit
==================
""" % {"lvp": LVP}

# LeakSanitizer in the default format (no {module}): one leak through the layer, one in the test tool only.
LEAKS = """
=================================================================
==11==ERROR: LeakSanitizer: detected memory leaks

Direct leak of 17 byte(s) in 1 object(s) allocated from:
    #0 0xffff8176a400 in malloc ../../../../src/libsanitizer/asan/asan_malloc_linux.cpp:69
    #1 0xffff7d934b8c  (/lib/aarch64-linux-gnu/libvulkan_gfxstream.so+0x134b8c) (BuildId: 4576ade4)
    #2 0xffff6f8009fc in bring_up_cand /src/src/layer/mirror/icd.cpp:688
    #3 0xaaaace96015c in smoke::Ctx::create_instance(bool) /src/tools/wdb_smoke/vk.cpp:208

Indirect leak of 10 byte(s) in 1 object(s) allocated from:
    #0 0xffff8176a400 in malloc ../../../../src/libsanitizer/asan/asan_malloc_linux.cpp:69
    #1 0xaaaace96015c in smoke::Ctx::create_instance(bool) /src/tools/wdb_smoke/vk.cpp:208

SUMMARY: AddressSanitizer: 27 byte(s) leaked in 2 allocation(s).
"""

UBSAN = """/src/src/layer/mirror/afr_present.cpp:598:52: runtime error: signed integer overflow: 2147483647 + 1 cannot be represented in type 'int'
    #0 0xffff9b500000 in handover_impl /src/src/layer/mirror/afr_present.cpp:598 {%(layer)s}
    #1 0xffff9b500100 in hw_vkQueuePresentKHR /src/src/layer/mirror/sync.cpp:1718 {%(layer)s}
SUMMARY: UndefinedBehaviorSanitizer: undefined-behavior /src/src/layer/mirror/afr_present.cpp:598:52
""" % {"layer": LAYER}


def run(text, rules=RULES):
    with tempfile.TemporaryDirectory() as d:
        p = os.path.join(d, "san.1")
        with open(p, "w") as f:
            f.write(text)
        findings = os.path.join(d, "findings.txt")
        argv = ["classify.py", "--run", "t", "--rules", rules, "--findings", findings, p]
        out = io.StringIO()
        old = sys.argv
        sys.argv = argv
        try:
            with redirect_stdout(out):
                C.main()
        finally:
            sys.argv = old
        found = ""
        if os.path.exists(findings):
            with open(findings) as f:
                found = f.read()
    lines = out.getvalue().splitlines()
    return [l for l in lines if l.startswith("SAN_REPORT")], [l for l in lines if l.startswith("SAN_SUMMARY")][0], found


class ClassifyTest(unittest.TestCase):
    def test_driver_race_is_suppressed_even_with_a_layer_mutex_creation_frame(self):
        reps, summ, found = run(DRIVER_RACE)
        self.assertEqual(len(reps), 1)
        self.assertIn("class=suppressed rule=race:libvulkan_lvp.so", reps[0])
        self.assertIn("sig=tsan:data-race|lp_fence_destroy@", reps[0])
        self.assertIn("layer=0 suppressed=1 other=0", summ)
        self.assertEqual(found, "")

    def test_driver_race_without_rules_is_other(self):
        reps, summ, _ = run(DRIVER_RACE, rules="")
        self.assertIn("class=other", reps[0])
        self.assertIn("layer=0 suppressed=0 other=1", summ)

    def test_layer_race_is_a_finding_whatever_the_rules(self):
        reps, summ, found = run(LAYER_RACE)
        self.assertEqual(len(reps), 1)
        self.assertIn("class=layer", reps[0])
        self.assertIn("layer_frame=wdb::mirror::afr::handover_impl@src/layer/mirror/afr_present.cpp:460", reps[0])
        self.assertIn("layer=1", summ)
        self.assertIn("handover_impl", found)

    def test_unrestored_stack_is_never_suppressed(self):
        for text in (UNRESTORED_RACE, EMPTY_ACCESS_RACE):
            reps, summ, found = run(text)
            self.assertEqual(len(reps), 1)
            self.assertIn("class=other note=unrestored-stack", reps[0])
            self.assertIn("layer=0 suppressed=0 other=1", summ)
            self.assertEqual(found, "")

    def test_restored_driver_race_has_no_unrestored_note(self):
        reps, _, _ = run(DRIVER_RACE)
        self.assertNotIn("unrestored", reps[0])

    def test_leaks_default_format(self):
        reps, summ, _ = run(LEAKS)
        self.assertEqual(len(reps), 2)
        self.assertIn("kind=leak:direct class=layer", reps[0])
        self.assertIn("layer_frame=bring_up_cand@src/layer/mirror/icd.cpp:688", reps[0])
        self.assertIn("kind=leak:indirect class=other", reps[1])
        self.assertIn("reports=2 layer=1 suppressed=0 other=1", summ)

    def test_ubsan(self):
        reps, summ, _ = run(UBSAN)
        self.assertEqual(len(reps), 1)
        self.assertIn("kind=ubsan:signed-integer-overflow class=layer", reps[0])

    def test_empty(self):
        reps, summ, _ = run("")
        self.assertEqual(reps, [])
        self.assertIn("reports=0 layer=0 suppressed=0 other=0", summ)

    def test_command_line(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "san.2")
            with open(p, "w") as f:
                f.write(LAYER_RACE)
            r = subprocess.run([sys.executable, os.path.join(HERE, "..", "..", "scripts", "sanitize", "classify.py"), "--run", "x", p],
                               capture_output=True, text=True, check=True)
            self.assertIn("SAN_SUMMARY run=x reports=1 layer=1", r.stdout)


if __name__ == "__main__":
    unittest.main()
