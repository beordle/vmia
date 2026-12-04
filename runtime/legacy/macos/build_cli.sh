#!/bin/sh
set -eu

out_path=$1
shift
source_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

exec xcrun clang -std=c11 -O2 -Wall -Wextra -Werror "$@" \
    "$source_dir/cli/vmia.c" "$source_dir/gui/wayland/wayland.c" \
    "$source_dir/core/gpu_device.c" "$source_dir/core/desktop_tray.c" "$source_dir/gui/macos_gpu/renderer.c" \
    "$source_dir/bundle/payload.c" "$source_dir/bundle/tar.c" \
    "$source_dir/gui/cocoa/display_cocoa.m" "$source_dir/gui/cocoa/file_drop.m" "$source_dir/gui/cocoa/tray_cocoa.m" \
    "$source_dir/gui/cocoa/file_export.m" "$source_dir/gui/cocoa/file_copy.c" \
    "$source_dir/perf/darwin/record.c" "$source_dir/macos/instance_control.c" "$source_dir/macos/ipc.c" \
    "$source_dir/macos/audio.m" \
    -fobjc-arc -framework Cocoa -framework QuartzCore -framework IOSurface -framework ImageIO \
    -framework CoreAudio -framework AudioToolbox -framework AVFoundation -o "$out_path"
