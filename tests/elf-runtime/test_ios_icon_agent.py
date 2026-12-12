"""Offline checks for launchd_sim events during Settings icon requests."""
import unittest

from ios_icon_agent import check_icon_agent


def event(pid, status):
    return f"(user/0/com.apple.iconservices.iconservicesagent [{pid}]) <Notice>: {status}"


class IconAgentTest(unittest.TestCase):
    def test_normal_exit(self):
        check_icon_agent([event(13, "service state: running"),
                          event(13, "exited due to exit(0), ran for 0ms")])

    def test_queued_job_is_not_a_running_service(self):
        with self.assertRaisesRegex(RuntimeError, "has no recorded running event"):
            check_icon_agent([event(13, "service state: spawning")])

    def test_spawn_error_precedes_proxy_exit(self):
        events = [event(12, "Service could not initialize: posix_spawn(iconservicesagent), error 0x2d"),
                  event(12, "exited due to exit(78), ran for 0ms")]
        with self.assertRaisesRegex(RuntimeError, "posix_spawn.*0x2d"):
            check_icon_agent(events)

    def test_restart_and_client_success_do_not_hide_abort(self):
        lookup = "failed lookup: name = com.apple.containermanagerd.system, requestor = iconservicesage[13]"
        events = [
            event(13, "service state: running"),
            "failed lookup: name = earlier, requestor = iconservicesagent[9]",
            lookup, lookup,
            event(13, "exited due to SIGABRT, ran for 0ms"),
            "failed lookup: name = com.apple.lsd.mapdb, requestor = ios-metal[8]",
            event(18, "service state: running"),
            "(user/0/com.vmia.test [8]) <Notice>: exited due to exit(0), ran for 0ms",
        ]
        with self.assertRaisesRegex(RuntimeError, "SIGABRT") as result:
            check_icon_agent(events)
        message = str(result.exception)
        self.assertEqual(message.count("com.apple.containermanagerd.system"), 1)
        self.assertNotIn("earlier", message)
        self.assertNotIn("lsd.mapdb", message)


if __name__ == "__main__":
    unittest.main()
