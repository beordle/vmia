import AppKit
import ApplicationServices

func fail(_ message: String) -> Never {
    FileHandle.standardError.write(Data((message + "\n").utf8))
    exit(1)
}

func pause(_ seconds: Double) { Thread.sleep(forTimeInterval: seconds) }
func pointer() -> CGPoint { CGEvent(source: nil)!.location }
func near(_ a: CGPoint, _ b: CGPoint) -> Bool { hypot(a.x - b.x, a.y - b.y) < 6 }

func ax(_ element: AXUIElement, _ key: String) -> CFTypeRef? {
    var result: CFTypeRef?
    return AXUIElementCopyAttributeValue(element, key as CFString, &result) == .success ? result : nil
}

func children(_ element: AXUIElement, _ key: String = kAXChildrenAttribute) -> [AXUIElement] {
    ax(element, key) as? [AXUIElement] ?? []
}

func dockMinimizedWindows(_ title: String) -> [AXUIElement] {
    guard let dock = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.dock").first
    else { return [] }
    func matching(_ item: AXUIElement, depth: Int) -> [AXUIElement] {
        if ax(item, kAXSubroleAttribute) as? String == "AXMinimizedWindowDockItem" &&
            ax(item, kAXTitleAttribute) as? String == title { return [item] }
        if depth == 0 { return [] }
        return children(item).flatMap { matching($0, depth: depth - 1) }
    }
    return matching(AXUIElementCreateApplication(dock.processIdentifier), depth: 5)
}

func findIcon(_ element: AXUIElement, _ name: String, depth: Int = 0) -> AXUIElement? {
    if ax(element, kAXTitleAttribute) as? String == name &&
        ax(element, kAXRoleAttribute) as? String == "AXImage" { return element }
    if depth == 10 { return nil }
    return children(element).lazy.compactMap { findIcon($0, name, depth: depth + 1) }.first
}

func center(_ element: AXUIElement) -> CGPoint? {
    guard let p = ax(element, kAXPositionAttribute), let s = ax(element, kAXSizeAttribute) else { return nil }
    var position = CGPoint.zero
    var size = CGSize.zero
    guard AXValueGetValue(p as! AXValue, .cgPoint, &position), AXValueGetValue(s as! AXValue, .cgSize, &size)
    else { return nil }
    return CGPoint(x: position.x + size.width / 2, y: position.y + size.height / 2)
}

struct Window {
    let pid: pid_t
    let id: Int
    let title: String
    let rect: CGRect

    init?(_ info: [String: Any]) {
        guard info[kCGWindowLayer as String] as? Int == 0,
              let pid = info[kCGWindowOwnerPID as String] as? Int,
              let id = info[kCGWindowNumber as String] as? Int,
              let b = info[kCGWindowBounds as String] as? [String: CGFloat],
              let x = b["X"], let y = b["Y"], let w = b["Width"], let h = b["Height"] else { return nil }
        self.pid = pid_t(pid)
        self.id = id
        title = info[kCGWindowName as String] as? String ?? ""
        rect = CGRect(x: x, y: y, width: w, height: h)
    }

    var app: AXUIElement { AXUIElementCreateApplication(pid) }
    var accessibilityWindow: AXUIElement? {
        children(app, kAXWindowsAttribute).first { ax($0, kAXTitleAttribute) as? String == title }
    }

    func raise() {
        AXUIElementSetAttributeValue(app, kAXFrontmostAttribute as CFString, kCFBooleanTrue)
        if let window = accessibilityWindow { AXUIElementPerformAction(window, kAXRaiseAction as CFString) }
        pause(0.20)
    }

    func point(_ x: CGFloat, _ y: CGFloat) -> CGPoint {
        CGPoint(x: rect.minX + rect.width * x, y: rect.minY + rect.height * y)
    }
}

func windows() -> [Window] {
    (CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID)
        as? [[String: Any]] ?? []).compactMap(Window.init)
}

func lookup(_ pid: pid_t, _ prefix: String) -> Window {
    guard let window = windows().first(where: { $0.pid == pid && $0.title.hasPrefix(prefix) })
    else { fail("Window absent: \(prefix)") }
    return window
}

func checkHit(_ p: CGPoint, in window: Window) {
    guard windows().first(where: { $0.rect.contains(p) })?.id == window.id
    else { fail("Test window is covered at \(p): \(window.title)") }
}

