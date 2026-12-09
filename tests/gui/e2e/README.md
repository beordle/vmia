# macOS GUI end-to-end checks

## Foreground `vmia run --gui`

On a logged-in Apple Silicon Mac with Zig on `PATH`, run the foreground CLI checks with both guest images.

```sh
sh tests/gui/e2e/wayland_cli.sh "$PWD/vmia" linux/amd64 alpine-x64
sh tests/gui/e2e/wayland_cli.sh "$PWD/vmia" linux/arm64 alpine
```

These checks cover the guest Wayland socket round trip, Wine window titles, viewport crops, size changes, cursor-only buffers, and size limits committed by a Wayland client. The Cocoa check verifies interactive size clamping, XRGB opacity, and ARGB alpha.

The WineMine desktop check uses Wine 11.8 on native Rosetta with the standard Wayland driver. To prepare a disposable copy of an Alpine x86-64 image before installing the WineHQ build, run:

```sh
cp -cR "$base_alpine_x64" "$staged_image"
sh runtime/tools/wine_alpine_x64.sh "$staged_image" "$package_cache"
```

The installer verifies the pinned WineHQ and Ubuntu packages. Wine and its glibc libraries live under `/opt/wine-11.8` inside Alpine. The launchers in `/usr/local/bin` select that build.

Run the check on an unlocked desktop with the permissions below and the mouse idle. Pass a Wine 11.8 home directory as the optional third argument to test with a disposable copy of an existing prefix.

```sh
sh tests/gui/e2e/wine_menu.sh ./vmia alpine-x64
```

The check clicks `Game`, verifies the popup is next to the trigger, and selects Expert, Intermediate, then Beginner. It verifies that the popup closes and that the Cocoa window reports the expected size after each selection. Edge and corner drags in Beginner and Expert must leave the window frame unchanged during and after the gesture. The test checks the disabled maximize button and double-clicks the caption. It clicks the Wine caption's minimize button in Beginner and Expert and restores the same focused window and frame from the Dock. The Wayland trace must show the minimize request and keyboard focus returning. It also exercises the Cocoa Cmd+M shortcut. Use separate minimized-window Dock items for the restore check.

## Desktop app

Run from the repository root on an Apple Silicon Mac with a logged-in desktop session. The test driver uses macOS Accessibility to locate test windows and posts native mouse and keyboard events. Leave the input devices idle while the tests run. Use two connected displays for the cross-display test. Enable Accessibility and event posting for the process running the driver, and allow access to window names through macOS screen recording permissions if the windows cannot be located.

Python 3.11 or later, the Xcode command line tools, a signed VMIA build, and an Alpine ARM64 image with GTK 3 and Chromium are required. The default image is the locally registered `alpine-chromium`. The suite runs the image directly through VMIA. First use may download the GTK build tools and Thunar inside disposable Alpine layers. `--image` accepts another compatible image or rootfs, and `--gtk-fixture` accepts an existing Alpine build of `gtk_fixture.c`.

```sh
python3 tests/gui/e2e/run.py
python3 tests/gui/e2e/run.py --vmia ./dist/vmia-desktop roundtrip resize
python3 tests/gui/e2e/run.py --resize-trials 5 --resize-wire-debug resize
python3 tests/gui/e2e/run.py --resize-corner --resize-live --resize-trials 3 resize
python3 tests/gui/e2e/run.py --perf --resize-corner --resize-live --resize-trials 3 resize
```

| Case | Pass condition |
| --- | --- |
| `roundtrip` | GTK → Finder → GTK completes. All directory names and file hashes match the original 32 MiB fixture, including empty directories. |
| `resize` | A rapid back-and-forth Chromium resize changes both the Cocoa window and Chromium viewport. The final configure is submitted to Core Animation with the window fully covered. |
| `displays` | A GTK window moves to a second display and receives Wayland output enter and leave events. |
| `menu` | A right-click opens a GTK popup and selecting its item executes the action. |
| `close` | The Cocoa close shortcut opens the GTK save confirmation. Cancel keeps the parent open. Save persists the fixture and closes the app. |
| `clipboard` | Finder ⌘C and a paste in Thunar copy the complete directory and preserve the original. |

