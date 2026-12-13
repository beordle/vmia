"""Offline checks for launchd_sim events during Settings icon requests."""
import unittest

from ios_icon_agent import check_icon_agent, check_registration


def event(pid, status):
    return f"(user/0/com.apple.iconservices.iconservicesagent [{pid}]) <Notice>: {status}"


class RegistrationTest(unittest.TestCase):
    start = "lsd[12:12] [appinstallation] #LSDatabaseBuilder Seeding database with UID: 0, EUID 0"
    system = "lsd[12:25] [appinstallation] Saved system content database to file:///system.csstore"
    session = "lsd[12:25] [db] _LSSessionSave: saved database for session LSSessionKey(system: 0 uid: 0)"
    partial = "lsd[12:25] [appinstallation] #LSDatabaseBuilder MobileInstallation reported PartialResultsReturned = YES"
    end = "lsd[12:25] [default] [12]: LSDatabaseBuilder: posting LSNotificationDatabaseSeedingComplete for UID 0"
    rebuild = "lsd[12:26] [db] Database seeding is incomplete, need to rebuild"

    def test_clean_registration(self):
        check_registration([self.start, self.system, self.session, self.end])

    def test_partial_registration_also_posts_completion(self):
        with self.assertRaisesRegex(RuntimeError, "PartialResultsReturned"):
            check_registration([self.start, self.system, self.partial, self.session, self.end, self.rebuild])
        with self.assertRaisesRegex(RuntimeError, "need to rebuild"):
            check_registration([self.start, self.system, self.session, self.end, self.rebuild])

    def test_failed_database_replacement_also_posts_completion(self):
        for message in ("could not write out system content database!", "Failed to save database to file:///db",
                        "_LSSessionSave: error saving database for session"):
            failed = f"lsd[12:25] [db] {message} Error Domain=NSCocoaErrorDomain Code=512"
            with self.subTest(message=message), self.assertRaisesRegex(RuntimeError, "Code=512"):
                check_registration([self.start, failed, self.end])

    def test_registration_progress_is_insufficient(self):
        for lines in ([self.end], [self.start, "lsd[12:26] Preferences: registered app bundle"],
                      [self.start, self.system, self.end], [self.start, self.session, self.end],
                      [self.start, self.system, self.session, self.end.replace("lsd[12:", "lsd[13:")],
                      [self.start, self.system, self.session, self.end, self.start, self.end]):
            with self.subTest(lines=lines), self.assertRaisesRegex(RuntimeError, "no completed"):
                check_registration(lines)

    def test_rebuild_can_recover(self):
        check_registration([self.start, self.partial, self.end, self.start, self.system, self.session, self.end])


class IconAgentTest(unittest.TestCase):
    def test_normal_exit(self):
        check_icon_agent([event(13, "service state: running"),
                          event(13, "exited due to exit(0), ran for 0ms")])

    def test_registered_request_requires_both_services(self):
        agent = event(12, "service state: running")
        lsd = "(user/0/com.apple.lsd [13]) <Notice>: service state: running"
        check_icon_agent([lsd, agent], require_lsd=True)
        with self.assertRaisesRegex(RuntimeError, "lsd has no recorded"):
            check_icon_agent([agent, "com.apple.Preferences/Unknown Persona: registered app bundle"],
                             require_lsd=True)
        with self.assertRaisesRegex(RuntimeError, "SIGABRT"):
            check_icon_agent([lsd, "(user/0/com.apple.lsd [13]) <Notice>: exited due to SIGABRT", agent, lsd],
                             require_lsd=True)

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
