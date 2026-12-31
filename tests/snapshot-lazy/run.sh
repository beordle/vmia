#!/bin/sh
# End-to-end lazy snapshot restore check against a local Mini COS HTTP Range server.
# Works on both macOS and Linux.
#
#   sh tests/snapshot-lazy/run.sh [OUT_DIR]
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
runtime="$root/runtime"
cc=${CC:-cc}

if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

os=$(uname -s)
case "$os" in
    Darwin)
        host_section=host-darwin
        fetch_section=fetch-darwin
        extra_cflags="-Wno-deprecated-declarations"
        extra_ldflags="-lpthread -framework Security -framework CoreFoundation -framework CFNetwork"
        ;;
    Linux)
        host_section=host-linux
        fetch_section=fetch-linux
        extra_cflags="-D_GNU_SOURCE"
        extra_ldflags="-lpthread"
        ;;
    *)
        printf 'tests/snapshot-lazy: unsupported host %s\n' "$os" >&2
        exit 1
        ;;
esac

. "$runtime/tools/sources.sh"
. "$runtime/tools/objects.sh"
objects_init "$runtime"

# shellcheck disable=SC2046,SC2086
set -- -std=c11 -O1 -g -Wall -Wextra -Werror -UNDEBUG $extra_cflags ${CFLAGS:-} \
    -I "$runtime" -I "$runtime/core" -I "$root/tests/core" \
    $(runtime_cflags "$runtime" "$host_section" fetch)

sources="$({ find "$runtime/core" "$runtime/personality" "$runtime/abi" -type f -name '*.c'; runtime_sources "$runtime" "$host_section" archive fetch "$fetch_section" | tr ' ' '\n'; } | grep . | LC_ALL=C sort -u | tr '\n' ' ')"
# shellcheck disable=SC2086
objects=$(objects_compile "$out/obj" "$cc" "$@" -- $sources)
rm -f "$out/libcore.a"
# shellcheck disable=SC2086
ar rcs "$out/libcore.a" $objects

# shellcheck disable=SC2086
"$cc" "$@" "$here/test_mini_cos_lazy.c" "$out/libcore.a" $extra_ldflags -o "$out/test_mini_cos_lazy"

# Generate a deterministic 1 MiB snapshot payload.
payload="$out/app.snap"
python3 - "$payload" <<'EOF'
import sys
size = 1024 * 1024
data = bytes(((i * 131 + 17) & 0xff) for i in range(size))
with open(sys.argv[1], "wb") as f:
    f.write(data)
EOF

# Start Mini COS server seeded with /bucket/app.snap (native) and /bucket/wasm.snap (wasm32).
ready_file="$out/mini_cos.ready"
rm -f "$ready_file"
python3 "$here/mini_cos.py" --seed /bucket/app.snap "$payload" --seed /bucket/wasm.snap "$payload" >"$ready_file" 2>"$out/mini_cos.err" &
server_pid=$!
cleanup() {
    kill "$server_pid" 2>/dev/null || :
    wait "$server_pid" 2>/dev/null || :
}
trap cleanup EXIT

base_url=
for _ in $(seq 1 50); do
    if [ -s "$ready_file" ]; then
        line=$(head -n 1 "$ready_file")
        case "$line" in
            READY\ *) base_url=${line#READY }; break ;;
        esac
    fi
    sleep 0.05
done
if [ -z "$base_url" ]; then
    printf 'tests/snapshot-lazy: mini_cos.py failed to start\n' >&2
    cat "$out/mini_cos.err" >&2 || :
    exit 1
fi

ASAN_OPTIONS=handle_segv=0:handle_sigbus=0 "$out/test_mini_cos_lazy" "$base_url" /bucket/app.snap "$payload"

# Print telemetry from Mini COS for native run.
stats=$(python3 -c "import urllib.request; print(urllib.request.urlopen('$base_url/_stats').read().decode())")
printf 'tests/snapshot-lazy (native %s): ok (%s)\n' "$os" "$stats"

# Also compile and run the real wasm32-wasi lazy-restore module in Node.js when zig + node are present.
zig_bin=${ZIG:-$(command -v zig 2>/dev/null || true)}
node_bin=${NODE:-$(command -v node 2>/dev/null || true)}
if [ -n "$zig_bin" ] && [ -n "$node_bin" ]; then
    wasm_sources=$(runtime_sources "$runtime" core host-nommu host-wasm)
    wasm_cflags=$(runtime_cflags "$runtime" host-nommu host-wasm)
    # shellcheck disable=SC2086
    wasm_objs=$(objects_compile "$out/wasm-obj" "$zig_bin" cc -target wasm32-wasi -std=c11 -D_GNU_SOURCE -D_WASI_EMULATED_PROCESS_CLOCKS \
        -O1 -Wall -Wextra -Werror -I "$runtime" -I "$runtime/core" $wasm_cflags -- $wasm_sources)
    # shellcheck disable=SC2086
    "$zig_bin" cc -target wasm32-wasi -std=c11 -D_GNU_SOURCE -D_WASI_EMULATED_PROCESS_CLOCKS -O1 -Wall -Wextra -Werror \
        -mexec-model=reactor -Wl,--export=run_wasm_lazy_test \
        -I "$runtime" -I "$runtime/core" $wasm_cflags \
        "$here/test_wasm_lazy.c" $wasm_objs -lwasi-emulated-process-clocks -o "$out/test_wasm_lazy.wasm"
    "$node_bin" "$here/run_wasm.mjs" "$out/test_wasm_lazy.wasm" "$base_url" /bucket/wasm.snap 1048576 65536
    wstats=$(python3 -c "import urllib.request; print(urllib.request.urlopen('$base_url/_stats').read().decode())")
    printf 'tests/snapshot-lazy (wasm32/Node): ok (%s)\n' "$wstats"
else
    printf 'tests/snapshot-lazy (wasm32/Node): skipped (needs zig and node)\n'
fi