The suite prints the directory containing its logs and fixtures. `--work` sets that directory. Each case uses only its own test windows. Desktop tests temporarily change the focused window and the clipboard. A test fails when an expected result is absent or the desktop interrupts the gesture.

The resize case loads a loopback HTTP page that reports its viewport size. It measures the time from mouse release to the first fully covering submission and splits it into the host queue, Wayland configure and acknowledgment, buffer commit, pixel copy, and Core Animation submission. It also reports the peak uncovered area, live configures, completed resize frames during the drag, and whether an earlier resize was outstanding at release. `--resize-live` verifies the size change in the Cocoa window before mouse-up. The optional wire log measures the interval from Chromium dispatching the configure to sending its acknowledgment, and subtracts it from the host configure-to-ack interval to show the time spent outside that interval. `--perf` preserves the VMIA timeline in `chromium.perf.jsonl`.

The companion Cocoa test checks duplicate basenames, no-overwrite publication, interrupted file copies, and a paste reader that closes before staging.

```sh
xcrun clang -Wall -Wextra -Werror -fobjc-arc -framework Cocoa \
  tests/gui/cocoa_file_drop.m runtime/legacy/gui/cocoa/file_drop.m runtime/legacy/gui/cocoa/file_copy.c \
  -o /tmp/vmia-cocoa-file-drop
/tmp/vmia-cocoa-file-drop
```

## Qt Quick GPU benchmark

Build the optional renderer on Apple Silicon with Xcode, `uv`, Ninja, `pkg-config`, and the ANGLE and libepoxy frameworks from UTM. The test rootfs needs the Alpine `qt6-qtwayland` package, Mesa with `virpipe`, and `/usr/lib/qt6/bin/qmlscene`.

```sh
sh runtime/legacy/build_macos_gpu.sh work/qt-gpu-support /Applications/UTM.app
sh runtime/legacy/build_macos_app.sh work/qt-gpu/VMIA.app "$alpine_rootfs" work/qt-gpu-support
python3 tests/gui/e2e/qt_quick_gpu.py work/qt-gpu/VMIA.app work/qt-gpu/results --trials 3
python3 tests/gui/e2e/qt_quick_gpu.py work/qt-gpu/VMIA.app work/qt-gpu/metal --mode gpu --metal-trace
```

Use `VMIA.app/Contents/MacOS/vmia shell --gpu COMMAND` to launch a guest with VirGL and ANGLE Metal. The builder installs and signs the renderer and its frameworks in the app. The app opens the bundled rootfs in place and runs the bundled worker and renderer directly.

The benchmark runs one animated Qt Quick scene in both modes. It checks the bundled process paths, the selected renderer, and the absence of a materialized runtime and rootfs in the temporary state directory. It records intervals between Core Animation layer submissions and CPU time summed across the VMIA process tree. CPU percentages use one fully occupied core as 100%. The separate Metal recording does not enter the performance comparison.

### Direct IOSurface presentation

Build the ARM64 Mesa variant in Docker and include it alongside the optional GPU renderer. The bundle keeps the two GPU modes independently selectable.

```sh
sh runtime/legacy/build_macos_gpu.sh work/qt-gpu-support /Applications/UTM.app
sh runtime/legacy/build_macos_iosurface_mesa.sh work/qt-iosurface-mesa
sh runtime/legacy/build_macos_app.sh work/qt-iosurface/VMIA.app "$alpine_rootfs" \
  work/qt-gpu-support work/qt-iosurface-mesa
python3 tests/gui/e2e/qt_quick_gpu.py work/qt-iosurface/VMIA.app work/qt-iosurface/results \
  --mode compare-direct --trials 3
```

`shell --gpu-direct` selects the packaged driver. On eligible full-frame Qt Quick swaps, VirGL renders directly into an IOSurface-backed Metal texture. The renderer passes its Mach right to Cocoa. Mesa retires the render target after handing it off so the next frame cannot overwrite a surface that Core Animation still owns. The benchmark rejects any measured frame that used the pixel-copy path in direct mode.

