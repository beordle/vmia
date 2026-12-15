#!/bin/sh
# Makes on Linux what tests/release/macos_cross.sh restores on a Mac (runtime/refactor/51-release.md,
# section 2.3): x86-64 snapshots taken elsewhere, which the macOS arm64 vmia hands to its x86-64 vmia
# under Rosetta (runtime/refactor/06-hosts.md section 6.4.7). Writes one archive, OUT/vmia-macos-check.tar.gz:
#
#   alpine-x86_64.tar.gz  Alpine 3.21.3's x86-64 minirootfs (checked against its SHA-256)
#   rootfs.pack           that root as the browser page's rootfs.pack (tools/pack_rootfs.py, as
#                         build_web.sh makes it)
#   page.snap             a counting shell snapshotted on the browser page's code path: vmia.wasm in
#                         Node (runtime/embed/js/node.mjs --snapshot-out), on rootfs.pack; without
#                         Node or vmia.wasm, the Linux vmia with --cpu x86-64-v2 on rootfs.pack
#   linux.snap            the same shell snapshotted by the Linux vmia, its default CPU baseline,
#                         on the minirootfs unpacked into a directory
#   *.before              what each printed before its snapshot
#   xsave, xsave.want     tests/linux/xsave.c, static (musl), and what it prints under the Linux vmia
#                         with --cpu x86-64-v3-crypto, the same with --debug shadow-emulate-xsave:
#                         the guest's XSAVE family as Rosetta's x86-64 vmia emulates it
#   MANIFEST              how each was made, and their SHA-256
#
# Each snapshot is first restored here, with the Linux vmia, and must count on: the native run is
# the oracle.
#
#   sh tests/release/macos_fixtures.sh OUT
#
# VMIA names the Linux vmia (default: build it with runtime/tools/build_linux.sh), VMIA_WASM
# vmia.wasm (default: build it with runtime/tools/build_wasm.sh), NODE Node 22 or later (default:
# node), ZIG zig 0.15.2, ALPINE_X86_64 the minirootfs archive (default: download it).
set -eu

