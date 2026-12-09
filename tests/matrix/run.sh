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
#   ROOTFS_X86_64     Alpine x86-64 rootfs dir (default: /tmp/vmia-gpu-demo/alpine)
#   ROOTFS_AARCH64    Alpine aarch64 rootfs dir (default: /tmp/vmia-macos-gpu/alpine-arm64)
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

ROOTFS_X86_64="${ROOTFS_X86_64:-/tmp/vmia-gpu-demo/alpine}"
ROOTFS_AARCH64="${ROOTFS_AARCH64:-/tmp/vmia-macos-gpu/alpine-arm64}"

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
    probe_cache "aarch64" "darwin-arm64" "build" "$OUT/macos-arm64/vmia" runtime/core runtime/host/darwin runtime/host/gles runtime/worker runtime/build.sh runtime/sources.txt
    if [ "$CELL_HIT" -eq 0 ]; then
        if sh "$ROOT/runtime/build.sh" "$OUT/macos-arm64" >"$OUT/logs/build_macos_arm64.log" 2>&1; then
            pass_cell "aarch64" "darwin-arm64" "build" "shadow+hv+CGL+AudioQueue signed"
        else
            fail_cell "aarch64" "darwin-arm64" "build" "build failed" "$OUT/logs/build_macos_arm64.log"
        fi
    fi

    probe_cache "x86_64" "darwin-rosetta" "build" "$OUT/macos-x86_64" runtime/core runtime/host/darwin runtime/host/gles runtime/worker runtime/build_rosetta_macos.sh runtime/sources.txt
    if [ "$CELL_HIT" -eq 0 ]; then
        if sh "$ROOT/runtime/build_rosetta_macos.sh" "$OUT/macos-x86_64" >"$OUT/logs/build_macos_x64.log" 2>&1; then
            pass_cell "x86_64" "darwin-rosetta" "build" "CGL+AudioQueue signed"
        else
            fail_cell "x86_64" "darwin-rosetta" "build" "build failed" "$OUT/logs/build_macos_x64.log"
        fi
    fi

    if [ -d "$ROOTFS_AARCH64/bin" ]; then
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

        # 4c. Live bidirectional hv <-> shadow migration
        MIG_HOME="$OUT/mig-home"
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
    else
        skip_cell "aarch64" "darwin-arm64" "live-suite" "ROOTFS_AARCH64 missing ($ROOTFS_AARCH64)"
    fi

    if [ -d "$ROOTFS_X86_64/bin" ]; then
        mkdir -p "$ROOTFS_X86_64/usr/lib/vmia" "$ROOTFS_X86_64/usr/bin"
        cp -a "$OUT/guest-gles/x86_64/lib"*.so* "$ROOTFS_X86_64/usr/lib/vmia/"
        "$ZIG" cc -target x86_64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
            "$ROOT/tests/web/gl_triangle.c" \
            "$OUT/guest-gles/x86_64/libEGL.so.1" "$OUT/guest-gles/x86_64/libGLESv2.so.2" \
            -o "$ROOTFS_X86_64/usr/bin/gl_triangle"
        "$ZIG" cc -target x86_64-linux-musl -fPIE -pie -O2 -Wall -Wextra -Werror \
            "$ROOT/tests/web/audio_beep.c" -lm -o "$ROOTFS_X86_64/usr/bin/audio_beep"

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
