#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
OUT="${1:-/tmp/vtrace_darwin}"

CC="${CC:-clang}"
CFLAGS=(
    -O2 -g
    -std=c11
    -Wall -Wextra -Werror
    -Wno-unused-parameter
    -I"$ROOT/runtime"
    -I"$ROOT/runtime/host/posix"
    -I"$ROOT/runtime/tools/vtrace_darwin"
)

SRCS=(
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_main.c"
    "$ROOT/runtime/host/posix/record_file.c"
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_macho.c"
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_dbt.c"
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_hv.c"
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_pthread.c"
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_workqueue.c"
    "$ROOT/runtime/host/darwin/hv_aarch64_vm.c"
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_dispatch.c"
    "$ROOT/runtime/tools/vtrace_darwin/vtrace_audit.c"
    "$ROOT/runtime/arch/aarch64/shadow_emit.c"
    "$ROOT/runtime/arch/aarch64/shadow_entry.S"
    "$ROOT/runtime/arch/aarch64/decode.c"
    "$ROOT/runtime/arch/aarch64/insn_isa.c"
    "$ROOT/runtime/arch/aarch64/store_decode.c"
    "$ROOT/runtime/abi/cpu_model.c"
    "$ROOT/runtime/abi/isa_policy.c"
    "$ROOT/runtime/abi/signal_layout.c"
    "$ROOT/runtime/core/util/debug_options.c"
    "$ROOT/runtime/engine/shadow/gdb_rsp.c"
    "$ROOT/runtime/host/common/gdb_rsp_host.c"
)

"$CC" "${CFLAGS[@]}" "${SRCS[@]}" -lpthread -o "$OUT"
codesign --force --sign - --entitlements "$ROOT/runtime/host/darwin/hv.plist" "$OUT"
echo "Built $OUT"
