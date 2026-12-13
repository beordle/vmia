"""Exercise the desktop probe without starting a guest."""
import json
from pathlib import Path
from types import SimpleNamespace
import subprocess
import unittest
from unittest.mock import Mock, patch

import claude_desktop_frame as claude
import darwin_account_events as setup
import darwin_desktop as desktop
import darwin_vp_report as vp


LOGIN = "(system/com.apple.loginwindow.DEF [7]) <Notice>: Successfully spawned loginwindow[7] because ipc"

AGENT = ("(system/com.apple.security.agent.login.ABC [17]) <Notice>: "
         "Successfully spawned SecurityAgent[17] because ipc")


class ClaudeWorkerTests(unittest.TestCase):
    crash = b"=== VMIA DARWIN CRASH sig=5 comm=Claude Helper (Renderer) ===\n"
    last = b"    RING[-1] workq_kernreturn(368)(0x100,0x1234) = 0 (177us) pc=0x5678\n"
    receipt = b"      KEVENT_ERROR filter=-17 flags=0x4007 fflags=0x1 errno=14\n"
    guard = b"      WORKLOOP_GUARD readable=4/8 cause=no-read-permission\n"

    def test_guard_receipt(self):
        with self.assertRaises(ValueError) as failure:
            claude.check_worker(self.crash + self.last + self.receipt + self.guard)
        message = str(failure.exception)
        self.assertIn("Renderer, last syscall workq_kernreturn(368)", message)
        self.assertIn("errno=14, WORKLOOP_GUARD readable=4/8 cause=no-read-permission", message)
        self.assertNotIn("0x1234", message)

    def test_failed_return_before_inspect(self):
        report = self.crash + self.last.replace(b" = 0 ", b" = -14 ") + b"=== VMIA DARWIN INSPECT ===\n"
        with self.assertRaisesRegex(ValueError, r"workq_kernreturn\(368\) returned -14"):
            claude.check_worker(report)

    def test_copy_fault(self):
        with self.assertRaisesRegex(ValueError, "KEVENT_FAULT stage=change-read"):
            claude.check_worker(self.crash + self.last + b"      KEVENT_FAULT stage=change-read\n")

    def test_ignore_earlier_and_sibling_errors(self):
        earlier = self.last.replace(b"[-1]", b"[-2]") + self.receipt
        sibling = b"=== VMIA DARWIN INSPECT ===\n" + self.last + self.receipt + self.guard
        for report in (self.crash, self.crash + earlier + self.last):
            with self.assertRaises(ValueError) as failure:
                claude.check_worker(report + sibling)
            self.assertNotIn("KEVENT", str(failure.exception))

    def test_policy_errors_in_both_logs(self):
        claude.check_task_policy(b"ordinary output", "no errors")
        for flavor in ("TASK_CATEGORY_POLICY", "TASK_SUPPRESSION_POLICY"):
            error = f"task_policy_set {flavor}: (os/kern) invalid argument (4)"
            for worker, main in ((error.encode(), ""), (b"", error)):
                with self.assertRaisesRegex(ValueError, flavor):
                    claude.check_task_policy(worker, main)

    def test_worker_status(self):
        claude.check_worker(b"ordinary output\n")
        for log in (b"", b"translated ARM64 stopped", b"VMIA DARWIN CRASH"):
            with self.assertRaises(ValueError):
                claude.check_worker(log)


class ClaudeCertificateTests(unittest.TestCase):
    fork = "[system-certificates] worker forked\n"
    done = "System CA prewarm finished in 867ms\n"

    def test_prewarm(self):
        with patch("builtins.print") as output:
            claude.check_ca_worker(self.fork + self.done)
            self.assertIn("867ms", output.call_args.args[0])

    def test_fallback_can_also_finish(self):
        for error in ("[system-certificates] worker exited (1)", "[systemCAs] no worker answered",
                      "Error: open EIO"):
            with self.subTest(error=error), self.assertRaises(ValueError):
                claude.check_ca_worker(self.fork + error + "\n" + self.done)

    def test_incomplete_or_repeated_launch(self):
        for log in (self.done, self.done + self.fork, self.fork, self.fork * 2 + self.done):
            with self.subTest(log=log), self.assertRaises(ValueError):
                claude.check_ca_worker(log)