func mouse(_ kind: CGEventType, at position: CGPoint, right: Bool = false, clickCount: Int64 = 1) {
    let event = CGEvent(mouseEventSource: nil, mouseType: kind, mouseCursorPosition: position,
                        mouseButton: right ? .right : .left)!
    event.setIntegerValueField(.mouseEventClickState, value: clickCount)
    event.post(tap: .cghidEventTap)
}

func key(_ code: CGKeyCode, _ flags: CGEventFlags = []) {
    for down in [true, false] {
        let event = CGEvent(keyboardEventSource: nil, virtualKey: code, keyDown: down)!
        event.flags = flags
        event.post(tap: .cghidEventTap)
        pause(0.035)
    }
}

func click(_ p: CGPoint, right: Bool = false) {
    mouse(.mouseMoved, at: p)
    pause(0.08)
    guard near(pointer(), p) else { fail("Pointer moved before click") }
    mouse(right ? .rightMouseDown : .leftMouseDown, at: p, right: right)
    pause(0.055)
    mouse(right ? .rightMouseUp : .leftMouseUp, at: p, right: right)
}

func drag(_ start: CGPoint, path: [(CGPoint, Int, Double)], beforeRelease: ((CGPoint) -> Bool)? = nil) {
    mouse(.mouseMoved, at: start)
    pause(0.09)
    guard near(start, pointer()) else { fail("Pointer moved before drag") }
    mouse(.leftMouseDown, at: start)
    pause(0.12)
    var last = start
    for (end, steps, hold) in path {
        let previous = last
        for step in 1...steps {
            if !near(last, pointer()) {
                mouse(.leftMouseUp, at: pointer())
                fail("Pointer moved during drag")
            }
            let t = CGFloat(step) / CGFloat(steps)
            last = CGPoint(x: previous.x + (end.x - previous.x) * t, y: previous.y + (end.y - previous.y) * t)
            mouse(.leftMouseDragged, at: last)
            pause(0.020)
        }
        pause(hold)
    }
    guard near(last, pointer()) else {
        mouse(.leftMouseUp, at: pointer())
        fail("Pointer moved before drop")
    }
    let verified = beforeRelease?(last) ?? true
    mouse(.leftMouseUp, at: last)
    if !verified { fail("Expected resize geometry was not visible before mouse-up") }
}

func displays() -> [CGRect] {
    var ids = [CGDirectDisplayID](repeating: 0, count: 16)
    var count: UInt32 = 0
    CGGetActiveDisplayList(UInt32(ids.count), &ids, &count)
    return ids.prefix(Int(count)).map(CGDisplayBounds)
}

let args = CommandLine.arguments
guard args.count >= 2 else { fail("Missing desktop action") }
let action = args[1]
if action == "screens" { print(displays().count); exit(0) }
if action == "ready" {
    guard !displays().isEmpty, let foreground = NSWorkspace.shared.frontmostApplication,
          foreground.bundleIdentifier != "com.apple.loginwindow" else {
        fail("The Wine mouse test requires an unlocked macOS desktop")
    }
    exit(0)
}
guard args.count >= 4, let pid = pid_t(args[2]) else { fail("Expected a PID and window prefix") }
let prefix = args[3]
var guest = lookup(pid, prefix)
if action == "inspect" {
    let screen = displays().firstIndex(where: { $0.contains(guest.point(0.5, 0.5)) }) ?? -1
    print("\(Int(guest.rect.width)) \(Int(guest.rect.height)) \(screen) \(guest.title)")
    exit(0)
}
guard AXIsProcessTrusted() && CGPreflightPostEventAccess() else { fail("Accessibility and event-posting access required") }

var original = pointer()
let finderActions = ["export", "return", "finder-copy"]
let needsMouse = !["paste", "close", "cancel-save", "save", "minimize-restore"].contains(action)
if needsMouse {
    let deadline = Date().addingTimeInterval(15)
    while true {
        original = pointer()
        pause(0.55)
        if near(original, pointer()), !CGEventSource.buttonState(.combinedSessionState, button: .left),
           !CGEventSource.buttonState(.combinedSessionState, button: .right) { break }
        if Date() >= deadline { fail("Pointer in use") }
    }
}
var restoreFrom: CGPoint?
defer {
    if let end = restoreFrom, near(end, pointer()) { mouse(.mouseMoved, at: original) }
}

