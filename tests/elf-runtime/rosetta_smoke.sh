#!/bin/sh
# Build the existing x86-64 fixture with the host's cross-assembler and an ELF linker.
# Optional arguments are x86-64 static PIE builds of fixtures/rosetta_libc.c.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
linker=${VMIA_ELF_LD:-ld.lld}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

build_guest() {
    source=$1
    shift
    name=${source%.*}
    xcrun clang --target=x86_64-linux-gnu "$@" -c "$here/fixtures/$source" -o "$out/$name.o"
    "$linker" -m elf_x86_64 -pie --no-dynamic-linker -z max-page-size=4096 "$out/$name.o" -o "$out/$name.elf"
}

build_guest static_entry_x86_64.S
build_guest red_zone_x86_64.S
build_guest generated_code_x86_64.S
build_guest rosetta_mapping_overflow.S
build_guest mmap_noreplace_x86_64.S
build_guest rosetta_yield_rusage_x86_64.S
build_guest vdso.c -ffreestanding -fPIE -fno-stack-protector -O2
build_guest thread_signals_x86_64.c -ffreestanding -fPIE -fno-stack-protector -O2
sh "$root/runtime/tools/build_macos_rosetta.sh" "$out/package/vmia"
xcrun lipo "$out/package/vmia" -verify_arch x86_64

# Every program runs in an instance of its own over a root directory: the fixtures' directory.
# Options of vmia run before the program are in $options.
options=
guest() {
    name=$1
    shift
    # shellcheck disable=SC2086 # one option per word
    "$out/package/vmia" run $options --root "$out:ro" "/$name.elf" "$@"
}

check_guest() {
    expected_code=$1
    expected=$2
    shift 2
    code=0
    actual=$("$@") || code=$?
    if [ "$code" -ne "$expected_code" ] || [ "$actual" != "$expected" ]; then
        printf 'Rosetta smoke failed (status %s, stdout %s)\n' "$code" "$actual" >&2
        exit 1
    fi
}

check_guest 23 'static entry ok' guest static_entry_x86_64 abi
check_guest 23 'external arguments' guest static_entry_x86_64 echo 'external arguments'
guest red_zone_x86_64
guest generated_code_x86_64
guest rosetta_mapping_overflow
guest mmap_noreplace_x86_64
guest rosetta_yield_rusage_x86_64
if [ -n "${VMIA_X86_COMPAT_UNICORN:-}" ]; then
    build_guest rosetta_compat_x86_64.S
    guest rosetta_compat_x86_64
    build_guest rosetta_compat_atomic_x86_64.S
    guest rosetta_compat_atomic_x86_64
    build_guest rosetta_compat_mutable_code_x86_64.S
    guest rosetta_compat_mutable_code_x86_64
fi
check_guest 0 'vDSO versioned clocks and syscall parity OK' guest vdso
check_guest 0 'real-time signals reached local and peer guest threads' \
    guest thread_signals_x86_64
options='--debug shadow-banks=2:16480 --debug shadow-trace'
if ! guest red_zone_x86_64 2>"$out/recycle.log"; then
    cat "$out/recycle.log" >&2
    exit 1
fi
if ! grep -q 'banks emptied for reuse' "$out/recycle.log"; then
    printf '%s\n' 'Rosetta smoke did not exercise code-bank recycling' >&2
    exit 1
fi
options=
if [ "$#" -gt 0 ]; then
    mkdir "$out/root" "$out/root-tmp"
    printf '%s\n' 'rosetta root' > "$out/root/input.txt"
    for guest do
        cp "$guest" "$out/root/fixture"
        check_guest 0 'libc and read-only root ok' "$out/package/vmia" run \
            -v "$out/root-tmp:/tmp" --root "$out/root:ro" /fixture
    done
fi
printf '%s\n' 'native macOS Rosetta smoke passed'
