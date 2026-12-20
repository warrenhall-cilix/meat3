"""scripts/sanitize/vvl_check.py: the PRESENT_AFTER_WRITE exception VX3 (2026-11-19) holds only when the trace shows every write of
the presented image since its acquire happening before the present, in a run where the overlapped copy (ruling 57) ran, and the
list's other conditions hold."""
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WDB = os.path.dirname(os.path.dirname(HERE))
CHECK = os.path.join(WDB, 'scripts', 'sanitize', 'vvl_check.py')
EXC = os.path.join(WDB, 'scripts', 'sanitize', 'vvl-exceptions.tsv')

MSG = ('Validation Error: [ SYNC-HAZARD-PRESENT-AFTER-WRITE ] | MessageID = 0xe17ab4ae\n'
       'vkQueuePresentKHR(): PRESENT_AFTER_WRITE hazard detected. vkQueuePresentKHR presents swapchain image 1 (VkImage 0x250000000025 '
       'from VkSwapchainKHR 0x230000000023), which was previously written during an image layout transition initiated by '
       'vkCmdPipelineBarrier.\n\n')


def trace(present_wait):
    ev = [
        'IMAGES sc=0x230000000023 images=0x240000000024,0x250000000025,',
        'ACQUIRE sc=0x230000000023 timeout=1 sem=0x4a000000004a fence=0x0 r=0 idx=1',
        'BEGIN cb=0xaaaa0001',
        'BARRIER cb=0xaaaa0001 src=0x10000 dst=0x10000 img=0x250000000025 0->7 sa=0x10000 da=0x18000',
        'BARRIER cb=0xaaaa0001 src=0x10000 dst=0x10000 img=0x250000000025 7->1000001002 sa=0x10000 da=0x18000',
        # a batch waiting for the layer's timeline value (signalled later from the CPU), then the frame's batch behind it
        'SUBMIT q=0xaaaaq fence=0x0 batch=0 wait=0x520000000052@10000, cbs= signal=',
        'SUBMIT q=0xaaaaq fence=0x0 batch=0 wait=0x4a000000004a@10000, cbs=0xaaaa0001, signal=0x350000000035,',
        f'PRESENT q=0xaaaaq wait={present_wait}, sc=0x230000000023 idx=1',
    ]
    return ''.join(f'{i} {1000 + i} T1/app {e}\n' for i, e in enumerate(ev))


LAYER = ('1 T1 INFO AFR_SWAPCHAIN sc=0x1 depth=2\n'
         '2 T1 INFO AFR_DEP_SYNC_TOTAL dev=D0 syncs=3 wait=gpu wait_knob=gpu wait_why=none overlapped=3 ov_jobs=3\n'
         '3 T1 INFO AFR_STATS why=destroy presents_deferred_a=2 presents_deferred_b=1\n')


class VvlCheckVX3(unittest.TestCase):
    def run_check(self, present_wait, layer=LAYER):
        with tempfile.TemporaryDirectory() as d:
            for name, text in (('vvl.txt', MSG), ('trace.txt', trace(present_wait)), ('layer-x-1.log', layer)):
                with open(os.path.join(d, name), 'w') as f:
                    f.write(text)
            r = subprocess.run([sys.executable, '-I', CHECK, '--vvl', os.path.join(d, 'vvl.txt'), '--trace', os.path.join(d, 'trace.txt'),
                                '--layer-logs', d, '--exceptions', EXC, '--label', 't'], capture_output=True, text=True)
            return r.returncode, r.stdout

    def test_present_after_its_writes_is_excepted(self):
        rc, out = self.run_check('0x350000000035')
        self.assertEqual(rc, 0, out)
        self.assertIn('class=exception:VX3', out)

    def test_present_not_ordered_after_the_write_is_not(self):
        rc, out = self.run_check('0x990000000099')  # waits a semaphore nothing signals: the write does not happen-before it
        self.assertEqual(rc, 1, out)
        self.assertIn('class=unexplained', out)
        self.assertIn('write_before_present:1 present(s) of image 1 not ordered after its writes', out)

    def test_without_the_overlapped_copy_it_is_not(self):
        rc, out = self.run_check('0x350000000035', LAYER.replace('wait=gpu', 'wait=cpu'))
        self.assertEqual(rc, 1, out)
        self.assertIn('overlap_gpu:no device ran the overlapped copy', out)


if __name__ == '__main__':
    unittest.main()
