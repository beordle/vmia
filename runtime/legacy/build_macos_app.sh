#!/bin/sh
set -eu

if [ "$#" -lt 2 ] || [ "$#" -gt 5 ]; then
    printf '%s\n' 'usage: sh runtime/build_macos_app.sh OUTPUT.app ALPINE_ARM64_ROOTFS_OR_TAR [GPU_DIRECTORY [IOSURFACE_MESA_DIRECTORY [QT_GPU_DIRECTORY]]]' >&2
    exit 2
fi

output=$1
rootfs=$2
gpu=${3:-}
mesa=${4:-}
qt_gpu=${5:-}
case "$output" in
    *.app) ;;
    *) printf '%s\n' 'OUTPUT must end in .app' >&2; exit 2 ;;
esac
if [ -e "$output" ] || [ -L "$output" ]; then
    printf 'Choose a new output path: %s\n' "$output" >&2
    exit 2
fi
source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$(dirname -- "$output")"
parent=$(CDPATH= cd -- "$(dirname -- "$output")" && pwd)
stage=$(mktemp -d "$parent/.vmia-app.XXXXXX")
trap 'rm -rf "$stage"' EXIT
contents="$stage/VMIA.app/Contents"
alpine="$contents/Resources/Alpine"
mkdir -p "$contents/MacOS" "$contents/Helpers" "$alpine"

if [ -n "$gpu" ]; then
    if [ ! -x "$gpu/bin/virgl_test_server" ]; then
        printf '%s\n' 'GPU_DIRECTORY is missing bin/virgl_test_server' >&2
        exit 2
    fi
    mkdir -p "$contents/Frameworks"
    for framework in EGL GLESv2 epoxy.0; do
        /usr/bin/ditto --noextattr --norsrc --noqtn \
            "$gpu/Frameworks/$framework.framework" "$contents/Frameworks/$framework.framework"
        codesign --force --sign - "$contents/Frameworks/$framework.framework"
    done
    install -m 755 "$gpu/bin/virgl_test_server" "$contents/Helpers/virgl_test_server"
    codesign --force --sign - "$contents/Helpers/virgl_test_server"
    if [ -d "$gpu/Licenses" ]; then
        /usr/bin/ditto "$gpu/Licenses" "$contents/Resources/GPU-Licenses"
    fi
fi

if [ -d "$rootfs" ]; then
    /usr/bin/ditto --noextattr --norsrc --noqtn "$rootfs" "$alpine"
else
    # The uppercase alias can replace the actual binary on a case-insensitive volume.
    /usr/bin/tar -xf "$rootfs" -C "$alpine" \
        --exclude 'usr/bin/Thunar' --exclude './usr/bin/Thunar' \
        --exclude 'dev/*' --exclude './dev/*'
fi
if [ ! -x "$alpine/usr/bin/thunar" ] || [ ! -d "$alpine/run" ] || [ ! -d "$alpine/root" ]; then
    printf '%s\n' 'Use a complete Alpine ARM64 rootfs containing /usr/bin/thunar' >&2
    exit 2
fi
has_udev=0
if [ -x "$alpine/sbin/udevd" ]; then
    has_udev=1
    mkdir -p "$alpine/run/udev" "$alpine/usr/libexec"
    install -m 755 "$source_dir/macos/udev_session.sh" "$alpine/usr/libexec/vmia-udev-session"
fi
if [ -x "$alpine/usr/bin/pulseaudio" ] && [ -x "$alpine/usr/bin/pactl" ]; then
    mkdir -p "$alpine/etc/vmia" "$alpine/usr/libexec" "$alpine/etc/pulse/client.conf.d"
    install -m 644 "$source_dir/macos/audio/default.pa" "$alpine/etc/vmia/audio.pa"
    install -m 755 "$source_dir/macos/audio/service.sh" "$alpine/usr/libexec/vmia-audio-service"
    cat > "$alpine/etc/pulse/client.conf.d/50-vmia.conf" <<'EOF'
default-server = unix:/tmp/.vmia-audio/native
autospawn = no
enable-shm = no
EOF
fi
if [ -n "${VMIA_GTK_CHECKPOINT_MODULE:-}" ]; then
    mkdir -p "$alpine/usr/lib/vmia"
    install -m 644 "$VMIA_GTK_CHECKPOINT_MODULE" "$alpine/usr/lib/vmia/libgtk-checkpoint.so"
fi
if [ -n "${VMIA_TRAY_HELPER:-}" ]; then
    mkdir -p "$alpine/usr/libexec"
    install -m 755 "$VMIA_TRAY_HELPER" "$alpine/usr/libexec/vmia-tray"
