"""Offline regression tests for the two Settings round trips."""
import contextlib
import io
import struct
import unittest

from ios_navigation import check, general_dispatch, measure


class GeneralDispatchTest(unittest.TestCase):
    def setUp(self):
        self.appear = ("2026-12-13 14:15:00.100+0800 Preferences[7:7] [Navigation] "
                       "PSGGeneralController: viewDidAppear: window of viewIfLoaded: <UIWindow: 0x12;")
        self.event = ("2026-12-13 14:15:02.300+0800 Preferences[7:7] [EventDispatch] "
                      "Sending UIEvent type: 0; subtype: 0; to window: <UIWindow: 0x12>")
        self.leave = ("2026-12-13 14:15:03.100+0800 Preferences[7:7] [Navigation] "
                      "PSGGeneralController: viewWillDisappear: Was called")
        self.trace = [self.appear, self.event, self.event.replace(".300", ".380")]

    def report(self, lines):
        return general_dispatch(lines, "14:15:02", "14:15:04")

    def test_dispatch_delay_uses_last_appearance_of_reopened_page(self):
        self.assertIn("2.200 s after viewDidAppear", self.report(self.trace))
        previous = [self.appear, self.leave.replace("03.100", "00.800")]
        reopened = self.appear.replace("00.100", "01.750")
        self.assertIn("0.550 s after viewDidAppear", self.report(previous + [reopened] + self.trace[1:]))
        with self.assertRaisesRegex(ValueError, "out-of-order"):
            self.report([self.appear, self.trace[2], self.trace[1]])

    def test_gesture_state_change_does_not_cancel_two_window_dispatches(self):
        decision = (self.event.split("Sending UIEvent")[0] + "Evaluating dispatch of UIEvent: 0x7; "
                    "type: 0; subtype: 0; backing type: 11; shouldSend: 1; ignoreInteractionEvents: 0, "
                    "systemGestureStateChange: 0")
        gesture = decision.replace(".300", ".400").replace("shouldSend: 1", "shouldSend: 0")[:-1] + "1"
        trace = [self.appear, decision + "2026-12-13 14:15:02.310+0800 Other[9:1]", self.event,
                 decision.replace(".300", ".360"), self.trace[2]]
        self.assertIn("UIKit allowed both dispatches, then a suppressed gesture", self.report(trace + [gesture]))
        self.assertIn("UIKit allowed both dispatches", self.report(trace))
        for bad in (decision[:-1], decision.replace("ignoreInteractionEvents: 0", "ignoreInteractionEvents: 1"),
                    decision.replace("[7:7]", "[8:8]"), gesture, decision.replace(".300", ".500")):
            with self.subTest(bad=bad):
                self.assertNotIn("UIKit allowed", self.report([self.appear, bad] + trace[2:]))

    def bridge(self, *messages):
        prefix = "2026-12-13 14:15:00.050+0800 Preferences[7:7] [View Controller Bridge] "
        return [prefix + message for message in messages]

    def proxy(self, session):
        return self.bridge(
            "Copying toolbarItems from <PSGGeneralController 0x1: navItem <UINavigationItem: 0x2>",
            f"Created UINavigationItemProxySession ObjectIdentifier({session}) "
            "(from: ObjectIdentifier(0x0002), to: ObjectIdentifier(0x003)).")

    item = "Update Navigation Item for <UINavigationItem: 0x3> title='General' style=navigator "
    before = item + "largeTitleDisplayMode=never"
    after = item + "leftItemsSupplementBackButton largeTitleDisplayMode=never"

    def test_only_updates_for_this_general_proxy_before_tap(self):
        logs = self.proxy("0x4") + self.bridge(self.before, self.after.replace("0x3", "0x5"),
                                               self.after.replace("General", "About"))
        other = self.bridge(self.after)[0].replace("[7:7]", "[8:8]")
        during = self.bridge(self.after)[0].replace("00.050", "02.400")
        report = self.report(logs + [other] + self.trace + [during])
        self.assertIn("General proxy 0x4 to 0x3", report)
        self.assertTrue(report.endswith("leftItemsSupplementBackButton unlisted"))

    def test_nested_about_does_not_replace_general_proxy(self):
        logs = self.proxy("0x4") + self.bridge(
            self.before, "Created UINavigationItemProxySession ObjectIdentifier(0x9) "
            "(from: ObjectIdentifier(0x6), to: ObjectIdentifier(0x7)).",
            self.after, "Teardown UINavigationItemProxySession ObjectIdentifier(0x9).", self.after)
        self.assertTrue(self.report(logs + self.trace).endswith("unlisted -> listed"))

    def test_reused_target_does_not_carry_over_old_state(self):
        logs = self.proxy("0x4") + self.bridge(self.after, "Teardown UINavigationItemProxySession ObjectIdentifier(0x4).")
        self.assertNotIn("General proxy", self.report(logs + self.trace))
        logs += self.proxy("0x5") + self.bridge(self.before)
        self.assertTrue(self.report(logs + self.trace).endswith("proxy 0x5 to 0x3, leftItemsSupplementBackButton unlisted"))

    def test_incomplete_bridge_is_not_negative_evidence(self):
        for messages in ([self.item], [self.after, "Initializing PSGGeneralController."]):
            self.assertNotIn("General proxy", self.report(self.proxy("0x4") + self.bridge(*messages) + self.trace))

    def test_general_item_before_and_after_proxy_creation(self):
        init, first, last = self.bridge("Initializing PSGGeneralController.", self.after, self.before)
        first += (" standardAppearance=0xa scrollEdgeAppearance=0xb compactAppearance=0xc"
                  " compactScrollEdgeAppearance=0xd")
        last += (" standardAppearance=0x1 scrollEdgeAppearance=0x2 compactAppearance=0x3"
                 " compactScrollEdgeAppearance=0xd")
        first = first.replace("00.050", "00.020")
        init = init.replace("00.050", "00.010")
        last = last.replace("00.050", "00.103066")
        proxy = self.proxy("0x4")
        result = self.report([init, first] + proxy + [last] + self.trace)
        self.assertIn("across proxy creation: listed -> unlisted, 83.066 ms, 3/4 appearance addresses changed", result)
        for before in ([first], [init, first, init], [init, first.replace("0x3>", "0xf>")],
                       [init, first.replace("[7:7]", "[8:8]")], [init, first.split(" compactAppearance")[0]]):
            self.assertNotIn("across proxy creation", self.report(before + proxy + [last] + self.trace))
        for after in ([last.replace("00.103066", "00.030")], self.bridge(self.item) + [last],
                      self.proxy("0x5") + [last]):
            self.assertNotIn("across proxy creation", self.report([init, first] + proxy + after + self.trace))

    def test_adjacent_general_descriptions_differ_only_by_flag(self):
        suffix = " compactScrollEdgeAppearance=0xab"
        before, after = self.bridge(self.before + suffix, self.after + suffix)
        logs = self.proxy("0x4") + [before]
        later = after.replace("00.050", "00.051867")
        result = self.report(logs + [later, later] + self.trace)
        self.assertIn("descriptions differ only by flag (1.867 ms apart)", result)
        for invalid in ([after], [later.replace("0xab", "0xcd")], [later.replace("00.051867", "00.049")],
                        self.bridge(self.item) + [later], self.proxy("0x5") + [later]):
            with self.subTest(invalid=invalid):
                self.assertNotIn("differ only by flag", self.report(logs + invalid + self.trace))

    def test_later_about_tap_cannot_hide_stuck_return(self):
        report = self.report(self.trace + [self.leave.replace("03.100", "04.000")])
        self.assertIn("no exit callback observed", report)

    def test_partial_and_complete_exit_differ(self):
        self.assertIn("exit started", self.report(self.trace + [self.leave]))
        done = self.leave.replace("Will", "Did").replace(".100", ".500")
        self.assertIn("exit completed", self.report(self.trace + [self.leave, done]))

    def test_only_a_single_contact_with_a_region_has_a_duration(self):
        def event(stamp, message):
            return f"2026-12-13 14:15:{stamp}+0800 backboardd[9:3] [TouchEvents] {message}"

        down = event("02.950", "contact 1 presence: touching")
        region = event("02.960", "Touch entered (insideExclusive) <BKSHitTestRegion: 0xfe; ...>")
        up = event("03.015", "contact 1 presence: none")
        self.assertIn("contact 65.000 ms in region 0xfe", self.report(self.trace + [down, region, up]))
        for events in ([down, region], [down, region, up, up], [down, region, up.replace("1 presence", "2 presence")],
                       [down, region, up.replace("[9:3]", "[10:3]")], [down, region, up.replace("03.015", "04.000")]):
            self.assertNotIn("contact", self.report(self.trace + events))

    def test_disappearance_does_not_imply_return_to_root(self):
        done = self.leave.replace("Will", "Did").replace(".100", ".500")
        pushed = self.report(self.trace + [self.leave, done + " navigationController: <NavController>"])
        self.assertIn("still attached", pushed)
        self.assertNotIn("selection will clear", pushed)
        clear = self.leave.split("PSGGeneralController")[0] + "selectionWillChangeFrom:to:)): 'Optional(general)' → 'nil'"
        popped = self.trace + [self.leave, done + " navigationController: (null)"]
        self.assertIn("detached, selection will clear", self.report(popped + [clear]))
        self.assertNotIn("selection will clear", self.report(popped + [clear.replace("[7:7]", "[8:8]")]))

    def test_only_one_tap_on_the_appeared_window(self):
        for other in ("SpringBoard[7:7]", "Preferences[8:8]", "Preferences[7:7]"):
            event = self.event.replace("Preferences[7:7]", other)
            if other == "Preferences[7:7]":
                event = event.replace("0x12", "0x34")
            with self.subTest(other=other), self.assertRaises(ValueError):
                self.report([self.appear, self.event, event])
        with self.assertRaises(ValueError):
            self.report(self.trace + [self.event])