[ "$#" = 1 ] || { echo 'usage: sh tests/release/macos_fixtures.sh OUT' >&2; exit 2; }
root=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
mkdir -p "$1"
out=$(CDPATH= cd -- "$1" && pwd)
work=$(mktemp -d)
guest=
cleanup() {
    [ -z "$guest" ] || kill "$guest" 2>/dev/null || true
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM
say() { printf 'macos_fixtures: %s\n' "$*"; }
fail() { printf 'macos_fixtures: %s\n' "$*" >&2; exit 1; }
fixtures=$work/vmia-macos-check
mkdir "$fixtures"

# The counting shell of tests/release/macos_cross.sh's snapshot steps: 60 ticks, 0.1 s apart.
script='i=0; while [ $i -lt 60 ]; do i=$((i+1)); echo tick $i; sleep 0.1; done'
# counts_on LABEL BEFORE AFTER: AFTER goes on from where BEFORE stopped, to 60.
counts_on() {
    last=$(sed -n 's/^tick //p' "$2" | tail -n 1)
    first=$(sed -n 's/^tick //p' "$3" | head -n 1)
    end=$(sed -n 's/^tick //p' "$3" | tail -n 1)
    [ -n "$last" ] && [ "$last" -lt 60 ] && [ "$first" = $((last + 1)) ] && [ "$end" = 60 ] ||
        fail "$1: restored here, it did not count on: before up to ${last:-nothing}, after ${first:-nothing} to ${end:-nothing}"
    say "$1: restored here with the Linux vmia: tick $last, then $first to $end"
}

alpine=$fixtures/alpine-x86_64.tar.gz
if [ -n "${ALPINE_X86_64:-}" ]; then
    cp "$ALPINE_X86_64" "$alpine"
else
    curl -fsSL -o "$alpine" \
        https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
fi
echo "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  $alpine" | sha256sum -c - >/dev/null ||
    fail 'the minirootfs is not Alpine 3.21.3 for x86-64'

vmia=${VMIA:-}
if [ -z "$vmia" ]; then
    say 'building the Linux vmia'
    sh "$root/runtime/tools/build_linux.sh" "$work/linux" >"$work/linux.log" 2>&1 || { tail -n 20 "$work/linux.log" >&2; exit 1; }
    vmia=$work/linux/vmia
fi
export VMIA_HOME="$work/home"
# vmia unpacks the archive itself, keeping Alpine's links inside the root (AGENTS.md).
"$vmia" import "$alpine" >/dev/null
alpine_root=$VMIA_HOME/images/default/rootfs
[ -x "$alpine_root/bin/busybox" ] || fail "vmia import left no $alpine_root/bin/busybox"
python3 -c 'import sys; from pathlib import Path; sys.path.insert(0, sys.argv[1]); from pack_rootfs import pack_rootfs
pack_rootfs(Path(sys.argv[2]), Path(sys.argv[3]).resolve(), (".",))' "$root/runtime/tools" "$alpine_root" "$fixtures/rootfs.pack"

# The browser page's code path: vmia.wasm in Node, as runtime/embed/web/worker.mjs saves a snapshot.
node=${NODE:-node}
page_how=
if command -v "$node" >/dev/null 2>&1; then
    wasm=${VMIA_WASM:-}
    if [ -z "$wasm" ]; then
        say 'building vmia.wasm'
        if sh "$root/runtime/tools/build_wasm.sh" "$work/wasm" >"$work/wasm.log" 2>&1; then
            wasm=$work/wasm/vmia.wasm
        else
            say "vmia.wasm did not build ($(tail -n 1 "$work/wasm.log")): the Linux vmia takes page.snap"
        fi
    fi
    if [ -n "$wasm" ]; then
        "$node" "$root/runtime/embed/js/node.mjs" --wasm "$wasm" --image page="$fixtures/rootfs.pack" \
            --snapshot-out "$fixtures/page.snap" --snapshot-on-output 'tick 10' \
            run --root page /bin/busybox sh -c "$script" >"$fixtures/page.before" 2>"$work/page.err" ||
            fail "vmia.wasm in Node took no snapshot: $(tail -n 3 "$work/page.err")"
        page_how="vmia.wasm in Node (runtime/embed/js/node.mjs --snapshot-out), --root rootfs.pack"
    fi
else
    say "no Node ($node): the Linux vmia takes page.snap"
fi
# snapshot_linux NAME ROOT [OPTION...]: the counting shell under the Linux vmia, snapshotted with
# --exit once it printed tick 10, into NAME.snap and NAME.before.
snapshot_linux() {
    name=$1 guest_root=$2
    shift 2
    "$vmia" run --name "fixture-$name" "$@" --root "$guest_root" /bin/busybox sh -c "$script" \
        >"$fixtures/$name.before" 2>"$work/$name.err" </dev/null &
    guest=$!
    tries=0
    until grep -q '^tick 10$' "$fixtures/$name.before"; do
        tries=$((tries + 1))
        [ "$tries" -lt 300 ] || fail "$name: the guest did not count: $(tail -n 3 "$work/$name.err")"
        sleep 0.1
    done
    "$vmia" snapshot --exit "fixture-$name" "$fixtures/$name.snap" || fail "$name: vmia snapshot"
    wait "$guest" || true
    guest=
}
if [ -z "$page_how" ]; then
    snapshot_linux page "$fixtures/rootfs.pack" --cpu x86-64-v2
    page_how="the Linux vmia, --cpu x86-64-v2 --root rootfs.pack (no vmia.wasm in Node here)"
fi
snapshot_linux linux "$alpine_root"

"$vmia" restore --root "$fixtures/rootfs.pack" "$fixtures/page.snap" >"$work/page.after" 2>&1 ||
    fail "page.snap: the Linux vmia cannot restore it: $(tail -n 3 "$work/page.after")"
counts_on page.snap "$fixtures/page.before" "$work/page.after"
"$vmia" restore --root "$alpine_root" "$fixtures/linux.snap" >"$work/linux.after" 2>&1 ||
    fail "linux.snap: the Linux vmia cannot restore it: $(tail -n 3 "$work/linux.after")"
counts_on linux.snap "$fixtures/linux.before" "$work/linux.after"

# The guest's XSAVE family (tests/linux/xsave.c): what the Mac's x86_64 slice, which emulates it
# under Rosetta, must print; here the CPU's and the emulated one print it alike.
"${ZIG:-zig}" cc -target x86_64-linux-musl -O1 -static "$root/tests/linux/xsave.c" -o "$fixtures/xsave" ||
    fail 'xsave.c: zig cc'
"$vmia" run --cpu x86-64-v3-crypto -v "$fixtures:/fixtures:ro" --root "$alpine_root" /fixtures/xsave \
    >"$fixtures/xsave.want" 2>"$work/xsave.err" || fail "xsave: $(tail -n 3 "$fixtures/xsave.want" "$work/xsave.err")"
"$vmia" run --cpu x86-64-v3-crypto --debug shadow-emulate-xsave -v "$fixtures:/fixtures:ro" --root "$alpine_root" \
    /fixtures/xsave >"$work/xsave.emulated" 2>&1 || fail "xsave, emulated: $(tail -n 3 "$work/xsave.emulated")"
cmp -s "$fixtures/xsave.want" "$work/xsave.emulated" ||
    fail "xsave: the emulated XSAVE family prints otherwise: $(diff "$fixtures/xsave.want" "$work/xsave.emulated" | head -n 10)"
say 'xsave: the emulated XSAVE family prints as the CPU does'

# The CPU baseline a snapshot's header records (abi/cpu_model.h; core/snapshot/snapshot.c, get_cpu):
# what the Mac's Rosetta must have whole for the restore.
baseline() {
    python3 - "$1" <<'PY'
import struct, sys
names = {0: "host", 1: "x86-64-v1", 2: "x86-64-v2", 3: "x86-64-v3", 4: "x86-64-v4", 5: "x86-64-v2-crypto",
         6: "x86-64-v3-crypto"}
data = open(sys.argv[1], "rb").read(1 << 16)
at = data.find(struct.pack("<HI", 62, 4096))  # the header: EM_X86_64, then the guest page size
print(names.get(struct.unpack_from("<IHH", data, at + 6)[2], "unknown") if at >= 0 else "unknown")
PY
}
{
    printf 'vmia-macos-check, made %s by tests/release/macos_fixtures.sh at %s\n' \
        "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$(git -C "$root" rev-parse --short HEAD 2>/dev/null || echo unknown)"
    printf 'page.snap: %s; CPU baseline %s\n' "$page_how" "$(baseline "$fixtures/page.snap")"
    printf 'linux.snap: %s, its default CPU baseline (%s), --root the minirootfs unpacked\n' "$("$vmia" --version)" \
        "$(baseline "$fixtures/linux.snap")"
    printf 'xsave: tests/linux/xsave.c (zig cc, x86_64-linux-musl, static); xsave.want: its output with --cpu x86-64-v3-crypto\n'
    (cd "$fixtures" && sha256sum alpine-x86_64.tar.gz rootfs.pack page.snap linux.snap xsave xsave.want)
} >"$fixtures/MANIFEST"
tar -C "$work" -czf "$out/vmia-macos-check.tar.gz" vmia-macos-check
say "wrote $out/vmia-macos-check.tar.gz"
sed 's/^/    /' "$fixtures/MANIFEST"
