#!/bin/sh
# Build the zero-WASI VMIA native wasm32 C/C++17+EH Guest SDK.
#
# Usage:
#   sh runtime/tools/build_guest_wasm_sdk.sh [OUT_DIR]
#
# Produces in OUT_DIR:
#   bin/vmia-cc              C compiler/linker wrapper (wasm32 -> vmia.syscall)
#   bin/vmia-c++             C++17+WasmEH compiler/linker wrapper (zero WASI imports)
#   lib/libvmia_libc.a       VMIA POSIX/stdio/malloc layer over vmia.syscall
#   lib/libvmia_musl_pure.a  Pure-C upstream musl objects (WASI-free, deduplicated)
#   lib/libc++.a             LLVM libc++ from Zig 0.15.2
#   lib/libc++abi_eh.a       LLVM libc++abi + libunwind with native Wasm EH enabled
#   lib/libcompiler_rt.a     LLVM compiler-rt builtins
#   include/                 VMIA POSIX/C headers
#   vmia-wasm32.cmake        CMake toolchain file
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO_ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
GUEST_DIR="$REPO_ROOT/runtime/guest/wasm32"
OUT_DIR=${1:-/tmp/vmia-wasm32-sdk}
ZIG=${ZIG:-zig}

if ! command -v "$ZIG" >/dev/null 2>&1; then
    echo "error: zig not found (set ZIG=/path/to/zig or install zig 0.15.2)" >&2
    exit 1
fi

ZIG_BIN=$(command -v "$ZIG")
ZIG_LIB=$("$ZIG_BIN" env | sed -n 's/.*\.lib_dir = "\([^"]*\)".*/\1/p')
if [ -z "$ZIG_LIB" ] || [ ! -d "$ZIG_LIB/libcxx" ]; then
    echo "error: could not locate Zig lib_dir (got '$ZIG_LIB')" >&2
    exit 1
fi

mkdir -p "$OUT_DIR/bin" "$OUT_DIR/lib" "$OUT_DIR/include"
OUT_DIR=$(CDPATH= cd -- "$OUT_DIR" && pwd)

