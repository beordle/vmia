"""Offline checks for launchd_sim events during Settings icon requests."""
from pathlib import Path
import struct
import tempfile
import unittest
from uuid import UUID

from ios_icon_agent import (GENERAL_HEADER_DESCRIPTOR, ROW_DIGESTS, cached_bitmap, check_icon_agent,
                            check_registration, check_relaunch, check_row_readback, check_settings_cache,
                            match_header, match_rows)


def event(pid, status):
    return f"(user/0/com.apple.iconservices.iconservicesagent [{pid}]) <Notice>: {status}"


class SettingsCacheTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.directory = Path(tmp.name)
        self.index = self.directory / "store.index"
        self.files = {}
        entries = bytearray()
        for number, (name, size) in enumerate([("gear", 60), ("gear", 29), ("accessibility", 29)]):
            digest = ROW_DIGESTS[name].bytes
            uid = UUID(int=number + 10)
            entry = bytearray(152)
            entry[:16] = entry[28:44] = digest
            struct.pack_into("<ddI", entry, 52, size, size, 3)
            entry[72:88] = UUID("32AFEB06-1183-3764-B197-7B175B199D11").bytes
            entry[88:104] = uid.bytes
            entries.extend(entry)
            if size != 29:
                continue
            path = self.directory / (str(uid).upper() + ".isdata")
            self.files[name] = path
            header = struct.pack("<4Iff24x", 9, 87 * 87 * 4, 0, 3, 29, 29)
            color = (0, 0, 0, 255) if name == "gear" else (255, 0, 0, 255)
            path.write_bytes(header + (bytes(color) * 43 + bytes([255] * 4) * 44) * 87)
        self.index.write_bytes(entries)

    def test_two_icons_and_another_size(self):
        result = check_settings_cache(self.directory)
        self.assertEqual(result["gear"], (3969, 255, 0))
        self.assertEqual(result["accessibility"], (3969, 255, 1953))

    def relaunch_events(self):
        agent = "iconservicesagent[13:47] [default] "
        start = "Successfully spawned Preferences[20]"
        return [event(13, "service state: running"), agent + "Resetting icon cache ...", start, start,
                *(agent + "ADDING_NEW_STORE_ENTRY with UUID: " + p.stem for p in self.files.values()),
                *(agent + "ADDED_INDEX_ITEM: " + str(uid).upper() for uid in ROW_DIGESTS.values()),
                "Successfully spawned Preferences[21]"]

    def test_relaunch_after_interleaved_writes_and_duplicate_notices(self):
        self.assertEqual(check_relaunch(self.relaunch_events(), self.directory), ("13", "20", "21"))

    def test_relaunch_requires_both_row_uuids_and_completed_writes(self):
        lines = self.relaunch_events()
        header = lines[4].replace(self.files["gear"].stem, str(UUID(int=10)).upper())
        for trace in (lines[:4] + [header] + lines[5:], lines[:-2] + lines[-2:][::-1]):
            with self.subTest(trace=trace), self.assertRaisesRegex(RuntimeError, "before relaunch"):
                check_relaunch(trace, self.directory)

    def test_reset_or_service_restart_invalidates_relaunch(self):
        lines = self.relaunch_events()
        for record in (lines[1], lines[1].replace("13:47", "14:47"),
                       event(13, "exited due to exit(0)"), event(14, "service state: running")):
            with self.subTest(record=record), self.assertRaisesRegex(RuntimeError, "cache reset|service changed"):
                check_relaunch(lines[:-1] + [record, lines[-1]], self.directory)

    def test_cannot_substitute_navigation_for_a_second_process(self):
        lines = self.relaunch_events()
        with self.assertRaisesRegex(RuntimeError, "two distinct"):
            check_relaunch(lines[:-1], self.directory)

    def test_full_client_readback(self):
        file = self.directory / "rows.raw"
        gear, access = (self.files[name].read_bytes()[48:] for name in ("gear", "accessibility"))
        file.write_bytes(gear + access)
        check_row_readback(self.directory, file)
        for images, reason in ((access + gear, "gear"), (gear + access[:-1], "accessibility"),
                               (gear + access + b"x", "trailing"), (b"x" + gear[1:] + access, "gear")):
            with self.subTest(reason=reason):
                file.write_bytes(images)
                with self.assertRaisesRegex(RuntimeError, reason):
                    check_row_readback(self.directory, file)

    def test_default_descriptor_does_not_prove_settings_cache_hit(self):
        entries = bytearray(self.index.read_bytes())
        entries[152+72:152+88] = UUID("9E1D8C88-D314-329D-BE0F-1D262142B74B").bytes
        self.index.write_bytes(entries)
        with self.assertRaisesRegex(RuntimeError, "gear: .*found 0"):
            check_settings_cache(self.directory)

    def test_same_size_different_descriptor_is_not_ambiguous(self):
        entries = self.index.read_bytes()
        other = bytearray(entries[152:304])
        other[72:88] = UUID("9E1D8C88-D314-329D-BE0F-1D262142B74B").bytes
        other[88:104] = UUID(int=99).bytes
        self.index.write_bytes(other + entries)
        self.assertIn("gear", check_settings_cache(self.directory))

    def test_same_placeholder(self):
        self.files["gear"].write_bytes(self.files["accessibility"].read_bytes())
        with self.assertRaisesRegex(RuntimeError, "identical"):
            check_settings_cache(self.directory)

    def test_incomplete_bitmap(self):
        self.files["gear"].write_bytes(b"short")
        with self.assertRaisesRegex(RuntimeError, "truncated"):
            check_settings_cache(self.directory)

    def test_transparent_center(self):
        path = self.files["gear"]
        path.write_bytes(path.read_bytes()[:48] + bytes(87 * 87 * 4))
        with self.assertRaisesRegex(RuntimeError, "insufficient"):
            check_settings_cache(self.directory)

    def test_wrong_size_only(self):
        self.index.write_bytes(self.index.read_bytes()[:152])
        with self.assertRaisesRegex(RuntimeError, "found 0"):
            check_settings_cache(self.directory)

    def test_header_requires_its_own_descriptor_and_bitmap(self):
        index = bytearray(self.index.read_bytes())
        with self.assertRaisesRegex(RuntimeError, "60 pt cache entry"):
            cached_bitmap(index, self.directory, "gear", header=True)
        index[72:88] = GENERAL_HEADER_DESCRIPTOR.bytes
        index = bytes(index)
        uid = UUID(bytes=index[88:104])
        path = self.directory / (str(uid).upper() + ".isdata")
        path.write_bytes(self.files["gear"].read_bytes())
        with self.assertRaisesRegex(RuntimeError, "truncated"):
            cached_bitmap(index, self.directory, "gear", header=True)
        pixels = (bytes([0, 0, 0, 255]) * 90 + bytes([255] * 4) * 90) * 180
        path.write_bytes(struct.pack("<4Iff24x", 9, len(pixels), 0, 3, 60, 60) + pixels)
        self.assertEqual(cached_bitmap(index, self.directory, "gear", header=True), pixels)
        self.assertEqual(cached_bitmap(index, self.directory, "gear"), self.files["gear"].read_bytes()[48:])

    def test_header_rejects_placeholder_and_wrong_artwork(self):
        pixels = (bytes([0, 0, 0, 255]) * 90 + bytes([255] * 4) * 90) * 180
        sample = ([130] * 20 + [235] * 20) * 40
        self.assertGreater(match_header(pixels, sample), 0.99)
        with self.assertRaisesRegex(RuntimeError, "no icon detail"):
            match_header(pixels, [225] * 1600)
        with self.assertRaisesRegex(RuntimeError, "weak match"):
            match_header(pixels, [130] * 800 + [235] * 800)


