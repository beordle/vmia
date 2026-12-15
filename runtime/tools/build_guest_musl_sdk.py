#!/usr/bin/env python3
"""Build a real upstream musl (wasm32-vmia-musl) zero-WASI C Guest SDK from Zig 0.15.2's bundled musl."""

import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, **kw)


def find_zig_lib(zig_bin):
    out = subprocess.check_output([zig_bin, "env"], text=True)
    m = re.search(r'\.lib_dir\s*=\s*"([^"]+)"', out)
    if not m:
        raise RuntimeError("could not parse lib_dir from zig env")
    return m.group(1)


def main():
    t0 = time.monotonic()
    out_dir = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "/tmp/vmia-musl-sdk")
    zig_bin = shutil.which(os.environ.get("ZIG", "zig"))
    if not zig_bin:
        sys.exit("error: zig not found")

    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    musl_arch_dir = os.path.join(repo_root, "runtime", "guest", "wasm32", "musl-arch")
    zig_lib = find_zig_lib(zig_bin)
    musl_dir = os.path.join(zig_lib, "libc", "musl")
    r32_bits = os.path.join(zig_lib, "libc", "include", "riscv32-linux-musl", "bits")
    a64_bits = os.path.join(zig_lib, "libc", "include", "aarch64-linux-musl", "bits")
    gen_bits = os.path.join(musl_dir, "arch", "generic", "bits")

    os.makedirs(os.path.join(out_dir, "bin"), exist_ok=True)
    os.makedirs(os.path.join(out_dir, "lib"), exist_ok=True)
    inc_dir = os.path.join(out_dir, "include")
    if os.path.exists(inc_dir):
        shutil.rmtree(inc_dir)
    shutil.copytree(os.path.join(musl_dir, "include"), inc_dir)

    bits_dir = os.path.join(inc_dir, "bits")
    os.makedirs(bits_dir, exist_ok=True)
    r32_arch_bits = os.path.join(musl_dir, "arch", "riscv32", "bits")
    for src_dir in (gen_bits, r32_arch_bits, r32_bits):
        for fn in os.listdir(src_dir):
            if fn.endswith(".h"):
                shutil.copy2(os.path.join(src_dir, fn), os.path.join(bits_dir, fn))
    # Use Linux AArch64 fcntl.h (O_DIRECTORY/O_NOFOLLOW) and syscall.h (GUEST_AARCH64 numbers).
    shutil.copy2(os.path.join(a64_bits, "fcntl.h"), os.path.join(bits_dir, "fcntl.h"))
    shutil.copy2(os.path.join(a64_bits, "syscall.h"), os.path.join(bits_dir, "syscall.h"))
    # Align _Addr with Clang wasm32's built-in size_t (unsigned long).
    alltypes_path = os.path.join(bits_dir, "alltypes.h")
    with open(alltypes_path, "r", encoding="utf-8") as f:
        txt = f.read()
    txt = txt.replace("#define _Addr int", "#define _Addr long", 1)
    with open(alltypes_path, "w", encoding="utf-8") as f:
        f.write(txt)

    # Collect all upstream musl pure-C translation units (using mallocng).
    src_root = os.path.join(musl_dir, "src")
    skip_rel = {
        "ldso/dlopen.c", "ldso/dlsym.c", "ldso/dlclose.c", "ldso/dlerror.c",
        "ldso/dladdr.c", "ldso/dlinfo.c", "ldso/dl_iterate_phdr.c", "ldso/tlsdesc.c",
        "ldso/dlsym_time64.c",
        "thread/__set_thread_area.c", "thread/clone.c",
        "signal/restore.c",
        "setjmp/setjmp.c", "setjmp/longjmp.c",
    }
    c_files = []
    for sub in sorted(os.listdir(src_root)):
        subdir = os.path.join(src_root, sub)
        if not os.path.isdir(subdir):
            continue
        if sub == "malloc":
            for fn in sorted(os.listdir(subdir)):
                if fn.endswith(".c"):
                    c_files.append(os.path.join(subdir, fn))
            mng = os.path.join(subdir, "mallocng")
            for fn in sorted(os.listdir(mng)):
                if fn.endswith(".c"):
                    c_files.append(os.path.join(mng, fn))
            continue
        for fn in sorted(os.listdir(subdir)):
            if not fn.endswith(".c"):
                continue
            rel = f"{sub}/{fn}"
            if rel in skip_rel:
                continue
            c_files.append(os.path.join(subdir, fn))

    c_files.append(os.path.join(musl_arch_dir, "vmia_musl_bridge.c"))

    work = tempfile.mkdtemp(prefix="vmia-musl-build.")
    try:
        obj_dir = os.path.join(work, "obj")
        os.makedirs(obj_dir)

        common_flags = [
            zig_bin, "cc",
            "-target", "wasm32-freestanding",
            "-mcpu=generic+exception_handling",
            "-mno-tail-call",
            "-fPIC", "-O2",
            "-std=c99", "-nostdinc", "-ffreestanding", "-fno-stack-protector",
            "-D_XOPEN_SOURCE=700",
            "-I", musl_arch_dir,
            "-I", os.path.join(musl_dir, "src", "internal"),
            "-I", os.path.join(musl_dir, "src", "include"),
            "-I", os.path.join(musl_dir, "arch", "generic"),
            "-I", inc_dir,
            "-Wno-all", "-Wno-extra",
            "-Wno-incompatible-library-redeclaration",
            "-Wno-unknown-pragmas",
            "-Wno-ignored-attributes",
            "-Wno-bitwise-op-parentheses",
            "-Wno-logical-op-parentheses",
            "-Wno-shift-op-parentheses",
            "-Wno-dangling-else",
            "-Wno-pointer-sign",
            "-Wno-int-conversion",
        ]

        print(f"[1/3] Compiling {len(c_files)} upstream musl units in parallel...")
        objs = []
        errors = []

        def compile_one(idx_path):
            idx, src = idx_path
            obj = os.path.join(obj_dir, f"m_{idx:04d}.o")
            res = subprocess.run(
                common_flags + ["-c", src, "-o", obj],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
            )
            if res.returncode != 0:
                return (src, res.stderr.strip())
            return (obj, None)

        max_workers = max(2, min(os.cpu_count() or 4, 12))
        with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
            for res_path, err in pool.map(compile_one, enumerate(c_files)):
                if err is not None:
                    errors.append((res_path, err))
                else:
                    objs.append(res_path)

        if errors:
            print(f"FAILED: {len(errors)}/{len(c_files)} musl units failed to compile:", file=sys.stderr)
            for src, err in errors[:15]:
                print(f"--- {src} ---\n{err[:600]}", file=sys.stderr)
            sys.exit(1)

        libc_a = os.path.join(out_dir, "lib", "libc.a")
        if os.path.exists(libc_a):
            os.remove(libc_a)
        print(f"[2/3] Archiving {len(objs)} objects into {libc_a}...")
        # Archive in chunks to stay well under ARG_MAX.
        for i in range(0, len(objs), 200):
            run([zig_bin, "ar", "rcs", libc_a] + objs[i:i + 200])

        # Extract libcompiler_rt.a via zig probe
        probe_c = os.path.join(work, "probe.c")
        with open(probe_c, "w") as f:
            f.write("int main(void) { return 0; }\n")
        probe = subprocess.run(
            [zig_bin, "cc", "-target", "wasm32-wasi", "-fPIC", "-mno-tail-call", "-v", probe_c, "-o", os.path.join(work, "probe.wasm")],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=True,
        )
        m = re.search(r'([^\s"]+/libcompiler_rt\.a)', probe.stdout)
        if not m:
            raise RuntimeError("could not locate libcompiler_rt.a")
        shutil.copy2(m.group(1), os.path.join(out_dir, "lib", "libcompiler_rt.a"))

        # Install vmia-cc wrapper targeting our real musl sysroot
        vmia_cc = os.path.join(out_dir, "bin", "vmia-cc")
        with open(vmia_cc, "w", encoding="utf-8") as f:
            f.write(f"""#!/bin/sh
set -eu
SDK="{out_dir}"
ZIG="${{ZIG:-{zig_bin}}}"
COMMON="-target wasm32-freestanding -mcpu=generic+exception_handling -mno-tail-call -nostdinc -isystem $SDK/include"

COMPILE_ONLY=0
IS_SHARED=0
IS_DYNAMIC=0
HAS_DL=0
for arg in "$@"; do
    case "$arg" in
        -c|-E|-S|-M|-MM|-fsyntax-only|--version|-v|-dM) COMPILE_ONLY=1 ;;
        -shared) IS_SHARED=1 ;;
        -pie|-rdynamic|-Wl,--export-dynamic|*.so|*.so.*) IS_DYNAMIC=1 ;;
        -ldl) HAS_DL=1 ;;
    esac
done
if [ "$COMPILE_ONLY" = 1 ]; then
    # shellcheck disable=SC2086
    exec "$ZIG" cc $COMMON "$@"
fi

TMPDIR_CC="$(mktemp -d "${{TMPDIR:-/tmp}}/vmia-musl-cc.XXXXXX")"
trap 'rm -rf "$TMPDIR_CC"' EXIT
CFLAGS_LIST=""
if [ "$IS_SHARED" = 1 ] || [ "$IS_DYNAMIC" = 1 ]; then CFLAGS_LIST="-fPIC"; fi
LD_ARGS=""
OUT_FILE="a.out"
idx=0
expect=""
for arg in "$@"; do
    if [ "$expect" = "o" ]; then OUT_FILE="$arg"; expect=""; continue
    elif [ "$expect" = "L" ]; then LD_ARGS="$LD_ARGS -L $arg"; expect=""; continue
    elif [ "$expect" = "l" ]; then
        case "$arg" in dl|m|pthread|rt) ;; *) LD_ARGS="$LD_ARGS -l $arg" ;; esac
        expect=""; continue
    fi
    case "$arg" in
        -o) expect="o" ;;
        -L) expect="L" ;;
        -l) expect="l" ;;
        -ldl|-lm|-lpthread|-lrt|-shared|-pie|-rdynamic|-fPIC|-fpic|-nostdlib) ;;
        -L*|-l*|*.o|*.a|*.so|*.so.*) LD_ARGS="$LD_ARGS $arg" ;;
        -Wl,*)
            wl="${{arg#-Wl,}}"
            OLD_IFS="$IFS"; IFS=","
            wl_skip=0; wl_z=0
            for tok in $wl; do
                if [ "$wl_skip" = 1 ]; then wl_skip=0; continue; fi
                if [ "$wl_z" = 1 ]; then
                    wl_z=0
                    case "$tok" in stack-size=*) LD_ARGS="$LD_ARGS -z $tok" ;; esac
                    continue
                fi
                case "$tok" in
                    -rpath|--rpath|-rpath-link|--rpath-link|-soname|--soname|-h) wl_skip=1 ;;
                    -z) wl_z=1 ;;
                    -rpath=*|--rpath=*|-rpath-link=*|--as-needed|--no-as-needed|--enable-new-dtags|--disable-new-dtags|--hash-style=*|-O[0-9]) ;;
                    *) LD_ARGS="$LD_ARGS $tok" ;;
                esac
            done
            IFS="$OLD_IFS" ;;
        *.c|*.S|*.s) ;;
        *) CFLAGS_LIST="$CFLAGS_LIST $arg" ;;
    esac
done
for arg in "$@"; do
    case "$arg" in
        *.c|*.S|*.s)
            idx=$((idx + 1))
            obj="$TMPDIR_CC/u_${{idx}}.o"
            # shellcheck disable=SC2086
            "$ZIG" cc $COMMON $CFLAGS_LIST -c "$arg" -o "$obj"
            LD_ARGS="$obj $LD_ARGS" ;;
    esac
done
if [ "$IS_SHARED" = 1 ]; then
    # shellcheck disable=SC2086
    "$ZIG" wasm-ld --experimental-pic --shared --export-all --unresolved-symbols=import-dynamic $LD_ARGS -o "$OUT_FILE"
    exit $?
fi
if [ "$IS_DYNAMIC" = 1 ]; then
    # shellcheck disable=SC2086
    "$ZIG" wasm-ld --experimental-pic --pie --no-entry --export=_start --export-all \\
        --import-memory --import-table --unresolved-symbols=import-dynamic \\
        $LD_ARGS "$SDK/lib/libc.a" "$SDK/lib/libcompiler_rt.a" -o "$OUT_FILE"
    exit $?
fi
# shellcheck disable=SC2086
"$ZIG" wasm-ld --no-entry --export=_start --export-table --growable-table \\
    --global-base=65536 -z stack-size=262144 \\
    $LD_ARGS "$SDK/lib/libc.a" "$SDK/lib/libcompiler_rt.a" -o "$OUT_FILE"
exit $?
""")
        os.chmod(vmia_cc, 0o755)
        print(f"[3/3] Real musl wasm32 SDK ready at {out_dir} in {time.monotonic() - t0:.1f}s")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