WORK=$(mktemp -d "${TMPDIR:-/tmp}/vmia-sdk-build.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

echo "[1/5] Compiling libvmia_libc.a..."
"$ZIG_BIN" cc -target wasm32-freestanding -mcpu=generic+exception_handling -O2 \
    -Wall -Wextra -Werror \
    -I "$GUEST_DIR/include" \
    -c "$GUEST_DIR/libc.c" -o "$WORK/vmia_libc.o"
"$ZIG_BIN" ar rcs "$OUT_DIR/lib/libvmia_libc.a" "$WORK/vmia_libc.o"

echo "[2/5] Extracting Zig wasm32-wasi LLVM libc++ / libc++abi / compiler_rt / musl..."
cat > "$WORK/probe.cpp" << 'EOF'
#include <iostream>
#include <vector>
#include <string>
int main() { std::vector<std::string> v = {"ok"}; std::cout << v[0] << "\n"; return 0; }
EOF

"$ZIG_BIN" c++ -target wasm32-wasi -mcpu=generic+exception_handling -std=c++17 -O2 -fno-exceptions \
    -v "$WORK/probe.cpp" -o "$WORK/probe.wasm" > "$WORK/probe.log" 2>&1

find_archive() {
    pat=$1
    tr ' \t' '\n\n' < "$WORK/probe.log" | tr -d '"' | grep -E "/${pat}\$" | head -n 1
}

LIBCXX=$(find_archive 'libc\+\+\.a')
LIBCXXABI=$(find_archive 'libc\+\+abi\.a')
LIBCRT=$(find_archive 'libcompiler_rt\.a')
LIBC_WASI=$(find_archive 'libc\.a')

for pair in "libc++.a:$LIBCXX" "libc++abi.a:$LIBCXXABI" "libcompiler_rt.a:$LIBCRT" "libc.a:$LIBC_WASI"; do
    name=${pair%%:*}
    path=${pair#*:}
    if [ -z "$path" ] || [ ! -f "$path" ]; then
        echo "error: failed to locate $name from zig c++ -v output" >&2
        cat "$WORK/probe.log" >&2
        exit 1
    fi
done

cp "$LIBCXX" "$OUT_DIR/lib/libc++.a"
cp "$LIBCRT" "$OUT_DIR/lib/libcompiler_rt.a"

echo "[3/5] Building Wasm-EH libc++abi_eh.a (cxa_exception + cxa_personality + Unwind-wasm)..."
CXXABI_FLAGS="-target wasm32-wasi -mcpu=generic+exception_handling -std=c++20 -O2 -fwasm-exceptions"
CXXABI_DEFS="-D_LIBCXXABI_BUILDING_LIBRARY -D_LIBCPP_HAS_NO_THREADS -D__USING_WASM_EXCEPTIONS__"
CXXABI_INCS="-I $ZIG_LIB/libcxxabi/include -I $ZIG_LIB/libcxxabi/src -I $ZIG_LIB/libcxx/src"

# shellcheck disable=SC2086
"$ZIG_BIN" c++ $CXXABI_FLAGS $CXXABI_DEFS $CXXABI_INCS \
    -c "$ZIG_LIB/libcxxabi/src/cxa_exception.cpp" -o "$WORK/cxa_exception.o"
# shellcheck disable=SC2086
"$ZIG_BIN" c++ $CXXABI_FLAGS $CXXABI_DEFS $CXXABI_INCS \
    -c "$ZIG_LIB/libcxxabi/src/cxa_personality.cpp" -o "$WORK/cxa_personality.o"
"$ZIG_BIN" cc -target wasm32-wasi -mcpu=generic+exception_handling -O2 -fwasm-exceptions \
    -D_LIBUNWIND_IS_BAREMETAL -D_LIBUNWIND_HAS_NO_THREADS -D_LIBUNWIND_HIDE_SYMBOLS \
    -I "$ZIG_LIB/libunwind/include" -I "$ZIG_LIB/libunwind/src" \
    -c "$ZIG_LIB/libunwind/src/Unwind-wasm.c" -o "$WORK/Unwind-wasm.o"

cp "$LIBCXXABI" "$OUT_DIR/lib/libc++abi_eh.a"
for bad in $("$ZIG_BIN" ar t "$OUT_DIR/lib/libc++abi_eh.a" | grep -E '(cxa_exception|cxa_noexception|cxa_personality)\.o$' || true); do
    "$ZIG_BIN" ar d "$OUT_DIR/lib/libc++abi_eh.a" "$bad" 2>/dev/null || true
done
"$ZIG_BIN" ar rcs "$OUT_DIR/lib/libc++abi_eh.a" \
    "$WORK/cxa_exception.o" "$WORK/cxa_personality.o" "$WORK/Unwind-wasm.o"

# Explicitly instantiate std::basic_filebuf / ifstream / ofstream / fstream (disabled in Zig's default wasm32-wasi libc++).
cat > "$WORK/fstream_inst.cpp" << 'FEOF'
#define _LIBCPP_BUILDING_LIBRARY
#include <fstream>
namespace std {
inline namespace __1 {
template class basic_filebuf<char>;
template class basic_ifstream<char>;
template class basic_ofstream<char>;
template class basic_fstream<char>;
}
}
FEOF
"$ZIG_BIN" c++ -target wasm32-wasi -mcpu=generic+exception_handling -std=c++20 -O2 -fwasm-exceptions \
    -U_LIBCPP_HAS_THREADS -D_LIBCPP_HAS_THREADS=1 -D_LIBCPP_HAS_THREAD_API_PTHREAD=1 \
    -U_LIBCPP_HAS_FILESYSTEM -D_LIBCPP_HAS_FILESYSTEM=1 \
    -c "$WORK/fstream_inst.cpp" -o "$WORK/fstream_inst.o"
"$ZIG_BIN" ar rcs "$OUT_DIR/lib/libc++.a" "$WORK/fstream_inst.o"

# Build real upstream LLVM libc++ threading units (_LIBCPP_HAS_THREADS=1 over POSIX pthread).
for tsrc in mutex.cpp mutex_destructor.cpp condition_variable.cpp condition_variable_destructor.cpp shared_mutex.cpp thread.cpp future.cpp; do
    tobj="$WORK/libcxx_${tsrc%.cpp}.o"
    "$ZIG_BIN" c++ -target wasm32-wasi -mcpu=generic+exception_handling -std=c++20 -O2 -fwasm-exceptions \
        -D_LIBCPP_BUILDING_LIBRARY \
        -U_LIBCPP_HAS_THREADS -D_LIBCPP_HAS_THREADS=1 -D_LIBCPP_HAS_THREAD_API_PTHREAD=1 \
        -U_LIBCPP_HAS_FILESYSTEM -D_LIBCPP_HAS_FILESYSTEM=1 \
        -I "$ZIG_LIB/libcxx/src" \
        -c "$ZIG_LIB/libcxx/src/$tsrc" -o "$tobj"
    "$ZIG_BIN" ar rcs "$OUT_DIR/lib/libc++.a" "$tobj"
done

echo "[4/5] Filtering pure-C upstream musl objects into libvmia_musl_pure.a..."
mkdir -p "$WORK/musl_objs"
(cd "$WORK/musl_objs" && "$ZIG_BIN" ar x "$LIBC_WASI")

# Use llvm-nm via zig? Zig doesn't expose llvm-nm directly, so prefer host nm / llvm-nm.
NM_BIN=""
for cand in nm llvm-nm; do
    if command -v "$cand" >/dev/null 2>&1; then
        NM_BIN=$(command -v "$cand")
        break
    fi
done
if [ -z "$NM_BIN" ]; then
    echo "error: nm or llvm-nm is required to filter musl objects" >&2
    exit 1
fi

"$NM_BIN" -g --defined-only "$WORK/vmia_libc.o" 2>/dev/null \
    | awk '{print $NF}' | sort -u > "$WORK/vmia_syms.txt"

KEPT=0
SKIPPED=0
rm -f "$OUT_DIR/lib/libvmia_musl_pure.a"
PURE_LIST="$WORK/pure_objs.txt"
: > "$PURE_LIST"

for obj in "$WORK/musl_objs"/*.o; do
    [ -f "$obj" ] || continue
    # Skip any object that references WASI imports or WASI-specific crt/environ hooks.
    if "$NM_BIN" "$obj" 2>/dev/null | grep -qE '__imported_wasi_|__wasi_'; then
        SKIPPED=$((SKIPPED + 1))
        continue
    fi
    # Skip any object whose defined global symbols overlap with libvmia_libc.a.
    "$NM_BIN" -g --defined-only "$obj" 2>/dev/null \
        | awk '{print $NF}' | sort -u > "$WORK/obj_syms.txt"
    if [ -s "$WORK/obj_syms.txt" ] && comm -12 "$WORK/vmia_syms.txt" "$WORK/obj_syms.txt" | grep -q .; then
        SKIPPED=$((SKIPPED + 1))
        continue
    fi
    printf '%s\n' "$obj" >> "$PURE_LIST"
    KEPT=$((KEPT + 1))
done

xargs "$ZIG_BIN" ar rcs "$OUT_DIR/lib/libvmia_musl_pure.a" < "$PURE_LIST"
echo "    kept $KEPT pure-C musl objects (filtered $SKIPPED WASI/overlapping objects)"

echo "[5/5] Installing headers, compiler wrappers, and CMake toolchain..."
cp -R "$GUEST_DIR/include/." "$OUT_DIR/include/"
mkdir -p "$OUT_DIR/include_cxx_override/sys" "$OUT_DIR/include_cxx_override/netinet" "$OUT_DIR/include_cxx_override/arpa"
cp "$GUEST_DIR/include/sys/wait.h" "$OUT_DIR/include_cxx_override/sys/wait.h"
cp "$GUEST_DIR/include/sys/utsname.h" "$OUT_DIR/include_cxx_override/sys/utsname.h"
cp "$GUEST_DIR/include/sys/resource.h" "$OUT_DIR/include_cxx_override/sys/resource.h"
cp "$GUEST_DIR/include/sys/times.h" "$OUT_DIR/include_cxx_override/sys/times.h"
cp "$GUEST_DIR/include/sys/mman.h" "$OUT_DIR/include_cxx_override/sys/mman.h"
cp "$GUEST_DIR/include/sys/socket.h" "$OUT_DIR/include_cxx_override/sys/socket.h"
cp "$GUEST_DIR/include/sys/random.h" "$OUT_DIR/include_cxx_override/sys/random.h"
cp "$GUEST_DIR/include/sys/syscall.h" "$OUT_DIR/include_cxx_override/sys/syscall.h"
cp "$GUEST_DIR/include/sys/un.h" "$OUT_DIR/include_cxx_override/sys/un.h"
cp "$GUEST_DIR/include/netinet/in.h" "$OUT_DIR/include_cxx_override/netinet/in.h"
cp "$GUEST_DIR/include/arpa/inet.h" "$OUT_DIR/include_cxx_override/arpa/inet.h"
cp "$GUEST_DIR/include/netdb.h" "$OUT_DIR/include_cxx_override/netdb.h"
cp "$GUEST_DIR/include/dlfcn.h" "$OUT_DIR/include_cxx_override/dlfcn.h"
cp "$GUEST_DIR/include/signal.h" "$OUT_DIR/include_cxx_override/signal.h"
cat > "$OUT_DIR/include_cxx_override/__typedef_sigset_t.h" << 'EOF'
#ifndef __wasilibc___typedef_sigset_t_h
#define __wasilibc___typedef_sigset_t_h
#ifndef __DEFINED_sigset_t
#define __DEFINED_sigset_t
typedef unsigned long long sigset_t;
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/sys/stat.h" << 'EOF'
#ifndef _VMIA_CXX_SYS_STAT_H
#define _VMIA_CXX_SYS_STAT_H
#include_next <sys/stat.h>
#ifdef __cplusplus
extern "C" {
#endif
mode_t umask(mode_t mask);
int chmod(const char *path, mode_t mode);
int fchmod(int fd, mode_t mode);
#ifdef __cplusplus
}
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/unistd.h" << 'EOF'
#pragma clang system_header
#ifndef _VMIA_CXX_UNISTD_H
#define _VMIA_CXX_UNISTD_H
#include_next <unistd.h>
#ifdef __cplusplus
extern "C" {
#endif
int pipe(int pipefd[2]);
int pipe2(int pipefd[2], int flags);
int dup(int oldfd);
int dup2(int oldfd, int newfd);
pid_t fork(void);
pid_t getpid(void);
pid_t getppid(void);
pid_t getpgrp(void);
pid_t getsid(pid_t pid);
pid_t setsid(void);
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
int setuid(uid_t uid);
int setgid(gid_t gid);
int chown(const char *path, uid_t owner, gid_t group);
int fchown(int fd, uid_t owner, gid_t group);
int execv(const char *path, char *const argv[]);
int execve(const char *path, char *const argv[], char *const envp[]);
int execvp(const char *file, char *const argv[]);
int gethostname(char *name, size_t len);
int pause(void);
#ifdef __cplusplus
}
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/stdlib.h" << 'EOF'
#ifndef _VMIA_CXX_STDLIB_H
#define _VMIA_CXX_STDLIB_H
#include_next <stdlib.h>
#include <locale.h>
#ifdef __cplusplus
extern "C" {
#endif
int mkstemp(char *tmpl);
int mkostemp(char *tmpl, int flags);
char *mkdtemp(char *tmpl);
long strtol_l(const char *nptr, char **endptr, int base, locale_t loc);
unsigned long strtoul_l(const char *nptr, char **endptr, int base, locale_t loc);
#ifdef __cplusplus
}
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/time.h" << 'EOF'
#pragma clang system_header
#ifndef _VMIA_CXX_TIME_H
#define _VMIA_CXX_TIME_H
#include_next <time.h>
#ifndef CLOCK_PROCESS_CPUTIME_ID
#define CLOCK_PROCESS_CPUTIME_ID CLOCK_MONOTONIC
#endif
#ifndef CLOCK_THREAD_CPUTIME_ID
#define CLOCK_THREAD_CPUTIME_ID CLOCK_MONOTONIC
#endif
#ifdef __cplusplus
extern "C" {
#endif
extern long timezone;
extern int daylight;
extern char *tzname[2];
void tzset(void);
#ifdef __cplusplus
}
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/stdio.h" << 'EOF'
#ifndef _VMIA_CXX_STDIO_H
#define _VMIA_CXX_STDIO_H
#include_next <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif
FILE *popen(const char *command, const char *type);
int pclose(FILE *stream);
#ifdef __cplusplus
}
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/poll.h" << 'EOF'
#ifndef _VMIA_CXX_POLL_H
#define _VMIA_CXX_POLL_H
#include_next <poll.h>
#ifndef POLLPRI
#define POLLPRI 0x0002
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/errno.h" << 'EOF'
#ifndef _VMIA_CXX_ERRNO_H
#define _VMIA_CXX_ERRNO_H
#include_next <errno.h>
#ifndef ESHUTDOWN
#define ESHUTDOWN 108
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/fcntl.h" << 'EOF'
#ifndef _VMIA_CXX_FCNTL_H
#define _VMIA_CXX_FCNTL_H
#include_next <fcntl.h>
#ifndef F_GETLK
#define F_GETLK  5
#define F_SETLK  6
#define F_SETLKW 7
#define F_RDLCK  0
#define F_WRLCK  1
#define F_UNLCK  2
#endif
#endif
EOF
cat > "$OUT_DIR/include_cxx_override/wchar.h" << 'EOF'
#ifndef _VMIA_CXX_WCHAR_H
#define _VMIA_CXX_WCHAR_H
#include_next <wchar.h>
#include <locale.h>
#ifdef __cplusplus
extern "C" {
#endif
long wcstol_l(const wchar_t *nptr, wchar_t **endptr, int base, locale_t loc);
unsigned long wcstoul_l(const wchar_t *nptr, wchar_t **endptr, int base, locale_t loc);
double wcstod_l(const wchar_t *nptr, wchar_t **endptr, locale_t loc);
#ifdef __cplusplus
}
#endif
#endif
EOF
sed "s|@SDK_DIR@|$OUT_DIR|g" "$GUEST_DIR/vmia-wasm32.cmake.in" > "$OUT_DIR/vmia-wasm32.cmake"

cat > "$OUT_DIR/bin/vmia-ar" << EOF
#!/bin/sh
exec "\${ZIG:-$ZIG_BIN}" ar "\$@"
EOF
chmod +x "$OUT_DIR/bin/vmia-ar"

cat > "$OUT_DIR/bin/vmia-ranlib" << EOF
#!/bin/sh
exec "\${ZIG:-$ZIG_BIN}" ranlib "\$@"
EOF
chmod +x "$OUT_DIR/bin/vmia-ranlib"

cat > "$OUT_DIR/bin/vmia-cc" << EOF
#!/bin/sh
set -eu
SDK="$OUT_DIR"
ZIG="\${ZIG:-$ZIG_BIN}"

COMPILE_ONLY=0
HAS_C_SRC=0
for arg in "\$@"; do
    case "\$arg" in
        -c|-E|-S|-M|-MM|-fsyntax-only|--version|-v|-dM) COMPILE_ONLY=1 ;;
        *.c|*.S|*.s) HAS_C_SRC=1 ;;
    esac
done

COMMON="-target wasm32-freestanding -mcpu=generic+exception_handling -I \$SDK/include"
if [ "\$COMPILE_ONLY" = 1 ]; then
    # shellcheck disable=SC2086
    exec "\$ZIG" cc \$COMMON "\$@"
fi

if [ "\$HAS_C_SRC" = 1 ]; then
    # Zig 0.15.2 can SIGABRT when compiling .c and linking .a in a single wasm32 invocation.
    TMPDIR_CC="\$(mktemp -d "\${TMPDIR:-/tmp}/vmia-cc.XXXXXX")"
    trap 'rm -rf "\$TMPDIR_CC"' EXIT
    CFLAGS_LIST=""
    idx=0
    skip_next=0
    for arg in "\$@"; do
        if [ "\$skip_next" = 1 ]; then
            skip_next=0
            continue
        fi
        case "\$arg" in
            -o|-L|-l|-Wl,*|*.o|*.a|*.wasm)
                if [ "\$arg" = "-o" ] || [ "\$arg" = "-L" ] || [ "\$arg" = "-l" ]; then
                    skip_next=1
                fi
                ;;
            *.c|*.S|*.s) ;;
            *)
                CFLAGS_LIST="\$CFLAGS_LIST \$arg"
                ;;
        esac
    done
    NEW_ARGS=""
    for arg in "\$@"; do
        case "\$arg" in
            *.c|*.S|*.s)
                idx=\$((idx + 1))
                obj="\$TMPDIR_CC/u_\${idx}.o"
                # shellcheck disable=SC2086
                "\$ZIG" cc \$COMMON \$CFLAGS_LIST -c "\$arg" -o "\$obj"
                NEW_ARGS="\$NEW_ARGS \$obj"
                ;;
            *)
                NEW_ARGS="\$NEW_ARGS \$arg"
                ;;
        esac
    done
    # shellcheck disable=SC2086
    "\$ZIG" cc \$COMMON -nostdlib \\
        -Wl,--no-entry,--export=_start,--export=__stack_pointer,--export=__vmia_thread_entry,--global-base=65536,-z,stack-size=1048576 \\
        \$NEW_ARGS \\
        "\$SDK/lib/libvmia_libc.a" \\
        "\$SDK/lib/libvmia_musl_pure.a" \\
        "\$SDK/lib/libcompiler_rt.a"
    exit \$?
fi

# shellcheck disable=SC2086
exec "\$ZIG" cc \$COMMON -nostdlib \\
    -Wl,--no-entry,--export=_start,--export=__stack_pointer,--export=__vmia_thread_entry,--global-base=65536,-z,stack-size=1048576 \\
    "\$@" \\
    "\$SDK/lib/libvmia_libc.a" \\
    "\$SDK/lib/libvmia_musl_pure.a" \\
    "\$SDK/lib/libcompiler_rt.a"
EOF
chmod +x "$OUT_DIR/bin/vmia-cc"

cat > "$OUT_DIR/bin/vmia-c++" << EOF
#!/bin/sh
set -eu
SDK="$OUT_DIR"
ZIG="\${ZIG:-$ZIG_BIN}"

COMPILE_ONLY=0
HAS_SRCS=0
for arg in "\$@"; do
    case "\$arg" in
        -c|-E|-S|-M|-MM|-fsyntax-only|--version|-v|-dM) COMPILE_ONLY=1 ;;
        *.cpp|*.cc|*.cxx|*.C|*.c) HAS_SRCS=1 ;;
    esac
done

CXX_COMMON="-target wasm32-wasi -mcpu=generic+exception_handling -fwasm-exceptions -D__linux__=1 -D__unix__=1 -U_LIBCPP_HAS_THREADS -D_LIBCPP_HAS_THREADS=1 -D_LIBCPP_HAS_THREAD_API_PTHREAD=1 -U_LIBCPP_HAS_FILESYSTEM -D_LIBCPP_HAS_FILESYSTEM=1 -I \$SDK/include_cxx_override -idirafter \$SDK/include"
if [ "\$COMPILE_ONLY" = 1 ]; then
    # shellcheck disable=SC2086
    exec "\$ZIG" c++ \$CXX_COMMON "\$@"
fi

if [ "\$HAS_SRCS" = 0 ]; then
    # Link-only invocation (e.g. CMake): link objects against zero-WASI C++17+EH archives.
    exec "\$ZIG" cc -target wasm32-freestanding -mcpu=generic+exception_handling -nostdlib \\
        -Wl,--no-entry,--export=_start,--export=__stack_pointer,--export=__vmia_thread_entry,--global-base=65536,-z,stack-size=1048576 \\
        "\$@" \\
        "\$SDK/lib/libc++.a" \\
        "\$SDK/lib/libc++abi_eh.a" \\
        "\$SDK/lib/libvmia_libc.a" \\
        "\$SDK/lib/libvmia_musl_pure.a" \\
        "\$SDK/lib/libcompiler_rt.a"
fi

# Mixed compile+link invocation: compile each source to a temp .o, then link zero-WASI.
TMP=\$(mktemp -d "\${TMPDIR:-/tmp}/vmia-cxx.XXXXXX")
trap 'rm -rf "\$TMP"' EXIT

# Collect compile flags vs link args.
OUT_FILE="a.out"
SKIP_NEXT=0
IDX=0
OBJ_LIST=""
CFLAGS_LIST=""
CCFLAGS_LIST=""
LFLAGS_LIST=""

# Parse arguments cleanly using positional shifting.
N=\$#
I=1
while [ "\$I" -le "\$N" ]; do
    eval "arg=\\\${\$I}"
    if [ "\$SKIP_NEXT" = 1 ]; then
        OUT_FILE="\$arg"
        SKIP_NEXT=0
        I=\$((I + 1))
        continue
    fi
    case "\$arg" in
        -o)
            SKIP_NEXT=1
            ;;
        -I|-D|-U|-isystem|-idirafter|-include)
            I=\$((I + 1))
            eval "next=\\\${\$I}"
            CFLAGS_LIST="\$CFLAGS_LIST \$arg \$next"
            CCFLAGS_LIST="\$CCFLAGS_LIST \$arg \$next"
            ;;
        -std=*++*)
            CFLAGS_LIST="\$CFLAGS_LIST \$arg"
            ;;
        -I*|-D*|-U*|-std=*|-O*|-g*|-W*|-f*|-m*|-isystem*|-idirafter*)
            CFLAGS_LIST="\$CFLAGS_LIST \$arg"
            CCFLAGS_LIST="\$CCFLAGS_LIST \$arg"
            ;;
        *.cpp|*.cc|*.cxx|*.C)
            IDX=\$((IDX + 1))
            obj="\$TMP/obj_\$IDX.o"
            # shellcheck disable=SC2086
            "\$ZIG" c++ \$CXX_COMMON \$CFLAGS_LIST -c "\$arg" -o "\$obj"
            OBJ_LIST="\$OBJ_LIST \$obj"
            ;;
        *.c)
            IDX=\$((IDX + 1))
            obj="\$TMP/obj_\$IDX.o"
            # shellcheck disable=SC2086
            "\$ZIG" cc -target wasm32-freestanding -mcpu=generic+exception_handling -I "\$SDK/include" \$CCFLAGS_LIST -c "\$arg" -o "\$obj"
            OBJ_LIST="\$OBJ_LIST \$obj"
            ;;
        *)
            LFLAGS_LIST="\$LFLAGS_LIST \$arg"
            ;;
    esac
    I=\$((I + 1))
done

# shellcheck disable=SC2086
exec "\$ZIG" cc -target wasm32-freestanding -mcpu=generic+exception_handling -nostdlib \\
    -Wl,--no-entry,--export=_start,--export=__stack_pointer,--export=__vmia_thread_entry,--global-base=65536,-z,stack-size=1048576 \\
    \$OBJ_LIST \$LFLAGS_LIST -o "\$OUT_FILE" \\
    "\$SDK/lib/libc++.a" \\
    "\$SDK/lib/libc++abi_eh.a" \\
    "\$SDK/lib/libvmia_libc.a" \\
    "\$SDK/lib/libvmia_musl_pure.a" \\
    "\$SDK/lib/libcompiler_rt.a"
EOF
chmod +x "$OUT_DIR/bin/vmia-c++"

echo "VMIA wasm32 Guest SDK ready at: $OUT_DIR"
echo "  C compiler:      $OUT_DIR/bin/vmia-cc"
echo "  C++17+EH:        $OUT_DIR/bin/vmia-c++"
echo "  CMake toolchain: $OUT_DIR/vmia-wasm32.cmake"
