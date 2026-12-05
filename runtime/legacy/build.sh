#!/bin/sh
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    printf '%s\n' 'usage: sh runtime/build.sh BUILD_DIRECTORY [ALPINE_ROOTFS]' >&2
    exit 2
fi
if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf '%s\n' 'the first worker builds on Apple Silicon macOS' >&2
    exit 2
fi

source_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$1"
build_dir=$(CDPATH= cd -- "$1" && pwd)
bundle="$build_dir/ELFRuntimeWorker.app"
mkdir -p "$bundle/Contents/MacOS"
cp "$source_dir/macos/Info.plist" "$bundle/Contents/Info.plist"
if [ "$#" -eq 2 ]; then
    rootfs=$2
    fixture_define=
    set -- --alpine-profile "$rootfs"
    if [ -n "${ELFRUN_MUSL_FIXTURES:-}" ]; then
        set -- "$@" "$ELFRUN_MUSL_FIXTURES"
        fixture_define=-DELF_RUNTIME_MUSL_FIXTURES
    fi
    if [ -n "${ELFRUN_MUSL_TEST_ELF:-}" ]; then
        set -- "$@" --test-elf "$ELFRUN_MUSL_TEST_ELF"
        fixture_define=-DELF_RUNTIME_MUSL_FIXTURES
    fi
    python3 "$source_dir/macos/rewrite_x18.py" "$@" >"$build_dir/alpine_profile.h"
    set -- -DELF_RUNTIME_ALPINE ${fixture_define:+"$fixture_define"} -I "$build_dir"
    if [ "${ELFRUN_ALPINE_NODE_PROFILE:-0}" = 1 ]; then
        python3 "$source_dir/macos/rewrite_x18.py" --node-profile "$rootfs" >"$build_dir/node_profile.h"
        set -- "$@" -DELF_RUNTIME_NODE
    fi
    if [ "${ELFRUN_ALPINE_PYTHON_PROFILE:-0}" = 1 ]; then
        python3 "$source_dir/macos/rewrite_x18.py" --python-profile "$rootfs" >"$build_dir/python_profile.h"
        set -- "$@" -DELF_RUNTIME_PYTHON
    fi
    if [ "${ELFRUN_ALPINE_CLI_PROFILE:-0}" = 1 ]; then
        python3 "$source_dir/macos/rewrite_x18.py" --cli-profile "$rootfs" >"$build_dir/cli_profile.h"
        set -- "$@" -DELF_RUNTIME_CLI_TOOLS
    fi
    if [ "${ELFRUN_ALPINE_INSTALL_TOOLS:-0}" = 1 ]; then
        python3 "$source_dir/macos/rewrite_x18.py" --install-tools-profile "$rootfs" >"$build_dir/install_tools_profile.h"
        set -- "$@" -DELF_RUNTIME_INSTALL_TOOLS
        if [ -f "$rootfs/usr/bin/zstd" ]; then set -- "$@" -DELF_RUNTIME_INSTALL_ZSTD; fi
    fi
else
    set --
fi
if [ "${ELFRUN_BUILD_JIT_PROBE:-0}" = 1 ]; then
    set -- "$@" -DELF_RUNTIME_JIT_PROBE -I "$source_dir/macos" \
        "$source_dir/macos/jit_alias.c" "$source_dir/../../tests/legacy/elf-runtime/fixtures/jit_alias_macos.c"
fi
translator_library=
if [ -n "${ELFRUN_UNICORN:-}" ]; then
    if [ ! -f "$ELFRUN_UNICORN/include/unicorn/unicorn.h" ] || [ ! -f "$ELFRUN_UNICORN/lib/libunicorn.a" ]; then
        printf '%s\n' 'ELFRUN_UNICORN must point to an ARM64 Unicorn installation with headers and lib/libunicorn.a' >&2
        exit 2
    fi
    translator_library="$ELFRUN_UNICORN/lib/libunicorn.a"
    set -- "$@" -DELF_RUNTIME_FIXED_ARM64 -isystem "$ELFRUN_UNICORN/include" \
        "$source_dir/macos/fixed_elf.c" "$source_dir/macos/fixed_aot.c"
