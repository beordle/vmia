#!/bin/sh
# The static fixture isolates exec/FD/wait from dyld. The other modes use the installed Apple
# system volume read-only, with the exact dyld and frameworks shipped by that macOS build.
set -eu
unset ELFRUN_WRITABLE_ROOT

if [ "$#" -lt 3 ] || [ "$#" -gt 4 ]; then
    echo "usage: $0 /absolute/path/to/elfrun OUT static|libsystem|session|bootstrap|windowserver|mach|mach-platform|iokit|notify|screens|appkit|appkit-auto|overlay|file-flags|sandbox-files|sandbox-mmap|sandbox-sysctl|shm|launchd|launchd-external|boot-darwin [MACOS_ROOTFS]" >&2
    exit 2
fi
elfrun=$1
mode=$3
[ "$mode" != sandbox-unlink ] || mode=sandbox-files
platform_test=0
if [ "$mode" = mach-platform ]; then
    mode=mach
    platform_test=1
fi
macos_root=${4-/}
external_root=0
if [ "$mode" = launchd-external ]; then
    mode=launchd
    external_root=1
fi
if [ "$#" -eq 4 ]; then
    case "$mode" in
        overlay|launchd|sandbox-mmap|shm|boot-darwin)
            if [ ! -d "$macos_root" ]; then
                echo "macOS rootfs directory not found: $macos_root" >&2
                exit 2
            fi
            ;;
        *)
            echo "MACOS_ROOTFS is supported by overlay, launchd, sandbox-mmap, shm and boot-darwin" >&2
            exit 2
            ;;
    esac
fi
mkdir -p "$2"
out=$(cd "$2" && pwd -P)
if [ "$mode" = boot-darwin ]; then
    log="$out/boot.log"
    instance=$(mktemp -d /tmp/vmia-darwin-boot.XXXXXX)
    control="$instance/control"
    ELFRUN_TRACE=1 "$elfrun" boot-darwin --rootfs "$macos_root" --instance "$control" </dev/null >"$log" 2>&1 &
    launcher=$!
    stop_boot() {
        kill -TERM "$launcher" 2>/dev/null || :
        wait "$launcher" || :
        rmdir "$instance" || :
    }
    trap stop_boot EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    attempt=0
    while kill -0 "$launcher" 2>/dev/null && [ "$attempt" -lt 60 ]; do
        if grep -qxF 'elfrun Darwin init pid=1 path=/sbin/launchd' "$log" &&
           grep -qF 'Mach-O path=/usr/libexec/smd ' "$log" &&
           grep -qE '\(system/com\.apple\.xpc\.smd \[[0-9]+\]\).*Successfully spawned smd\[' "$log"; then
            "$elfrun" instance-stop "$control"
            wait "$launcher"
            trap - EXIT
            rmdir "$instance"
            printf 'Stock guest launchd[1] started com.apple.xpc.smd. See %s\n' "$log"
            exit 0
        fi
        attempt=$((attempt + 1))
        sleep 1
    done
    if kill -0 "$launcher" 2>/dev/null; then
        printf 'Timed out waiting for com.apple.xpc.smd. See %s\n' "$log" >&2
    else
        boot_status=0
        wait "$launcher" || boot_status=$?
        trap - EXIT
        rmdir "$instance" || :
        printf 'Darwin boot exited (%s) before starting com.apple.xpc.smd. See %s\n' "$boot_status" "$log" >&2
    fi
    exit 1
fi

here=$(cd "$(dirname "$0")" && pwd -P)
fixtures="$here/fixtures"
mkdir -p "$out/root"

if [ "$mode" = launchd ]; then
    parent_source="$fixtures/darwin_launchd_parent.c"
    parent_elf=${LINUX_PID1_ELF:-}
else
    parent_source="$fixtures/darwin_exec_parent.c"
    parent_elf=${LINUX_PARENT_ELF:-}
fi
if [ -n "$parent_elf" ]; then
    cp "$parent_elf" "$out/root/parent"
else
    "${ZIG:-zig}" cc -target aarch64-linux-musl -O2 -static -Wl,-z,max-page-size=16384 \
        "$parent_source" -o "$out/root/parent"
fi

case "$mode" in
static)
    xcrun clang -arch arm64 -mmacosx-version-min=13.0 -c "$fixtures/darwin_pipe_child.S" -o "$out/pipe.o"
    xcrun ld -arch arm64 -platform_version macos 13.0 13.0 -e _start -static \
        -o "$out/root/pipe-child" "$out/pipe.o"
    exec "$elfrun" run --rootfs "$out/root" /parent /pipe-child
    ;;
libsystem)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_libsystem_child.c" -o "$out/root/libsystem-child"
    exec "$elfrun" run --rootfs / "$out/root/parent" "$out/root/libsystem-child"
    ;;
