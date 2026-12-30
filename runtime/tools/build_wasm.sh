#!/bin/sh
# Builds vmia.wasm, the WebAssembly worker (target wasm32-x86_64-worker in sources.txt;
# refactor/34-wasm.md, M2): core/ with the WebAssembly host, the IR interpreter and its x86-64 front
# end, worker/wasm_x86_64.c and the embedded command line (cli/embed.c), for wasm32-wasi. The module
# is a WASI reactor: the embedder (runtime/embed/js/) calls _initialize, then the entry points
# cli/embed.c and the worker export.
#
#   sh runtime/tools/build_wasm.sh BUILD_DIR
#
# Needs zig 0.15.2 (ZIG, default: zig), whose clang, wasi-libc and wasm-ld it uses. Writes
# BUILD_DIR/vmia.wasm. Prints, for each unit that did not compile, what the compiler said, then
# how many of how many compiled, and exits 1 when one did not or the link failed. EXTRA_CFLAGS adds
# options to every compilation.
set -eu

if [ "$#" -lt 1 ]; then
    printf '%s\n' 'usage: sh runtime/tools/build_wasm.sh BUILD_DIR [--mt] [--arch x86_64|aarch64]' >&2
    exit 2
fi
build_arg=$1
shift
mt=0
arch=x86_64
while [ "$#" -gt 0 ]; do
    case "$1" in
        --mt) mt=1; shift ;;
        --arch)
            [ "$#" -ge 2 ] || { printf '%s\n' 'usage: --arch x86_64|aarch64' >&2; exit 2; }
            arch=$2; shift 2 ;;
        *) printf '%s\n' 'usage: sh runtime/tools/build_wasm.sh BUILD_DIR [--mt] [--arch x86_64|aarch64]' >&2; exit 2 ;;
    esac
done
mkdir -p "$build_arg"
build_dir=$(CDPATH= cd -- "$build_arg" && pwd)
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
zig=${ZIG:-zig}

target_name="wasm32-${arch}-worker"
. "$runtime/tools/sources.sh"
sources=$(runtime_target_sources "$runtime" "$target_name")
cflags="$(runtime_target_cflags "$runtime" "$target_name") ${EXTRA_CFLAGS:-}"

. "$runtime/tools/objects.sh"
objects_init "$runtime"
# The same language as the Linux build (build_linux.sh): C11 with the C library's extensions;
# wasi-libc keeps clock() behind _WASI_EMULATED_PROCESS_CLOCKS (host_thread_cpu_ns).
target="-target wasm32-wasi"
wasm_features="-msimd128 -mbulk-memory"
mt_cflags=""
mt_ldflags=""
if [ "$arch" = "aarch64" ]; then
    obj_dir="$build_dir/obj-aarch64"
    out_wasm="$build_dir/vmia-aarch64.wasm"
else
    obj_dir="$build_dir/obj"
    out_wasm="$build_dir/vmia.wasm"
fi
if [ "$mt" -eq 1 ]; then
    mt_cflags="-pthread -matomics -Dfprintf=wasm_fprintf" # host/nommu/host_sync.c
    mt_ldflags="-Wl,--import-memory,--shared-memory,--export=__wasm_init_tls,--export=__tls_base,--export=__tls_size,--export=__tls_align,--export=__stack_pointer"
    obj_dir="${obj_dir}-mt"
    out_wasm="${out_wasm%.wasm}-mt.wasm"
fi
status=0
# shellcheck disable=SC2086 # one path per word; paths contain no spaces
objects=$(objects_compile "$obj_dir" "$zig" cc $target $wasm_features $mt_cflags -std=c11 -D_GNU_SOURCE -D_WASI_EMULATED_PROCESS_CLOCKS -O2 \
    -Wall -Wextra -Werror -I "$runtime" $cflags -- $sources) || status=1
total=$(printf '%s\n' $sources | wc -l)
compiled=$(printf '%s\n' $objects | grep -c . || :)
if [ "$status" -ne 0 ]; then
    # shellcheck disable=SC2086
    objects_failed "$obj_dir" $sources >&2
fi
printf 'wasm32: %s of %s units compiled\n' "$compiled" "$total"
[ "$status" -eq 0 ] || exit 1

extra_objs=""
if [ "$arch" = "x86_64" ]; then
    # Build and embed the bare-syscall x86-64 guest GLES/EGL/Vulkan drivers so --gpu can mount
    # /usr/lib/vmia read-only in memory without modifying the guest rootfs (refactor/42-gles.md).
    ZIG="$zig" sh "$runtime/tools/build_guest_gles.sh" "$build_dir/guest-gles" x86_64 --strip-debug >/dev/null
    python3 "$runtime/tools/embed_guest_gles.py" \
        "$build_dir/guest-gles/x86_64/libEGL.so.1" \
        "$build_dir/guest-gles/x86_64/libGLESv2.so.2" \
        "$build_dir/guest-gles/x86_64/libvulkan_vmia.so" \
        "$build_dir/guest-gles/x86_64/libGL.so.1" \
        "$build_dir/guest_gles_embed.c"
    mkdir -p "$obj_dir"
    # shellcheck disable=SC2086
    "$zig" cc $target $wasm_features $mt_cflags -std=c11 -O2 -Wall -Wextra -Werror -c \
        "$build_dir/guest_gles_embed.c" -o "$obj_dir/guest_gles_embed.o"
    extra_objs="$obj_dir/guest_gles_embed.o"
fi

# The link. Each guest process's address space is a block of the module's memory
# (host/wasm/memory.h), so the memory may grow to wasm32's 4 GiB, less the last 64 KiB page, which
# the linker's 32-bit setting cannot name. The module's own stack, which the interpreter and core's
# system calls run on, is 8 MiB.
# shellcheck disable=SC2086
if ! "$zig" cc $target $wasm_features $mt_cflags -mexec-model=reactor -O2 -o "$out_wasm" $objects $extra_objs \
    -lwasi-emulated-process-clocks -lwasi-emulated-signal $mt_ldflags -Wl,--max-memory=4294901760 -Wl,-z,stack-size=8388608; then
    printf '%s\n' 'wasm32: the link failed' >&2
    exit 1
fi
printf 'wasm32: %s\n' "$out_wasm"
