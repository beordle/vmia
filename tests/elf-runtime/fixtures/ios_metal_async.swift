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
                request { continuation.resume(returning: $0) }
            }
            withTransaction(Transaction()) {
                completion(image)
            }
        }
    }
}

#if os(macOS)
// Exercise delivery without requiring a booted Simulator or an icon service.
@main
struct DeliveryCheck {
    static func main() {
        for mode in ["background", "nil", "inline"] {
            let expected = mode == "nil" ? nil : NSObject()
            var received = false
            IconContinuation.load({ reply in
                if mode == "inline" {
                    reply(expected)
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
        print("Swift icon continuation: background, nil and inline responses returned on the main thread")
    }
}
#endif
