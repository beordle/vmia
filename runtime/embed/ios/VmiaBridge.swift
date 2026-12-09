// Minimal Swift bridge wrapping VMIA.xcframework (worker/ios_aarch64.h).
// Demonstrates the clean App/Library boundary on iOS:
//   - AVAudioSession lifecycle owned by the iOS app (never forced inside libvmia_ios.a)
//   - core/tty sandbox-safe PTY streams (output callback + vmia_ios_write / resize)
//   - HostDisplayHal -> CALayer/CGImage presentation + touch/pointer forwarding
//   - No-JIT execution (--debug engine=threaded) ready for real iOS devices

import AVFAudio
import CoreGraphics
import Foundation
import QuartzCore
import UIKit
import VMIA

public final class VmiaSession: ObservableObject {
    @Published public private(set) var terminalText: String = ""
    @Published public private(set) var running: Bool = false
    @Published public private(set) var exitStatus: Int32?
    @Published public private(set) var lastError: String?

    public weak var displayLayer: CALayer?

    private var instance: OpaquePointer?
    private var displayCallbacks = HostDisplayCallbacks()
    private var hasDisplayCallbacks = false
    private var activeWinId: UInt32 = 0
    private var hal = HostDisplayHal()
    private var retainedSelf: Unmanaged<VmiaSession>?

    public init() {}

    deinit {
        stop()
    }

    /// Activates the app's AVAudioSession so guest writes to /dev/dsp play through AudioToolbox.
    public func configureAudioSession() {
        let session = AVAudioSession.sharedInstance()
        do {
            try session.setCategory(.playback, mode: .default, options: [.mixWithOthers])
            try session.setActive(true)
        } catch {
            // Non-fatal: headless simulator or muted device still runs without audio.
        }
    }

    public func start(
        rootPath: String,
        program: String = "/bin/busybox",
        arguments: [String] = ["sh", "-l"],
        enableAudio: Bool = true,
        enableGpu: Bool = true,
        enableGui: Bool = true
    ) {
        guard instance == nil else { return }
        lastError = nil
        exitStatus = nil
        terminalText = ""

        if enableAudio {
            configureAudioSession()
        }

        let stateURL = FileManager.default.temporaryDirectory
            .appendingPathComponent("vmia-state-\(UUID().uuidString.prefix(8))", isDirectory: true)
        try? FileManager.default.createDirectory(at: stateURL, withIntermediateDirectories: true)

        var isDir: ObjCBool = false
        guard FileManager.default.fileExists(atPath: rootPath, isDirectory: &isDir) else {
            lastError = "Root not found: \(rootPath)"
            return
        }

        let box = Unmanaged.passRetained(self)
        retainedSelf = box
        let ctx = box.toOpaque()
        setupDisplayHal(context: ctx)

        let argvStrings = [program] + arguments
        let debugStrings = ["engine=threaded"]

        let rootC = strdup(rootPath)
        let guestRootC = strdup("/")
        let stateC = strdup(stateURL.path)
        let guiC = enableGui ? strdup("ios") : nil
        var argvC = argvStrings.map { UnsafePointer<CChar>(strdup($0)) }
        var debugC = debugStrings.map { UnsafePointer<CChar>(strdup($0)) }

        defer {
            free(rootC)
            free(guestRootC)
            free(stateC)
            if let guiC { free(guiC) }
            for p in argvC { free(UnsafeMutablePointer(mutating: p)) }
            for p in debugC { free(UnsafeMutablePointer(mutating: p)) }
        }

        var spec = RunSpec()
        spec.root_kind = isDir.boolValue ? RUN_ROOT_DIRECTORY : RUN_ROOT_PACK
        spec.root.host = UnsafePointer(rootC)
        spec.root.guest = UnsafePointer(guestRootC)
        spec.state_dir = UnsafePointer(stateC)
        spec.tty = true
        spec.tty_cols = 80
        spec.tty_rows = 24
        spec.audio = enableAudio
        spec.gpu = enableGpu
        spec.gui = UnsafePointer(guiC)

        var msgBuf = [CChar](repeating: 0, count: 256)
        var inst: OpaquePointer?

        let err: Int32 = argvC.withUnsafeMutableBufferPointer { argvPtr in
            debugC.withUnsafeMutableBufferPointer { debugPtr in
                spec.argv.items = argvPtr.baseAddress
                spec.argv.count = argvPtr.count
                spec.debug.items = debugPtr.baseAddress
                spec.debug.count = debugPtr.count

                return withUnsafePointer(to: &hal) { halPtr in
                    var cbs = VmiaIosCallbacks()
                    cbs.context = ctx
                    cbs.output = { ctx, _, data, size in
                        guard let ctx, let data, size > 0 else { return }
                        let session = Unmanaged<VmiaSession>.fromOpaque(ctx).takeUnretainedValue()
                        let chunk = Data(bytes: data, count: size)
                        let text = String(decoding: chunk, as: UTF8.self)
                        DispatchQueue.main.async {
                            session.terminalText.append(text)
                            if session.terminalText.count > 65536 {
                                session.terminalText.removeFirst(session.terminalText.count - 65536)
                            }
                        }
                    }
                    cbs.exited = { ctx, status in
                        guard let ctx else { return }
                        let session = Unmanaged<VmiaSession>.fromOpaque(ctx).takeUnretainedValue()
                        DispatchQueue.main.async {
                            session.running = false
                            session.exitStatus = status
                        }
                    }
                    cbs.display_hal = enableGui ? halPtr : nil
                    cbs.display_ready = { ctx, readyCbs in
                        guard let ctx, let readyCbs else { return }
                        let session = Unmanaged<VmiaSession>.fromOpaque(ctx).takeUnretainedValue()
                        session.displayCallbacks = readyCbs.pointee
                        session.hasDisplayCallbacks = true
                    }
                    return vmia_ios_start(&spec, &cbs, &inst, &msgBuf, msgBuf.count)
                }
            }
        }

        if err != 0 {
            lastError = String(cString: msgBuf)
            retainedSelf?.release()
            retainedSelf = nil
            return
        }

        instance = inst
        running = true
    }