session)
    xcrun clang -arch arm64 -O2 -Wno-deprecated-declarations "$fixtures/darwin_session_child.c" -framework Security \
        -o "$out/root/session-child"
    exec "$elfrun" run --rootfs / "$out/root/parent" "$out/root/session-child"
    ;;
bootstrap)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_bootstrap_child.c" -o "$out/root/bootstrap-child"
    exec "$elfrun" run --gui=host --root / "$out/root/parent" "$out/root/bootstrap-child"
    ;;
windowserver)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_windowserver_child.c" -o "$out/root/windowserver-child"
    exec "$elfrun" run --gui=host --root / "$out/root/parent" "$out/root/windowserver-child"
    ;;
notify)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_notify_child.c" -o "$out/root/notify-child"
    "$elfrun" run --root /:ro --egress deny "$out/root/parent" "$out/root/notify-child" 2>"$out/notify.log" ||
        { cat "$out/notify.log" >&2; exit 1; }
    if grep -q 'vmia darwin-service rpc .* wall_ns=' "$out/notify.log"; then
        echo 'unexpected service timing without tracing' >&2
        exit 1
    fi
    log="$out/notify-trace.log"
    "$elfrun" run --root /:ro --egress deny --debug darwin-service-trace \
        "$out/root/parent" "$out/root/notify-child" 2>"$log" ||
        { cat "$log" >&2; exit 1; }
    for kind in rpc send; do
        grep -Eq "vmia darwin-service $kind .*kr=0.* wall_ns=[0-9]+ cpu_ns=[0-9]+" "$log" ||
            { echo "missing service timing for $kind" >&2; exit 1; }
    done
    # Check what this OS actually requested. Do not assume a fixed libnotify message ID or QoS.
    awk '
        /vmia darwin-service lookup com[.]apple[.]system[.]notification_center -> kr=0 port=/ {
            sub(/^.* port=/, "ep=")
            notify = $0
        }
        /vmia darwin-service rpc / && notify && index($0, notify " ") {
            ++calls
            if (!/ qos_requested=0 qos_forwarded=0$/ && !/ qos_requested=1 qos_forwarded=1$/) bad = 1
        }
        END { exit (!calls || bad) }
    ' "$log" || { echo "missing or mismatched notification QoS flags" >&2; exit 1; }
    ;;
screens)
    xcrun clang -arch arm64 -O2 "$fixtures/darwin_screens_child.c" -framework CoreGraphics \
        -o "$out/root/screens-child"
    exec "$elfrun" run --gui=host --root / "$out/root/parent" "$out/root/screens-child"
    ;;
appkit|appkit-auto)
    automated=0
    [ "$mode" != appkit-auto ] || automated=1
    xcrun clang -arch arm64 -fobjc-arc -DVMIA_APPKIT_SMOKE_EVENTS="$automated" \
        "$fixtures/darwin_appkit_child.m" -framework AppKit -framework CoreGraphics \
        -o "$out/root/appkit-child"
    exec "$elfrun" run --gui=host --root / "$out/root/parent" "$out/root/appkit-child"
    ;;
mach)
    xcrun clang -arch arm64 -O2 -DVMIA_MACH_PLATFORM_SMOKE="$platform_test" \
        -I "$here/../../runtime" -I "$here/../../runtime/host/posix" \
        "$fixtures/darwin_mach_child.c" -o "$out/root/mach-child"
    exec "$elfrun" run --engine shadow --egress deny --root /:ro --upper "$out/root" /parent /mach-child
    ;;
