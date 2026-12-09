#!/bin/sh
# End-to-end ESP32-S3 QEMU regression for VMIA:
#   ESP1: Cross-host Rosetta (x86-64) -> COS HTTP Range -> ESP32-S3 QEMU lazy snapshot restore
#   ESP2: Local Flash XIP ELFROOT3 Alpine busybox shell on ESP32-S3 QEMU (fallback when no COS)
#
# Environment (all optional, auto-detected when installed):
#   ESP_IDF        path to esp-idf checkout (default: $HOME/esp/esp-idf)
#   QEMU_ESP32     path to Espressif qemu-system-xtensa (auto-detected under ~/.espressif/tools/qemu-xtensa)
#   ESP32_BUILD    persistent IDF build directory (default: /tmp/vmia-esp32-qemu-build)
#   ROSETTA_BIN    macOS Rosetta x86-64 vmia binary (default: /tmp/vmia-rosetta-live; built on Darwin if absent)
#   ALPINE_PACK    ELFROOT3 rootfs pack (default: /tmp/vmia-web-demo/web/rootfs.pack)
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
ESP_IDF=${ESP_IDF:-"$HOME/esp/esp-idf"}
if [ ! -f "$ESP_IDF/export.sh" ]; then
    echo "run_esp32_qemu: skipped (ESP_IDF not found at $ESP_IDF)"
    exit 0
fi

if [ -z "${QEMU_ESP32:-}" ]; then
    QEMU_ESP32=$(find "$HOME/.espressif/tools/qemu-xtensa" -name qemu-system-xtensa -type f 2>/dev/null | sort -r | head -n 1 || true)
fi
if [ -z "$QEMU_ESP32" ] || [ ! -x "$QEMU_ESP32" ]; then
    echo "run_esp32_qemu: skipped (Espressif qemu-system-xtensa not found)"
    exit 0
fi

PACK=${ALPINE_PACK:-/tmp/vmia-web-demo/web/rootfs.pack}
# ESP32-S3 rootfs partition in partitions.csv is 10 MiB (0xA00000); if the supplied pack is
# missing or exceeds 10 MiB (e.g. moon's full matrix pack with GLES/GUI demos), build a slim
# Alpine minirootfs pack (~8 MiB) from cache.
PACK_SIZE=0
[ -f "$PACK" ] && PACK_SIZE=$(wc -c <"$PACK" | tr -d ' ')
if [ ! -f "$PACK" ] || [ "$PACK_SIZE" -gt 10485760 ]; then
    CACHE=${VMIA_QEMU_CACHE:-"$HOME/.cache/vmia-qemu"}
    mkdir -p "$CACHE"
    SLIM_PACK="$CACHE/alpine-esp32-3.21.3.pack"
    if [ ! -f "$SLIM_PACK" ]; then
        ALPINE_TGZ="$CACHE/alpine-minirootfs-3.21.3-x86_64.tar.gz"
        if [ ! -f "$ALPINE_TGZ" ]; then
            curl -fsSL -o "$ALPINE_TGZ.tmp" \
                "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz"
            mv "$ALPINE_TGZ.tmp" "$ALPINE_TGZ"
        fi
        SLIM_DIR=$(mktemp -d /tmp/vmia-esp32-slim.XXXXXX)
        tar -xzf "$ALPINE_TGZ" -C "$SLIM_DIR"
        PYTHONPATH="$REPO/runtime/tools" python3 -c "from pathlib import Path; from pack_rootfs import pack_rootfs; pack_rootfs(Path('$SLIM_DIR'), Path('$SLIM_PACK.tmp').resolve(), ('.',))" >/dev/null
        mv "$SLIM_PACK.tmp" "$SLIM_PACK"
        rm -rf "$SLIM_DIR"
    fi
    PACK="$SLIM_PACK"
fi

BUILD_DIR=${ESP32_BUILD:-/tmp/vmia-esp32-qemu-build}
OUT=$(mktemp -d /tmp/vmia-esp32-qemu.XXXXXX)
COS_PID=
cleanup() {
    [ -n "$COS_PID" ] && kill "$COS_PID" 2>/dev/null || true
    rm -rf "$OUT"
}
trap cleanup EXIT

# Source ESP-IDF environment and build firmware incrementally.
# shellcheck disable=SC1090
. "$ESP_IDF/export.sh" >/dev/null 2>&1
(
    cd "$REPO/runtime/embed/esp32"
    idf.py -B "$BUILD_DIR" -D "SDKCONFIG=$BUILD_DIR/sdkconfig" build >/dev/null
)