fi
if [ -x "$alpine/usr/libexec/vmia-tray" ]; then
    if [ ! -x "$alpine/usr/bin/dbus-run-session" ] || [ ! -x "$alpine/usr/bin/dbus-daemon" ] ||
       [ ! -f "$alpine/usr/lib/libgio-2.0.so.0" ]; then
        printf '%s\n' 'Tray support requires the Alpine dbus and glib packages in the build rootfs' >&2
        exit 2
    fi
    if [ ! -s "$alpine/etc/machine-id" ] && [ ! -s "$alpine/var/lib/dbus/machine-id" ]; then
        /usr/bin/uuidgen | tr -d '-' | tr '[:upper:]' '[:lower:]' > "$alpine/etc/machine-id"
    fi
fi
if [ -n "$mesa" ]; then
    if [ -z "$gpu" ] || [ ! -f "$mesa/lib/libEGL.so.1" ]; then
        printf '%s\n' 'IOSurface mode requires GPU support and a built IOSURFACE_MESA_DIRECTORY' >&2
        exit 2
    fi
    mkdir -p "$alpine/opt/vmia-iosurface"
    /usr/bin/ditto --noextattr --norsrc --noqtn "$mesa/lib" "$alpine/opt/vmia-iosurface/lib"
    if [ -d "$mesa/share" ]; then
        /usr/bin/ditto --noextattr --norsrc --noqtn "$mesa/share" "$alpine/opt/vmia-iosurface/share"
    fi
    if [ -f "$mesa/virgl-recovery" ]; then
        install -m 644 "$mesa/virgl-recovery" "$alpine/opt/vmia-iosurface/virgl-recovery"
    elif [ -f "$alpine/opt/vmia-iosurface/virgl-recovery" ]; then
        rm "$alpine/opt/vmia-iosurface/virgl-recovery"
    fi
fi

if [ -n "$qt_gpu" ]; then
    recovery="$qt_gpu/plugins/generic/libvmia-gpu-recovery.so"
    if [ -z "$gpu" ] || [ ! -f "$recovery" ]; then
        printf '%s\n' 'Qt GPU recovery requires GPU support and an installed QT_GPU_DIRECTORY' >&2
        exit 2
    fi
    mkdir -p "$alpine/opt/vmia-qt-gpu/plugins/generic"
    install -m 755 "$recovery" "$alpine/opt/vmia-qt-gpu/plugins/generic/libvmia-gpu-recovery.so"
fi

# Translate guest-absolute symlinks into bundle-relative paths before signing.
python3 - "$alpine" <<'PY'
import os
from pathlib import Path
import shutil
import sys

root = Path(sys.argv[1])
for path in root.rglob('*'):
    if not path.is_symlink():
        continue
    target = os.readlink(path)
    if target.startswith('/'):
        path.unlink()
        path.symlink_to(os.path.relpath(root / target.lstrip('/'), path.parent))

# /proc is virtual in the guest. Give the bundled etc/mtab symlink a sealed target.
(root / 'proc').mkdir(exist_ok=True)
mounts = root / 'proc/mounts'
if not mounts.exists() and not mounts.is_symlink():
    mounts.touch()

# The guest /root mount covers this placeholder. File drops go into the
# user's writable home directory, even with the signed system tree read-only.
drop = root / 'run/vmia-drops'
if drop.is_symlink() or drop.is_file():
    drop.unlink()
elif drop.is_dir():
    shutil.rmtree(drop)
(root / 'root/.vmia-drops').mkdir(exist_ok=True)
drop.symlink_to('../root/.vmia-drops')
PY

if [ "$has_udev" -eq 1 ]; then
    ELFRUN_BUILD_NETWORK=1 sh "$source_dir/../build.sh" "$stage/runtime"
    sh "$source_dir/macos/build_cli.sh" "$stage/runtime/desktop-vmia"
    mv "$stage/runtime/desktop-vmia" "$stage/runtime/vmia"
else
    ELFRUN_BUILD_NETWORK=1 sh "$source_dir/build.sh" "$stage/runtime"
fi
mv "$stage/runtime/vmia" "$contents/MacOS/vmia"
mv "$stage/runtime/elfrun" "$contents/Helpers/elfrun"
mv "$stage/runtime/ELFRuntimeWorker.app" "$contents/Helpers/ELFRuntimeWorker.app"
cp "$source_dir/macos/DesktopInfo.plist" "$contents/Info.plist"
codesign --force --sign - "$contents/Helpers/elfrun"
codesign --verify --strict "$contents/Helpers/ELFRuntimeWorker.app"
codesign --force --sign - "$stage/VMIA.app"
codesign --verify --deep --strict "$stage/VMIA.app"
mv "$stage/VMIA.app" "$output"
printf 'Built %s\n' "$output"
