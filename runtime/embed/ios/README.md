# VMIA iOS Embedder & Minimal SwiftUI Demo

Runs unmodified Linux AArch64 ELF programs inside an iOS app (no JIT, `--debug engine=threaded`)
using `VMIA.xcframework`, with:

- **Terminal**: sandbox-safe `core/tty` PTY (`vmia_ios_write`, `vmia_ios_set_terminal_size`)
- **Display**: in-instance Wayland compositor bridged to a `CALayer` (`HostDisplayHal`) with touch forwarding
- **GPU**: native iOS `OpenGLES.framework` (`EAGLContext`, OpenGL ES 3.0)
- **Audio**: `AudioToolbox` (`AudioQueue`), with `AVAudioSession` configured by the host app

## Build `VMIA.xcframework`

```sh
sh runtime/tools/build_ios.sh /tmp/vmia-ios --xcframework
# Produces /tmp/vmia-ios/VMIA.xcframework (ios-arm64 + ios-arm64-simulator)
```

Or via `moon`:

```sh
moon run vmia:build-ios-xcframework
```

## Integrate into an Xcode iOS App

1. Drag `VMIA.xcframework` into your iOS App target's **Frameworks, Libraries, and Embedded Content** (static library: Do Not Embed).
2. Add `runtime/embed/ios/VmiaBridge.swift` and `runtime/embed/ios/VmiaDemoApp.swift` to the target.
3. Add a packed rootfs (e.g. `alpine-aarch64.pack`) to **Copy Bundle Resources**.
4. Build & run on iOS 17.4+ Simulator or physical iPhone/iPad (no JIT entitlement needed).