### VirGL hotplug

```sh
python3 tests/gui/e2e/qt_quick_hotplug.py work/qt-iosurface/VMIA.app work/qt-iosurface/hotplug
python3 tests/gui/e2e/qt_quick_hotplug.py work/qt-iosurface/VMIA.app work/qt-iosurface/hotplug --direct
```

The test passes one end of a connected Unix datagram socket to `shell --gpu [--gpu-control-fd FD]`. The control endpoint accepts `status`, `detach` and `attach` as individual datagrams. A successful request replies with `ok attached GENERATION` or `ok absent GENERATION`. Invalid transitions reply with `error MESSAGE`.

The test checks for Metal-backed Qt Quick frames, removes the renderer, and waits for the old Qt process to report a vtest transport error and exit. Current Mesa virpipe can abort or crash on that error. The test keeps an old socket across reattachment to verify it stays disconnected, then runs the same animation in a new Qt process in the same VMIA session. The second scene exits after 90 swaps. The test captures the two renderer PIDs, the old guest exit status, and Cocoa frame counts in each presentation mode.

### Qt Quick recovery in the same process

Build the Qt plugin on Alpine ARM64 with the same Qt minor version as the rootfs. The builder needs `build-base`, `cmake`, `pkgconf`, `qt6-qtbase-dev`, `qt6-qtdeclarative-dev`, `mesa-dev` and `wayland-dev`.

```sh
cmake -S runtime/legacy/gui/qt_gpu -B work/qt-gpu-build -DCMAKE_BUILD_TYPE=Release
cmake --build work/qt-gpu-build
cmake --install work/qt-gpu-build --prefix "$PWD/work/qt-gpu-install"
```

Pass that install directory as the fifth argument to `build_macos_app.sh`. With the plugin bundled, a GPU session using `--gpu-control-fd` loads the plugin through Qt's generic plugin loader. The same `detach` and `attach` commands coordinate a device transition through Wayland. For the transport-loss test above, use a bundle without the recovery plugin.

```sh
python3 tests/gui/e2e/qt_quick_recovery.py VMIA.app work/qt-recovery-results
python3 tests/gui/e2e/qt_quick_recovery.py VMIA.app work/qt-recovery-results --direct
```

The recovery test checks the original Qt worker PID, Cocoa window ID and QML state across the transition. It checks that the old transport stays disconnected and that both generations render with Metal. The display holds the last rendered frame until the replacement scene graph begins presenting.

Use the rebuilt Mesa driver and the Qt recovery plugin for unexpected renderer failure. With `--crash`, the test sends `SIGKILL` to the live VirGL helper and supplies no control descriptor. It waits for VMIA to publish a replacement automatically and for the original Qt window to present again. Both presentation modes use the bundled loss-aware Mesa driver when the recovery plugin is present.

```sh
python3 tests/gui/e2e/qt_quick_recovery.py VMIA.app work/qt-recovery-results --crash
python3 tests/gui/e2e/qt_quick_recovery.py VMIA.app work/qt-recovery-results --crash --direct
```


### Wayland connection across a checkpoint

Build the protocol fixture in an ARM64 Alpine build environment, then use the signed macOS app:

```sh
cc -O2 -Wall -Wextra -Werror -static -no-pie -Wl,-z,max-page-size=16384 \
  tests/gui/e2e/wayland_checkpoint.c -o wayland-checkpoint
python3 tests/gui/e2e/wayland_checkpoint.py VMIA.app wayland-checkpoint work/wayland-checkpoint
python3 tests/gui/e2e/wayland_checkpoint.py VMIA.app wayland-checkpoint work/wayland-discard --discarded-snapshots 35
```

The desktop instance stays up across the worker replacement. The fixture verifies that the new worker receives the queued Wayland callback exactly once and completes a fresh round trip over the same connection. It also checks an event counter whose aliases share a pending 64-bit value but keep separate close-on-exec flags. A saved Wayland connection can be restored once against its original instance broker.

The discard test keeps one restorable image while repeatedly unlinking other images. The original broker must free the discarded connections and still restore the kept image.

