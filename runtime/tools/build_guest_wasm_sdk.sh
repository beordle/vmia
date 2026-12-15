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
"$ZIG_BIN" cc -target wasm32-freestanding -mcpu=generic+exception_handling -mno-tail-call -fPIC -O2 \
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

"$ZIG_BIN" c++ -target wasm32-wasi -mcpu=generic+exception_handling -mno-tail-call -fPIC -std=c++17 -O2 -fno-exceptions \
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
CXXABI_FLAGS="-target wasm32-wasi -mcpu=generic+exception_handling -mno-tail-call -fPIC -std=c++20 -O2 -fwasm-exceptions"
CXXABI_DEFS="-D_LIBCXXABI_BUILDING_LIBRARY -D_LIBCPP_HAS_NO_THREADS -D__USING_WASM_EXCEPTIONS__"
CXXABI_INCS="-I $ZIG_LIB/libcxxabi/include -I $ZIG_LIB/libcxxabi/src -I $ZIG_LIB/libcxx/src"

# shellcheck disable=SC2086
"$ZIG_BIN" c++ $CXXABI_FLAGS $CXXABI_DEFS $CXXABI_INCS \
    -c "$ZIG_LIB/libcxxabi/src/cxa_exception.cpp" -o "$WORK/cxa_exception.o"
# shellcheck disable=SC2086
"$ZIG_BIN" c++ $CXXABI_FLAGS $CXXABI_DEFS $CXXABI_INCS \
    -c "$ZIG_LIB/libcxxabi/src/cxa_personality.cpp" -o "$WORK/cxa_personality.o"
"$ZIG_BIN" cc -target wasm32-wasi -mcpu=generic+exception_handling -mno-tail-call -fPIC -O2 -fwasm-exceptions \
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
"$ZIG_BIN" c++ -target wasm32-wasi -mcpu=generic+exception_handling -mno-tail-call -fPIC -std=c++20 -O2 -fwasm-exceptions \
    -U_LIBCPP_HAS_THREADS -D_LIBCPP_HAS_THREADS=1 -D_LIBCPP_HAS_THREAD_API_PTHREAD=1 \
    -U_LIBCPP_HAS_FILESYSTEM -D_LIBCPP_HAS_FILESYSTEM=1 \
    -c "$WORK/fstream_inst.cpp" -o "$WORK/fstream_inst.o"
"$ZIG_BIN" ar rcs "$OUT_DIR/lib/libc++.a" "$WORK/fstream_inst.o"

# Build real upstream LLVM libc++ threading units (_LIBCPP_HAS_THREADS=1 over POSIX pthread).
for tsrc in mutex.cpp mutex_destructor.cpp condition_variable.cpp condition_variable_destructor.cpp shared_mutex.cpp thread.cpp future.cpp; do
    tobj="$WORK/libcxx_${tsrc%.cpp}.o"
    "$ZIG_BIN" c++ -target wasm32-wasi -mcpu=generic+exception_handling -mno-tail-call -fPIC -std=c++20 -O2 -fwasm-exceptions \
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

PURE_LIST="$WORK/pure_objs.txt"
python3 - "$WORK/vmia_libc.o" "$WORK/musl_objs" "$PURE_LIST" << 'PYEOF'
import glob, os, sys

def read_uleb(buf, pos):
    val, shift = 0, 0
    while pos < len(buf):
        b = buf[pos]; pos += 1
        val |= (b & 0x7f) << shift
        if (b & 0x80) == 0:
            return val, pos
        shift += 7
    return val, pos

def read_str(buf, pos):
    n, pos = read_uleb(buf, pos)
    return buf[pos:pos + n].decode('utf-8', 'replace'), pos + n