class AccountEventTests(unittest.TestCase):
    @staticmethod
    def event(fmt, process="opendirectoryd"):
        return json.dumps({"processImagePath": "/usr/libexec/" + process,
                           "formatString": fmt, "eventMessage": "private test data"})

    def setUp(self):
        self.create = self.event("%{public}s ODNodeCreateRecord request, NodeID: %@")
        self.change = self.event("%{public}s ODRecordChangePassword request, NodeID: %@")
        self.failure = self.event("Failed creating new AKS verifier for %@: 0x%x")

    def test_record_and_home_are_insufficient(self):
        home = self.event("Creating home directory at %@", "sysadminctl")
        for events in ([], [self.create], [self.change, self.create], [self.create, home]):
            with self.assertRaisesRegex(RuntimeError, "Incomplete"):
                setup.check_events(events)

    def test_first_failure_survives_later_requests(self):
        with self.assertRaisesRegex(RuntimeError, "AKS verifier") as caught:
            setup.check_events([self.create, self.change, self.failure,
                                self.event("Change password failed with %d"), self.change])
        self.assertNotIn("private test data", str(caught.exception))

    def test_other_setup_failures(self):
        for message, stage in (("Failed creating first unlock record %@", "unlock record"),
                               ("Change password failed with %d", "account password")):
            with self.assertRaisesRegex(RuntimeError, stage):
                setup.check_events([self.create, self.change, self.event(message)])

    def test_sep_failure_without_verifier_diagnostic(self):
        failed = "Failed to add or update SEP credential for %@"
        setup.check_events([self.create, self.change, self.event("Adding SEP credential for %@"),
                            self.event(failed, "other")])
        with self.assertRaisesRegex(RuntimeError, "SEP credential") as caught:
            setup.check_events([self.create, self.change, self.event(failed)])
        self.assertNotIn("private test data", str(caught.exception))

    def test_only_guest_directory_templates_in_order(self):
        setup.check_events(["header", "null", self.failure, self.create, self.change,
                            self.event("Change password failed with %d", "other"), "footer"])


class VirtualPlatformTests(unittest.TestCase):
    # Synthetic macOS VP topology. No authentication records or guest identifiers.
    services = [
        "IOPlatformExpertDevice AppleVirtualPlatformARM=1",
        "IOResources IOKit=1",
        "AppleKeyStore present=1 driver=com.apple.driver.AppleVPKeyStore parent_IOResources=1 provider_match=1",
        "AppleCredentialManager present=1 driver=com.apple.driver.AppleVPCredentialManager parent_IOResources=1 provider_match=1",
        "AppleVirtualPlatformARMPE present=1 driver=com.apple.driver.AppleVirtualPlatform parent_IOPlatformExpertDevice=1 provider_match=1",
    ]

    def test_client_misses_follow_the_inspected_process(self):
        header = "=== VMIA DARWIN INSPECT host_pid=31 guest_pid=7 comm=keybagd cache=0x3000000000 ==="
        missed = "  IOKIT_NO_MATCH class=AppleKeyStore count=4"
        foreign = header.replace("keybagd", "other")
        self.assertEqual(vp.clients([missed, header, foreign, missed])[0], 2)
        self.assertEqual(vp.clients([header, missed.replace("AppleKeyStore", "AppleKeyStoreTest")])[0], 2)
        self.assertEqual(vp.clients([header, missed, header])[0], 2)
        status, details = vp.clients([header, missed, "private data", foreign])
        self.assertEqual(status, 1)
        self.assertIn("keybagd -> AppleKeyStore  lookup missed", details)
        self.assertNotIn("private", str(details))
        self.assertNotIn("0x", str(details))

    def test_boot_stages_are_distinct(self):
        lines = ["Kext com.apple.driver.AppleVirtualPlatform is already loaded.",
                 "Kext com.apple.driver.AppleVPCredentialManager is now started.",
                 "Kext com.apple.driver.AppleVPCredentialManager registered class AppleCredentialManager.",
                 "Kext com.apple.driver.AppleVPKeyStore registered class AppleKeyStoreUserClient.",
                 "Kext com.apple.driver.AppleVPKeyStore successfully resolved dependencies."]
        self.assertEqual(vp.boot(lines)[0], 2)
        lines.append("Kext com.apple.driver.AppleVPKeyStore is now started.")
        self.assertEqual(vp.boot(lines)[0], 2)
        lines.append("Kext com.apple.driver.AppleVPKeyStore registered class AppleKeyStore.")
        self.assertEqual(vp.boot(lines)[0], 0)
        self.assertEqual(vp.services(lines)[0], 2)

    def test_virtual_services_do_not_require_physical_sep(self):
        self.assertEqual(vp.services(self.services)[0], 0)
        self.assertEqual(vp.boot(self.services)[0], 2)

    def test_physical_driver_is_not_a_vp_provider(self):
        lines = self.services.copy()
        lines[2] = lines[2].replace("AppleVPKeyStore", "AppleSEPKeyStore")
        self.assertEqual(vp.services(lines)[0], 1)

    def test_provider_requires_matching_parent_and_resource(self):
        for index, field in [(0, "AppleVirtualPlatformARM"), (1, "IOKit"), (2, "provider_match"),
                             (3, "parent_IOResources"), (4, "present")]:
            lines = self.services.copy()
            lines[index] = lines[index].replace(field + "=1", field + "=0")
            with self.subTest(field=field):
                self.assertEqual(vp.services(lines)[0], 1)

    def test_incomplete_or_mixed_captures(self):
        for lines in ([], self.services[:-1], self.services * 2,
                      ["IOPlatformExpertDevice AppleVirtualPlatformARM=2"] + self.services[1:],
                      ["IOPlatformExpertDevice AppleVirtualPlatformARM=1 AppleVirtualPlatformARM=0"] + self.services[1:],
                      self.services[:2] + ["AppleKeyStore present=1"] + self.services[3:],
                      [line.replace("com.apple.driver.AppleVPKeyStore", "-") for line in self.services]):
            self.assertEqual(vp.services(lines)[0], 2)
        self.assertNotIn("private data", str(vp.services(["private data"] + self.services)))


