import json
import sys
import unittest

from darwin_mach_rpc import exchanges


def event(kind, t, pid, tx=0, channel=1, code=0, parent=0):
    return dict(event=kind, time_ns=t, pid=pid, tx=tx, object=channel, code=code,
                parent=parent, identity=pid, call=8, wait=4)


class MachTrace(unittest.TestCase):
    def setUp(self):
        self.events = [
            event("mach.send", 100, 1, 51, parent=2),
            event("mach.receive", 150, 2, 51, code=17020),
            event("mach.send", 164, 2, 59, 2),
            event("mach.wake", 181, 1, channel=2, code=1),
            event("sched.unblock", 182, 1, channel=2),
            event("sched.unblock", 183, 1, channel=2),
            event("mach.locked", 185, 1, channel=2, code=1),
            event("mach.receive", 200, 1, 59, 2, 17120),
        ]

    def test_breakdown(self):
        self.assertEqual(list(exchanges(self.events, 17020, 1)), [
            dict(request=50, service=14, reply=36, total=100, to_wake=17, relock=4, abi=2, post_lock=15)])
        self.assertFalse(list(exchanges(self.events, 17020, 3)))

    def test_incomplete_or_reused(self):
        for i in (0, 1, 2, 7):
            self.assertFalse(list(exchanges(self.events[:i] + self.events[i+1:], 17020)))
        for field in ("pid", "identity", "call", "object", "code", "tx"):
            wrong = dict(self.events[-1], **{field: 55})
            self.assertFalse(list(exchanges(self.events[:-1] + [wrong], 17020)))

    def test_no_attribution_on_ambiguous_wake(self):
        self.events.insert(4, self.events[3])
        self.assertEqual(list(exchanges(self.events, 17020)), [
            dict(request=50, service=14, reply=36, total=100)])

    def test_live_markers(self):
        if "--timeline" not in sys.argv:
            self.skipTest("requires --timeline from a recorded Shadow IPC check")
        events = json.load(sys.stdin)["events"]
        def keys(kind):
            return {(e["identity"], e["call"], e["wait"], e["object"])
                    for e in events if e["event"] == kind}
        self.assertTrue(keys("mach.wake") & keys("mach.locked"))


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