### Foreground CLI Wayland

On a logged-in Apple Silicon Mac, run the Wayland protocol fixture through the CLI on both architectures. It verifies that the guest receives the runtime socket, completes a Wayland round trip and gets `ECONNREFUSED` for an unbound abstract socket. Set `ZIG` to the compiler path if it is outside `PATH`.

These need `vmia run --gui`, which macOS's `vmia` does not have yet (`runtime/refactor/31-cli.md`,
section 7, step 4); until then they fail.

```sh
sh tests/gui/e2e/wayland_cli.sh ./vmia linux/amd64 /path/to/alpine-x64
sh tests/gui/e2e/wayland_cli.sh ./vmia linux/arm64 /path/to/alpine-arm64
```

### Qt Quick checkpoint and GPU reattachment

Use the same signed bundle with the direct IOSurface Mesa driver and the Qt recovery plugin:

```sh
python3 tests/gui/e2e/qt_quick_checkpoint.py VMIA.app work/qt-checkpoint --trials 3
python3 tests/gui/e2e/qt_quick_checkpoint.py VMIA.app work/qt-checkpoint-cold --trials 5 --cold-cache
```

The driver runs the same Qt Quick recovery scene, detaches the GPU, and checkpoints the workload through the live instance broker. After the old worker exits, the driver restores a new worker and probes the native window with F8 every 50 ms until QML replies while the GPU is absent. It measures from the new worker's start and checks that the reply contains the saved QML state. Next it attaches a fresh renderer and measures the first IOSurface layer submission to the same Cocoa window. Each trial saves its timing and guest logs alongside the shared host log.

One broker stays online throughout the series. Each trial captures a fresh instance of the scene because a successful restore consumes its saved Wayland connection. In cold-cache mode the driver invalidates only the snapshot file with `msync` and checks that `mincore` reports zero resident pages before worker launch. The first trial also checks that the broker rejects a second restore of the exact same snapshot.

## eudev camera hotplug

Build the Mac app with an Alpine ARM64 desktop rootfs containing `eudev` and `qt6-qtwayland`. Build the guest probe on Alpine ARM64 with `build-base`, `linux-headers`, `qt6-qtbase-dev` and `eudev-dev`.

```sh
g++ -std=c++17 -O2 tests/gui/e2e/udev_camera_qt.cpp -o camera-probe \
  $(pkg-config --cflags --libs Qt6Widgets libudev)
```

On macOS, run `python3 tests/gui/e2e/udev_camera.py VMIA.app camera-probe work/udev-camera-results`. The probe uses libudev's `udev` channel and checks the `v4l_id` property and eudev database. The driver starts two instances from the same signed app, checks that attaching to one does not affect the other, and verifies distinct V4L2 frames before and after reattachment. The old file descriptor stays invalid and the original Qt app displays the replacement frame.

### eudev camera cold restore

Use the same guest probe with a bundle from the shared Darwin worker. The [runtime regression suite](../../elf-runtime/README.md#mac-桌面快照回归) runs the cold restore and publication rollback as separate cases. It checks the Cocoa window title and asks the guest's Qt event loop to activate the button. The direct driver can also exercise the Cocoa mouse path with `--native-input`, which needs Accessibility permission and an idle host pointer. Both modes need access to inspect window titles.

```sh
xcrun swiftc tests/gui/e2e/desktop.swift -o work/desktop-input
python3 tests/gui/e2e/udev_camera_checkpoint.py VMIA.app camera-probe work/udev-checkpoint-results \
  --desktop-tool work/desktop-input
```

The driver first verifies that a connected camera blocks capture. It detaches the camera and activates the Qt button. An occupied destination must preserve both the existing file and the running desktop. The button increments the same counter after rollback, and a retry saves once the path is available and waits for the original process tree to exit. The saved Qt application reconnects to Wayland, and the counter advances again while the camera is absent. Reattaching delivers a fresh event to the saved libudev subscription. The guest opens the replacement device and checks that the original descriptor still returns `ENODEV`. Both launches must use the signed bundle paths and leave the runtime cache empty.