def parse_wasm_obj(path):
    with open(path, 'rb') as f:
        buf = f.read()
    if len(buf) < 8 or buf[:4] != b'\x00asm':
        return set(), False
    pos = 8
    defined_globals = set()
    has_wasi = False
    while pos < len(buf):
        sec_id = buf[pos]; pos += 1
        sec_size, pos = read_uleb(buf, pos)
        sec_end = min(pos + sec_size, len(buf))
        p = pos
        if sec_id == 2:  # Import section
            cnt, p = read_uleb(buf, p)
            for _ in range(cnt):
                if p >= sec_end:
                    break
                mod, p = read_str(buf, p)
                name, p = read_str(buf, p)
                if mod.startswith('wasi_') or '__imported_wasi_' in name or '__wasi_' in name:
                    has_wasi = True
                kind = buf[p]; p += 1
                if kind == 0:
                    _, p = read_uleb(buf, p)
                elif kind == 1:
                    p += 1; flags = buf[p]; p += 1
                    _, p = read_uleb(buf, p)
                    if flags & 1:
                        _, p = read_uleb(buf, p)
                elif kind == 2:
                    flags = buf[p]; p += 1
                    _, p = read_uleb(buf, p)
                    if flags & 1:
                        _, p = read_uleb(buf, p)
                elif kind == 3:
                    p += 2
                elif kind == 4:
                    p += 1; _, p = read_uleb(buf, p)
        elif sec_id == 0:  # Custom section
            cname, p = read_str(buf, p)
            if cname == 'linking' and p < sec_end:
                ver, p = read_uleb(buf, p)
                if ver == 2:
                    while p < sec_end:
                        sub_type = buf[p]; p += 1
                        sub_size, p = read_uleb(buf, p)
                        sub_end = min(p + sub_size, sec_end)
                        if sub_type == 8:  # WASM_SYMBOL_TABLE
                            scnt, sp = read_uleb(buf, p)
                            for _ in range(scnt):
                                if sp >= sub_end:
                                    break
                                kind = buf[sp]; sp += 1
                                flags, sp = read_uleb(buf, sp)
                                is_local = (flags & 0x02) != 0
                                is_undef = (flags & 0x10) != 0
                                has_explicit = (flags & 0x40) != 0
                                sym_name = ''
                                if kind in (0, 2, 4, 5):  # FUNC/GLOBAL/EVENT/TABLE
                                    _, sp = read_uleb(buf, sp)
                                    if (not is_undef) or has_explicit:
                                        sym_name, sp = read_str(buf, sp)
                                elif kind == 1:  # DATA
                                    sym_name, sp = read_str(buf, sp)
                                    if not is_undef:
                                        _, sp = read_uleb(buf, sp)
                                        _, sp = read_uleb(buf, sp)
                                        _, sp = read_uleb(buf, sp)
                                elif kind == 3:  # SECTION
                                    _, sp = read_uleb(buf, sp)
                                if sym_name:
                                    if '__imported_wasi_' in sym_name or '__wasi_' in sym_name:
                                        has_wasi = True
                                    if not is_undef and not is_local:
                                        defined_globals.add(sym_name)
                        p = sub_end
        pos = sec_end
    return defined_globals, has_wasi

vmia_obj, musl_dir, out_list = sys.argv[1], sys.argv[2], sys.argv[3]
vmia_syms, _ = parse_wasm_obj(vmia_obj)
if not vmia_syms:
    sys.stderr.write('error: failed to parse defined symbols from vmia_libc.o\n')
    sys.exit(1)

kept, skipped = 0, 0
pure = []
for obj in sorted(glob.glob(os.path.join(musl_dir, '*.o'))):
    syms, has_wasi = parse_wasm_obj(obj)
    if has_wasi or (syms & vmia_syms):
        skipped += 1
        continue
    pure.append(obj)
    kept += 1

with open(out_list, 'w', encoding='utf-8') as f:
    for obj in pure:
        f.write(obj + '\n')
print(f'    kept {kept} pure-C musl objects (filtered {skipped} WASI/overlapping objects)')
PYEOF

rm -f "$OUT_DIR/lib/libvmia_musl_pure.a"
xargs "$ZIG_BIN" ar rcs "$OUT_DIR/lib/libvmia_musl_pure.a" < "$PURE_LIST"

