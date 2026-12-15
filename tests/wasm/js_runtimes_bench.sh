#!/bin/sh
# Daily/manual regression and warm-start benchmark for Node 24 + Bun (x86-64 musl) inside vmia.wasm.
#
#   sh tests/wasm/js_runtimes_bench.sh PATH_TO_VMIA_WASM [CACHE_DIR]
#
# Caches the packed rootfs (Alpine 3.21.3 + libstdc++ + Bun baseline + Node 24 musl + 4000-fn TS
# sample) under CACHE_DIR so subsequent runs require no network access. Runs 3 rounds per workload
# inside a single vmia.wasm instance to verify correctness and measure both cold (run #1) and warm
# (run #2/#3, reusing live JIT translations) execution times.
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    printf '%s\n' 'usage: sh tests/wasm/js_runtimes_bench.sh PATH_TO_VMIA_WASM [CACHE_DIR]' >&2
    exit 2
fi

wasm=$1
cache=${2:-${TMPDIR:-/tmp}/vmia-js-runtimes-cache}
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
node=${NODE:-$(command -v node)}

mkdir -p "$cache"
pack="$cache/js-runtimes-v1.pack"

if [ ! -f "$pack" ]; then
    printf 'js-runtimes: preparing cached rootfs pack in %s\n' "$cache"
    root="$cache/rootfs"
    rm -rf "$root"
    mkdir -p "$root/usr/local/bin" "$root/bench"

    # 1. Alpine 3.21.3 x86_64 minirootfs (pinned SHA-256)
    alpine_tgz="$cache/alpine-minirootfs-3.21.3-x86_64.tar.gz"
    if [ ! -f "$alpine_tgz" ]; then
        curl -fsSL -o "$alpine_tgz" \
            https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
    fi
    if command -v sha256sum >/dev/null 2>&1; then
        printf '%s  %s\n' \
            '1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239' \
            "$alpine_tgz" | sha256sum -c - >/dev/null
    else
        printf '%s  %s\n' \
            '1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239' \
            "$alpine_tgz" | shasum -a 256 -c - >/dev/null
    fi
    tar -xzf "$alpine_tgz" -C "$root"

    # 2. Alpine 3.21 libgcc & libstdc++ (required by Bun and Node musl binaries)
    apk_base="https://dl-cdn.alpinelinux.org/alpine/v3.21/main/x86_64"
    curl -fsSL "$apk_base/APKINDEX.tar.gz" | tar -xzO APKINDEX >"$cache/APKINDEX"
    for pkg in libgcc libstdc++; do
        ver=$(awk -v p="$pkg" '$0=="P:"p{f=1} f && /^V:/{print substr($0,3); exit}' "$cache/APKINDEX")
        apk_file="$cache/$pkg-$ver.apk"
        if [ ! -f "$apk_file" ]; then
            curl -fsSL -o "$apk_file" "$apk_base/$pkg-$ver.apk"
        fi
        tar -xzf "$apk_file" -C "$root" 2>/dev/null || :
    done

    # 3. Official Bun linux-x64-musl-baseline (x86-64-v2 compatible, no AVX2)
    bun_zip="$cache/bun-linux-x64-musl-baseline.zip"
    if [ ! -f "$bun_zip" ]; then
        curl -fsSL -o "$bun_zip" \
            https://github.com/oven-sh/bun/releases/latest/download/bun-linux-x64-musl-baseline.zip
    fi
    unzip -o -j "$bun_zip" '*/bun' -d "$root/usr/local/bin/" >/dev/null
    chmod +x "$root/usr/local/bin/bun"

    # 4. Official Node.js v24 linux-x64-musl
    node_txz="$cache/node24-linux-x64-musl.tar.xz"
    if [ ! -f "$node_txz" ]; then
        node_ver=$(curl -fsSL https://unofficial-builds.nodejs.org/download/release/index.json | python3 -c '
import json, sys
for e in json.load(sys.stdin):
    if e["version"].startswith("v24.") and "linux-x64-musl" in e.get("files", []):
        print(e["version"]); break
')
        curl -fsSL -o "$node_txz" \
            "https://unofficial-builds.nodejs.org/download/release/$node_ver/node-$node_ver-linux-x64-musl.tar.xz"
    fi
    tar -xJf "$node_txz" -C "$root/usr/local" --strip-components=1 --include='*/bin/node' 2>/dev/null || {
        tmp_node="$cache/node-extract"
        rm -rf "$tmp_node" && mkdir -p "$tmp_node"
        tar -xJf "$node_txz" -C "$tmp_node"
        cp "$tmp_node"/node-v24*-linux-x64-musl/bin/node "$root/usr/local/bin/node"
        rm -rf "$tmp_node"
    }
    chmod +x "$root/usr/local/bin/node"

    # 5. Deterministic 4,000-function TypeScript sample (~341 KiB) for bun build
    python3 -c '
import sys
lines = [f"export function fn_{i}(a: number, b: number): number {{ return (a * {i+1} + b) ^ {i}; }}" for i in range(4000)]
lines.append("export const total = fn_0(1, 2) + fn_3999(3, 4);")
open(sys.argv[1], "w").write("\n".join(lines) + "\n")
' "$root/bench/sample.ts"

    python3 "$repo/runtime/tools/pack_rootfs.py" "$root" "$pack"
    rm -rf "$root"
fi

# Run 3 rounds per workload in one vmia.wasm instance (cold #1 + warm #2/#3) and verify every output.
"$node" "$repo/runtime/embed/js/node.mjs" --wasm "$wasm" --image "root=$pack" \
    run --root root /bin/sh -c '
set -eu
now_cs() {
    awk "{ printf \"%d\", \$1 * 100 }" /proc/uptime
}
bench() {
    label=$1
    expect=$2
    shift 2
    times=""
    for r in 1 2 3; do
        t0=$(now_cs)
        out=$("$@" 2>&1)
        t1=$(now_cs)
        dt=$(( (t1 - t0) * 10 ))
        printf "%s" "$out" | grep -qE "$expect" || {
            printf "FAIL %s run#%s: got [%s], want /%s/\n" "$label" "$r" "$out" "$expect" >&2
            exit 1
        }
        times="${times} run#${r}=${dt}ms"
    done
    printf "ok  %-18s%s\n" "$label" "$times"
}

bench "bun --version"  "^[0-9]+\.[0-9]+\.[0-9]+" /usr/local/bin/bun --version
bench "bun -e 20+22"   "^BUN_OK:42$"            /usr/local/bin/bun -e "console.log(\"BUN_OK:\" + (20 + 22))"
bench "bun build 341K" "Bundled 1 module"       /usr/local/bin/bun build /bench/sample.ts --outfile /tmp/out.js
test -s /tmp/out.js
bench "node --version" "^v24\."                 /usr/local/bin/node --version
bench "node -e 20+22"  "^NODE_OK:42$"           /usr/local/bin/node -e "console.log(\"NODE_OK:\" + (20 + 22))"
echo "JS_RUNTIMES_WASM_BENCH_OK"
'
