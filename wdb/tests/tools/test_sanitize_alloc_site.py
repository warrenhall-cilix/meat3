"""Unit tests for scripts/sanitize/alloc_site.py: class=layer leak reports split by the frame that made the allocation
(docs/SANITIZE.md section 7). Report texts as the RTX 5080 run printed them (GCC 16, stack_trace_format "    #%n %p %F %L {%m}").
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "..", "..", "scripts", "sanitize", "alloc_site.py")
ASAN = "/usr/lib/libasan.so.8"
LAYER = "/b/build-asan/libVkLayer_wdb_afr.so"
GLCORE = "/usr/lib/libnvidia-glcore.so.615.78.08"
SMOKE = "/b/build-asan/tools/wdb_smoke/wdb_smoke"

# NVIDIA's vkDestroySwapchainKHR allocates and never frees; the layer frame only forwarded the call.
DRIVER_LEAK = f"""Direct leak of 1392 byte(s) in 1 object(s) allocated from:
    #0 0x7f4f6d18a5b1 in malloc (/usr/lib/libasan.so.8+0x18a5b1) {{{ASAN}}}
    #1 0x7b4f66fe78d1  ({GLCORE}+0x9e78d1) {{{GLCORE}}}
    #2 0x7b4f66fd04a8  ({GLCORE}+0x9d04a8) {{{GLCORE}}}
    #3 0x7f4f6c9b0a11 in operator() /s/src/layer/mirror/sync.cpp:1909 {{{LAYER}}}
    #4 0x7f4f6c9b0b22 in wdb::mirror::hw_vkDestroySwapchainKHR(VkDevice_T*, VkSwapchainKHR_T*, VkAllocationCallbacks const*) /s/src/layer/mirror/sync.cpp:1905 {{{LAYER}}}
    #5 0x5d0e00001234 in ~AfrSwap /s/tools/wdb_smoke/sc_afr.cpp:144 {{{SMOKE}}}

"""

# The layer's own operator new under one of its entry points: a real layer leak.
LAYER_LEAK = f"""Direct leak of 64 byte(s) in 1 object(s) allocated from:
    #0 0x7f4f6d18c111 in operator new(unsigned long) (/usr/lib/libasan.so.8+0x18c111) {{{ASAN}}}
    #1 0x7f4f6c9a0001 in wdb::mirror::afr::make_record(wdb::mirror::MDev&) /s/src/layer/mirror/afr_present.cpp:200 {{{LAYER}}}
    #2 0x7f4f6c9a0002 in wdb::mirror::hw_vkQueuePresentKHR(VkQueue_T*, VkPresentInfoKHR const*) /s/src/layer/mirror/sync.cpp:2000 {{{LAYER}}}
    #3 0x5d0e00001234 in main /s/tools/wdb_smoke/main.cpp:365 {{{SMOKE}}}

"""

# No layer frame at all: not counted (classify.py has already called it class=other).
NO_LAYER = f"""Direct leak of 32 byte(s) in 1 object(s) allocated from:
    #0 0x7f4f6d18a5b1 in malloc (/usr/lib/libasan.so.8+0x18a5b1) {{{ASAN}}}
    #1 0x7f4f6bb26d64  (/usr/lib/libxcb.so.1+0xcd64) {{/usr/lib/libxcb.so.1}}
    #2 0x5d0e00001234 in smoke::Ctx::make_surface() /s/tools/wdb_smoke/vk.cpp:502 {{{SMOKE}}}

"""


def run(text):
    with tempfile.NamedTemporaryFile("w", suffix=".txt", delete=False) as f:
        f.write(text)
        path = f.name
    try:
        p = subprocess.run([sys.executable, TOOL, path], capture_output=True, text=True)
    finally:
        os.unlink(path)
    return p.returncode, [ln for ln in p.stdout.splitlines() if ln.startswith("ALLOC_SITE ")]


class AllocSite(unittest.TestCase):
    def test_driver_allocation_under_forwarding(self):
        rc, lines = run(DRIVER_LEAK + DRIVER_LEAK)
        self.assertEqual(rc, 0)
        self.assertEqual(len(lines), 1)
        self.assertIn("owner=driver", lines[0])
        self.assertIn("site=libnvidia-glcore.so.615.78.08", lines[0])
        self.assertIn("via=wdb::mirror::hw_vkDestroySwapchainKHR", lines[0])
        self.assertIn("n=2 bytes=2784", lines[0])

    def test_layer_allocation_fails(self):
        rc, lines = run(DRIVER_LEAK + LAYER_LEAK)
        self.assertEqual(rc, 1)
        own = [ln for ln in lines if "owner=layer" in ln]
        self.assertEqual(len(own), 1)
        self.assertIn("site=libVkLayer_wdb_afr.so:wdb::mirror::afr::make_record", own[0])
        self.assertIn("bytes=64", own[0])

    def test_report_without_layer_frame_is_ignored(self):
        rc, lines = run(NO_LAYER)
        self.assertEqual(rc, 0)
        self.assertEqual(lines, [])

    def test_missing_findings_file_is_empty(self):
        p = subprocess.run([sys.executable, TOOL, os.path.join(tempfile.gettempdir(), "wdb-no-such-findings.txt")],
                           capture_output=True, text=True)
        self.assertEqual(p.returncode, 0)
        self.assertEqual(p.stdout, "")


if __name__ == "__main__":
    unittest.main()
