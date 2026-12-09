#!/bin/sh
# Automated 3-axis verification matrix: ISA x Host x Feature, with content-addressed caching.
# Records last passed timestamp, git branch, and commit ID for every cell.
#
# Usage:
#   sh tests/matrix/run.sh [--no-cache] [OUT_DIR]
#
# Optional env:
#   ZIG               path to zig 0.15.2 (default: $HOME/.local/bin/zig or zig on PATH)
#   MATRIX_CACHE      cache file path (default: $HOME/.cache/vmia-matrix/cache.json)
#   ROOTFS_X86_64     Alpine x86-64 rootfs dir (default: auto-prepared in $OUT/rootfs-x86_64)
#   ROOTFS_AARCH64    Alpine aarch64 rootfs dir (default: auto-prepared in $OUT/rootfs-aarch64)
set -eu

NO_CACHE=0
if [ "${1:-}" = "--no-cache" ]; then
    NO_CACHE=1
    shift
fi

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
RUNTIME="$ROOT/runtime"
. "$RUNTIME/tools/sources.sh"

OUT="${1:-/tmp/vmia-matrix}"
CACHE="${MATRIX_CACHE:-$HOME/.cache/vmia-matrix/cache.json}"
mkdir -p "$OUT/logs"

if [ -z "${ZIG:-}" ]; then
    if [ -x "$HOME/.local/bin/zig" ]; then ZIG="$HOME/.local/bin/zig"; else ZIG="zig"; fi
fi
export ZIG
export VMIA_OBJECT_CACHE=off

ROOTFS_X86_64="${ROOTFS_X86_64:-$OUT/rootfs-x86_64}"
ROOTFS_AARCH64="${ROOTFS_AARCH64:-$OUT/rootfs-aarch64}"

OS="$(uname -s)"
ARCH="$(uname -m)"
META="$(python3 "$ROOT/tests/matrix/cache.py" meta "$ROOT")"
RUN_AT="$(printf '%s' "$META" | cut -f1)"
RUN_BRANCH="$(printf '%s' "$META" | cut -f2)"
RUN_COMMIT="$(printf '%s' "$META" | cut -f3)"

PASS=0
CACHED=0
SKIP=0
FAIL=0
MD="$OUT/matrix.md"
TSV="$OUT/matrix.tsv"
: > "$TSV"

cat <<EOF > "$MD"
# VMIA Automated Test Matrix ($OS/$ARCH)

