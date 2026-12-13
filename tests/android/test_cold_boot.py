"""Host-only checks for the evidence retained by ReDroid cold boots."""
import unittest

from boot_perf import boot_timing
from cold_boot import anr_evidence, guest_health, process_start_timeouts


class BootTimingTest(unittest.TestCase):
    def test_retry_and_partial_pairs(self):
        log = """12-31 23:59:59.000 100 101 I boot_progress_pms_ready: 4200
12-31 23:59:59.010 100 101 I am_proc_bound: [0,3,early]
12-31 23:59:59.100 100 101 I am_proc_start: [0,4,123,app,service]
12-31 23:59:59.200 100 101 I am_process_start_timeout: [0,4,123,app]
12-31 23:59:59.500 100 101 I am_proc_start: [0,5,123,app,service]
12-31 23:59:59.600 100 101 I am_proc_start: [0,6,123,app:worker,service]
12-31 23:59:59.850 100 101 I am_proc_bound: [0,6,app:worker]
01-01 00:00:00.100 100 101 I am_proc_bound: [0,5,app]"""
        self.assertEqual(boot_timing(log), dict(milestones_ms={"boot_progress_pms_ready": 4200},
            matched=2, unmatched_starts=1, median_ms=425, p95_ms=600,
            slowest=dict(pid=5, process="app", ms=600), timeouts=[dict(pid=4, process="app")]))

    def test_no_samples_when_clock_goes_backwards(self):
        log = """12-11 10:05:00.000 32 33 I am_proc_start: [0,7,123,app,service]
12-11 10:04:59.000 32 33 I am_proc_bound: [0,7,app]"""
        timing = boot_timing(log)
        self.assertEqual(timing["matched"], 0)
        self.assertIsNone(timing["p95_ms"])
        self.assertIsNone(timing["median_ms"])


class AnrEvidenceTest(unittest.TestCase):
    def test_same_incident_across_logs(self):
        guest = """12-12 14:30:10.762 209 242 I am_anr  : [0,1336,com.android.camera2,551074885,Broadcast of Intent { act=android.intent.action.BOOT_COMPLETED }]
12-12 14:30:10.941 209 242 I am_kill : [0,1336,com.android.camera2,0,bg anr]"""
        self.assertEqual(anr_evidence({"system_app_anr": 1, "SYSTEM_BOOT": 1}, guest),
                         {"system_app_anr": 1, "processes": ["com.android.camera2"]})

    def test_partial_logs(self):
        self.assertEqual(anr_evidence({"data_app_anr": 1}, ""), {"data_app_anr": 1})
        self.assertEqual(anr_evidence({}, "I am_anr : [0,15,app:worker,0,Input dispatching timed out]"),
                         {"processes": ["app:worker"]})
        self.assertEqual(anr_evidence({}, "I am_kill : [0,1490,com.android.gallery3d,915,bg anr]"),
                         {"processes": ["com.android.gallery3d"]})

    def test_attach_timeout_is_distinct_from_anr(self):
        guest = """I am_process_start_timeout: [0,1026,10035,android.process.acore]
I am_kill : [0,1026,android.process.acore,-10000,start timeout]
I am_kill : [0,1035,app:service,-10000,start timeout]
I am_kill : [0,1200,com.android.nfc,0,change com.android.nfc]"""
        self.assertEqual(process_start_timeouts(guest), [
            {"pid": 1026, "process": "android.process.acore"},
            {"pid": 1035, "process": "app:service"}])
        self.assertEqual(anr_evidence({}, guest), {})

    def test_strict_boot_health(self):
        self.assertFalse(any(guest_health({"system_server_wtf": 2}, "I am_wtf : warning").values()))
        for tags, log in [({"system_app_crash": 1}, ""), ({"system_server_watchdog": 1}, ""),
                          ({}, "I am_process_start_timeout: [0,501,10071,app]"),
                          ({}, "E AndroidRuntime: FATAL EXCEPTION: main"),
                          ({}, "I am_crash : [0,500,com.android.systemui]")]:
            self.assertTrue(any(guest_health(tags, log).values()))

    def test_package_change_is_not_an_anr(self):
        self.assertEqual(anr_evidence({"system_server_wtf": 3},
                                      "I am_kill : [0,1442,com.android.nfc,0,change com.android.nfc]"), {})


if __name__ == "__main__":
    unittest.main()
