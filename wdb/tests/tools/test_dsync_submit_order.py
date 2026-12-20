"""Review F2 (ruling 57, docs/AFR.md 17.10): in sync.cpp submit_impl the second-queue rule (afr::dsync::before_submit) runs
after the submit's route is read (afr::route_now) and before any queue lock is taken.

A present on another thread takes its job (under job_mu) before it moves the owner (release). A submit that reads the new
owner (acquire) and only then looks for jobs in flight is sure to see that job; a submit that looked first could miss it and
still be routed to the new owner, unordered against the copy. A source-level check: the race itself needs a preemption
between two lines.
Run: /usr/bin/python3 -m unittest discover -s tests/tools
"""
import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SYNC = os.path.normpath(os.path.join(HERE, "..", "..", "src", "layer", "mirror", "sync.cpp"))


def submit_impl_body():
    with open(SYNC, encoding="utf-8") as f:
        text = f.read()
    start = text.index("VkResult submit_impl(VkQueue queue")
    end = text.index("\n}\n", start)
    return text[start:end]


class SubmitOrder(unittest.TestCase):
    def test_before_submit_after_route_before_queue_locks(self):
        body = submit_impl_body()
        calls = [m.start() for m in re.finditer(r"afr::dsync::before_submit\(", body)]
        self.assertEqual(len(calls), 1, "exactly one before_submit call in submit_impl")
        route = body.find("afr::route_now(*md)")
        self.assertGreaterEqual(route, 0, "route_now not found in submit_impl")
        self.assertLess(route, calls[0], "before_submit runs before the route is read (review F2)")
        for lock in ("AqGuard", "bq_lock(", "std::unique_lock<wdb::UTimedMutex>"):
            at = body.find(lock)
            if at >= 0:
                self.assertLess(calls[0], at, "before_submit runs after %s (it must hold no queue lock)" % lock)


if __name__ == "__main__":
    unittest.main()