echo "[5/5] Installing headers, compiler wrappers, and CMake toolchain..."
cp -R "$GUEST_DIR/include/." "$OUT_DIR/include/"
mkdir -p "$OUT_DIR/include_cxx_override/sys"
cp "$GUEST_DIR/include/sys/wait.h" "$OUT_DIR/include_cxx_override/sys/wait.h"
cp "$GUEST_DIR/include/sys/utsname.h" "$OUT_DIR/include_cxx_override/sys/utsname.h"
cp "$GUEST_DIR/include/sys/resource.h" "$OUT_DIR/include_cxx_override/sys/resource.h"
cp "$GUEST_DIR/include/sys/times.h" "$OUT_DIR/include_cxx_override/sys/times.h"
cp "$GUEST_DIR/include/sys/mman.h" "$OUT_DIR/include_cxx_override/sys/mman.h"
cp "$GUEST_DIR/include/signal.h" "$OUT_DIR/include_cxx_override/signal.h"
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
IS_SHARED=0
IS_DYNAMIC=0
HAS_DL=0
for arg in "\$@"; do
    case "\$arg" in
        -c|-E|-S|-M|-MM|-fsyntax-only|--version|-v|-dM) COMPILE_ONLY=1 ;;
        *.c|*.S|*.s) HAS_C_SRC=1 ;;
        -shared) IS_SHARED=1 ;;
        -pie|-rdynamic|-Wl,--export-dynamic|*.so|*.so.*) IS_DYNAMIC=1 ;;
        -ldl) HAS_DL=1 ;;
    esac
done

COMMON="-target wasm32-freestanding -mcpu=generic+exception_handling -mno-tail-call -I \$SDK/include"
if [ "\$COMPILE_ONLY" = 1 ]; then
    # shellcheck disable=SC2086
    exec "\$ZIG" cc \$COMMON "\$@"
fi