iokit|overlay|file-flags|sandbox-files|sandbox-mmap|sandbox-sysctl|shm|launchd)
    if [ "$mode" = iokit ]; then
        xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations "$fixtures/darwin_iokit_child.c" -framework IOKit -framework CoreFoundation \
            -framework IOSurface -o "$out/root/iokit-child"
        exec "$elfrun" run --engine shadow --egress deny --root /:ro --upper "$out/root" /parent /iokit-child
    elif [ "$mode" = overlay ]; then
        xcrun clang -arch arm64 -O2 "$fixtures/darwin_workqueue_child.c" -o "$out/root/workqueue-child"
    elif [ "$mode" = file-flags ]; then
        xcrun clang -arch arm64 -O2 "$fixtures/darwin_file_flags_child.c" -o "$out/root/file-flags-child"
    elif [ "$mode" = sandbox-files ]; then
        touch "$out/root/vmia-xattr-open" "$out/root/vmia-xattr-restricted" "$out/root/vmia-xattr-pattern"
        xattr -w com.example.vmia.attribute sample "$out/root/vmia-xattr-open"
        xattr -w com.example.vmia.attribute restricted "$out/root/vmia-xattr-restricted"
        xattr -w user.vmia.vfs-fixture private "$out/root/vmia-xattr-open"
        xattr -w com.example.vmia.named hidden "$out/root/vmia-xattr-open"
        ln -s /vmia-xattr-restricted "$out/root/vmia-xattr-alias"
        mkdir -p "$out/root/vmia-read-policy/AB-19"
        printf 'r' > "$out/root/vmia-read-policy/AB-19/blocked"
        touch "$out/root/vmia-read-policy/AB-19/blocked-extra"
        ln -s /vmia-read-policy/AB-19/blocked "$out/root/vmia-read-policy/alias"
        xcrun clang -arch arm64 -O2 -DVMIA_MIXED_EXEC "$fixtures/darwin_sandbox_namespace_child.c" -framework IOKit \
            -framework CoreFoundation \
            -o "$out/root/namespace-child"
        cp "$out/root/namespace-child" "$out/root/namespace-exec-interpreter"
        "${ZIG:-zig}" cc -target aarch64-linux-musl -O2 -static -Wl,-z,max-page-size=16384 \
            "$fixtures/darwin_sandbox_namespace_child.c" -o "$out/root/namespace-linux"
    elif [ "$mode" = sandbox-mmap ]; then
        xcrun clang -arch arm64 -O2 "$fixtures/darwin_sandbox_map_child.c" -o "$out/root/sandbox-map-child"
    elif [ "$mode" = sandbox-sysctl ]; then
        xcrun clang -arch arm64 -O2 "$fixtures/darwin_sysctl_child.c" -o "$out/root/sysctl-child"
    elif [ "$mode" = shm ]; then
        xcrun clang -arch arm64 -O2 -Wall -Wextra -Werror "$fixtures/darwin_shm_child.c" -o "$out/root/shm-child"
        exec "$elfrun" run --engine shadow --egress deny --root "$macos_root:ro" --upper "$out/root" /parent /shm-child
    else
        # PID 1 tries the system cache path before the OS Cryptex has been set up in the guest.
        cache=/System/Library/dyld
        cryptex_cache=/System/Cryptexes/OS$cache
        if [ ! -d "${macos_root%/}$cache" ] && [ -d "${macos_root%/}$cryptex_cache" ] && [ ! -e "$out/root$cache" ] &&
           [ ! -L "$out/root$cache" ]; then
            mkdir -p "$out/root/System/Library"
            ln -s "$cryptex_cache" "$out/root$cache"
        fi
        if [ "$external_root" -eq 1 ]; then
            # tzinit replaces data-volume symlinks. Precreate its writable directory in the upper
            # so that the host broker can update entries even when the lower directory has mode 0555.
            mkdir -p "$out/root/private/var/db/timezone"
        fi
    fi
    instance=$(mktemp -d /tmp/vmia-overlay.XXXXXX)
    control="$instance/control"
    set -- "$elfrun" instance --rootfs "$macos_root"
    if [ "$external_root" -eq 1 ]; then set -- "$@" --darwin-external-root; fi
    if [ "$mode" = launchd ] || [ "$mode" = file-flags ] || [ "$mode" = sandbox-sysctl ]; then
        ELFRUN_USER=0:0 ELFRUN_ROOT_UPPER="$out/root" "$@" "$control" &
    else
        ELFRUN_ROOT_UPPER="$out/root" "$@" "$control" &
    fi
    launcher=$!
    stop_instance() {
        "$elfrun" instance-stop "$control" || kill "$launcher" 2>/dev/null || :
        wait "$launcher" || :
        rmdir "$instance" || :
    }
    trap stop_instance EXIT
    attempt=0
    while [ ! -S "$control" ]; do
        if [ "$attempt" -eq 50 ] || ! kill -0 "$launcher" 2>/dev/null; then
            echo "macOS overlay instance did not start" >&2
            exit 1
        fi
        attempt=$((attempt + 1))
        sleep 0.1
    done
    if [ "$mode" = launchd ]; then
        "$elfrun" run --instance "$control" /parent
    elif [ "$mode" = file-flags ]; then
        "$elfrun" run --instance "$control" /parent /file-flags-child
    elif [ "$mode" = sandbox-files ]; then
        "$elfrun" instance-camera "$control" attach
        "$elfrun" run --instance "$control" /parent /namespace-child
        "$elfrun" run --instance "$control" /namespace-linux inbound-start
    elif [ "$mode" = sandbox-mmap ]; then
        "$elfrun" run --instance "$control" /parent /sandbox-map-child
    elif [ "$mode" = sandbox-sysctl ]; then
        "$elfrun" run --instance "$control" /parent /sysctl-child
    else
        "$elfrun" run --instance "$control" /bin/sh -c 'printf "Apple shell entered\n" > /vmia-boot-ok'
        [ "$(cat "$out/root/vmia-boot-ok")" = "Apple shell entered" ]
        "$elfrun" run --instance "$control" /parent /workqueue-child
    fi
    ;;
*)
    echo "unknown mode: $mode" >&2
    exit 2
    ;;
esac
