// Model the continuation and transaction in 23B86 AsyncIconImage. The
// caller inspects the callback object itself, without another cache read.
import Foundation
import SwiftUI

@objc(VMIAIconContinuation)
public final class IconContinuation: NSObject {
    @objc(load:completion:)
    public static func load(_ request: @escaping (@escaping (NSObject?) -> Void) -> Void,
                            completion: @escaping (NSObject?) -> Void) {
        Task { @MainActor in
            let image: NSObject? = await withCheckedContinuation { continuation in
                request { response in
                    continuation.resume(returning: response)
                    fputs("Swift icon: resume returned\n", stderr)
                }
            }
            fputs("Swift icon: MainActor resumed\n", stderr)
            withTransaction(Transaction()) {
                fputs("Swift icon: entered transaction\n", stderr)
                completion(image)
            }
        }
    }
}

#if os(macOS) || VMIA_ICON_DELIVERY_CHECK
// Keep the same renderer alive across the callback. Rebuilding its root
// with a cached image would mask a missing invalidation of the first view.
@MainActor
private final class RowProbe {
    var binding: Binding<CGImage?>?
    var evaluations = 0

    func attach(_ binding: Binding<CGImage?>) {
        self.binding = binding
        evaluations += 1
    }
}

private struct IconRow: View {
    @State var icon: CGImage?
    let probe: RowProbe

    var body: some View {
        let _ = probe.attach($icon)
        if let icon {
            Image(decorative: icon, scale: 3).interpolation(.none)
        } else {
            Color(white: 0.88).frame(width: 29, height: 29)
        }
    }
}

private final class RowImage: NSObject, Sendable {
    let image: CGImage

    init(_ image: CGImage) {
        self.image = image
    }
}

@available(macOS 13, *)
@MainActor
private func checkRefresh(_ pixels: Data) {
    let color = CGColorSpaceCreateDeviceRGB()
    let alpha = CGImageAlphaInfo.premultipliedLast.rawValue
    let source = CGImage(width: 87, height: 87, bitsPerComponent: 8, bitsPerPixel: 32,
                         bytesPerRow: 348, space: color, bitmapInfo: CGBitmapInfo(rawValue: alpha),
                         provider: CGDataProvider(data: pixels as CFData)!, decode: nil,
                         shouldInterpolate: false, intent: .defaultIntent)!
    let probe = RowProbe()
    let renderer = ImageRenderer(content: IconRow(probe: probe))
    renderer.scale = 3
    func draw() -> Data {
        let image = renderer.cgImage!
        precondition(image.width == 87 && image.height == 87)
        var result = Data(count: pixels.count)
        result.withUnsafeMutableBytes { pointer in
            let context = CGContext(data: pointer.baseAddress, width: 87, height: 87,
                                    bitsPerComponent: 8, bytesPerRow: 348, space: color, bitmapInfo: alpha)!
            context.draw(image, in: CGRect(x: 0, y: 0, width: 87, height: 87))
        }
        return result
    }
    precondition(draw() != pixels && probe.binding != nil)
    let previous = probe.evaluations
    var invalidated = false
    var received = false
    let observer = renderer.objectWillChange.sink { _ in invalidated = true }
    defer { observer.cancel() }
    let payload = RowImage(source)
    IconContinuation.load({ reply in
        DispatchQueue.global(qos: .userInitiated).async { reply(payload) }
    }, completion: { result in
        precondition(Thread.isMainThread && result === payload)
        probe.binding!.wrappedValue = (result as! RowImage).image
        received = true
    })
    let deadline = ProcessInfo.processInfo.systemUptime + 10
    while (!received || !invalidated) && ProcessInfo.processInfo.systemUptime < deadline {
        CFRunLoopRunInMode(.defaultMode, 0.05, true)
    }
    precondition(received, "missing MainActor image")
    precondition(invalidated, "no SwiftUI invalidation after image delivery")
    precondition(draw() == pixels && probe.evaluations > previous, "stale SwiftUI row")
}

// Exercise delivery without requiring a booted Simulator or an icon service.
private final class DeliveryToken: NSObject, Sendable {}

@main
struct DeliveryCheck {
    @MainActor static func main() throws {
        for mode in ["background", "detached", "nil", "inline"] {
            let expected = mode == "nil" ? nil : DeliveryToken()
            var received = false
            IconContinuation.load({ reply in
                if mode == "inline" {
                    reply(expected)
                } else if mode == "detached" {
                    Task.detached { reply(expected) }
                } else {
                    DispatchQueue.global(qos: .userInitiated).async { reply(expected) }
                }
            }, completion: { result in
                precondition(Thread.isMainThread && result === expected)
                received = true
            })
            let deadline = ProcessInfo.processInfo.systemUptime + 10
            while !received && ProcessInfo.processInfo.systemUptime < deadline {
                CFRunLoopRunInMode(.defaultMode, 0.05, true)
            }
            precondition(received, "no MainActor delivery for \(mode)")
        }
        print("Swift icon continuation: background, detached, nil and inline responses returned on the main thread")
        if #available(macOS 13, *) {
            if CommandLine.arguments.count == 2 {
                let rows = try Data(contentsOf: URL(fileURLWithPath: CommandLine.arguments[1]))
                precondition(rows.count == 2 * 87 * 87 * 4)
                checkRefresh(rows.prefix(rows.count / 2))
                checkRefresh(rows.suffix(rows.count / 2))
            } else {
                var pattern = Data()
                for y in 0..<87 {
                    for x in 0..<87 {
                        pattern.append(contentsOf: [x < y ? 0 : 255, y < 43 ? 255 : 0, 0, 255])
                    }
                }
                checkRefresh(pattern)
            }
            print("SwiftUI icon row: state invalidated and redrawn pixels match")
        } else {
            print("SKIP SwiftUI icon row: ImageRenderer requires macOS 13")
        }
    }
}
#endif