- **Run At**: $RUN_AT
- **Branch@Commit**: \`$RUN_BRANCH@$RUN_COMMIT\`
- **Cache**: \`$CACHE\`

| ISA | Host | Feature | Status | Detail | Last Passed | Branch@Commit |
| --- | --- | --- | --- | --- | --- | --- |
EOF

emit_row() {
    isa="$1"; host="$2"; feat="$3"; st="$4"; detail="$5"; passed_at="$6"; ref="$7"
    case "$st" in
        PASS) PASS=$((PASS + 1)) ;;
        CACHED) CACHED=$((CACHED + 1)) ;;
        SKIP) SKIP=$((SKIP + 1)) ;;
        FAIL) FAIL=$((FAIL + 1)) ;;
    esac
    printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$isa" "$host" "$feat" "$st" "$detail" "$passed_at" "$ref" >> "$TSV"
    printf '| %s | %s | %s | **%s** | %s | %s | `%s` |\n' "$isa" "$host" "$feat" "$st" "$detail" "$passed_at" "$ref" >> "$MD"
    printf '  [%-6s] %-8s | %-20s | %-16s | %-34s | %s (%s)\n' "$st" "$isa" "$host" "$feat" "$detail" "$passed_at" "$ref"
}

# Cache probe helper: sets CELL_HIT=1 (and emits CACHED row) or CELL_HIT=0 + CELL_HASH.
probe_cache() {
    isa="$1"; host="$2"; feat="$3"; artifact="$4"
    shift 4
    key="${isa}|${host}|${feat}"
    res="$(python3 "$ROOT/tests/matrix/cache.py" check "$CACHE" "$ROOT" "$key" "$artifact" "$@")"
    tag="$(printf '%s' "$res" | cut -f1)"
    CELL_HASH="$(printf '%s' "$res" | cut -f2)"
    if [ "$NO_CACHE" -eq 0 ] && [ "$tag" = "HIT" ]; then
        c_detail="$(printf '%s' "$res" | cut -f3)"
        c_at="$(printf '%s' "$res" | cut -f4)"
        c_ref="$(printf '%s' "$res" | cut -f5)"
        emit_row "$isa" "$host" "$feat" "CACHED" "$c_detail" "$c_at" "$c_ref"
        CELL_HIT=1
    else
        CELL_HIT=0
    fi
}

pass_cell() {
    isa="$1"; host="$2"; feat="$3"; detail="$4"
    key="${isa}|${host}|${feat}"
    put_res="$(python3 "$ROOT/tests/matrix/cache.py" put "$CACHE" "$ROOT" "$key" "$CELL_HASH" "$detail")"
    p_at="$(printf '%s' "$put_res" | cut -f1)"
    p_ref="$(printf '%s' "$put_res" | cut -f2)"
    emit_row "$isa" "$host" "$feat" "PASS" "$detail" "$p_at" "$p_ref"
}

fail_cell() {
    isa="$1"; host="$2"; feat="$3"; detail="$4"; log="$5"
    emit_row "$isa" "$host" "$feat" "FAIL" "$detail (log: $log)" "-" "${RUN_BRANCH}@${RUN_COMMIT}"
}

skip_cell() {
    isa="$1"; host="$2"; feat="$3"; detail="$4"
    emit_row "$isa" "$host" "$feat" "SKIP" "$detail" "-" "${RUN_BRANCH}@${RUN_COMMIT}"
}

check_gl_pixels() {
    file="$1"
    grep -q '^16,16: 255 0 0 255$' "$file" &&
    grep -q '^24,12: 255 0 0 255$' "$file" &&
    grep -q '^12,40: 255 0 0 255$' "$file" &&
    grep -q '^48,48: 0 0 255 255$' "$file" &&
    grep -q '^60,30: 0 0 255 255$' "$file" &&
    grep -q '^0,0: 0 0 255 255$' "$file" &&
    grep -q '^63,63: 0 0 255 255$' "$file"
}

echo "=== VMIA Automated Test Matrix: ISA x Host x Feature ($OS/$ARCH, $RUN_BRANCH@$RUN_COMMIT) ==="

# ---- 1. Core / Common ------------------------------------------------------------------------
probe_cache "all" "common" "layout" "-" runtime/sources.txt runtime/tools/layout_rules.txt runtime/tools/check_layout.sh tests/matrix/run.sh
if [ "$CELL_HIT" -eq 0 ]; then
    if sh "$ROOT/runtime/tools/check_layout.sh" >"$OUT/logs/layout.log" 2>&1; then
        pass_cell "all" "common" "layout" "check_layout.sh clean"
    else
        fail_cell "all" "common" "layout" "layout violation" "$OUT/logs/layout.log"
    fi
fi

probe_cache "all" "common" "unit:host_gles" "-" runtime/host/gles tests/core/test_host_gles.c
if [ "$CELL_HIT" -eq 0 ]; then
    GLES_UNIT_SRCS="$(runtime_target_sources "$RUNTIME" gles-unit-tests)"
    # shellcheck disable=SC2086
    if cc -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
          -I"$RUNTIME" "$ROOT/tests/core/test_host_gles.c" $GLES_UNIT_SRCS \
          -o "$OUT/test_host_gles" >"$OUT/logs/test_host_gles.log" 2>&1 && \
       "$OUT/test_host_gles" >>"$OUT/logs/test_host_gles.log" 2>&1; then
        pass_cell "all" "common" "unit:host_gles" "ASan+UBSan protocol & tables"
    else
        fail_cell "all" "common" "unit:host_gles" "failed" "$OUT/logs/test_host_gles.log"
    fi
fi

probe_cache "all" "common" "unit:core" "-" runtime/core runtime/abi runtime/host/darwin runtime/host/posix tests/core/test_sched.c tests/core/run.sh
if [ "$CELL_HIT" -eq 0 ]; then
    if [ "$OS" = "Linux" ]; then
        if sh "$ROOT/tests/core/run.sh" "$OUT/unit-core" >"$OUT/logs/unit_core.log" 2>&1; then
            pass_cell "all" "common" "unit:core" "tests/core/run.sh full suite"
        else
            fail_cell "all" "common" "unit:core" "failed" "$OUT/logs/unit_core.log"
        fi
    else
        CORE_SCHED_SRCS="$(runtime_sources "$RUNTIME" core abi abi-x86_64 host-darwin)"
        CORE_SCHED_CFLAGS="$(runtime_cflags "$RUNTIME" host-darwin)"
        # shellcheck disable=SC2086
        if cc -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-deprecated-declarations \
              -fsanitize=address,undefined -fno-sanitize-recover=all \
              -I"$RUNTIME" -I"$RUNTIME/core" -I"$ROOT/tests/core" $CORE_SCHED_CFLAGS \
              "$ROOT/tests/core/test_sched.c" $CORE_SCHED_SRCS -lpthread \
              -o "$OUT/test_sched" >"$OUT/logs/unit_core.log" 2>&1 && \
           "$OUT/test_sched" >>"$OUT/logs/unit_core.log" 2>&1; then
            pass_cell "all" "common" "unit:core" "ASan+UBSan test_sched (M:1)"
        else
            fail_cell "all" "common" "unit:core" "failed" "$OUT/logs/unit_core.log"
        fi
    fi
fi

if command -v node >/dev/null 2>&1; then
    probe_cache "x86_64" "wasm32-browser" "js-syntax" "-" runtime/embed/js/vmia.mjs runtime/embed/web
    if [ "$CELL_HIT" -eq 0 ]; then
        if node --check "$ROOT/runtime/embed/js/vmia.mjs" \
                        "$ROOT/runtime/embed/web/webgpu_gl.mjs" \
                        "$ROOT/runtime/embed/web/gl.mjs" \
                        "$ROOT/runtime/embed/web/audio.mjs" \
                        "$ROOT/runtime/embed/web/screen.mjs" \
                        "$ROOT/runtime/embed/web/desktop.mjs" \
                        "$ROOT/runtime/embed/web/worker.mjs" \
                        "$ROOT/runtime/embed/web/page.mjs" >"$OUT/logs/js_check.log" 2>&1; then
            pass_cell "x86_64" "wasm32-browser" "js-syntax" "8 embed/web mjs modules"
        else
            fail_cell "x86_64" "wasm32-browser" "js-syntax" "syntax error" "$OUT/logs/js_check.log"
        fi
    fi
else
    skip_cell "x86_64" "wasm32-browser" "js-syntax" "node not on PATH"
fi

# ---- 2. Guest bare-syscall drivers (x86_64 + aarch64) ----------------------------------------
for garch in x86_64 aarch64; do
    probe_cache "$garch" "guest-driver" "libEGL+libGLESv2" "$OUT/guest-gles/$garch/libGLESv2.so.2" runtime/guest/gles runtime/host/gles/gles_proto.h runtime/tools/build_guest_gles.sh
    if [ "$CELL_HIT" -eq 0 ]; then
        if sh "$ROOT/runtime/tools/build_guest_gles.sh" "$OUT/guest-gles" "$garch" >"$OUT/logs/guest_${garch}.log" 2>&1; then
            pass_cell "$garch" "guest-driver" "libEGL+libGLESv2" "zero-libc -Werror"
        else
            fail_cell "$garch" "guest-driver" "libEGL+libGLESv2" "build failed" "$OUT/logs/guest_${garch}.log"
        fi
    fi
done

# ---- 3. Cross-host builds --------------------------------------------------------------------
probe_cache "x86_64" "wasm32-browser" "build" "$OUT/wasm/vmia.wasm" runtime/core runtime/host/wasm runtime/host/gles runtime/display runtime/worker runtime/sources.txt
if [ "$CELL_HIT" -eq 0 ]; then
    if sh "$ROOT/runtime/tools/build_wasm.sh" "$OUT/wasm" >"$OUT/logs/build_wasm.log" 2>&1; then
        pass_cell "x86_64" "wasm32-browser" "build" "vmia.wasm (WebGPU+WebGL2+WebAudio)"
    else
        fail_cell "x86_64" "wasm32-browser" "build" "build failed" "$OUT/logs/build_wasm.log"
    fi
fi

# Prepare portable rootfs images via prepare_rootfs.sh when using default $OUT paths.
if [ "$ROOTFS_X86_64" = "$OUT/rootfs-x86_64" ]; then
    sh "$ROOT/tests/matrix/prepare_rootfs.sh" "$OUT" x86_64 >"$OUT/logs/prepare_rootfs_x86_64.log" 2>&1
fi
if [ "$ROOTFS_AARCH64" = "$OUT/rootfs-aarch64" ]; then
    sh "$ROOT/tests/matrix/prepare_rootfs.sh" "$OUT" aarch64 >"$OUT/logs/prepare_rootfs_aarch64.log" 2>&1
fi

if command -v node >/dev/null 2>&1 && [ -f "$OUT/wasm/vmia.wasm" ] && [ -d "$ROOTFS_X86_64/bin" ]; then
    WASM_PACK="$OUT/wasm-alpine-x86_64.pack"
    if [ ! -f "$WASM_PACK" ] || [ "$ROOTFS_X86_64/usr/bin/threads_test" -nt "$WASM_PACK" ]; then
        PYTHONPATH="$RUNTIME/tools" python3 -c "from pathlib import Path; from pack_rootfs import pack_rootfs; pack_rootfs(Path('$ROOTFS_X86_64'), Path('$WASM_PACK').resolve(), ('.',))" >"$OUT/logs/wasm_pack.log" 2>&1
    fi

    probe_cache "x86_64" "wasm32(node)" "smoke" "-" runtime/core runtime/host/wasm runtime/worker runtime/embed/js/vmia.mjs runtime/embed/js/node.mjs
    if [ "$CELL_HIT" -eq 0 ]; then
        if node "$RUNTIME/embed/js/node.mjs" --wasm "$OUT/wasm/vmia.wasm" --image "alpine=$WASM_PACK" run alpine /bin/busybox cat /etc/alpine-release >"$OUT/logs/wasm_smoke.log" 2>&1; then
            pass_cell "x86_64" "wasm32(node)" "smoke" "alpine $(tr -d '\r\n' < "$OUT/logs/wasm_smoke.log")"
        else
            fail_cell "x86_64" "wasm32(node)" "smoke" "failed" "$OUT/logs/wasm_smoke.log"
        fi
    fi

    probe_cache "x86_64" "wasm32(node)" "fork+exec" "-" runtime/core/task runtime/core/sched runtime/host/wasm runtime/worker
    if [ "$CELL_HIT" -eq 0 ]; then
        if node "$RUNTIME/embed/js/node.mjs" --wasm "$OUT/wasm/vmia.wasm" --image "alpine=$WASM_PACK" run alpine /bin/busybox sh -c 'ls / | wc -l && echo WASM_FORK_EXEC_OK' >"$OUT/logs/wasm_fork.log" 2>&1 && \
           grep -q '^WASM_FORK_EXEC_OK$' "$OUT/logs/wasm_fork.log"; then
            pass_cell "x86_64" "wasm32(node)" "fork+exec" "pipe + sh + busybox OK"
        else
            fail_cell "x86_64" "wasm32(node)" "fork+exec" "failed" "$OUT/logs/wasm_fork.log"
        fi
    fi

    probe_cache "x86_64" "wasm32(node)" "threads" "-" runtime/core/sched runtime/core/event runtime/host/wasm runtime/worker tests/matrix/threads_test.c
    if [ "$CELL_HIT" -eq 0 ]; then
        if node "$RUNTIME/embed/js/node.mjs" --wasm "$OUT/wasm/vmia.wasm" --image "alpine=$WASM_PACK" run alpine /usr/bin/threads_test >"$OUT/logs/wasm_threads.log" 2>&1 && \
           grep -q 'THREADS_AND_MM_OK sum=400000 threads=4' "$OUT/logs/wasm_threads.log"; then
            pass_cell "x86_64" "wasm32(node)" "threads" "4 threads + mprotect/munmap (M:1)"
        else
            fail_cell "x86_64" "wasm32(node)" "threads" "failed" "$OUT/logs/wasm_threads.log"
        fi
    fi
fi

probe_cache "x86_64" "linux-x86_64" "build" "$OUT/linux-x86_64/vmia" runtime/core runtime/host/linux runtime/host/gles runtime/worker runtime/sources.txt
if [ "$CELL_HIT" -eq 0 ]; then
    if sh "$ROOT/runtime/tools/build_linux.sh" "$OUT/linux-x86_64" >"$OUT/logs/build_linux.log" 2>&1; then
        pass_cell "x86_64" "linux-x86_64" "build" "musl static (EGL+ALSA/Pulse)"
    else
        fail_cell "x86_64" "linux-x86_64" "build" "build failed" "$OUT/logs/build_linux.log"
    fi
fi

probe_cache "x86_64" "win32-x64" "build" "$OUT/win-x64/vmia.exe" runtime/core runtime/host/win32 runtime/host/gles runtime/sources.txt
if [ "$CELL_HIT" -eq 0 ]; then
    if sh "$ROOT/runtime/tools/build_windows.sh" "$OUT/win-x64" >"$OUT/logs/build_win_x64.log" 2>&1; then
        pass_cell "x86_64" "win32-x64" "build" "vmia.exe (WGL+WinMM)"
    else
        fail_cell "x86_64" "win32-x64" "build" "build failed" "$OUT/logs/build_win_x64.log"
    fi
fi

probe_cache "aarch64" "win32-arm64" "build" "$OUT/win-arm64/vmia-arm64.exe" runtime/core runtime/host/win32 runtime/host/gles runtime/sources.txt
if [ "$CELL_HIT" -eq 0 ]; then
    if sh "$ROOT/runtime/tools/build_windows.sh" "$OUT/win-arm64" --arch aarch64 >"$OUT/logs/build_win_arm64.log" 2>&1; then
        pass_cell "aarch64" "win32-arm64" "build" "vmia-arm64.exe (WGL+WinMM)"
    else
        fail_cell "aarch64" "win32-arm64" "build" "build failed" "$OUT/logs/build_win_arm64.log"
    fi
fi

# ---- 4. macOS Apple Silicon (shadow + hv + migration) & Rosetta ------------------------------
if [ "$OS" = "Darwin" ] && [ "$ARCH" = "arm64" ]; then
    probe_cache "aarch64" "darwin-arm64" "build" "$OUT/macos-arm64/vmia" runtime/core runtime/host/darwin runtime/host/gles runtime/worker runtime/tools/build_macos.sh runtime/sources.txt
    if [ "$CELL_HIT" -eq 0 ]; then
        if sh "$ROOT/runtime/tools/build_macos.sh" "$OUT/macos-arm64" >"$OUT/logs/build_macos_arm64.log" 2>&1; then
            pass_cell "aarch64" "darwin-arm64" "build" "shadow+hv+CGL+AudioQueue signed"
        else
            fail_cell "aarch64" "darwin-arm64" "build" "build failed" "$OUT/logs/build_macos_arm64.log"
        fi
    fi

    probe_cache "x86_64" "darwin-rosetta" "build" "$OUT/macos-x86_64" runtime/core runtime/host/darwin runtime/host/gles runtime/worker runtime/tools/build_macos_rosetta.sh runtime/sources.txt
    if [ "$CELL_HIT" -eq 0 ]; then
        if sh "$ROOT/runtime/tools/build_macos_rosetta.sh" "$OUT/macos-x86_64" >"$OUT/logs/build_macos_x64.log" 2>&1; then
            pass_cell "x86_64" "darwin-rosetta" "build" "CGL+AudioQueue signed"
        else
            fail_cell "x86_64" "darwin-rosetta" "build" "build failed" "$OUT/logs/build_macos_x64.log"
        fi
    fi

    if [ -d "$ROOTFS_AARCH64/bin" ]; then
        if [ "$ROOTFS_AARCH64" != "$OUT/rootfs-aarch64" ]; then
            mkdir -p "$ROOTFS_AARCH64/usr/lib/vmia" "$ROOTFS_AARCH64/usr/bin"
            cp -a "$OUT/guest-gles/aarch64/lib"*.so* "$ROOTFS_AARCH64/usr/lib/vmia/"
            "$ZIG" cc -target aarch64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
                "$ROOT/tests/web/gl_triangle.c" \
                "$OUT/guest-gles/aarch64/libEGL.so.1" "$OUT/guest-gles/aarch64/libGLESv2.so.2" \
                -o "$ROOTFS_AARCH64/usr/bin/gl_triangle"
            "$ZIG" cc -target aarch64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
                "$ROOT/tests/web/audio_beep.c" -lm -o "$ROOTFS_AARCH64/usr/bin/audio_beep"
            "$ZIG" cc -target aarch64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
                "$ROOT/tests/matrix/counter.c" -o "$ROOTFS_AARCH64/usr/bin/counter"
            "$ZIG" cc -target aarch64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
                "$ROOT/tests/matrix/threads_test.c" -lpthread -o "$ROOTFS_AARCH64/usr/bin/threads_test"
        fi

        # 4a. darwin-arm64 (shadow, App Sandbox)
        probe_cache "aarch64" "darwin-arm64(sh)" "smoke" "-" runtime/core runtime/host/darwin runtime/worker
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --root "$ROOTFS_AARCH64" /bin/busybox cat /etc/alpine-release >"$OUT/logs/mac_sh_smoke.log" 2>&1; then
                pass_cell "aarch64" "darwin-arm64(sh)" "smoke" "alpine $(tr -d '\r\n' < "$OUT/logs/mac_sh_smoke.log")"
            else
                fail_cell "aarch64" "darwin-arm64(sh)" "smoke" "busybox failed" "$OUT/logs/mac_sh_smoke.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(sh)" "gpu" "-" runtime/core/gpu runtime/host/gles runtime/host/darwin runtime/guest/gles tests/web/gl_triangle.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --gpu --root "$ROOTFS_AARCH64" /usr/bin/gl_triangle >"$OUT/logs/mac_sh_gpu.log" 2>&1 && \
               check_gl_pixels "$OUT/logs/mac_sh_gpu.log"; then
                pass_cell "aarch64" "darwin-arm64(sh)" "gpu" "7/7 pixels exact (CGL Metal)"
            else
                fail_cell "aarch64" "darwin-arm64(sh)" "gpu" "pixel mismatch" "$OUT/logs/mac_sh_gpu.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(sh)" "audio" "-" runtime/core/audio runtime/host/darwin tests/web/audio_beep.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --audio --root "$ROOTFS_AARCH64" /usr/bin/audio_beep >"$OUT/logs/mac_sh_audio.log" 2>&1 && \
               grep -q 'played 16800 frames (67200 bytes)' "$OUT/logs/mac_sh_audio.log"; then
                pass_cell "aarch64" "darwin-arm64(sh)" "audio" "16800 frames (AudioQueue)"
            else
                fail_cell "aarch64" "darwin-arm64(sh)" "audio" "audio failed" "$OUT/logs/mac_sh_audio.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(sh)" "fork+exec" "-" runtime/host/darwin runtime/host/posix/host_sync_host.h
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --root "$ROOTFS_AARCH64" /bin/busybox sh -c 'ls / | wc -l && /bin/busybox echo SH_FORK_EXEC_OK' >"$OUT/logs/mac_sh_fork.log" 2>&1 && \
               grep -q '^SH_FORK_EXEC_OK$' "$OUT/logs/mac_sh_fork.log"; then
                pass_cell "aarch64" "darwin-arm64(sh)" "fork+exec" "pipe + execve + fork OK"
            else
                fail_cell "aarch64" "darwin-arm64(sh)" "fork+exec" "failed" "$OUT/logs/mac_sh_fork.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(sh)" "threads" "-" runtime/host/darwin tests/matrix/threads_test.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --root "$ROOTFS_AARCH64" /usr/bin/threads_test >"$OUT/logs/mac_sh_threads.log" 2>&1 && \
               grep -q 'THREADS_AND_MM_OK sum=400000 threads=4' "$OUT/logs/mac_sh_threads.log"; then
                pass_cell "aarch64" "darwin-arm64(sh)" "threads" "4 threads + mprotect/munmap"
            else
                fail_cell "aarch64" "darwin-arm64(sh)" "threads" "failed" "$OUT/logs/mac_sh_threads.log"
            fi
        fi

        # 4b. darwin-arm64 (hv, Apple Hypervisor.framework)
        probe_cache "aarch64" "darwin-arm64(hv)" "smoke" "-" runtime/core runtime/host/darwin runtime/worker
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --debug engine=hv --root "$ROOTFS_AARCH64" /bin/busybox cat /etc/alpine-release >"$OUT/logs/mac_hv_smoke.log" 2>&1; then
                pass_cell "aarch64" "darwin-arm64(hv)" "smoke" "alpine $(tr -d '\r\n' < "$OUT/logs/mac_hv_smoke.log")"
            else
                fail_cell "aarch64" "darwin-arm64(hv)" "smoke" "busybox failed" "$OUT/logs/mac_hv_smoke.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(hv)" "gpu" "-" runtime/core/gpu runtime/host/gles runtime/host/darwin runtime/guest/gles tests/web/gl_triangle.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --debug engine=hv --gpu --root "$ROOTFS_AARCH64" /usr/bin/gl_triangle >"$OUT/logs/mac_hv_gpu.log" 2>&1 && \
               check_gl_pixels "$OUT/logs/mac_hv_gpu.log"; then
                pass_cell "aarch64" "darwin-arm64(hv)" "gpu" "7/7 pixels exact (Apple HV + CGL)"
            else
                fail_cell "aarch64" "darwin-arm64(hv)" "gpu" "pixel mismatch" "$OUT/logs/mac_hv_gpu.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(hv)" "audio" "-" runtime/core/audio runtime/host/darwin tests/web/audio_beep.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --debug engine=hv --audio --root "$ROOTFS_AARCH64" /usr/bin/audio_beep >"$OUT/logs/mac_hv_audio.log" 2>&1 && \
               grep -q 'played 16800 frames (67200 bytes)' "$OUT/logs/mac_hv_audio.log"; then
                pass_cell "aarch64" "darwin-arm64(hv)" "audio" "16800 frames (Apple HV + AQ)"
            else
                fail_cell "aarch64" "darwin-arm64(hv)" "audio" "audio failed" "$OUT/logs/mac_hv_audio.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(hv)" "fork+exec" "-" runtime/host/darwin runtime/host/posix/host_sync_host.h
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --debug engine=hv --root "$ROOTFS_AARCH64" /bin/busybox sh -c 'ls / | wc -l && /bin/busybox echo HV_FORK_EXEC_OK' >"$OUT/logs/mac_hv_fork.log" 2>&1 && \
               grep -q '^HV_FORK_EXEC_OK$' "$OUT/logs/mac_hv_fork.log"; then
                pass_cell "aarch64" "darwin-arm64(hv)" "fork+exec" "pipe + execve + fork OK"
            else
                fail_cell "aarch64" "darwin-arm64(hv)" "fork+exec" "failed" "$OUT/logs/mac_hv_fork.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64(hv)" "threads" "-" runtime/host/darwin tests/matrix/threads_test.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --debug engine=hv --root "$ROOTFS_AARCH64" /usr/bin/threads_test >"$OUT/logs/mac_hv_threads.log" 2>&1 && \
               grep -q 'THREADS_AND_MM_OK sum=400000 threads=4' "$OUT/logs/mac_hv_threads.log"; then
                pass_cell "aarch64" "darwin-arm64(hv)" "threads" "4 hv_vcpu + mprotect/munmap"
            else
                fail_cell "aarch64" "darwin-arm64(hv)" "threads" "failed" "$OUT/logs/mac_hv_threads.log"
            fi
        fi

        # 4c. Live bidirectional hv <-> shadow migration (short temp dir for macOS 104B sun_path limit)
        MIG_HOME="$(mktemp -d "${TMPDIR:-/tmp}/vmia-mig.XXXXXX")"
        trap 'rm -rf "$MIG_HOME"' EXIT
        probe_cache "aarch64" "darwin(hv->sh)" "migrate" "-" runtime/core/snapshot runtime/host/darwin tests/matrix/counter.c
        if [ "$CELL_HIT" -eq 0 ]; then
            rm -rf "$MIG_HOME" "$OUT/hv2sh.snap"
            mkdir -p "$MIG_HOME"
            VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" run --name m1 --debug engine=hv --root "$ROOTFS_AARCH64" /usr/bin/counter >"$OUT/logs/mig_hv1.log" 2>&1 &
            P1=$!
            sleep 1.1
            VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" snapshot --exit m1 "$OUT/hv2sh.snap" >"$OUT/logs/mig_hv_snap.log" 2>&1 || true
            wait "$P1" || true
            if VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" restore --root "$ROOTFS_AARCH64" "$OUT/hv2sh.snap" >"$OUT/logs/mig_sh2.log" 2>&1 && \
               grep -q '^tick 1$' "$OUT/logs/mig_hv1.log" && grep -q '^DONE$' "$OUT/logs/mig_sh2.log"; then
                pass_cell "aarch64" "darwin(hv->sh)" "migrate" "hv -> snapshot -> shadow DONE"
            else
                fail_cell "aarch64" "darwin(hv->sh)" "migrate" "migration failed" "$OUT/logs/mig_sh2.log"
            fi
        fi

        probe_cache "aarch64" "darwin(sh->hv)" "migrate" "-" runtime/core/snapshot runtime/host/darwin tests/matrix/counter.c
        if [ "$CELL_HIT" -eq 0 ]; then
            rm -rf "$MIG_HOME" "$OUT/sh2hv.snap"
            mkdir -p "$MIG_HOME"
            VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" run --name m2 --root "$ROOTFS_AARCH64" /usr/bin/counter >"$OUT/logs/mig_sh1.log" 2>&1 &
            P2=$!
            sleep 1.1
            VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" snapshot --exit m2 "$OUT/sh2hv.snap" >"$OUT/logs/mig_sh_snap.log" 2>&1 || true
            wait "$P2" || true
            if VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" restore --debug engine=hv --root "$ROOTFS_AARCH64" "$OUT/sh2hv.snap" >"$OUT/logs/mig_hv2.log" 2>&1 && \
               grep -q '^tick 1$' "$OUT/logs/mig_sh1.log" && grep -q '^DONE$' "$OUT/logs/mig_hv2.log"; then
                pass_cell "aarch64" "darwin(sh->hv)" "migrate" "shadow -> snapshot -> hv DONE"
            else
                fail_cell "aarch64" "darwin(sh->hv)" "migrate" "migration failed" "$OUT/logs/mig_hv2.log"
            fi
        fi

        # 4d. darwin-arm64 --root *.pack (shadow + hv) and run -d / ps / exec / stop
        ARM_PACK="$OUT/alpine-aarch64.pack"
        if [ ! -f "$ARM_PACK" ] || [ "$ROOTFS_AARCH64/usr/bin/threads_test" -nt "$ARM_PACK" ]; then
            PYTHONPATH="$RUNTIME/tools" python3 -c "from pathlib import Path; from pack_rootfs import pack_rootfs; pack_rootfs(Path('$ROOTFS_AARCH64'), Path('$ARM_PACK').resolve(), ('.',))" >"$OUT/logs/arm_pack.log" 2>&1
        fi

        probe_cache "aarch64" "darwin-arm64" "gdb(sh+hv)" "-" runtime/engine/shadow runtime/host/darwin tests/matrix/test_gdb_rsp.py
        if [ "$CELL_HIT" -eq 0 ]; then
            if python3 "$ROOT/tests/matrix/test_gdb_rsp.py" 19441 "$OUT/macos-arm64/vmia" run --debug gdb=19441 --root "$ROOTFS_AARCH64" /bin/busybox cat /etc/alpine-release >"$OUT/logs/mac_gdb.log" 2>&1 && \
               python3 "$ROOT/tests/matrix/test_gdb_rsp.py" 19442 "$OUT/macos-arm64/vmia" run --debug engine=hv --debug gdb=19442 --root "$ROOTFS_AARCH64" /bin/busybox cat /etc/alpine-release >>"$OUT/logs/mac_gdb.log" 2>&1; then
                pass_cell "aarch64" "darwin-arm64" "gdb(sh+hv)" "RSP regs + single-step + continue (shadow & hv)"
            else
                fail_cell "aarch64" "darwin-arm64" "gdb(sh+hv)" "failed" "$OUT/logs/mac_gdb.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64" "gui(sh+hv)" "-" runtime/display tests/web/wl_window.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --gui=headless-once --root "$ROOTFS_AARCH64" /usr/bin/wl_window >"$OUT/logs/mac_gui_sh.log" 2>&1 && \
               grep -q '240x160 pixel=0xff2060c0' "$OUT/logs/mac_gui_sh.log" && grep -q 'wl_window: done' "$OUT/logs/mac_gui_sh.log" && \
               "$OUT/macos-arm64/vmia" run --debug engine=hv --gui=headless-once --root "$ROOTFS_AARCH64" /usr/bin/wl_window >"$OUT/logs/mac_gui_hv.log" 2>&1 && \
               grep -q '240x160 pixel=0xff2060c0' "$OUT/logs/mac_gui_hv.log" && grep -q 'wl_window: done' "$OUT/logs/mac_gui_hv.log"; then
                pass_cell "aarch64" "darwin-arm64" "gui(sh+hv)" "wl_window 240x160 0xff2060c0 (shadow & hv)"
            else
                fail_cell "aarch64" "darwin-arm64" "gui(sh+hv)" "failed" "$OUT/logs/mac_gui_hv.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64" "pack(sh+hv)" "-" runtime/core/fs runtime/host/darwin
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-arm64/vmia" run --root "$ARM_PACK" /bin/busybox sh -c 'echo ok > /p && cat /p' >"$OUT/logs/mac_pack.log" 2>&1 && \
               "$OUT/macos-arm64/vmia" run --root "$ARM_PACK:ro" /bin/busybox sh -c 'touch /ro 2>&1 || echo RO_OK' >>"$OUT/logs/mac_pack.log" 2>&1 && \
               "$OUT/macos-arm64/vmia" run --debug engine=hv --root "$ARM_PACK" /bin/busybox sh -c 'echo ok > /p && cat /p' >>"$OUT/logs/mac_pack.log" 2>&1 && \
               grep -q '^RO_OK$' "$OUT/logs/mac_pack.log"; then
                pass_cell "aarch64" "darwin-arm64" "pack(sh+hv)" "imagefs overlay + :ro (shadow & hv)"
            else
                fail_cell "aarch64" "darwin-arm64" "pack(sh+hv)" "failed" "$OUT/logs/mac_pack.log"
            fi
        fi

        probe_cache "aarch64" "darwin-arm64" "detach+exec" "-" runtime/host/darwin runtime/host/posix
        if [ "$CELL_HIT" -eq 0 ]; then
            rm -rf "$MIG_HOME"
            mkdir -p "$MIG_HOME"
            if VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" run -d --name mexec --root "$ARM_PACK" /bin/busybox sleep 30 >"$OUT/logs/mac_dexec.log" 2>&1 && \
               VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" ps >>"$OUT/logs/mac_dexec.log" 2>&1 && \
               VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" exec mexec /bin/busybox sh -c 'echo EXEC_OK' >>"$OUT/logs/mac_dexec.log" 2>&1 && \
               VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" stop mexec >>"$OUT/logs/mac_dexec.log" 2>&1 && \
               grep -q '^EXEC_OK$' "$OUT/logs/mac_dexec.log"; then
                pass_cell "aarch64" "darwin-arm64" "detach+exec" "run -d + ps + exec + stop OK"
            else
                VMIA_HOME="$MIG_HOME" "$OUT/macos-arm64/vmia" stop mexec >/dev/null 2>&1 || true
                fail_cell "aarch64" "darwin-arm64" "detach+exec" "failed" "$OUT/logs/mac_dexec.log"
            fi
        fi
    else
        skip_cell "aarch64" "darwin-arm64" "live-suite" "ROOTFS_AARCH64 missing ($ROOTFS_AARCH64)"
    fi

    if [ -d "$ROOTFS_X86_64/bin" ]; then
        if [ "$ROOTFS_X86_64" != "$OUT/rootfs-x86_64" ]; then
            mkdir -p "$ROOTFS_X86_64/usr/lib/vmia" "$ROOTFS_X86_64/usr/bin"
            cp -a "$OUT/guest-gles/x86_64/lib"*.so* "$ROOTFS_X86_64/usr/lib/vmia/"
            "$ZIG" cc -target x86_64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
                "$ROOT/tests/web/gl_triangle.c" \
                "$OUT/guest-gles/x86_64/libEGL.so.1" "$OUT/guest-gles/x86_64/libGLESv2.so.2" \
                -o "$ROOTFS_X86_64/usr/bin/gl_triangle"
            "$ZIG" cc -target x86_64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
                "$ROOT/tests/web/audio_beep.c" -lm -o "$ROOTFS_X86_64/usr/bin/audio_beep"
        fi

        probe_cache "x86_64" "darwin-rosetta" "smoke" "-" runtime/core runtime/host/darwin runtime/worker
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-x86_64" run --root "$ROOTFS_X86_64" /bin/busybox cat /etc/alpine-release >"$OUT/logs/mac_x64_smoke.log" 2>&1; then
                pass_cell "x86_64" "darwin-rosetta" "smoke" "alpine $(tr -d '\r\n' < "$OUT/logs/mac_x64_smoke.log")"
            else
                fail_cell "x86_64" "darwin-rosetta" "smoke" "busybox failed" "$OUT/logs/mac_x64_smoke.log"
            fi
        fi

        probe_cache "x86_64" "darwin-rosetta" "fork+exec" "-" runtime/host/darwin runtime/host/posix/host_sync_host.h
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-x86_64" run --root "$ROOTFS_X86_64" /bin/busybox sh -c 'ls / | wc -l && echo ROSETTA_FORK_EXEC_OK' >"$OUT/logs/mac_x64_fork.log" 2>&1 && \
               grep -q '^ROSETTA_FORK_EXEC_OK$' "$OUT/logs/mac_x64_fork.log"; then
                pass_cell "x86_64" "darwin-rosetta" "fork+exec" "pipe + execve + fork OK"
            else
                fail_cell "x86_64" "darwin-rosetta" "fork+exec" "failed" "$OUT/logs/mac_x64_fork.log"
            fi
        fi

        probe_cache "x86_64" "darwin-rosetta" "threads" "-" runtime/host/darwin tests/matrix/threads_test.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-x86_64" run --root "$ROOTFS_X86_64" /usr/bin/threads_test >"$OUT/logs/mac_x64_threads.log" 2>&1 && \
               grep -q 'THREADS_AND_MM_OK sum=400000 threads=4' "$OUT/logs/mac_x64_threads.log"; then
                pass_cell "x86_64" "darwin-rosetta" "threads" "4 threads + mprotect/munmap"
            else
                fail_cell "x86_64" "darwin-rosetta" "threads" "failed" "$OUT/logs/mac_x64_threads.log"
            fi
        fi

        probe_cache "x86_64" "darwin-rosetta" "gpu" "-" runtime/core/gpu runtime/host/gles runtime/host/darwin runtime/guest/gles tests/web/gl_triangle.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-x86_64" run --gpu --root "$ROOTFS_X86_64" /usr/bin/gl_triangle >"$OUT/logs/mac_x64_gpu.log" 2>&1 && \
               check_gl_pixels "$OUT/logs/mac_x64_gpu.log"; then
                pass_cell "x86_64" "darwin-rosetta" "gpu" "7/7 pixels exact (CGL Metal)"
            else
                fail_cell "x86_64" "darwin-rosetta" "gpu" "pixel mismatch" "$OUT/logs/mac_x64_gpu.log"
            fi
        fi

        probe_cache "x86_64" "darwin-rosetta" "audio" "-" runtime/core/audio runtime/host/darwin tests/web/audio_beep.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-x86_64" run --audio --root "$ROOTFS_X86_64" /usr/bin/audio_beep >"$OUT/logs/mac_x64_audio.log" 2>&1 && \
               grep -q 'played 16800 frames (67200 bytes)' "$OUT/logs/mac_x64_audio.log"; then
                pass_cell "x86_64" "darwin-rosetta" "audio" "16800 frames (AudioQueue)"
            else
                fail_cell "x86_64" "darwin-rosetta" "audio" "audio failed" "$OUT/logs/mac_x64_audio.log"
            fi
        fi

        probe_cache "x86_64" "darwin-rosetta" "gdb" "-" runtime/engine/shadow runtime/worker tests/matrix/test_gdb_rsp.py
        if [ "$CELL_HIT" -eq 0 ]; then
            if python3 "$ROOT/tests/matrix/test_gdb_rsp.py" 19443 "$OUT/macos-x86_64" run --debug gdb=19443 --root "$ROOTFS_X86_64" /bin/busybox cat /etc/alpine-release >"$OUT/logs/mac_x64_gdb.log" 2>&1; then
                pass_cell "x86_64" "darwin-rosetta" "gdb" "RSP regs + single-step + continue"
            else
                fail_cell "x86_64" "darwin-rosetta" "gdb" "failed" "$OUT/logs/mac_x64_gdb.log"
            fi
        fi

        probe_cache "x86_64" "darwin-rosetta" "gui" "-" runtime/display tests/web/wl_window.c
        if [ "$CELL_HIT" -eq 0 ]; then
            if "$OUT/macos-x86_64" run --gui=headless-once --root "$ROOTFS_X86_64" /usr/bin/wl_window >"$OUT/logs/mac_x64_gui.log" 2>&1 && \
               grep -q '240x160 pixel=0xff2060c0' "$OUT/logs/mac_x64_gui.log" && grep -q 'wl_window: done' "$OUT/logs/mac_x64_gui.log"; then
                pass_cell "x86_64" "darwin-rosetta" "gui" "wl_window 240x160 0xff2060c0"
            else
                fail_cell "x86_64" "darwin-rosetta" "gui" "failed" "$OUT/logs/mac_x64_gui.log"
            fi
        fi

        if [ -f "$OUT/wasm-alpine-x86_64.pack" ]; then
            probe_cache "x86_64" "darwin-rosetta" "pack" "-" runtime/core/fs runtime/host/darwin
            if [ "$CELL_HIT" -eq 0 ]; then
                if "$OUT/macos-x86_64" run --root "$OUT/wasm-alpine-x86_64.pack" /bin/busybox sh -c 'echo ok > /p && cat /p' >"$OUT/logs/mac_x64_pack.log" 2>&1 && \
                   grep -q '^ok$' "$OUT/logs/mac_x64_pack.log"; then
                    pass_cell "x86_64" "darwin-rosetta" "pack" "imagefs overlay OK"
                else
                    fail_cell "x86_64" "darwin-rosetta" "pack" "failed" "$OUT/logs/mac_x64_pack.log"
                fi
            fi
        fi

        probe_cache "x86_64" "darwin-rosetta" "migrate" "-" runtime/core/snapshot runtime/worker tests/matrix/counter.c
        if [ "$CELL_HIT" -eq 0 ]; then
            RMIG="$(mktemp -d "${TMPDIR:-/tmp}/vmia-rmig.XXXXXX")"
            VMIA_HOME="$RMIG" "$OUT/macos-x86_64" run --name r1 --root "$ROOTFS_X86_64" /usr/bin/counter >"$OUT/logs/mig_r1.log" 2>&1 &
            PR=$!
            sleep 1.1
            VMIA_HOME="$RMIG" "$OUT/macos-x86_64" snapshot --exit r1 "$RMIG/r.snap" >"$OUT/logs/mig_r_snap.log" 2>&1 || true
            wait "$PR" || true
            if VMIA_HOME="$RMIG" "$OUT/macos-x86_64" restore --root "$ROOTFS_X86_64" "$RMIG/r.snap" >"$OUT/logs/mig_r2.log" 2>&1 && \
               grep -q '^tick 1$' "$OUT/logs/mig_r1.log" && grep -q '^DONE$' "$OUT/logs/mig_r2.log"; then
                pass_cell "x86_64" "darwin-rosetta" "migrate" "snapshot -> restore DONE"
            else
                fail_cell "x86_64" "darwin-rosetta" "migrate" "failed" "$OUT/logs/mig_r2.log"
            fi
            rm -rf "$RMIG"
        fi
    else
        skip_cell "x86_64" "darwin-rosetta" "live-suite" "ROOTFS_X86_64 missing ($ROOTFS_X86_64)"
    fi
else
    skip_cell "aarch64" "darwin-arm64" "build+live" "not Apple Silicon macOS ($OS/$ARCH)"
    skip_cell "x86_64" "darwin-rosetta" "build+live" "not macOS ($OS/$ARCH)"
fi

# ---- 5. Windows x64 live WGL + WinMM via Wine / CrossOver (zero VM) --------------------------
WINE_BIN=""
if command -v wine64 >/dev/null 2>&1; then WINE_BIN="$(command -v wine64)"
elif command -v wine >/dev/null 2>&1; then WINE_BIN="$(command -v wine)"
elif [ -x "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wineloader" ]; then
    WINE_BIN="/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wineloader"
fi

if [ -n "$WINE_BIN" ]; then
    probe_cache "x86_64" "win32-x64(wine)" "gpu+audio" "-" runtime/host/win32 runtime/host/gles tests/matrix/test_win32_media.c
    if [ "$CELL_HIT" -eq 0 ]; then
        WIN32_MEDIA_SRCS="$(runtime_target_sources "$RUNTIME" win32-media-tests)"
        # shellcheck disable=SC2086
        "$ZIG" cc -target x86_64-windows-gnu -O2 -Wall -Wextra -Werror \
            -I"$RUNTIME" -I"$RUNTIME/host/win32" \
            "$ROOT/tests/matrix/test_win32_media.c" $WIN32_MEDIA_SRCS \
            -o "$OUT/test_win32_media.exe" >"$OUT/logs/win32_media_build.log" 2>&1
        mkdir -p "$HOME/.cache/vmia-wine-test"
        if WINEPREFIX="$HOME/.cache/vmia-wine-test" WINEDEBUG=-all "$WINE_BIN" "$OUT/test_win32_media.exe" >"$OUT/logs/win32_media.log" 2>&1 && \
           grep -q '^WIN32_AUDIO_OK:' "$OUT/logs/win32_media.log" && \
           grep -q '^WIN32_WGL_OK:' "$OUT/logs/win32_media.log"; then
            pass_cell "x86_64" "win32-x64(wine)" "gpu+audio" "$(grep '^WIN32_WGL_OK:' "$OUT/logs/win32_media.log" | tr -d '\r') + WinMM"
        else
            fail_cell "x86_64" "win32-x64(wine)" "gpu+audio" "failed" "$OUT/logs/win32_media.log"
        fi
    fi

    WIN_TAR="${VMIA_CACHE_DIR:-$HOME/.cache/vmia-matrix}/downloads/alpine-3.21.3-x86_64.tar.gz"
    if [ -f "$WIN_TAR" ] && [ -f "$OUT/win-x64/vmia.exe" ]; then
        probe_cache "x86_64" "win32-x64(wine)" "import->pack" "-" runtime/host/win32 runtime/core/util
        if [ "$CELL_HIT" -eq 0 ]; then
            WIMP="$(mktemp -d "${TMPDIR:-/tmp}/vmia-wimp.XXXXXX")"
            if WINEPREFIX="$HOME/.cache/vmia-wine-test" WINEDEBUG=-all VMIA_HOME="Z:$WIMP" \
               "$WINE_BIN" "$OUT/win-x64/vmia.exe" import "Z:$WIN_TAR" >"$OUT/logs/win32_import.log" 2>&1 && \
               [ "$(head -c 8 "$WIMP/images/default/rootfs" 2>/dev/null)" = "ELFROOT3" ]; then
                pass_cell "x86_64" "win32-x64(wine)" "import->pack" "ELFROOT3 pack unpacked (no admin)"
            else
                fail_cell "x86_64" "win32-x64(wine)" "import->pack" "failed" "$OUT/logs/win32_import.log"
            fi
            rm -rf "$WIMP"
        fi
    fi
else
    skip_cell "x86_64" "win32-x64" "gpu+audio" "no wine/CrossOver (compiled only)"
fi

# ---- 6. Linux x86-64 live --------------------------------------------------------------------
if [ "$OS" = "Linux" ] && [ "$ARCH" = "x86_64" ] && [ -d "$ROOTFS_X86_64/bin" ]; then
    probe_cache "x86_64" "linux-x86_64" "smoke" "-" runtime/core runtime/host/linux runtime/worker
    if [ "$CELL_HIT" -eq 0 ]; then
        if "$OUT/linux-x86_64/vmia" run --root "$ROOTFS_X86_64" /bin/busybox cat /etc/alpine-release >"$OUT/logs/linux_smoke.log" 2>&1; then
            pass_cell "x86_64" "linux-x86_64" "smoke" "alpine $(tr -d '\r\n' < "$OUT/logs/linux_smoke.log")"
        else
            fail_cell "x86_64" "linux-x86_64" "smoke" "failed" "$OUT/logs/linux_smoke.log"
        fi
    fi

    probe_cache "x86_64" "linux-x86_64" "fork+exec" "-" runtime/core runtime/host/linux runtime/worker
    if [ "$CELL_HIT" -eq 0 ]; then
        if "$OUT/linux-x86_64/vmia" run --root "$ROOTFS_X86_64" /bin/busybox sh -c 'ls / | wc -l && echo LINUX_FORK_EXEC_OK' >"$OUT/logs/linux_fork.log" 2>&1 && \
           grep -q '^LINUX_FORK_EXEC_OK$' "$OUT/logs/linux_fork.log"; then
            pass_cell "x86_64" "linux-x86_64" "fork+exec" "pipe + execve + fork OK"
        else
            fail_cell "x86_64" "linux-x86_64" "fork+exec" "failed" "$OUT/logs/linux_fork.log"
        fi
    fi

    probe_cache "x86_64" "linux-x86_64" "threads" "-" runtime/core runtime/host/linux runtime/worker tests/matrix/threads_test.c
    if [ "$CELL_HIT" -eq 0 ]; then
        if "$OUT/linux-x86_64/vmia" run --root "$ROOTFS_X86_64" /usr/bin/threads_test >"$OUT/logs/linux_threads.log" 2>&1 && \
           grep -q 'THREADS_AND_MM_OK sum=400000 threads=4' "$OUT/logs/linux_threads.log"; then
            pass_cell "x86_64" "linux-x86_64" "threads" "4 threads + mprotect/munmap"
        else
            fail_cell "x86_64" "linux-x86_64" "threads" "failed" "$OUT/logs/linux_threads.log"
        fi
    fi
else
    skip_cell "x86_64" "linux-x86_64" "live-suite" "not Linux x86_64 host (compiled only)"
fi

python3 - "$TSV" "$OUT/matrix.json" "$OS" "$ARCH" "$RUN_AT" "$RUN_BRANCH" "$RUN_COMMIT" "$PASS" "$CACHED" "$SKIP" "$FAIL" <<'PY'
import json, sys
tsv, out_json, os_name, arch, run_at, branch, commit, p, c, s, f = sys.argv[1:]
rows = []
with open(tsv) as fh:
    for line in fh:
        isa, host, feat, st, detail, passed_at, ref = line.rstrip("\n").split("\t", 6)
        rows.append({"isa": isa, "host": host, "feature": feat, "status": st, "detail": detail,
                     "last_passed": passed_at, "branch_commit": ref})
with open(out_json, "w") as fh:
    json.dump({"host_os": os_name, "host_arch": arch, "run_at": run_at,
               "branch": branch, "commit": commit,
               "passed": int(p), "cached": int(c), "skipped": int(s), "failed": int(f),
               "rows": rows}, fh, indent=2)
PY

echo "================================================================"
echo "Matrix summary: $PASS passed, $CACHED cached, $SKIP skipped, $FAIL failed"
echo "Reports: $MD | $OUT/matrix.json | Cache: $CACHE"
[ "$FAIL" -eq 0 ]
