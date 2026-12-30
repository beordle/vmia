#!/usr/bin/env python3
"""Build the standardized wasm32-vmia-musl zero-WASI C/C++17+EH Guest SDK.

Uses the upstream musl release in runtime/third_party/musl and the LLVM libc++, libc++abi and libunwind bundled
with Zig (0.15.2 and 0.17.1 are tested), with VMIA's thin runtime/guest/wasm32/musl-arch/ port layer. Zero WASI headers or imports.

Output layout (standard cross-compilation toolchain):
  <out>/
    bin/
      wasm32-vmia-musl-{cc,c++,ar,ranlib,pkg-config}
      vmia-{cc,c++,ar,ranlib} -> wasm32-vmia-musl-*
    sysroot/usr/
      include/              (upstream musl C headers)
      include/c++/v1/       (upstream LLVM libc++ headers)
      lib/
        libc.a
        libc++.a
        libc++abi.a
        libcompiler_rt.a
        pkgconfig/
    share/
      cmake/vmia-wasm32.cmake
      meson/vmia-wasm32.ini
"""

import concurrent.futures
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time


CXX_CONFIG_DEFS = [
    "-D__linux__=1",
    "-D__unix__=1",
    "-D__USING_WASM_EXCEPTIONS__=1",
    "-D_LIBCPP_ABI_VERSION=1",
    "-D_LIBCPP_ABI_NAMESPACE=__1",
    "-D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS=1",
    "-D_LIBCPP_ENABLE_CXX17_REMOVED_UNEXPECTED_FUNCTIONS=1",
    "-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE",
    "-D_LIBCPP_ASSERTION_SEMANTIC_DEFAULT=_LIBCPP_ASSERTION_SEMANTIC_HARDENING_DEPENDENT",
    "-D_LIBCPP_HAS_FILESYSTEM=1",
    "-D_LIBCPP_HAS_LOCALIZATION=1",
    "-D_LIBCPP_HAS_MONOTONIC_CLOCK=1",
    "-D_LIBCPP_HAS_MUSL_LIBC=1",
    "-D_LIBCPP_HAS_NO_STD_MODULES=1",
    "-D_LIBCPP_HAS_RANDOM_DEVICE=1",
    "-D_LIBCPP_HAS_TERMINAL=1",
    "-D_LIBCPP_HAS_THREADS=1",
    "-D_LIBCPP_HAS_TIME_ZONE_DATABASE=0",
    "-D_LIBCPP_HAS_UNICODE=1",
    "-D_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS=0",
    "-D_LIBCPP_HAS_WIDE_CHARACTERS=1",
    "-D_LIBCPP_PSTL_BACKEND_SERIAL=1",
]


def run(cmd, **kw):
    return subprocess.run(cmd, check=True, **kw)


def find_zig_lib(zig_bin):
    out = subprocess.check_output([zig_bin, "env"], text=True)
    m = re.search(r'\.lib_dir\s*=\s*"([^"]+)"', out)
    if not m:
        raise RuntimeError("could not parse lib_dir from zig env")
    return m.group(1)


def compile_parallel(jobs, label):
    """jobs: list of (src_path, obj_path, cmd). Returns list of obj_paths or exits on error."""
    print(f"{label} ({len(jobs)} units)...")
    objs = []
    errors = []
    max_workers = max(2, min(os.cpu_count() or 4, 12))

    def _one(job):
        src, obj, cmd = job
        res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if res.returncode != 0:
            return (src, res.stderr.strip())
        return (obj, None)

    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as pool:
        for res_path, err in pool.map(_one, jobs):
            if err is not None:
                errors.append((res_path, err))
            else:
                objs.append(res_path)

    if errors:
        print(f"FAILED: {len(errors)}/{len(jobs)} units failed:", file=sys.stderr)
        for src, err in errors[:12]:
            print(f"--- {src} ---\n{err[:700]}", file=sys.stderr)
        sys.exit(1)
    return objs


def archive(zig_bin, out_a, objs):
    if os.path.exists(out_a):
        os.remove(out_a)
    for i in range(0, len(objs), 200):
        run([zig_bin, "ar", "rcs", out_a] + objs[i:i + 200])


def symlink_force(target, link_path):
    if os.path.lexists(link_path):
        os.remove(link_path)
    os.symlink(target, link_path)


MUSL_VERSION = "1.2.5"
MUSL_SHA256 = "a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4"


def unpack_musl(directory):
    """The musl source: the release archive in runtime/third_party/musl, unpacked into directory.

    Zig's bundled musl/src is not complete: each release moves more of it into Zig's own lib/c (0.15 has no
    strcasecmp.c or abs.c, 0.17 no unistd/), and a libc.a built from it lacks those functions.
    """
    archive_path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "third_party", "musl",
                                f"musl-{MUSL_VERSION}.tar.gz")
    with open(archive_path, "rb") as f:
        digest = hashlib.sha256(f.read()).hexdigest()
    if digest != MUSL_SHA256:
        sys.exit(f"error: {archive_path}: SHA-256 is {digest}, not {MUSL_SHA256}")
    with tarfile.open(archive_path, "r:gz") as tf:
        tf.extractall(directory)
    source = os.path.join(directory, f"musl-{MUSL_VERSION}")
    # musl's own Makefile generates this one.
    with open(os.path.join(source, "src", "internal", "version.h"), "w", encoding="utf-8") as f:
        f.write(f'#define VERSION "{MUSL_VERSION}"\n')
    return source