if [ "\$IS_SHARED" = 1 ] || [ "\$IS_DYNAMIC" = 1 ] || [ "\$HAS_DL" = 1 ]; then
    TMPDIR_CC="\$(mktemp -d "\${TMPDIR:-/tmp}/vmia-cc-dyn.XXXXXX")"
    trap 'rm -rf "\$TMPDIR_CC"' EXIT
    CFLAGS_LIST=""
    if [ "\$IS_SHARED" = 1 ] || [ "\$IS_DYNAMIC" = 1 ]; then
        CFLAGS_LIST="-fPIC"
    fi
    LD_ARGS=""
    OUT_FILE=""
    idx=0
    expect=""
    for arg in "\$@"; do
        if [ "\$expect" = "o" ]; then
            OUT_FILE="\$arg"
            expect=""
            continue
        elif [ "\$expect" = "L" ]; then
            LD_ARGS="\$LD_ARGS -L \$arg"
            expect=""
            continue
        elif [ "\$expect" = "l" ]; then
            case "\$arg" in
                dl|m|pthread|rt) ;;
                *) LD_ARGS="\$LD_ARGS -l \$arg" ;;
            esac
            expect=""
            continue
        fi
        case "\$arg" in
            -o) expect="o" ;;
            -L) expect="L" ;;
            -l) expect="l" ;;
            -ldl|-lm|-lpthread|-lrt) ;;
            -L*|-l*|*.o|*.a|*.so|*.so.*) LD_ARGS="\$LD_ARGS \$arg" ;;
            -Wl,*)
                wl="\${arg#-Wl,}"
                OLD_IFS="\$IFS"; IFS=","
                wl_skip=0
                wl_z=0
                for tok in \$wl; do
                    if [ "\$wl_skip" = 1 ]; then wl_skip=0; continue; fi
                    if [ "\$wl_z" = 1 ]; then
                        wl_z=0
                        case "\$tok" in
                            stack-size=*) LD_ARGS="\$LD_ARGS -z \$tok" ;;
                        esac
                        continue
                    fi
                    case "\$tok" in
                        -rpath|--rpath|-rpath-link|--rpath-link|-soname|--soname|-h) wl_skip=1 ;;
                        -z) wl_z=1 ;;
                        -rpath=*|--rpath=*|-rpath-link=*|--as-needed|--no-as-needed|--enable-new-dtags|--disable-new-dtags|--hash-style=*|-O[0-9]) ;;
                        *) LD_ARGS="\$LD_ARGS \$tok" ;;
                    esac
                done
                IFS="\$OLD_IFS"
                ;;
            -shared|-pie|-rdynamic|-fPIC|-fpic|-nostdlib) ;;
            *.c|*.S|*.s) ;;
            *) CFLAGS_LIST="\$CFLAGS_LIST \$arg" ;;
        esac
    done
    for arg in "\$@"; do
        case "\$arg" in
            *.c|*.S|*.s)
                idx=\$((idx + 1))
                obj="\$TMPDIR_CC/u_\${idx}.o"
                # shellcheck disable=SC2086
                "\$ZIG" cc \$COMMON \$CFLAGS_LIST -c "\$arg" -o "\$obj"
                LD_ARGS="\$obj \$LD_ARGS"
                ;;
        esac
    done
    [ -n "\$OUT_FILE" ] || OUT_FILE="a.out"
    if [ "\$IS_SHARED" = 1 ]; then
        # shellcheck disable=SC2086
        "\$ZIG" wasm-ld --experimental-pic --shared --export-all --unresolved-symbols=import-dynamic \\
            \$LD_ARGS -o "\$OUT_FILE"
        exit \$?
    fi
    if [ "\$IS_DYNAMIC" = 1 ]; then
        # Dynamically-linked PIE executable (dylink.0 + NEEDED)
        # shellcheck disable=SC2086
        "\$ZIG" wasm-ld --experimental-pic --pie --no-entry --export=_start --export-all \\
            --import-memory --import-table --unresolved-symbols=import-dynamic \\
            \$LD_ARGS \\
            "\$SDK/lib/libvmia_libc.a" \\
            "\$SDK/lib/libvmia_musl_pure.a" \\
            "\$SDK/lib/libcompiler_rt.a" \\
            -o "\$OUT_FILE"
        exit \$?
    fi
    # Static executable with -ldl: growable exported indirect function table for runtime dlopen()
    # shellcheck disable=SC2086
    "\$ZIG" wasm-ld --no-entry --export=_start --export-table --growable-table \\
        --global-base=65536 -z stack-size=262144 \\
        \$LD_ARGS \\
        "\$SDK/lib/libvmia_libc.a" \\
        "\$SDK/lib/libvmia_musl_pure.a" \\
        "\$SDK/lib/libcompiler_rt.a" \\
        -o "\$OUT_FILE"
    exit \$?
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
        -Wl,--no-entry,--export=_start,--export-table,--global-base=65536,-z,stack-size=262144 \\
        \$NEW_ARGS \\
        "\$SDK/lib/libvmia_libc.a" \\
        "\$SDK/lib/libvmia_musl_pure.a" \\
        "\$SDK/lib/libcompiler_rt.a"
    exit \$?
fi

# shellcheck disable=SC2086
exec "\$ZIG" cc \$COMMON -nostdlib \\
    -Wl,--no-entry,--export=_start,--export-table,--global-base=65536,-z,stack-size=262144 \\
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
IS_SHARED=0
IS_DYNAMIC=0
HAS_DL=0
for arg in "\$@"; do
    case "\$arg" in
        -c|-E|-S|-M|-MM|-fsyntax-only|--version|-v|-dM) COMPILE_ONLY=1 ;;
        *.cpp|*.cc|*.cxx|*.C|*.c) HAS_SRCS=1 ;;
        -shared) IS_SHARED=1 ;;
        -pie|-rdynamic|-Wl,--export-dynamic|*.so|*.so.*) IS_DYNAMIC=1 ;;
        -ldl) HAS_DL=1 ;;
    esac
done

CXX_COMMON="-target wasm32-wasi -mcpu=generic+exception_handling -mno-tail-call -fwasm-exceptions -D__linux__=1 -D__unix__=1 -U_LIBCPP_HAS_THREADS -D_LIBCPP_HAS_THREADS=1 -D_LIBCPP_HAS_THREAD_API_PTHREAD=1 -U_LIBCPP_HAS_FILESYSTEM -D_LIBCPP_HAS_FILESYSTEM=1 -I \$SDK/include_cxx_override -idirafter \$SDK/include"
if [ "\$COMPILE_ONLY" = 1 ]; then
    # shellcheck disable=SC2086
    exec "\$ZIG" c++ \$CXX_COMMON "\$@"
