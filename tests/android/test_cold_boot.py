"""Host-only checks for the evidence retained by ReDroid cold boots."""
import unittest

from cold_boot import anr_evidence, process_start_timeouts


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

    def test_package_change_is_not_an_anr(self):
        self.assertEqual(anr_evidence({"system_server_wtf": 3},
                                      "I am_kill : [0,1442,com.android.nfc,0,change com.android.nfc]"), {})


if __name__ == "__main__":
    unittest.main()
