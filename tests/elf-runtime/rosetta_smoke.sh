#!/bin/sh
# Build the existing x86-64 fixture with the host's cross-assembler and an ELF linker.
# Optional arguments are x86-64 static PIE builds of fixtures/rosetta_libc.c.
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../.." && pwd)
linker=${ELFRUN_ELF_LD:-ld.lld}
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
sh "$root/runtime/build_rosetta_macos.sh" "$out/package/elfrun" --embed "$out/static_entry_x86_64.elf"
xcrun lipo "$out/package/elfrun" -verify_arch arm64 x86_64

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

check_guest 23 'static entry ok' "$out/package/elfrun" run "$out/static_entry_x86_64.elf" abi
check_guest 23 'external arguments' "$out/package/elfrun" run "$out/static_entry_x86_64.elf" echo 'external arguments'
"$out/package/elfrun" run "$out/red_zone_x86_64.elf"
"$out/package/elfrun" run "$out/generated_code_x86_64.elf"
"$out/package/elfrun" run "$out/rosetta_mapping_overflow.elf"
"$out/package/elfrun" run "$out/mmap_noreplace_x86_64.elf"
"$out/package/elfrun" run "$out/rosetta_yield_rusage_x86_64.elf"
if [ -n "${VMIA_X86_COMPAT_UNICORN:-}" ]; then
    build_guest rosetta_compat_x86_64.S
    "$out/package/elfrun" run "$out/rosetta_compat_x86_64.elf"
    build_guest rosetta_compat_atomic_x86_64.S
    "$out/package/elfrun" run "$out/rosetta_compat_atomic_x86_64.elf"
    build_guest rosetta_compat_mutable_code_x86_64.S
    "$out/package/elfrun" run "$out/rosetta_compat_mutable_code_x86_64.elf"
fi
check_guest 0 'vDSO versioned clocks and syscall parity OK' "$out/package/elfrun" run "$out/vdso.elf"
check_guest 0 'real-time signals reached local and peer guest threads' \
    "$out/package/elfrun" run "$out/thread_signals_x86_64.elf"
if ! ELFRUN_SHADOW_BANKS=2:16480 ELFRUN_SHADOW_TRACE=1 \
    "$out/package/elfrun" run "$out/red_zone_x86_64.elf" 2>"$out/recycle.log"; then
    cat "$out/recycle.log" >&2
    exit 1
fi
if ! grep -q 'banks emptied for reuse' "$out/recycle.log"; then
    printf '%s\n' 'Rosetta smoke did not exercise code-bank recycling' >&2
    exit 1
fi
rm "$out/static_entry_x86_64.elf" "$out/static_entry_x86_64.o"
(
    cd "$out/package"
    TMPDIR=$PWD
    export TMPDIR
    check_guest 23 'static entry ok' ./elfrun embedded abi
    check_guest 23 'embedded arguments' ./elfrun embedded echo 'embedded arguments'
    [ "$(find . -mindepth 1 -print)" = ./elfrun ]
)
if [ "$#" -gt 0 ]; then
    mkdir "$out/root" "$out/root-tmp"
    printf '%s\n' 'rosetta root' > "$out/root/input.txt"
    for guest do
        cp "$guest" "$out/root/fixture"
        check_guest 0 'libc and read-only root ok' "$out/package/elfrun" run \
            --bind-rw "$out/root-tmp" /tmp --rootfs "$out/root" /fixture
    done
fi
printf '%s\n' 'native macOS Rosetta smoke passed'
