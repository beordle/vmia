#!/bin/sh
# End-to-end CLI parity gate for native Wasm32 live migration:
#   vmia run --name -> vmia ps -> vmia snapshot (continue) -> vmia snapshot --exit -> vmia preflight -> vmia restore
#
# Usage: sh tests/cli/wasm32_cli_parity.sh <path-to-vmia> [path-to-zig]
set -eu

vmia=${1:?usage: $0 <path-to-vmia> [path-to-zig]}
zig=${2:-${ZIG:-$(command -v zig 2>/dev/null || python3 -c 'import ziglang, os; print(os.path.join(os.path.dirname(ziglang.__file__), "zig"))' 2>/dev/null || true)}}
if [ -z "$zig" ] || [ ! -x "$zig" ]; then
    printf 'wasm32_cli_parity: skipped (zig not found)\n'
    exit 0
fi

out=$(mktemp -d)
step="init"
cleanup() {
    rc=$?
    if [ "$rc" -ne 0 ]; then
        printf 'wasm32_cli_parity: FAILED at step=%s rc=%d\n' "$step" "$rc" >&2
        for f in part1.err part1.out part2.err part2.out live_resumed.err; do
            if [ -s "$out/$f" ]; then
                printf -- '--- %s ---\n' "$f" >&2
                cat "$out/$f" >&2
            fi
        done
    fi
    rm -rf "$out"
}
trap cleanup EXIT
mkdir -p "$out/home" "$out/root/bin"

cat >"$out/counter.c" <<'EOF'
#include <stdint.h>
extern int64_t __vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5)
    __attribute__((import_module("vmia"), import_name("syscall")));
static void put_tick(uint32_t i, uint64_t acc) {
    char buf[40];
    int p = 0;
    buf[p++] = 't'; buf[p++] = 'i'; buf[p++] = 'c'; buf[p++] = 'k'; buf[p++] = ' ';
    if (i >= 10) buf[p++] = (char)('0' + (i / 10));
    buf[p++] = (char)('0' + (i % 10));
    buf[p++] = ' ';
    const char *h = "0123456789abcdef";
    for (int k = 0; k < 16; ++k) buf[p++] = h[(acc >> ((15 - k) * 4)) & 0xfu];
    buf[p++] = '\n';
    (void)__vmia_syscall(64, 1, (int64_t)(uintptr_t)buf, p, 0, 0, 0);
}
void _start(void) {
    uint64_t acc = UINT64_C(0x123456789abcdef0);
    struct { int64_t sec; int64_t nsec; } ts = {0, 150000000}; /* 150ms */
    for (uint32_t i = 1; i <= 12; ++i) {
        acc = (acc * UINT64_C(6364136223846793005)) + i;
        put_tick(i, acc);
        (void)__vmia_syscall(101 /* nanosleep */, (int64_t)(uintptr_t)&ts, 0, 0, 0, 0, 0);
    }
    (void)__vmia_syscall(94, 0, 0, 0, 0, 0, 0);
}
EOF

"$zig" cc -target wasm32-freestanding -O2 -nostdlib \
    -Wl,--entry=_start -Wl,--export=_start \
    "$out/counter.c" -o "$out/root/bin/counter.wasm"

export VMIA_HOME="$out/home"

# 1. Start named Wasm32 guest
step="run"
"$vmia" run --name wapp --root "$out/root" /bin/counter.wasm >"$out/part1.out" 2>"$out/part1.err" &
pid=$!

tries=0
while [ "$tries" -lt 60 ]; do
    if [ -s "$out/part1.out" ] && [ "$(wc -l < "$out/part1.out")" -ge 2 ]; then
        break
    fi
    tries=$((tries + 1))
    sleep 0.1
done
[ "$(wc -l < "$out/part1.out")" -ge 2 ]

# 2. Verify `vmia ps` lists the running Wasm32 instance
step="ps"
"$vmia" ps >"$out/ps.out"
grep -q 'wapp' "$out/ps.out"

# 3. Live snapshot WITHOUT --exit (guest must continue running!)
step="snapshot-live"
"$vmia" snapshot wapp "$out/live.snap"
[ "$(head -c 8 "$out/live.snap")" = "VMIAWASM" ]
before_lines=$(wc -l < "$out/part1.out")
tries=0
while [ "$tries" -lt 40 ]; do
    now_lines=$(wc -l < "$out/part1.out")
    if [ "$now_lines" -gt "$before_lines" ]; then
        break
    fi
    tries=$((tries + 1))
    sleep 0.1
done
[ "$(wc -l < "$out/part1.out")" -gt "$before_lines" ]

# 4. Live snapshot WITH --exit
step="snapshot-exit"
"$vmia" snapshot --exit wapp "$out/exit.snap"
wait "$pid" || true
[ "$(head -c 8 "$out/exit.snap")" = "VMIAWASM" ]

# 5. Verify `vmia preflight` accepts VMIAWASM snapshots cleanly
step="preflight"
"$vmia" preflight "$out/exit.snap" >"$out/preflight.out"
grep -q 'VMIAWASM' "$out/preflight.out"
grep -q 'Mount preflight passed' "$out/preflight.out"

# 6. Restore both exit.snap and live.snap and verify exact final hash at tick 12
step="restore-exit"
"$vmia" restore --root "$out/root" "$out/exit.snap" >"$out/part2.out" 2>"$out/part2.err"
cat "$out/part1.out" "$out/part2.out" >"$out/combined.out"
[ "$(wc -l < "$out/combined.out")" -eq 12 ]
final_line=$(tail -n 1 "$out/combined.out")
case "$final_line" in
    'tick 12 '*) ;;
    *) printf 'unexpected final line: %s\n' "$final_line" >&2; exit 1 ;;
esac

step="restore-live"
"$vmia" restore --root "$out/root" "$out/live.snap" >"$out/live_resumed.out" 2>"$out/live_resumed.err"
[ "$(tail -n 1 "$out/live_resumed.out")" = "$final_line" ]

printf 'WASM32_CLI_PARITY_OK (%s)\n' "$final_line"