class GeneralImageTest(unittest.TestCase):
    def setUp(self):
        # Independent half-plane patterns at the two resolutions. Vary the
        # contrast to exercise correlation rather than exact color equality.
        self.rows = {}
        self.visible = {}
        for axis in ("horizontal", "vertical"):
            def mask(x, y, side):
                return (y if axis == "horizontal" else x) < side // 2

            self.rows[axis] = b"".join(bytes((0, 220 if mask(x, y, 63) else 60, 0, 255))
                                       for y in range(63) for x in range(63))
            self.visible[axis] = [bytes(180 if mask(x, y, 16) else 80 for y in range(16) for x in range(16))]

    def test_recognizes_distinct_rows(self):
        scores = match_rows(self.rows, self.visible)
        self.assertEqual(len(scores), 2)
        self.assertGreater(min(scores.values()), 0.95)

    def test_rejects_swapped_images_with_detail(self):
        self.visible["horizontal"], self.visible["vertical"] = self.visible["vertical"], self.visible["horizontal"]
        with self.assertRaisesRegex(RuntimeError, "horizontal: .*best vertical"):
            match_rows(self.rows, self.visible)

    def test_rejects_ambiguous_match(self):
        self.rows["vertical"] = self.rows["horizontal"]
        with self.assertRaisesRegex(RuntimeError, "ambiguous"):
            match_rows(self.rows, self.visible)

    def test_rejects_placeholder_and_missing_row(self):
        self.visible["horizontal"] = [bytes([224, 226] * 128)]
        with self.assertRaisesRegex(RuntimeError, "no icon detail"):
            match_rows(self.rows, self.visible)
        del self.visible["horizontal"]
        with self.assertRaisesRegex(RuntimeError, "same set"):
            match_rows(self.rows, self.visible)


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