if finderActions.contains(action) {
    guard args.count == 6,
          let application = NSRunningApplication.runningApplications(withBundleIdentifier: "com.apple.finder").first
    else { fail("Expected a Finder window and folder name") }
    var finder = lookup(application.processIdentifier, args[4])
    if action != "finder-copy" && guest.rect.intersects(finder.rect) {
        guard let window = guest.accessibilityWindow else { fail("VMIA test window is not accessible") }
        let area = displays().first(where: { !$0.contains(finder.point(0.5, 0.5)) }) ?? displays()[0]
        let left = area.minX + 25
        let right = area.maxX - guest.rect.width - 25
        var position = CGPoint(x: finder.rect.midX > area.midX ? left : right,
                               y: area.midY - guest.rect.height / 2)
        AXUIElementSetAttributeValue(window, kAXPositionAttribute as CFString, AXValueCreate(.cgPoint, &position)!)
        pause(0.25)
    }
    if action == "export" { guest.raise() } else { finder.raise() }
    guest = lookup(pid, prefix)
    finder = lookup(application.processIdentifier, args[4])
    guard !needsMouse || near(original, pointer()) else { fail("Pointer moved while arranging windows") }

    if action == "export" {
        let from = guest.point(0.55, 0.55), to = finder.point(0.77, 0.72)
        checkHit(from, in: guest)
        checkHit(to, in: finder)
        click(from)
        drag(from, path: [(CGPoint(x: from.x - 9, y: from.y + 20), 7, 0.40), (to, 36, 0.55)])
        restoreFrom = to
    } else {
        guard let window = finder.accessibilityWindow,
              let entry = findIcon(window, args[5]), let from = center(entry)
        else { fail("Finder test folder icon absent: \(args[5])") }
        if action == "finder-copy" {
            checkHit(from, in: finder)
            click(from)
            restoreFrom = from
            pause(0.18)
            guard NSWorkspace.shared.frontmostApplication?.processIdentifier == finder.pid
            else { fail("Finder lost focus before copy") }
            let pasteboard = NSPasteboard.general
            let change = pasteboard.changeCount
            key(8, .maskCommand)
            let deadline = Date().addingTimeInterval(2)
            while pasteboard.changeCount == change && Date() < deadline { pause(0.08) }
            let copied = pasteboard.readObjects(forClasses: [NSURL.self], options: [.urlReadingFileURLsOnly: true]) as? [URL]
            guard pasteboard.changeCount != change, copied?.count == 1, copied?.first?.lastPathComponent == args[5]
            else { fail("Finder did not copy the selected test folder") }
        } else {
            checkHit(from, in: finder)
            click(from)
            pause(0.20)
            let to = guest.point(0.60, 0.60)
            checkHit(to, in: guest)
            drag(from, path: [(CGPoint(x: from.x + 20, y: from.y - 10), 5, 0.25), (to, 36, 0.80)])
            restoreFrom = to
        }
    }
} else {
    // The popup owns keyboard focus. Raising its parent would consume the first
    // click in the popup as a window activation.
    if action != "menu-item" { guest.raise() }
    guest = lookup(pid, prefix)
    guard !needsMouse || near(original, pointer()) else { fail("Pointer moved while activating VMIA") }
    guard NSWorkspace.shared.frontmostApplication?.processIdentifier == guest.pid
    else { fail("VMIA did not activate") }
    switch action {
    case "click":
        guard args.count == 6, let x = Double(args[4]), let y = Double(args[5]),
              (0...1).contains(x), (0...1).contains(y) else { fail("Expected a relative point in the window") }
        let p = guest.point(x, y)
        checkHit(p, in: guest)
        click(p)
        restoreFrom = p
    case "wine-fixed-size":
        let grips = [CGPoint(x: guest.rect.maxX - 2, y: guest.rect.midY),
                     CGPoint(x: guest.rect.maxX - 2, y: guest.rect.maxY - 2)]
        for (index, grip) in grips.enumerated() {
            checkHit(grip, in: guest)
            guard let screen = displays().first(where: { $0.contains(grip) }) else { fail("Grip is off-screen") }
            let dx = grip.x + 80 < screen.maxX ? 80.0 : -80.0
            let dy = grip.y + 54 < screen.maxY ? 54.0 : -54.0
            let end = CGPoint(x: grip.x + dx, y: index == 0 ? grip.y : grip.y + dy)
            drag(grip, path: [(end, 12, 0.18)], beforeRelease: { _ in
                windows().first(where: { $0.id == guest.id })?.rect == guest.rect
            })
            restoreFrom = end
            pause(0.18)
            guard lookup(pid, prefix).rect == guest.rect else { fail("WineMine frame changed after the edge drag") }
        }
        print("WineMine kept \(Int(guest.rect.width))×\(Int(guest.rect.height)) during edge and corner drags")
    case "wine-window-state":
        let title = CGPoint(x: guest.rect.minX + 44, y: guest.rect.minY + 15)
        let maximize = CGPoint(x: guest.rect.maxX - 29, y: title.y)
        checkHit(maximize, in: guest)
        click(maximize)
        pause(0.18)
        guard lookup(pid, prefix).rect == guest.rect else { fail("WineMine's disabled maximize button changed its frame") }

        checkHit(title, in: guest)
        click(title)
        mouse(.leftMouseDown, at: title, clickCount: 2)
        pause(0.045)
        mouse(.leftMouseUp, at: title, clickCount: 2)
        pause(0.25)
        guard lookup(pid, prefix).rect == guest.rect else { fail("Double-clicking the WineMine title changed its frame") }
        restoreFrom = title
        print("WineMine stayed fixed on disabled maximize and caption double-click")
    case "minimize-restore", "wine-caption-minimize-restore":
        guard let window = guest.accessibilityWindow else { fail("\(guest.title) window is not accessible") }
        let previousDockItems = dockMinimizedWindows(guest.title)
        let trigger: String
        if action == "wine-caption-minimize-restore" {
            let minimize = CGPoint(x: guest.rect.maxX - 47, y: guest.rect.minY + 15)
            checkHit(minimize, in: guest)
            click(minimize)
            restoreFrom = minimize
            trigger = "the Wine caption button"
        } else {
            key(46, .maskCommand)
            trigger = "Cmd+M"
        }
        let minimizeDeadline = Date().addingTimeInterval(3)
        var dockItems = [AXUIElement]()
        repeat {
            dockItems = dockMinimizedWindows(guest.title).filter { item in
                !previousDockItems.contains(where: { CFEqual($0, item) })
            }
            if dockItems.count == 1 && !windows().contains(where: { $0.id == guest.id }) { break }
            pause(0.05)
        } while Date() < minimizeDeadline
        guard !windows().contains(where: { $0.id == guest.id }),
              ax(window, kAXMinimizedAttribute) as? Bool == true
        else { fail("Could not minimize \(guest.title) with \(trigger)") }
        // The Dock item appears before the minimize animation allows it to be reopened.
        pause(0.65)
        guard dockItems.count == 1,
              AXUIElementPerformAction(dockItems[0], kAXPressAction as CFString) == .success
        else { fail("Could not press \(guest.title)'s minimized window in the Dock") }
        let restoreDeadline = Date().addingTimeInterval(3)
        var restoredFrame: CGRect?
        var focused = false
        repeat {
            restoredFrame = windows().first(where: { $0.id == guest.id })?.rect
            focused = NSWorkspace.shared.frontmostApplication?.processIdentifier == pid &&
                (ax(guest.app, kAXFocusedWindowAttribute).map { CFEqual($0, window) } ?? false)
            if restoredFrame == guest.rect && focused { break }
            pause(0.05)
        } while Date() < restoreDeadline
        guard restoredFrame == guest.rect
        else { fail("\(guest.title) did not restore \(guest.rect), last frame \(String(describing: restoredFrame))") }
        guard focused else { fail("\(guest.title) did not regain focus after Dock restore") }
        print("\(guest.title) minimized with \(trigger) and regained focus from the Dock at \(Int(guest.rect.width))×\(Int(guest.rect.height))")
    case "wine-difficulty":
        guard args.count == 6, let row = Double(args[4]), (0...1).contains(row),
              let width = Int(args[5]), [160, 272, 496].contains(width)
        else { fail("Expected a WineMine menu row and window width") }
        let game = CGPoint(x: guest.rect.minX + 15, y: guest.rect.minY + 37)
        checkHit(game, in: guest)
        click(game)
        restoreFrom = game
        var menu: Window?
        let menuDeadline = Date().addingTimeInterval(3)
        repeat {
            menu = windows().first {
                $0.pid == pid && $0.id != guest.id && $0.rect.height > 100 && $0.rect.width > 100
            }
            if menu == nil { pause(0.03) }
        } while menu == nil && Date() < menuDeadline
        guard let menu else { fail("WineMine Game menu did not appear") }
        guard menu.rect.minY >= game.y && menu.rect.minY <= game.y + 12,
              menu.rect.minX >= guest.rect.minX && menu.rect.minX <= game.x + 4
        else { fail("WineMine Game menu detached from its trigger: \(menu.rect), expected near \(game)") }
        let item = menu.point(0.45, row)
        checkHit(item, in: menu)
        click(item)
        restoreFrom = item
        let height = width == 160 ? 233 : 345
        let resizeDeadline = Date().addingTimeInterval(3)
        var resized = false
        repeat {
            let current = lookup(pid, prefix)
            if Int(current.rect.width) == width && Int(current.rect.height) == height &&
                !windows().contains(where: { $0.id == menu.id }) {
                print("Game menu anchored at (\(Int(menu.rect.minX - guest.rect.minX)), " +
                      "\(Int(menu.rect.minY - guest.rect.minY))) and WineMine resized to \(width)×\(height)")
                resized = true
                break
            }
            pause(0.05)
        } while Date() < resizeDeadline
        guard resized else { fail("WineMine did not resize to \(width)×\(height) after clicking the Game menu") }
    case "paste": key(9, .maskCommand)
    case "close": key(12, .maskCommand)
    case "cancel-save": key(8, .maskCommand)
    case "save": key(1, .maskCommand)
    case "menu":
        let p = guest.point(0.45, 0.56)
        checkHit(p, in: guest)
        click(p, right: true)
        restoreFrom = p
    case "menu-item":
        let origin = guest.point(0.45, 0.56)
        let popup = windows().first {
            $0.pid == guest.pid && $0.id != guest.id && $0.rect.insetBy(dx: -12, dy: -12).contains(origin)
        }
        guard let popup else { fail("GTK popup window absent") }
        let p = popup.point(0.5, 0.5)
        checkHit(p, in: popup)
        click(p)
        restoreFrom = p
    case "resize":
        let margin = CGFloat(args.count > 4 ? Int(args[4]) ?? 18 : 18)
        let direction = CGFloat(args.count > 5 && args[5] == "-1" ? -1 : 1)
        let diagonal = args.count > 6 && args[6] == "corner"
        let grip = CGPoint(x: guest.rect.maxX - margin, y: diagonal ? guest.rect.maxY - 34 : guest.rect.midY)
        checkHit(grip, in: guest)
        let verifyLive = args.count > 7 && args[7] == "live"
        var offsets: [CGFloat] = diagonal ? [150, -130, 185, -95, 165, -45, 112] : [75, -55, 95, -42, 69, -25, 56]
        if verifyLive { offsets = offsets + offsets + offsets }
        guard let screen = displays().first(where: { $0.contains(grip) }) else { fail("Resize grip is outside the displays") }
        let safe = screen.insetBy(dx: 8, dy: 8)
        let targets = offsets.map {
            CGPoint(x: min(safe.maxX, max(safe.minX, grip.x + $0 * direction)),
                    y: min(safe.maxY, max(safe.minY, grip.y + (diagonal ? $0 * direction * 0.58 : 0))))
        }
        drag(grip, path: targets.map { ($0, 2, 0) }, beforeRelease: verifyLive ? { target in
            let deadline = Date().addingTimeInterval(0.1)
            repeat {
                let liveWindows = windows().filter { $0.pid == guest.pid }
                if liveWindows.contains(where: { $0.id != guest.id }) { return false }
                if liveWindows.contains(where: { $0.rect.size != guest.rect.size }) { return true }
                pause(0.008)
            } while Date() < deadline && near(pointer(), target)
            return false
        } : nil)
        restoreFrom = targets.last
    case "cross":
        let from = CGPoint(x: guest.rect.midX - 95, y: guest.rect.minY + 45)
        guard let screen = displays().first(where: { !$0.contains(guest.point(0.5, 0.5)) })
        else { fail("A second display is required") }
        let to = CGPoint(x: screen.midX - 95, y: screen.midY - guest.rect.height / 2 + 45)
        checkHit(from, in: guest)
        drag(from, path: [(CGPoint(x: from.x + 20, y: from.y + 7), 5, 0.2), (to, 45, 0.3)])
        restoreFrom = to
    default: fail("Unknown desktop action: \(action)")
    }
}