fi
xcrun clang -O2 -Wall -Wextra -Werror -DVMIA_DOH "$source_dir/core/dns.c" "$source_dir/core/egress.c" \
    "$source_dir/macos/launcher.c" "$source_dir/macos/instance.c" "$source_dir/macos/instance_control.c" \
    "$source_dir/macos/process.c" "$source_dir/macos/rootfs.c" "$source_dir/macos/rootfs_ipc.c" "$source_dir/macos/local_namespace.c" \
    "$source_dir/macos/instance_jobs.c" "$source_dir/macos/tty_mode.c" "$source_dir/core/job_control.c" \
    "$source_dir/macos/ipc.c" "$source_dir/macos/session_control.c" "$source_dir/core/session_checkpoint.c" \
    -lcurl -o "$build_dir/elfrun"
sh "$source_dir/macos/build_cli.sh" "$build_dir/vmia"
xcrun clang -O2 -Wall -Wextra -Werror \
    "$@" \
    "$source_dir/core/elf.c" "$source_dir/core/elf_rebase.c" "$source_dir/core/linux.c" "$source_dir/core/vdso.c" \
    "$source_dir/core/futex.c" "$source_dir/core/waiter.c" "$source_dir/core/pipe.c" "$source_dir/core/epoll.c" \
    "$source_dir/core/mm.c" "$source_dir/core/signal.c" "$source_dir/core/sysvipc.c" \
    "$source_dir/core/namecodec.c" "$source_dir/core/vfs.c" "$source_dir/core/netlink.c" \
    "$source_dir/core/fd_table.c" "$source_dir/core/file_io.c" "$source_dir/core/fd_events.c" "$source_dir/core/socket.c" "$source_dir/core/dns.c" "$source_dir/core/egress.c" \
    "$source_dir/macos/worker.c" \
    "$source_dir/perf/darwin/worker.c" \
    "$source_dir/macos/darwin_guest.c" \
    "$source_dir/macos/fd_events.c" \
    "$source_dir/macos/unix_message.c" \
    "$source_dir/macos/guest_futex.c" \
    "$source_dir/macos/guest_jit.c" \
    "$source_dir/macos/guest_code.c" \
    "$source_dir/macos/checkpoint.c" "$source_dir/macos/session.c" "$source_dir/core/session_checkpoint.c" \
    "$source_dir/../core/mm/pager.c" \
    "$source_dir/arch/aarch64/shadow_emit.c" \
    "$source_dir/macos/fixed_native.c" \
    "$source_dir/macos/syscall_entry.c" \
    "$source_dir/macos/signal_frame.c" \
    "$source_dir/macos/rootfs.c" "$source_dir/macos/rootfs_ipc.c" "$source_dir/macos/local_namespace.c" "$source_dir/macos/ipc.c" \
    "$source_dir/macos/instance_jobs.c" "$source_dir/macos/tty_mode.c" "$source_dir/core/job_control.c" \
    "$source_dir/macos/entry.S" "$source_dir/arch/aarch64/shadow_entry.S" ${translator_library:+"$translator_library"} -o "$bundle/Contents/MacOS/ELFRuntimeWorker"
entitlements="$source_dir/macos/sandbox.plist"
if [ "${ELFRUN_BUILD_NETWORK:-0}" = 1 ]; then
    entitlements="$build_dir/network-sandbox.plist"
    cp "$source_dir/macos/sandbox.plist" "$entitlements"
    /usr/libexec/PlistBuddy -c 'Add :com.apple.security.network.client bool true' \
        -c 'Add :com.apple.security.network.server bool true' "$entitlements"
fi
codesign --force --sign - --options runtime --entitlements "$entitlements" "$bundle"
codesign --verify --strict "$bundle"