fi

if [ "\$IS_SHARED" = 1 ] || [ "\$IS_DYNAMIC" = 1 ] || [ "\$HAS_DL" = 1 ]; then
    TMP=\$(mktemp -d "\${TMPDIR:-/tmp}/vmia-cxx-dyn.XXXXXX")
    trap 'rm -rf "\$TMP"' EXIT
    OUT_FILE="a.out"
    IDX=0
    OBJ_LIST=""
    CFLAGS_LIST=""
    CCFLAGS_LIST=""
    LD_ARGS=""
    if [ "\$IS_SHARED" = 1 ] || [ "\$IS_DYNAMIC" = 1 ]; then
        CFLAGS_LIST="-fPIC"
        CCFLAGS_LIST="-fPIC"
    fi
    N=\$#
    I=1
    while [ "\$I" -le "\$N" ]; do
        eval "arg=\\\${\$I}"
        case "\$arg" in
            -o)
                I=\$((I + 1)); eval "OUT_FILE=\\\${\$I}" ;;
            -L)
                I=\$((I + 1)); eval "next=\\\${\$I}"; LD_ARGS="\$LD_ARGS -L \$next" ;;
            -l)
                I=\$((I + 1)); eval "next=\\\${\$I}"
                case "\$next" in
                    dl|m|pthread|rt) ;;
                    *) LD_ARGS="\$LD_ARGS -l \$next" ;;
                esac ;;
            -ldl|-lm|-lpthread|-lrt|-shared|-pie|-rdynamic|-fPIC|-fpic|-nostdlib) ;;
            -L*|-l*|*.o|*.a|*.so|*.so.*)
                LD_ARGS="\$LD_ARGS \$arg" ;;
            -Wl,*)
                wl="\${arg#-Wl,}"
                OLD_IFS="\$IFS"; IFS=","
                wl_skip=0
                wl_z=0
                for tok in \$wl; do
                    if [ "\$wl_skip" = 1 ]; then wl_skip=0; continue; fi
                    if [ "\$wl_z" = 1 ]; then
                        wl_z=0
                        case "\$tok" in
                            stack-size=*) LD_ARGS="\$LD_ARGS -z \$tok" ;;
                        esac
                        continue
                    fi
                    case "\$tok" in
                        -rpath|--rpath|-rpath-link|--rpath-link|-soname|--soname|-h) wl_skip=1 ;;
                        -z) wl_z=1 ;;
                        -rpath=*|--rpath=*|-rpath-link=*|--as-needed|--no-as-needed|--enable-new-dtags|--disable-new-dtags|--hash-style=*|-O[0-9]) ;;
                        *) LD_ARGS="\$LD_ARGS \$tok" ;;
                    esac
                done
                IFS="\$OLD_IFS" ;;
            -I|-D|-U|-isystem|-idirafter|-include)
                I=\$((I + 1)); eval "next=\\\${\$I}"
                CFLAGS_LIST="\$CFLAGS_LIST \$arg \$next"
                CCFLAGS_LIST="\$CCFLAGS_LIST \$arg \$next" ;;
            -std=*++*)
                CFLAGS_LIST="\$CFLAGS_LIST \$arg" ;;
            -I*|-D*|-U*|-std=*|-O*|-g*|-W*|-f*|-m*|-isystem*|-idirafter*)
                CFLAGS_LIST="\$CFLAGS_LIST \$arg"
                CCFLAGS_LIST="\$CCFLAGS_LIST \$arg" ;;
            *.cpp|*.cc|*.cxx|*.C)
                IDX=\$((IDX + 1))
                obj="\$TMP/obj_\$IDX.o"
                # shellcheck disable=SC2086
                "\$ZIG" c++ \$CXX_COMMON \$CFLAGS_LIST -c "\$arg" -o "\$obj"
                OBJ_LIST="\$OBJ_LIST \$obj" ;;
            *.c)
                IDX=\$((IDX + 1))
                obj="\$TMP/obj_\$IDX.o"
                # shellcheck disable=SC2086
                "\$ZIG" cc -target wasm32-freestanding -mcpu=generic+exception_handling -mno-tail-call -I "\$SDK/include" \$CCFLAGS_LIST -c "\$arg" -o "\$obj"
                OBJ_LIST="\$OBJ_LIST \$obj" ;;
            *)
                LD_ARGS="\$LD_ARGS \$arg" ;;
        esac
        I=\$((I + 1))
    done
    if [ "\$IS_SHARED" = 1 ]; then
        # shellcheck disable=SC2086
        "\$ZIG" wasm-ld --experimental-pic --shared --export-all --unresolved-symbols=import-dynamic \\
            \$OBJ_LIST \$LD_ARGS \\
            "\$SDK/lib/libc++.a" \\
            "\$SDK/lib/libc++abi_eh.a" \\
            -o "\$OUT_FILE"
        exit \$?
    fi
    if [ "\$IS_DYNAMIC" = 1 ]; then
        # shellcheck disable=SC2086
        "\$ZIG" wasm-ld --experimental-pic --pie --no-entry --export=_start --export-all \\
            --import-memory --import-table --unresolved-symbols=import-dynamic \\
            \$OBJ_LIST \$LD_ARGS \\
            "\$SDK/lib/libc++.a" \\
            "\$SDK/lib/libc++abi_eh.a" \\
            "\$SDK/lib/libvmia_libc.a" \\
            "\$SDK/lib/libvmia_musl_pure.a" \\
            "\$SDK/lib/libcompiler_rt.a" \\
            -o "\$OUT_FILE"
        exit \$?
    fi
    # shellcheck disable=SC2086
    "\$ZIG" wasm-ld --no-entry --export=_start --export-table --growable-table \\
        --global-base=65536 -z stack-size=262144 \\
        \$OBJ_LIST \$LD_ARGS \\
        "\$SDK/lib/libc++.a" \\
        "\$SDK/lib/libc++abi_eh.a" \\
        "\$SDK/lib/libvmia_libc.a" \\
        "\$SDK/lib/libvmia_musl_pure.a" \\
        "\$SDK/lib/libcompiler_rt.a" \\
        -o "\$OUT_FILE"
    exit \$?