def main():
    t0 = time.monotonic()
    out_dir = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "/tmp/vmia-musl-sdk")
    zig_bin = shutil.which(os.environ.get("ZIG", "zig"))
    if not zig_bin:
        sys.exit("error: zig not found")

    wasm_ld_help = subprocess.check_output([zig_bin, "wasm-ld", "--help"], text=True)
    no_stack_first_flag = "--no-stack-first" if "--no-stack-first" in wasm_ld_help else ""

    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    musl_arch_dir = os.path.join(repo_root, "runtime", "guest", "wasm32", "musl-arch")
    zig_lib = find_zig_lib(zig_bin)
    work = tempfile.mkdtemp(prefix="vmia-musl-sdk.")
    musl_dir = unpack_musl(work)
    libcxx_dir = os.path.join(zig_lib, "libcxx")
    libcxxabi_dir = os.path.join(zig_lib, "libcxxabi")
    libunwind_dir = os.path.join(zig_lib, "libunwind")
    r32_bits = os.path.join(zig_lib, "libc", "include", "riscv32-linux-musl", "bits")
    r32_arch_bits = os.path.join(musl_dir, "arch", "riscv32", "bits")
    a64_bits = os.path.join(zig_lib, "libc", "include", "aarch64-linux-musl", "bits")
    gen_bits = os.path.join(musl_dir, "arch", "generic", "bits")

    # Standard cross-toolchain directory tree
    bin_dir = os.path.join(out_dir, "bin")
    sysroot = os.path.join(out_dir, "sysroot")
    inc_dir = os.path.join(sysroot, "usr", "include")
    cxx_inc_dir = os.path.join(inc_dir, "c++", "v1")
    lib_dir = os.path.join(sysroot, "usr", "lib")
    pc_dir = os.path.join(lib_dir, "pkgconfig")
    cmake_dir = os.path.join(out_dir, "share", "cmake")
    meson_dir = os.path.join(out_dir, "share", "meson")
    for d in (bin_dir, lib_dir, pc_dir, cmake_dir, meson_dir):
        os.makedirs(d, exist_ok=True)

    # 1. Install upstream musl C headers + LLVM libc++ headers into sysroot/usr/include
    if os.path.exists(inc_dir):
        shutil.rmtree(inc_dir)
    shutil.copytree(os.path.join(musl_dir, "include"), inc_dir)
    bits_dir = os.path.join(inc_dir, "bits")
    os.makedirs(bits_dir, exist_ok=True)
    for src_dir in (gen_bits, r32_arch_bits, r32_bits):
        for fn in os.listdir(src_dir):
            if fn.endswith(".h"):
                shutil.copy2(os.path.join(src_dir, fn), os.path.join(bits_dir, fn))
    shutil.copy2(os.path.join(a64_bits, "fcntl.h"), os.path.join(bits_dir, "fcntl.h"))
    shutil.copy2(os.path.join(a64_bits, "syscall.h"), os.path.join(bits_dir, "syscall.h"))
    # Use generic fenv.h (wasm has fixed round-to-nearest-even and no FP exception flags).
    shutil.copy2(os.path.join(gen_bits, "fenv.h"), os.path.join(bits_dir, "fenv.h"))
    alltypes_path = os.path.join(bits_dir, "alltypes.h")
    with open(alltypes_path, "r", encoding="utf-8") as f:
        txt = f.read().replace("#define _Addr int", "#define _Addr long", 1)
    with open(alltypes_path, "w", encoding="utf-8") as f:
        f.write(txt)
    stdint_bits_path = os.path.join(bits_dir, "stdint.h")
    with open(stdint_bits_path, "r", encoding="utf-8") as f:
        stxt = f.read()
    for old_l, new_l in (
        ("#define INTPTR_MIN      INT32_MIN", "#define INTPTR_MIN      (-1L-0x7fffffffL)"),
        ("#define INTPTR_MAX      INT32_MAX", "#define INTPTR_MAX      (0x7fffffffL)"),
        ("#define UINTPTR_MAX     UINT32_MAX", "#define UINTPTR_MAX     (0xffffffffUL)"),
        ("#define PTRDIFF_MIN     INT32_MIN", "#define PTRDIFF_MIN     (-1L-0x7fffffffL)"),
        ("#define PTRDIFF_MAX     INT32_MAX", "#define PTRDIFF_MAX     (0x7fffffffL)"),
        ("#define SIZE_MAX        UINT32_MAX", "#define SIZE_MAX        (0xffffffffUL)"),
    ):
        stxt = stxt.replace(old_l, new_l, 1)
    with open(stdint_bits_path, "w", encoding="utf-8") as f:
        f.write(stxt)
    inttypes_path = os.path.join(inc_dir, "inttypes.h")
    with open(inttypes_path, "r", encoding="utf-8") as f:
        itxt = f.read().replace('#define __PRIPTR ""', '#define __PRIPTR "l"', 1)
    with open(inttypes_path, "w", encoding="utf-8") as f:
        f.write(itxt)
    setjmp_h_path = os.path.join(inc_dir, "setjmp.h")
    with open(setjmp_h_path, "r", encoding="utf-8") as f:
        sj_txt = f.read()
    sj_target = "_Noreturn void siglongjmp (sigjmp_buf, int);"
    sj_patch = (
        "_Noreturn void siglongjmp (sigjmp_buf, int);\n"
        "void *__vmia_sigsetjmp_save(void *, int);\n"
        "#define sigsetjmp(env, savesigs) setjmp((struct __jmp_buf_tag *)__vmia_sigsetjmp_save((env), (savesigs)))"
    )
    if sj_target in sj_txt:
        sj_txt = sj_txt.replace(sj_target, sj_patch, 1)
        with open(setjmp_h_path, "w", encoding="utf-8") as f:
            f.write(sj_txt)

    shutil.copytree(os.path.join(libcxx_dir, "include"), cxx_inc_dir)
    for h in ("cxxabi.h", "__cxxabi_config.h"):
        shutil.copy2(os.path.join(libcxxabi_dir, "include", h), os.path.join(cxx_inc_dir, h))
    # Install Linux UAPI headers (linux/*, asm-generic/*) so <linux/futex.h>, <linux/input-event-codes.h>, etc. work.
    any_linux = os.path.join(zig_lib, "libc", "include", "any-linux-any")
    for uapi in ("linux", "asm-generic", "asm"):
        src_u = os.path.join(any_linux, uapi)
        if os.path.isdir(src_u):
            shutil.copytree(src_u, os.path.join(inc_dir, uapi), dirs_exist_ok=True)
    a64_linux = os.path.join(zig_lib, "libc", "include", "aarch64-linux-any", "asm")
    if os.path.isdir(a64_linux):
        shutil.copytree(a64_linux, os.path.join(inc_dir, "asm"), dirs_exist_ok=True)
    # aarch64-linux-any/asm/bitsperlong.h hardcodes 64; wasm32 is 32-bit ILP32.
    with open(os.path.join(inc_dir, "asm", "bitsperlong.h"), "w", encoding="utf-8") as f:
        f.write("#include <asm-generic/bitsperlong.h>\n")
    asm_types = os.path.join(inc_dir, "asm", "types.h")
    if not os.path.exists(asm_types):
        os.makedirs(os.path.dirname(asm_types), exist_ok=True)
        with open(asm_types, "w", encoding="utf-8") as f:
            f.write("#include <asm-generic/types.h>\n")

    try:
        # 2. Compile upstream musl libc.a
        src_root = os.path.join(musl_dir, "src")
        skip_rel = {
            "ldso/dlopen.c", "ldso/dlsym.c", "ldso/dlclose.c", "ldso/dlerror.c",
            "ldso/dladdr.c", "ldso/dlinfo.c", "ldso/dl_iterate_phdr.c", "ldso/tlsdesc.c",
            "ldso/__dlsym.c",
            "thread/__set_thread_area.c", "thread/clone.c", "thread/pthread_getattr_np.c",
            "thread/__unmapself.c",
            "signal/restore.c", "signal/siglongjmp.c", "signal/sigsetjmp_tail.c",
            "setjmp/setjmp.c", "setjmp/longjmp.c",
            "unistd/lseek.c",
        }
        # The library for programs with threads has malloc and free with a cache for each thread
        # (vmia_thread_cache.c) in place of musl's wrappers, which only call the heap.
        for rel, old, new in (
            ("malloc/lite_malloc.c", "weak_alias(default_malloc, malloc);",
             "#ifndef VMIA_MT_TLS\nweak_alias(default_malloc, malloc);\n#endif"),
            ("malloc/free.c", "void free(void *p)\n{\n\t__libc_free(p);\n}",
             "#ifndef VMIA_MT_TLS\nvoid free(void *p)\n{\n\t__libc_free(p);\n}\n#endif"),
            ("thread/pthread_create.c", "weak_alias(dummy_0, __pthread_tsd_run_dtors);",
             "weak_alias(dummy_0, __pthread_tsd_run_dtors);\nweak_alias(dummy_0, __vmia_thread_cache_end);"),
            ("thread/pthread_create.c", "\t__pthread_tsd_run_dtors();\n",
             "\t__pthread_tsd_run_dtors();\n\t__vmia_thread_cache_end();\n"),
        ):
            with open(os.path.join(src_root, rel), encoding="utf-8") as f:
                txt = f.read()
            if txt.count(old) != 1:
                sys.exit(f"error: musl's {rel} is not the one this patch is for")
            with open(os.path.join(src_root, rel), "w", encoding="utf-8") as f:
                f.write(txt.replace(old, new))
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
                if fn.endswith(".c") and f"{sub}/{fn}" not in skip_rel:
                    c_files.append(os.path.join(subdir, fn))
        c_files.append(os.path.join(musl_arch_dir, "vmia_musl_bridge.c"))
        c_files.append(os.path.join(musl_arch_dir, "pthread_getattr_np.c"))
        c_files.append(os.path.join(musl_arch_dir, "vmia_thread_cache.c"))

        lib_mt_dir = os.path.join(lib_dir, "mt")
        os.makedirs(lib_mt_dir, exist_ok=True)
        for is_mt_pass, cpu_flag, target_lib_dir, pass_tag in (
            (False, "-mcpu=generic+exception_handling", lib_dir, "st"),
            (True, "-mcpu=generic+atomics+bulk_memory+exception_handling", lib_mt_dir, "mt"),
        ):
            musl_obj_dir = os.path.join(work, f"musl_obj_{pass_tag}")
            os.makedirs(musl_obj_dir)
            musl_flags = [
                zig_bin, "cc",
                "-target", "wasm32-freestanding",
                cpu_flag,
                "-mno-tail-call", "-fPIC", "-O2",
                "-std=c99", "-nostdinc", "-ffreestanding", "-fno-stack-protector",
                "-D_XOPEN_SOURCE=700",
                "-I", musl_arch_dir,
                "-I", os.path.join(musl_dir, "src", "internal"),
                "-I", os.path.join(musl_dir, "src", "include"),
                "-I", inc_dir,
                "-I", os.path.join(musl_dir, "arch", "generic"),
                "-Wno-all", "-Wno-extra",
                "-Wno-incompatible-library-redeclaration",
                "-Wno-unknown-pragmas", "-Wno-ignored-attributes",
                "-Wno-bitwise-op-parentheses", "-Wno-logical-op-parentheses",
                "-Wno-shift-op-parentheses", "-Wno-dangling-else",
                "-Wno-pointer-sign", "-Wno-int-conversion",
            ]
            musl_jobs = []
            for i, src in enumerate(c_files):
                extra = ["-DVMIA_MT_TLS=1"] if is_mt_pass else []
                if os.path.basename(src) == "vmia_thread_cache.c":
                    extra += ["-I", os.path.join(src_root, "malloc", "mallocng")]
                if os.path.basename(src) == "vmia_musl_bridge.c":
                    extra.append("-fwasm-exceptions")
                obj = os.path.join(musl_obj_dir, f"m_{i:04d}.o")
                musl_jobs.append((src, obj, musl_flags + extra + ["-c", src, "-o", obj]))
            musl_objs = compile_parallel(musl_jobs, f"[1/4] Compiling upstream musl libc.a ({pass_tag})")
            archive(zig_bin, os.path.join(target_lib_dir, "libc.a"), musl_objs)

            # 3. Compile upstream LLVM libc++abi + libunwind (Wasm EH) against our musl headers
            abi_obj_dir = os.path.join(work, f"abi_obj_{pass_tag}")
            os.makedirs(abi_obj_dir)
            abi_srcs = [
                "abort_message.cpp", "cxa_aux_runtime.cpp", "cxa_default_handlers.cpp",
                "cxa_demangle.cpp", "cxa_exception.cpp", "cxa_exception_storage.cpp",
                "cxa_guard.cpp", "cxa_handlers.cpp", "cxa_personality.cpp",
                "cxa_thread_atexit.cpp", "cxa_vector.cpp", "cxa_virtual.cpp",
                "fallback_malloc.cpp", "private_typeinfo.cpp",
                "stdlib_exception.cpp", "stdlib_new_delete.cpp",
                "stdlib_stdexcept.cpp", "stdlib_typeinfo.cpp",
            ]
            abi_flags = [
                zig_bin, "c++",
                "-target", "wasm32-freestanding",
                cpu_flag,
                "-mno-tail-call", "-fPIC", "-O2", "-std=c++20", "-fwasm-exceptions",
                "-nostdinc", "-nostdinc++", "-fno-stack-protector",
                "-D_LIBCXXABI_BUILDING_LIBRARY=1",
                "-D_GNU_SOURCE=1",
            ] + CXX_CONFIG_DEFS + [
                "-I", cxx_inc_dir,
                "-isystem", inc_dir,
                "-I", os.path.join(libcxxabi_dir, "include"),
                "-I", os.path.join(libcxxabi_dir, "src"),
                "-I", os.path.join(libcxx_dir, "src"),
                "-Wno-all", "-Wno-extra",
            ]
            abi_jobs = []
            for i, fn in enumerate(abi_srcs):
                src = os.path.join(libcxxabi_dir, "src", fn)
                obj = os.path.join(abi_obj_dir, f"abi_{i:02d}.o")
                abi_jobs.append((src, obj, abi_flags + ["-c", src, "-o", obj]))
            uw_src = os.path.join(libunwind_dir, "src", "Unwind-wasm.c")
            uw_obj = os.path.join(abi_obj_dir, "unwind_wasm.o")
            uw_cmd = [
                zig_bin, "cc",
                "-target", "wasm32-freestanding",
                cpu_flag,
                "-mno-tail-call", "-fPIC", "-O2", "-fwasm-exceptions",
                "-nostdinc", "-fno-stack-protector",
                "-D_LIBUNWIND_IS_BAREMETAL=1", "-D_LIBUNWIND_HAS_NO_THREADS=1",
                "-D_LIBUNWIND_HIDE_SYMBOLS=1",
                "-isystem", inc_dir,
                "-I", os.path.join(libunwind_dir, "include"),
                "-I", os.path.join(libunwind_dir, "src"),
                "-c", uw_src, "-o", uw_obj,
            ]
            abi_jobs.append((uw_src, uw_obj, uw_cmd))
            abi_objs = compile_parallel(abi_jobs, f"[2/4] Compiling LLVM libc++abi.a ({pass_tag})")
            archive(zig_bin, os.path.join(target_lib_dir, "libc++abi.a"), abi_objs)

            # 4. Compile upstream LLVM libc++.a against our musl headers
            cxx_obj_dir = os.path.join(work, f"cxx_obj_{pass_tag}")
            os.makedirs(cxx_obj_dir)
            cxx_srcs = [
                "algorithm.cpp", "any.cpp", "atomic.cpp", "barrier.cpp", "bind.cpp",
                "call_once.cpp", "charconv.cpp", "chrono.cpp",
                "condition_variable.cpp", "condition_variable_destructor.cpp",
                "error_category.cpp", "exception.cpp", "expected.cpp",
                "fstream.cpp", "functional.cpp", "future.cpp", "hash.cpp",
                "ios.cpp", "ios.instantiations.cpp", "iostream.cpp",
                "locale.cpp", "memory.cpp", "memory_resource.cpp",
                "mutex.cpp", "mutex_destructor.cpp",
                "new.cpp", "new_handler.cpp", "new_helpers.cpp",
                "optional.cpp", "ostream.cpp", "print.cpp",
                "random.cpp", "random_shuffle.cpp", "regex.cpp",
                "shared_mutex.cpp", "stdexcept.cpp", "string.cpp", "strstream.cpp",
                "system_error.cpp", "thread.cpp", "typeinfo.cpp",
                "valarray.cpp", "variant.cpp", "vector.cpp", "verbose_abort.cpp",
                "ryu/d2fixed.cpp", "ryu/d2s.cpp", "ryu/f2s.cpp",
                "filesystem/directory_entry.cpp", "filesystem/directory_iterator.cpp",
                "filesystem/filesystem_clock.cpp", "filesystem/filesystem_error.cpp",
                "filesystem/int128_builtins.cpp", "filesystem/operations.cpp",
                "filesystem/path.cpp",
            ]
            cxx_flags = [
                zig_bin, "c++",
                "-target", "wasm32-freestanding",
                cpu_flag,
                "-mno-tail-call", "-fPIC", "-O2", "-std=c++23", "-fwasm-exceptions",
                "-nostdinc", "-nostdinc++", "-fno-stack-protector",
                "-D_LIBCPP_BUILDING_LIBRARY=1",
                "-DLIBCXX_BUILDING_LIBCXXABI=1",
                "-D_GNU_SOURCE=1",
                "-DPATH_MAX=4096",
                "-DLIBC_NAMESPACE=__llvm_libc_common_utils",
            ] + CXX_CONFIG_DEFS + [
                "-I", cxx_inc_dir,
                "-isystem", inc_dir,
                "-I", os.path.join(libcxx_dir, "src"),
                "-I", os.path.join(libcxx_dir, "src", "include"),
                "-I", os.path.join(libcxx_dir, "libc"),
                "-Wno-all", "-Wno-extra",
            ]
            cxx_jobs = []
            for i, rel in enumerate(cxx_srcs):
                src = os.path.join(libcxx_dir, "src", rel)
                if not os.path.exists(src):
                    continue
                obj = os.path.join(cxx_obj_dir, f"cxx_{i:03d}.o")
                cxx_jobs.append((src, obj, cxx_flags + ["-c", src, "-o", obj]))
            cxx_objs = compile_parallel(cxx_jobs, f"[3/4] Compiling LLVM libc++.a ({pass_tag})")
            archive(zig_bin, os.path.join(target_lib_dir, "libc++.a"), cxx_objs)

            # 5. Extract libcompiler_rt.a + build static __cpp_exception tag object
            eh_tag_s = os.path.join(work, f"eh_tags_static_{pass_tag}.S")
            with open(eh_tag_s, "w", encoding="utf-8") as f:
                f.write(
                    ".globl __cpp_exception\n"
                    ".tagtype __cpp_exception i32\n"
                    "__cpp_exception:\n\n"
                    ".globl __c_longjmp\n"
                    ".tagtype __c_longjmp i32\n"
                    "__c_longjmp:\n"
                )
            subprocess.run(
                [zig_bin, "cc", "-target", "wasm32-freestanding", cpu_flag,
                 "-c", eh_tag_s, "-o", os.path.join(target_lib_dir, "eh_tags_static.o")],
                check=True,
            )
            probe_c = os.path.join(work, f"probe_{pass_tag}.c")
            with open(probe_c, "w") as f:
                f.write("int main(void) { return 0; }\n")
            probe_cpu = ["-mcpu=generic+atomics+bulk_memory"] if is_mt_pass else []
            probe = subprocess.run(
                [zig_bin, "cc", "-target", "wasm32-wasi"] + probe_cpu + ["-fPIC", "-mno-tail-call", "-v", probe_c, "-o", os.path.join(work, f"probe_{pass_tag}.wasm")],
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, check=True,
            )
            m = re.search(r'([^\s"]+/libcompiler_rt\.a)', probe.stdout)
            if not m:
                raise RuntimeError("could not locate libcompiler_rt.a")
            shutil.copy2(m.group(1), os.path.join(target_lib_dir, "libcompiler_rt.a"))

        # 6. Install standard toolchain wrappers + CMake/Meson cross files
        print("[4/4] Installing wasm32-vmia-musl toolchain wrappers, CMake & Meson files...")
        cxx_defs_str = " ".join(CXX_CONFIG_DEFS)

        def write_exec(path, content):
            with open(path, "w", encoding="utf-8") as f:
                f.write(content)
            os.chmod(path, 0o755)

        write_exec(os.path.join(bin_dir, "wasm32-vmia-musl-ar"),
                   f'#!/bin/sh\nexec "${{ZIG:-{zig_bin}}}" ar "$@"\n')
        write_exec(os.path.join(bin_dir, "wasm32-vmia-musl-ranlib"),
                   f'#!/bin/sh\nexec "${{ZIG:-{zig_bin}}}" ranlib "$@"\n')
        write_exec(os.path.join(bin_dir, "wasm32-vmia-musl-pkg-config"), f"""#!/bin/sh
export PKG_CONFIG_SYSROOT_DIR="{sysroot}"
export PKG_CONFIG_LIBDIR="{pc_dir}:{sysroot}/usr/share/pkgconfig"
export PKG_CONFIG_PATH=""
exec pkg-config "$@"
""")

        cc_wrapper = f"""#!/usr/bin/env bash
set -e
SDK="{out_dir}"
SYSROOT="$SDK/sysroot"
ZIG="${{ZIG:-{zig_bin}}}"
COMPILE_ONLY=0
IS_SHARED=0
IS_DYNAMIC=0
IS_MT=0
for arg in "$@"; do
    case "$arg" in
        -c|-E|-S|-M|-MM|-fsyntax-only|--version|-v|-dM) COMPILE_ONLY=1 ;;
        -shared) IS_SHARED=1 ;;
        -pthread|-lpthread) IS_MT=1 ;;
        -Wl,-E|-Wl,*,-E|-Wl,*,-E,*|-Wl,*--export-dynamic*) IS_DYNAMIC=1 ;;
        -Wl,*) ;;
        -pie|-rdynamic|*.so|*.so.*) IS_DYNAMIC=1 ;;
    esac
done
if [ "$IS_MT" = 1 ] && [ "$IS_SHARED" = 0 ] && [ "$IS_DYNAMIC" = 0 ]; then
    CPU_FLAG="-mcpu=generic+atomics+bulk_memory+exception_handling"
else
    CPU_FLAG="-mcpu=generic+exception_handling"
fi
COMMON=(-target wasm32-freestanding -fhosted "$CPU_FLAG" -mno-tail-call -fwasm-exceptions -mllvm -wasm-enable-sjlj -D__linux__=1 -D__unix__=1 -nostdinc -isystem "$SYSROOT/usr/include")
if [ "$COMPILE_ONLY" = 1 ]; then
    exec "$ZIG" cc "${{COMMON[@]}}" "$@"
fi

TMPDIR_CC="$(mktemp -d "${{TMPDIR:-/tmp}}/vmia-musl-cc.XXXXXX")"
trap 'rm -rf "$TMPDIR_CC"' EXIT
CFLAGS_LIST=()
if [ "$IS_SHARED" = 1 ] || [ "$IS_DYNAMIC" = 1 ]; then CFLAGS_LIST+=(-fPIC); fi
SRC_LIST=()
OBJ_LIST=()
LD_ARGS=()
LD_SO_ARGS=()
OUT_FILE="a.out"
idx=0
expect=""
wl_skip=0
wl_z=0
for arg in "$@"; do
    if [ "$expect" = "o" ]; then OUT_FILE="$arg"; expect=""; continue
    elif [ "$expect" = "L" ]; then LD_ARGS+=(-L "$arg"); expect=""; continue
    elif [ "$expect" = "cf" ]; then CFLAGS_LIST+=("$arg"); expect=""; continue
    elif [ "$expect" = "l" ]; then
        case "$arg" in dl|m|pthread|rt) ;; *) LD_ARGS+=(-l "$arg") ;; esac
        expect=""; continue
    fi
    case "$arg" in
        -o) expect="o" ;;
        -o*) OUT_FILE="${{arg#-o}}" ;;
        -L) expect="L" ;;
        -l) expect="l" ;;
        -I|-D|-U|-isystem|-idirafter|-iquote|-imacros|-include|-MF|-MT|-MQ|-x|-mllvm|-Xclang) CFLAGS_LIST+=("$arg"); expect="cf" ;;
        -ldl|-lm|-lpthread|-lrt|-pthread|-pipe|-static|--sysroot=*|-shared|-pie|-rdynamic|-fPIC|-fpic|-nostdlib) ;;
        -Wl,*)
            wl="${{arg#-Wl,}}"
            OLD_IFS="$IFS"; IFS=","
            for tok in $wl; do
                if [ "$wl_skip" = 1 ]; then wl_skip=0; continue; fi
                if [ "$wl_z" = 1 ]; then
                    wl_z=0
                    case "$tok" in stack-size=*) LD_ARGS+=(-z "$tok") ;; esac
                    continue
                fi
                case "$tok" in
                    -rpath|--rpath|-rpath-link|--rpath-link|-soname|--soname|-h) wl_skip=1 ;;
                    -z) wl_z=1 ;;
                    -rpath=*|--rpath=*|-rpath-link=*|-soname=*|--soname=*|--as-needed|--no-as-needed|--enable-new-dtags|--disable-new-dtags|--hash-style=*|-O[0-9]|-E|--export-dynamic) ;;
                    *) LD_ARGS+=("$tok") ;;
                esac
            done
            IFS="$OLD_IFS" ;;
        *.so|*.so.*) LD_SO_ARGS+=("$arg") ;;
        -L*|-l*|*.o|*.a) LD_ARGS+=("$arg") ;;
        *.c|*.S|*.s) SRC_LIST+=("$arg") ;;
        *) CFLAGS_LIST+=("$arg") ;;
    esac
done
for src in "${{SRC_LIST[@]}}"; do
    idx=$((idx + 1))
    obj="$TMPDIR_CC/u_${{idx}}.o"
    "$ZIG" cc "${{COMMON[@]}}" "${{CFLAGS_LIST[@]}}" -c "$src" -o "$obj"
    OBJ_LIST+=("$obj")
done
if [ "$IS_SHARED" = 1 ]; then
    "$ZIG" wasm-ld --experimental-pic --shared --export-all --unresolved-symbols=import-dynamic "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" "${{LD_SO_ARGS[@]}}" -o "$OUT_FILE"
    exit $?
fi
if [ "$IS_DYNAMIC" = 1 ]; then
    "$ZIG" wasm-ld --experimental-pic --pie --no-entry --export=_start --export-all \\
        --import-memory --import-table --unresolved-symbols=import-dynamic \\
        "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" --whole-archive "$SYSROOT/usr/lib/libc.a" --no-whole-archive "${{LD_SO_ARGS[@]}}" "$SYSROOT/usr/lib/libcompiler_rt.a" -o "$OUT_FILE"
    exit $?
fi
if [ "$IS_MT" = 1 ]; then
    "$ZIG" wasm-ld --no-entry --export=_start --export-table --growable-table \\
        --shared-memory --import-memory --max-memory=268435456 \\
        --export-if-defined=__wasm_init_tls --export-if-defined=__tls_base --export-if-defined=__tls_size --export-if-defined=__tls_align \\
        --export-if-defined=__vmia_thread_entry --export-if-defined=__stack_pointer \\
        --global-base=65536 {no_stack_first_flag} --table-base=16 -z stack-size=262144 \\
        "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" "${{LD_SO_ARGS[@]}}" "$SYSROOT/usr/lib/mt/eh_tags_static.o" "$SYSROOT/usr/lib/mt/libc.a" "$SYSROOT/usr/lib/mt/libcompiler_rt.a" -o "$OUT_FILE"
    exit $?
fi
"$ZIG" wasm-ld --no-entry --export=_start --export-table --growable-table \\
    --global-base=65536 {no_stack_first_flag} --table-base=16 -z stack-size=262144 \\
    "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" "${{LD_SO_ARGS[@]}}" "$SYSROOT/usr/lib/eh_tags_static.o" "$SYSROOT/usr/lib/libc.a" "$SYSROOT/usr/lib/libcompiler_rt.a" -o "$OUT_FILE"
exit $?
"""
        write_exec(os.path.join(bin_dir, "wasm32-vmia-musl-cc"), cc_wrapper)

        cxx_wrapper = f"""#!/usr/bin/env bash
set -e
SDK="{out_dir}"
SYSROOT="$SDK/sysroot"
ZIG="${{ZIG:-{zig_bin}}}"
COMPILE_ONLY=0
IS_SHARED=0
IS_DYNAMIC=0
IS_MT=0
for arg in "$@"; do
    case "$arg" in
        -c|-E|-S|-M|-MM|-fsyntax-only|--version|-v|-dM) COMPILE_ONLY=1 ;;
        -shared) IS_SHARED=1 ;;
        -pthread|-lpthread) IS_MT=1 ;;
        -Wl,-E|-Wl,*,-E|-Wl,*,-E,*|-Wl,*--export-dynamic*) IS_DYNAMIC=1 ;;
        -Wl,*) ;;
        -pie|-rdynamic|*.so|*.so.*) IS_DYNAMIC=1 ;;
    esac
done
if [ "$IS_MT" = 1 ] && [ "$IS_SHARED" = 0 ] && [ "$IS_DYNAMIC" = 0 ]; then
    CPU_FLAG="-mcpu=generic+atomics+bulk_memory+exception_handling"
else
    CPU_FLAG="-mcpu=generic+exception_handling"
fi
CXX_COMMON=(-target wasm32-freestanding -fhosted "$CPU_FLAG" -mno-tail-call -fwasm-exceptions -mllvm -wasm-enable-sjlj -nostdinc -nostdinc++ {cxx_defs_str} -I "$SYSROOT/usr/include/c++/v1" -isystem "$SYSROOT/usr/include")
C_COMMON=(-target wasm32-freestanding -fhosted "$CPU_FLAG" -mno-tail-call -fwasm-exceptions -mllvm -wasm-enable-sjlj -D__linux__=1 -D__unix__=1 -nostdinc -isystem "$SYSROOT/usr/include")
if [ "$COMPILE_ONLY" = 1 ]; then
    exec "$ZIG" c++ "${{CXX_COMMON[@]}}" "$@"
fi

TMP="$(mktemp -d "${{TMPDIR:-/tmp}}/vmia-musl-cxx.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
OUT_FILE="a.out"
IDX=0
SRC_LIST=()
OBJ_LIST=()
CFLAGS_LIST=()
CCFLAGS_LIST=()
LD_ARGS=()
LD_SO_ARGS=()
if [ "$IS_SHARED" = 1 ] || [ "$IS_DYNAMIC" = 1 ]; then
    CFLAGS_LIST+=(-fPIC)
    CCFLAGS_LIST+=(-fPIC)
fi
expect=""
wl_skip=0
wl_z=0
for arg in "$@"; do
    if [ "$expect" = "o" ]; then OUT_FILE="$arg"; expect=""; continue
    elif [ "$expect" = "L" ]; then LD_ARGS+=(-L "$arg"); expect=""; continue
    elif [ "$expect" = "cf" ]; then CFLAGS_LIST+=("$arg"); CCFLAGS_LIST+=("$arg"); expect=""; continue
    elif [ "$expect" = "l" ]; then
        case "$arg" in dl|m|pthread|rt) ;; *) LD_ARGS+=(-l "$arg") ;; esac
        expect=""; continue
    fi
    case "$arg" in
        -o) expect="o" ;;
        -o*) OUT_FILE="${{arg#-o}}" ;;
        -L) expect="L" ;;
        -l) expect="l" ;;
        -ldl|-lm|-lpthread|-lrt|-pthread|-pipe|-static|--sysroot=*|-shared|-pie|-rdynamic|-fPIC|-fpic|-nostdlib) ;;
        -Wl,*)
            wl="${{arg#-Wl,}}"
            OLD_IFS="$IFS"; IFS=","
            for tok in $wl; do
                if [ "$wl_skip" = 1 ]; then wl_skip=0; continue; fi
                if [ "$wl_z" = 1 ]; then
                    wl_z=0
                    case "$tok" in stack-size=*) LD_ARGS+=(-z "$tok") ;; esac
                    continue
                fi
                case "$tok" in
                    -rpath|--rpath|-rpath-link|--rpath-link|-soname|--soname|-h) wl_skip=1 ;;
                    -z) wl_z=1 ;;
                    -rpath=*|--rpath=*|-rpath-link=*|-soname=*|--soname=*|--as-needed|--no-as-needed|--enable-new-dtags|--disable-new-dtags|--hash-style=*|-O[0-9]|-E|--export-dynamic) ;;
                    *) LD_ARGS+=("$tok") ;;
                esac
            done
            IFS="$OLD_IFS" ;;
        *.so|*.so.*) LD_SO_ARGS+=("$arg") ;;
        -L*|-l*|*.o|*.a) LD_ARGS+=("$arg") ;;
        -I|-D|-U|-isystem|-idirafter|-iquote|-imacros|-include|-MF|-MT|-MQ|-x|-mllvm|-Xclang)
            CFLAGS_LIST+=("$arg")
            CCFLAGS_LIST+=("$arg")
            expect="cf" ;;
        -std=*++*) CFLAGS_LIST+=("$arg") ;;
        -I*|-D*|-U*|-std=*|-O*|-g*|-W*|-f*|-m*|-isystem*|-idirafter*|-iquote*|-MD|-MMD|-MP|-MF*|-MT*|-MQ*|-pedantic*|-ansi|-undef|-nostdinc*)
            CFLAGS_LIST+=("$arg")
            CCFLAGS_LIST+=("$arg") ;;
        *.cpp|*.cc|*.cxx|*.C|*.c|*.S|*.s) SRC_LIST+=("$arg") ;;
        *) LD_ARGS+=("$arg") ;;
    esac
done
for src in "${{SRC_LIST[@]}}"; do
    case "$src" in
        *.cpp|*.cc|*.cxx|*.C)
            IDX=$((IDX + 1))
            obj="$TMP/obj_$IDX.o"
            "$ZIG" c++ "${{CXX_COMMON[@]}}" "${{CFLAGS_LIST[@]}}" -c "$src" -o "$obj"
            OBJ_LIST+=("$obj") ;;
        *.c|*.S|*.s)
            IDX=$((IDX + 1))
            obj="$TMP/obj_$IDX.o"
            "$ZIG" cc "${{C_COMMON[@]}}" "${{CCFLAGS_LIST[@]}}" -c "$src" -o "$obj"
            OBJ_LIST+=("$obj") ;;
    esac
done
if [ "$IS_SHARED" = 1 ]; then
    "$ZIG" wasm-ld --experimental-pic --shared --export-all --unresolved-symbols=import-dynamic \\
        "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" "${{LD_SO_ARGS[@]}}" -o "$OUT_FILE"
    exit $?
fi
if [ "$IS_DYNAMIC" = 1 ]; then
    "$ZIG" wasm-ld --experimental-pic --pie --no-entry --export=_start --export-all \\
        --import-memory --import-table --unresolved-symbols=import-dynamic \\
        "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" \\
        --whole-archive "$SYSROOT/usr/lib/libc++.a" "$SYSROOT/usr/lib/libc++abi.a" "$SYSROOT/usr/lib/libc.a" --no-whole-archive \\
        "${{LD_SO_ARGS[@]}}" "$SYSROOT/usr/lib/libcompiler_rt.a" -o "$OUT_FILE"
    exit $?
fi
if [ "$IS_MT" = 1 ]; then
    "$ZIG" wasm-ld --no-entry --export=_start --export-table --growable-table \\
        --shared-memory --import-memory --max-memory=268435456 \\
        --export-if-defined=__wasm_init_tls --export-if-defined=__tls_base --export-if-defined=__tls_size --export-if-defined=__tls_align \\
        --export-if-defined=__vmia_thread_entry --export-if-defined=__stack_pointer \\
        --global-base=65536 {no_stack_first_flag} --table-base=16 -z stack-size=262144 \\
        "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" "${{LD_SO_ARGS[@]}}" "$SYSROOT/usr/lib/mt/libc++.a" "$SYSROOT/usr/lib/mt/libc++abi.a" \\
        "$SYSROOT/usr/lib/mt/eh_tags_static.o" "$SYSROOT/usr/lib/mt/libc.a" "$SYSROOT/usr/lib/mt/libcompiler_rt.a" -o "$OUT_FILE"
    exit $?
fi
"$ZIG" wasm-ld --no-entry --export=_start --export-table --growable-table \\
    --global-base=65536 {no_stack_first_flag} --table-base=16 -z stack-size=262144 \\
    "${{OBJ_LIST[@]}}" "${{LD_ARGS[@]}}" "${{LD_SO_ARGS[@]}}" "$SYSROOT/usr/lib/libc++.a" "$SYSROOT/usr/lib/libc++abi.a" \\
    "$SYSROOT/usr/lib/eh_tags_static.o" "$SYSROOT/usr/lib/libc.a" "$SYSROOT/usr/lib/libcompiler_rt.a" -o "$OUT_FILE"
exit $?
"""
        write_exec(os.path.join(bin_dir, "wasm32-vmia-musl-c++"), cxx_wrapper)

        for short, full in (
            ("vmia-cc", "wasm32-vmia-musl-cc"),
            ("vmia-c++", "wasm32-vmia-musl-c++"),
            ("vmia-ar", "wasm32-vmia-musl-ar"),
            ("vmia-ranlib", "wasm32-vmia-musl-ranlib"),
            ("vmia-pkg-config", "wasm32-vmia-musl-pkg-config"),
        ):
            symlink_force(full, os.path.join(bin_dir, short))

        with open(os.path.join(cmake_dir, "vmia-wasm32.cmake"), "w", encoding="utf-8") as f:
            f.write(f"""set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR wasm32)
set(CMAKE_SYSROOT "{sysroot}")
set(CMAKE_C_COMPILER "{bin_dir}/wasm32-vmia-musl-cc")
set(CMAKE_CXX_COMPILER "{bin_dir}/wasm32-vmia-musl-c++")
set(CMAKE_AR "{bin_dir}/wasm32-vmia-musl-ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "{bin_dir}/wasm32-vmia-musl-ranlib" CACHE FILEPATH "" FORCE)
set(PKG_CONFIG_EXECUTABLE "{bin_dir}/wasm32-vmia-musl-pkg-config" CACHE FILEPATH "" FORCE)
set(CMAKE_EXECUTABLE_SUFFIX "")
set(CMAKE_FIND_ROOT_PATH "{sysroot}/usr")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
""")

        with open(os.path.join(meson_dir, "vmia-wasm32.ini"), "w", encoding="utf-8") as f:
            f.write(f"""[binaries]
c = '{bin_dir}/wasm32-vmia-musl-cc'
cpp = '{bin_dir}/wasm32-vmia-musl-c++'
ar = '{bin_dir}/wasm32-vmia-musl-ar'
pkgconfig = '{bin_dir}/wasm32-vmia-musl-pkg-config'

[properties]
sys_root = '{sysroot}'
pkg_config_libdir = '{pc_dir}:{sysroot}/usr/share/pkgconfig'

[host_machine]
system = 'linux'
cpu_family = 'wasm32'
cpu = 'wasm32'
endian = 'little'
""")

        print(f"wasm32-vmia-musl SDK ready at {out_dir} in {time.monotonic() - t0:.1f}s")
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