# Merge bootloader + partition table + app + rootfs pack (at 0x410000 per partitions.csv) into 16 MiB flash.
FLASH="$OUT/flash.bin"
esptool.py --chip esp32s3 merge_bin -o "$FLASH" \
    --flash_mode dio --flash_freq 80m --flash_size 16MB --fill-flash-size 16MB \
    0x0 "$BUILD_DIR/bootloader/bootloader.bin" \
    0x8000 "$BUILD_DIR/partition_table/partition-table.bin" \
    0x10000 "$BUILD_DIR/vmia_esp32.bin" \
    0x410000 "$PACK" >/dev/null

# Helper: boot ESP32-S3 QEMU and stop once DONE_MARKER appears (or timeout seconds).
run_qemu() {
    log=$1
    marker=$2
    timeout_s=$3
    "$QEMU_ESP32" -nographic -machine esp32s3 -m 8M \
        -drive "file=$FLASH,if=mtd,format=raw" \
        -nic user,model=open_eth >"$log" 2>&1 &
    qpid=$!
    t=0
    while [ "$t" -lt "$timeout_s" ]; do
        if grep -q "$marker" "$log" 2>/dev/null; then
            sleep 0.2
            kill "$qpid" 2>/dev/null || true
            wait "$qpid" 2>/dev/null || true
            return 0
        fi
        if ! kill -0 "$qpid" 2>/dev/null; then
            wait "$qpid" 2>/dev/null || true
            break
        fi
        sleep 0.5
        t=$((t + 1))
    done
    kill "$qpid" 2>/dev/null || true
    wait "$qpid" 2>/dev/null || true
    grep -q "$marker" "$log" 2>/dev/null
}

# ---- ESP1: Cross-host Rosetta -> COS HTTP Range -> ESP32-S3 QEMU lazy restore ----
ROSETTA=${ROSETTA_BIN:-/tmp/vmia-rosetta-live}
if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ] && [ ! -x "$ROSETTA" ]; then
    VMIA_OBJECT_CACHE=off ZIG="${ZIG:-$HOME/.local/bin/zig}" \
        sh "$REPO/runtime/tools/build_macos_rosetta.sh" "$ROSETTA" >/dev/null
fi

if [ -x "$ROSETTA" ]; then
    VMIA_HOME="$OUT/home" "$ROSETTA" run --cpu x86-64-v2 --name esp1 --root "$PACK" /bin/busybox sh -c '
        echo ESP1_READY
        sleep 1
        echo ESP1_RESUMED_ON_ESP32
    ' >"$OUT/rosetta.out" 2>&1 &
    RPID=$!
    for _ in $(seq 1 60); do grep -q ESP1_READY "$OUT/rosetta.out" 2>/dev/null && break; sleep 0.05; done
    sleep 0.1
    VMIA_HOME="$OUT/home" "$ROSETTA" snapshot --exit esp1 "$OUT/rosetta.snap"
    wait "$RPID" || true

    python3 "$REPO/tests/snapshot-lazy/mini_cos.py" --host 127.0.0.1 --port 18080 --seed /bucket/rosetta.snap "$OUT/rosetta.snap" >"$OUT/cos.log" 2>&1 &
    COS_PID=$!
    sleep 0.4

    if ! run_qemu "$OUT/esp1.log" "guest exited with status=" 90; then
        echo "ESP1 FAILED (timeout waiting for ESP32-S3 QEMU):" >&2
        tail -n 40 "$OUT/esp1.log" >&2
        exit 1
    fi
    if ! grep -q "ESP1_RESUMED_ON_ESP32" "$OUT/esp1.log" || ! grep -q "guest exited with status=0" "$OUT/esp1.log"; then
        echo "ESP1 FAILED (unexpected ESP32-S3 output):" >&2
        tail -n 40 "$OUT/esp1.log" >&2
        exit 1
    fi
    kill "$COS_PID" 2>/dev/null || true
    wait "$COS_PID" 2>/dev/null || true
    COS_PID=
    echo "ESP1 (Rosetta -> COS -> ESP32-S3 QEMU lazy restore): PASS"
else
    echo "ESP1: skipped (no Rosetta binary on this host)"
fi

# ---- ESP2: Local Flash XIP ELFROOT3 Alpine busybox shell on ESP32-S3 QEMU ----
if ! run_qemu "$OUT/esp2.log" "guest exited with status=" 90; then
    echo "ESP2 FAILED (timeout waiting for ESP32-S3 QEMU):" >&2
    tail -n 40 "$OUT/esp2.log" >&2
    exit 1
fi
if ! grep -q "VMIA_ESP32_S3_PASS" "$OUT/esp2.log" || ! grep -q "guest exited with status=0" "$OUT/esp2.log"; then
    echo "ESP2 FAILED (unexpected ESP32-S3 output):" >&2
    tail -n 40 "$OUT/esp2.log" >&2
    exit 1
fi
echo "ESP2 (ESP32-S3 QEMU Flash XIP Alpine busybox): PASS"
echo "tests/snapshot-lazy/run_esp32_qemu.sh: ALL ESP32 QEMU TESTS PASS"