fi

if [ "\$HAS_SRCS" = 0 ]; then
    # Link-only invocation (e.g. CMake): link objects against zero-WASI C++17+EH archives.
    exec "\$ZIG" cc -target wasm32-freestanding -mcpu=generic+exception_handling -nostdlib \\
        -Wl,--no-entry,--export=_start,--global-base=65536,-z,stack-size=262144 \\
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
            "\$ZIG" cc -target wasm32-freestanding -mcpu=generic+exception_handling -mno-tail-call -I "\$SDK/include" \$CCFLAGS_LIST -c "\$arg" -o "\$obj"
            OBJ_LIST="\$OBJ_LIST \$obj"
            ;;
        -lm|-lpthread|-lrt) ;;
        *)
            LFLAGS_LIST="\$LFLAGS_LIST \$arg"
            ;;
    esac
    I=\$((I + 1))
done

# shellcheck disable=SC2086
"\$ZIG" cc -target wasm32-freestanding -mcpu=generic+exception_handling -nostdlib \\
    -Wl,--no-entry,--export=_start,--global-base=65536,-z,stack-size=262144 \\
    \$OBJ_LIST \$LFLAGS_LIST -o "\$OUT_FILE" \\
    "\$SDK/lib/libc++.a" \\
    "\$SDK/lib/libc++abi_eh.a" \\
    "\$SDK/lib/libvmia_libc.a" \\
    "\$SDK/lib/libvmia_musl_pure.a" \\
    "\$SDK/lib/libcompiler_rt.a"
exit \$?
EOF
chmod +x "$OUT_DIR/bin/vmia-c++"

echo "VMIA wasm32 Guest SDK ready at: $OUT_DIR"
echo "  C compiler:      $OUT_DIR/bin/vmia-cc"
echo "  C++17+EH:        $OUT_DIR/bin/vmia-c++"
echo "  CMake toolchain: $OUT_DIR/vmia-wasm32.cmake"