def frame(general, *, icons=True, button=True, bottom_up=False, faint_siri=False, search=False, reduced=False,
          about=False, scrolled=False):
    # Minimal BMP with marks in the title and label regions. No Apple assets
    # or simulator installation required. Coordinates are viewer pixels.
    pixels = bytearray(b"\xff" * (1280 * 720 * 3))
    header = bytearray(54)
    struct.pack_into("<2sI4xIIiiHHI", header, 0, b"BM", 54 + len(pixels), 54, 40,
                     1280, 720 if bottom_up else -720, 1, 24, 0)

    def mark(x, y, width, height, value=0):
        for line in range(y, y + height):
            row = 719 - line if bottom_up else line
            start = (row * 1280 + x) * 3
            pixels[start:start + width * 3] = bytes([value]) * width * 3

    if (general or about) and button:
        if button == "scrolled":
            # The About icon shows through the translucent bar on scroll.
            mark(500, 45, 23, 18, 166)
        elif button == "bar":
            mark(502, 28, 3, 16)
        else:
            for dy in range(-7, 8):
                x = 510 - abs(dy) if button == "right" else 501 + abs(dy)
                mark(x, 36 + dy, 3, 1)
    if scrolled:
        mark(620, 30, 39, 10)
        for y in (130, 175, 219, 264, 308, 383, 428, 473, 518, 563, 637):
            mark(536, y - 4, 75, 9)
            mark(500, y - 11, 23, 23, 224)
            if icons is True or (icons == "mixed" and y < 500):
                mark(504, y - 6, 12, 12, 64)
    elif about:
        mark(621, 31, 32, 8)
        for y in (96, 139, 184, 231, 271):
            mark(504, y, 70, 10)
    elif general:
        mark(502, 160, 62, 10)
        labels = (315, 389, 433, 478, 522, 566, 642, 687) if reduced else (315, 359, 403, 479, 523, 567, 611, 655)
        for y in labels:
            mark(536, y, 85, 9)
            if icons:
                mark(504, y - 2, 12, 12, 64)
    else:
        mark(490, 72, 115, 12)
        labels = (235, 279, 323, 367, 411, 455, 528, 602) if reduced else (235, 279, 323, 367, 411, 455, 499, 572)
        for y in labels:
            mark(536, y - 4, 85, 9)
            if y == 323 and faint_siri:
                mark(500, y - 11, 23, 23, 235)
                mark(504, y - 6, 12, 12, 255)
                continue
            mark(500, y - 11, 23, 23, 222)
            if icons:
                mark(504, y - 6, 12, 12, 64)
    if search:
        mark(515, 670, 5, 8, 150)
        mark(540, 671, 20, 5, 150)
        mark(752, 670, 6, 6, 150)
    return measure(header + pixels, "fixture")