class DesktopTests(unittest.TestCase):
    def test_login_label(self):
        self.assertEqual(desktop.spawned_service(AGENT, "com.apple.security.agent.login", "SecurityAgent"),
                         "system/com.apple.security.agent.login.ABC")
        with self.assertRaises(RuntimeError):
            desktop.spawned_service(LOGIN, "com.apple.security.agent.login", "SecurityAgent")

    def test_latest_loginwindow(self):
        history = "\n".join([LOGIN, LOGIN.replace("DEF", "NEW"), LOGIN.replace("Successfully", "Never")])
        self.assertEqual(desktop.spawned_service(history, "com.apple.loginwindow", "loginwindow"),
                         "system/com.apple.loginwindow.NEW")

    def test_restarted_service(self):
        with self.assertRaisesRegex(RuntimeError, "started 2 times"):
            desktop.service_pid("\tstate = running\n\tpid = 13\n\truns = 2\n", "opendirectoryd")

    def test_first_directory_failure_before_login(self):
        history = ("(system/com.apple.opendirectoryd [73]) <Notice>: exited due to SIGSEGV, ran for 0ms\n"
                   "(system/com.apple.opendirectoryd [3229]) <Notice>: exited due to exit(133), ran for 0ms")
        with self.assertRaisesRegex(RuntimeError, "opendirectoryd exited due to SIGSEGV"):
            desktop.check_service_exits(history, 501)
        with self.assertRaisesRegex(RuntimeError, r"exit\(133\)"):
            desktop.check_service_exits(history.splitlines()[1], 501)

    def test_system_service_startup_failure_before_login(self):
        # An on-demand daemon may normally exit idle. A replacement PID
        # must not obscure the original startup failure.
        for label in ("filesystems.fskitd", "diskarbitrationd", "storagekitd", "metadata.mds"):
            service = "system/com.apple." + label
            history = (f"({service} [300]) <Notice>: exited due to exit(1), ran for 0ms\n"
                       f"({service} [783]) <Notice>: Successfully spawned worker[783] because ipc")
            with self.assertRaises(RuntimeError) as failure:
                desktop.check_service_exits(history, 501)
            self.assertIn(service + " exited due to exit(1)", str(failure.exception))
            desktop.check_service_exits(history.replace("exit(1)", "exit(0)"), 501)

    def test_filter_guest_service_exits(self):
        desktop.check_service_exits("(gui/502/com.apple.Finder [7]) exited due to SIGSEGV", 501)
        desktop.check_service_exits("(system/com.apple.loginwindow.X [7]) exited due to exit(0)", 501)
        with self.assertRaisesRegex(RuntimeError, "loginwindow.X exited due to SIGABRT"):
            desktop.check_service_exits("(system/com.apple.loginwindow.X [7]) exited due to SIGABRT", 501)

    def test_guest_home(self):
        record = "NFSHomeDirectory: /Users/Test User\nUniqueID: 502\nPrimaryGroupID: 20\n"
        command = Mock(side_effect=["502\n", record, "502 Directory\n", "", "", "", "", ""])
        with patch("builtins.print"):
            desktop.check_account(command, "vmuitest", 502, 20)
        self.assertEqual(command.call_args_list[2].args,
                         ("exec-darwin", "--user", "502:20", "/usr/bin/stat", "-f", "%u %HT", "/Users/Test User"))
        self.assertEqual([call.args[-2] for call in command.call_args_list[3:7]], ["-w", "-x", "-d", "-d"])
        self.assertEqual(command.call_args_list[5].args[-1], "/Users/Test User/Desktop")
        self.assertEqual(command.call_args_list[6].args[-1], "/Users/Test User/Library")
        self.assertEqual(command.call_args_list[7].args,
                         ("exec-darwin", "--user", "502:20", "/usr/bin/mdfind", "-onlyin",
                          "/Users/Test User", 'kMDItemFSName == "vmia-test-absent"'))

    def test_spotlight_crash_after_successful_search(self):
        history = "(system/com.apple.metadata.mds [59]) <Notice>: exited due to exit(133), ran for 0ms"
        with self.assertRaisesRegex(RuntimeError, r"metadata.mds exited due to exit\(133\)"):
            desktop.check_service_exits(history, 503)

    def test_empty_home_after_template_failure(self):
        record = "UniqueID: 502\nPrimaryGroupID: 20\nNFSHomeDirectory: /Users/vmuitest\n"
        command = Mock(side_effect=["502", record, "502 Directory", "", "", RuntimeError("missing Desktop")])
        with self.assertRaisesRegex(RuntimeError, "missing Desktop"):
            desktop.check_account(command, "vmuitest", 502, 20)

    def test_partial_account(self):
        record = "UniqueID: 502\nPrimaryGroupID: 20\nNFSHomeDirectory: /Users/vmuitest\n"
        for responses in (["501"], ["502", record.replace("20", "80")], ["502", "UniqueID: 502"],
                          ["502", record, RuntimeError("ENOENT")], ["502", record, "0 Directory"],
                          ["502", record, "502 Regular File"], ["502", record, "502 Directory", RuntimeError("EACCES")]):
            with self.subTest(responses=responses), self.assertRaises(RuntimeError):
                desktop.check_account(Mock(side_effect=responses), "vmuitest", 502, 20)

    def test_black_and_cursor_frames(self):
        for pixels in (0, 66):
            with self.assertRaises(RuntimeError):
                desktop.check_frame(f"frame serial=1 1280x720 stride=5120 nonblack={pixels}")

    def run_probe(self, second_finder=23, open_status=0, gui_status=0, stage="desktop", domains=()):
        args = SimpleNamespace(vm="vmia", control=Path("control"), upper=Path("upper"), stage=stage,
                               uid=501, gid=20, account=None, folder="/Users/vmia", timeout=2, observe=1, frame=Path("frame"))
        pids = iter([1, 2, 7, 17] * 2 if stage == "login" else [1, 2, 7, 23, 24, 1, 2, 7, second_finder, 24])
        calls = []

        def guest(cmd, **kwargs):
            calls.append(cmd)
            if gui_status and "gui/501/com.apple.Finder" in cmd:
                return subprocess.CompletedProcess(cmd, gui_status, "Could not print domain")
            if cmd[-1] in ("gui/501", "user/501"):
                return subprocess.CompletedProcess(cmd, 0 if cmd[-1] in domains else 125, "")
            if "/usr/bin/open" in cmd:
                return subprocess.CompletedProcess(cmd, open_status, "")
            if cmd[1] == "trace-darwin":
                return subprocess.CompletedProcess(cmd, 0, "1280x720 stride=5120 nonblack=921557")
            return subprocess.CompletedProcess(cmd, 0, f"\tpid = {next(pids)}\n\tstate = running\n")

        with patch.object(Path, "is_socket", return_value=True), patch.object(Path, "read_text", return_value=LOGIN + "\n" + AGENT), \
             patch.object(desktop.time, "sleep"), patch.object(subprocess, "run", side_effect=guest), patch("builtins.print"):
            desktop.check(args)
        return calls

    def test_desktop_requires_gui_and_open(self):
        calls = self.run_probe()
        self.assertIn("system/com.apple.loginwindow.DEF", calls[2])
        self.assertIn("gui/501/com.apple.Finder", calls[3])
        self.assertIn("gui/501/com.apple.Dock.agent", calls[4])
        self.assertIn("/usr/bin/open", calls[5])
        self.assertEqual(calls[-1][1:3], ["trace-darwin", "screen"])
        with self.assertRaisesRegex(RuntimeError, "exited 1"):
            self.run_probe(open_status=1)

    def test_missing_gui_domain(self):
        with self.assertRaisesRegex(RuntimeError, "gui/501/com.apple.Finder exited 125"):
            self.run_probe(gui_status=125)

    def test_background_user_does_not_count_as_login(self):
        with self.assertRaisesRegex(RuntimeError, "Only user/501 is available"):
            self.run_probe(gui_status=125, domains=("user/501",))

    def test_gui_without_finder(self):
        with self.assertRaisesRegex(RuntimeError, "gui/501 is available but gui/501/com.apple.Finder"):
            self.run_probe(gui_status=125, domains=("user/501", "gui/501"))

    def test_login_probe(self):
        calls = self.run_probe(stage="login")
        self.assertEqual(calls[3][-1], "system/com.apple.security.agent.login.ABC")
        self.assertEqual(calls[:4], calls[4:8])
        self.assertEqual(calls[8][1], "trace-darwin")

    def test_finder_relaunch(self):
        with self.assertRaisesRegex(RuntimeError, "Finder restarted"):
            self.run_probe(second_finder=25)


if __name__ == "__main__":
    unittest.main()