    public func sendInput(_ text: String) {
        guard let instance else { return }
        let bytes = Array(text.utf8)
        bytes.withUnsafeBytes { raw in
            guard let base = raw.baseAddress else { return }
            _ = vmia_ios_write(instance, base, raw.count)
        }
    }

    public func resizeTerminal(rows: UInt32, cols: UInt32) {
        guard let instance else { return }
        _ = vmia_ios_set_terminal_size(instance, rows, cols)
    }

    public func forwardPointerMotion(x: Double, y: Double) {
        guard hasDisplayCallbacks, activeWinId != 0, let fn = displayCallbacks.on_pointer_motion else { return }
        let ts = UInt32(truncatingIfNeeded: DispatchTime.now().uptimeNanoseconds / 1_000_000)
        fn(displayCallbacks.ctx, activeWinId, x, y, ts)
    }

    public func forwardPointerButton(pressed: Bool) {
        guard hasDisplayCallbacks, activeWinId != 0, let fn = displayCallbacks.on_pointer_button else { return }
        let ts = UInt32(truncatingIfNeeded: DispatchTime.now().uptimeNanoseconds / 1_000_000)
        fn(displayCallbacks.ctx, activeWinId, UInt32(DISPLAY_BTN_LEFT), pressed ? 1 : 0, ts)
    }

    public func stop() {
        guard let inst = instance else { return }
        instance = nil
        _ = vmia_ios_stop(inst)
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            var status: Int32 = 0
            vmia_ios_wait(inst, &status)
            vmia_ios_destroy(inst)
            DispatchQueue.main.async {
                self?.running = false
                self?.exitStatus = status
                self?.hasDisplayCallbacks = false
                self?.retainedSelf?.release()
                self?.retainedSelf = nil
            }
        }
    }

    private func setupDisplayHal(context: UnsafeMutableRawPointer) {
        hal = HostDisplayHal()
        hal.ctx = context
        hal.win_create = { ctx, winId, _, _, _, _, _, _ in
            guard let ctx else { return -1 }
            let session = Unmanaged<VmiaSession>.fromOpaque(ctx).takeUnretainedValue()
            session.activeWinId = winId
            return 0
        }
        hal.win_destroy = { ctx, winId in
            guard let ctx else { return }
            let session = Unmanaged<VmiaSession>.fromOpaque(ctx).takeUnretainedValue()
            if session.activeWinId == winId { session.activeWinId = 0 }
        }
        hal.win_present_argb = { ctx, _, pixels, width, height, stride, _, hasAlpha in
            guard let ctx, let pixels, width > 0, height > 0, stride >= width * 4 else { return }
            let session = Unmanaged<VmiaSession>.fromOpaque(ctx).takeUnretainedValue()
            let byteCount = Int(stride) * Int(height)
            let data = Data(bytes: pixels, count: byteCount)
            guard let provider = CGDataProvider(data: data as CFData) else { return }
            let alphaInfo: CGImageAlphaInfo = hasAlpha != 0 ? .premultipliedFirst : .noneSkipFirst
            let bitmapInfo = CGBitmapInfo(rawValue: CGBitmapInfo.byteOrder32Little.rawValue | alphaInfo.rawValue)
            guard let image = CGImage(
                width: Int(width),
                height: Int(height),
                bitsPerComponent: 8,
                bitsPerPixel: 32,
                bytesPerRow: Int(stride),
                space: CGColorSpaceCreateDeviceRGB(),
                bitmapInfo: bitmapInfo,
                provider: provider,
                decode: nil,
                shouldInterpolate: false,
                intent: .defaultIntent
            ) else { return }
            DispatchQueue.main.async {
                session.displayLayer?.contents = image
            }
        }
        hal.get_scale = { _ in
            Int32(max(1, Int(UIScreen.main.scale.rounded())))
        }
        hal.get_screen_size = { _, outW, outH in
            let bounds = UIScreen.main.bounds
            outW?.pointee = Int32(bounds.width)
            outH?.pointee = Int32(bounds.height)
        }
        hal.clipboard_set_text = { _, utf8, len in
            guard let utf8, len > 0 else { return }
            let str = String(decoding: Data(bytes: utf8, count: len), as: UTF8.self)
            DispatchQueue.main.async { UIPasteboard.general.string = str }
        }
        hal.clipboard_get_text = { _, outLen in
            guard let str = UIPasteboard.general.string else {
                outLen?.pointee = 0
                return nil
            }
            let utf8 = Array(str.utf8)
            outLen?.pointee = utf8.count
            guard let buf = malloc(utf8.count + 1)?.assumingMemoryBound(to: CChar.self) else { return nil }
            _ = utf8.withUnsafeBytes { memcpy(buf, $0.baseAddress, utf8.count) }
            buf[utf8.count] = 0
            return buf
        }
    }
}