class SettingsNavigationTest(unittest.TestCase):
    def setUp(self):
        self.root = frame(False)
        self.general = frame(True)
        self.frames = [self.root, self.general, frame(False, bottom_up=True), self.general, self.root]

    def compare(self, **options):
        with contextlib.redirect_stdout(io.StringIO()):
            check(self.frames, **options)

    def test_reduced_installation(self):
        root = frame(False, reduced=True)
        general = frame(True, reduced=True)
        self.assertEqual((root.page, general.page), ("Settings", "General"))
        self.assertFalse(general.missing)
        self.assertIn("In-App Web Browsing", frame(True, reduced=True, icons=False).missing)
        self.frames = [root, general, root, general, root]
        self.compare(require_icons=True, require_back_button=True)
        self.frames[-1] = general
        with self.assertRaisesRegex(ValueError, "back 2: expected Settings, observed General"):
            self.compare()

    def test_missing_icons_without_camera(self):
        root = frame(False, reduced=True, icons=False)
        self.assertEqual(len(root.missing), 8)
        self.assertNotIn("Camera", root.missing)
        self.assertIn("Passcode", root.missing)

    def test_first_frame_may_have_placeholders_but_return_cannot_mask_stale_root(self):
        initial = frame(False, icons=False)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            check(self.frames, require_icons=True, initial_settings=initial)
        self.assertIn("8 gained detail, 0 stayed low-detail", output.getvalue())
        self.frames[0] = initial
        with self.assertRaisesRegex(ValueError, "start: 8/8 Settings"):
            self.compare(require_icons=True, initial_settings=initial)
        with self.assertRaisesRegex(ValueError, "lost detail in General"):
            self.compare(initial_settings=self.root)

    def test_first_frame_requires_matching_rows(self):
        for wrong in (self.general, frame(False, reduced=True, icons=False)):
            with self.assertRaisesRegex(ValueError, "same Settings layout"):
                self.compare(initial_settings=wrong)

    def test_general_scroll_checks_newly_visible_rows_in_the_same_frame(self):
        mixed = frame(True, scrolled=True, icons="mixed", button="scrolled")
        self.assertEqual(mixed.page, "General (scrolled)")
        self.assertEqual(mixed.missing, ["Keyboard", "Language & Region", "VPN & Device Management"])
        self.assertFalse(mixed.back_detail)
        self.compare(scrolled_general=mixed)
        with self.assertRaisesRegex(ValueError, "scroll: 3/11"):
            self.compare(scrolled_general=mixed, require_icons=True)
        self.compare(scrolled_general=frame(True, scrolled=True, bottom_up=True), require_icons=True)

    def test_general_scroll_does_not_accept_unscrolled_or_replace_a_failed_return(self):
        with self.assertRaisesRegex(ValueError, "scroll: expected"):
            self.compare(scrolled_general=self.general)
        self.frames[-1] = self.general
        with self.assertRaisesRegex(ValueError, "back 2: expected Settings"):
            self.compare(scrolled_general=frame(True, scrolled=True))

    def test_two_returns(self):
        self.compare(require_icons=True, require_back_button=True)

    def test_only_left_chevron_counts_as_back(self):
        self.assertTrue(frame(True, bottom_up=True).back_detail)
        for button in ("scrolled", "bar", "right"):
            with self.subTest(button=button):
                self.assertFalse(frame(True, button=button).back_detail)

    def test_recovery_screens_also_check_settings_icons(self):
        self.frames[4] = self.general
        blank = frame(False, icons=False)
        with self.assertRaisesRegex(ValueError, "after About 2: 8/8 Settings icons"):
            self.compare(require_icons=True, after_about={2: (frame(False, about=True), self.general, blank)})
        with self.assertRaisesRegex(ValueError, "after swipe: 8/8 Settings icons"):
            self.compare(require_icons=True, after_swipe=blank)

    def test_late_icons_do_not_change_page_identity(self):
        self.frames[0] = frame(False, icons=False)
        self.compare()
        with self.assertRaisesRegex(ValueError, "start: 8/8 Settings icons"):
            self.compare(require_icons=True)

    def test_faint_catalog_icon_after_second_return(self):
        self.frames[4] = frame(False, faint_siri=True)
        self.assertEqual(self.frames[4].missing, ["Apple Intelligence & Siri"])
        self.compare(require_back_button=True)
        with self.assertRaisesRegex(ValueError, "back 2: 1/8 Settings icons"):
            self.compare(require_icons=True)

    def test_second_return_stuck_even_when_button_missing(self):
        self.frames[3] = self.frames[4] = frame(True, button=False)
        with self.assertRaises(ValueError) as result:
            self.compare(require_back_button=True)
        self.assertIn("open 2: blank back button", str(result.exception))
        self.assertIn("back 2: expected Settings, observed General", str(result.exception))

    def test_search_dismissal_does_not_count_as_return(self):
        self.frames[3] = frame(True, search=True, bottom_up=True)
        self.frames[4] = self.general
        output = io.StringIO()
        with contextlib.redirect_stdout(output), self.assertRaisesRegex(
                ValueError, "back 2: expected Settings, observed General"):
            check(self.frames)
        self.assertIn("open 2: Search is visible over General", output.getvalue())
        self.assertIn("back 2: Search disappeared but General remained", output.getvalue())
        self.assertNotIn("open 1: Search", output.getvalue())
        self.frames[4] = self.root
        self.compare()

    def test_swipe_recovery_does_not_hide_second_tap_failure(self):
        self.frames[4] = self.general
        output = io.StringIO()
        with contextlib.redirect_stdout(output), self.assertRaisesRegex(
                ValueError, "back 2: expected Settings, observed General"):
            check(self.frames, after_swipe=self.root)
        self.assertIn("swipe restored Settings after the failed tap", output.getvalue())
        with self.assertRaises(ValueError) as result:
            self.compare(after_swipe=self.general)
        self.assertIn("back 2: expected Settings", str(result.exception))
        self.assertIn("swipe: expected Settings", str(result.exception))

    def test_reopened_icons_do_not_hide_missing_button(self):
        self.frames[1] = frame(True, icons=False)
        self.frames[3] = self.frames[4] = frame(True, button=False)
        output = io.StringIO()
        with contextlib.redirect_stdout(output), self.assertRaises(ValueError) as result:
            check(self.frames, require_back_button=True)
        self.assertIn("all General icons have detail after reopening", output.getvalue())
        self.assertIn("open 2: blank back button", str(result.exception))
        self.assertIn("back 2: expected Settings", str(result.exception))

    def test_about_recovery_preserves_both_failures(self):
        about = frame(False, about=True)
        self.assertEqual(about.page, "About")
        missing = frame(True, button=False)
        self.frames = [self.root, missing, missing, missing, missing]
        recovery = (about, self.general, self.root)
        output = io.StringIO()
        with contextlib.redirect_stdout(output), self.assertRaises(ValueError) as result:
            check(self.frames, after_about={1: recovery, 2: recovery})
        for number in (1, 2):
            self.assertIn(f"back {number}: expected Settings", str(result.exception))
            self.assertIn(f"after About {number}: General has a back button", output.getvalue())

    def test_about_recovery_requires_each_frame(self):
        about = frame(False, about=True)
        with self.assertRaisesRegex(ValueError, "requires a separate failed tap"):
            self.compare(after_about={2: (about, self.general, self.root)})
        self.frames[4] = self.general
        for frames, reason in (((self.general, self.general, self.root), "expected About"),
                               ((about, frame(True, button=False), self.root), "expected General"),
                               ((about, self.general, self.general), "expected Settings")):
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, f"after About 2: {reason}"):
                self.compare(after_about={2: frames})

    def test_extra_swipe_requires_failed_tap(self):
        with self.assertRaisesRegex(ValueError, "swipe requires a separate failed tap"):
            self.compare(after_swipe=self.root)

    def test_reversed_references(self):
        with self.assertRaisesRegex(ValueError, "start: expected Settings"):
            self.frames = [self.general, self.root, self.general, self.root, self.general]
            self.compare()

    def test_truncated_image(self):
        with self.assertRaisesRegex(ValueError, "incomplete BMP"):
            measure(b"BM", "truncated")


if __name__ == "__main__":
    unittest.main()
