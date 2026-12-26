#!/bin/sh
# Build a standalone, LLVM-free SwiftShader Vulkan 1.3 ICD (libvk_swiftshader.so)
# using the lightweight Subzero Reactor backend (~4 MB stripped).
#
# This script is intentionally decoupled from build_linux.sh and sources.txt so
# the core VMIA build chain stays pure C11 with zero CMake or C++ dependencies.
# Upstream SwiftShader is shallow-fetched to WORK_DIR at a pinned commit rather
# than vendored into the repository.
#
# Usage:
#   sh runtime/tools/build_swiftshader.sh [OUT_DIR] [WORK_DIR]
#
# Defaults:
#   OUT_DIR   ${VMIA_HOME:-$HOME/.vmia}/lib   (auto-detected by gpu_vk.c, no JSON needed)
#   WORK_DIR  /tmp/vmia-swiftshader-build
#
# Environment overrides:
#   SWIFTSHADER_REPO        Git remote (default: https://github.com/google/swiftshader.git)
#   SWIFTSHADER_COMMIT      Pinned upstream commit SHA
#   SWIFTSHADER_BACKEND     Reactor backend: Subzero (default, ~4 MB) | LLVM (~22 MB, handles huge shaders)
#   SWIFTSHADER_STATIC_CXX  auto (default) | 1 (require -static-libstdc++ -static-libgcc) | 0
#   JOBS                    Parallel build jobs (default: host CPU count)
set -eu

SWIFTSHADER_REPO="${SWIFTSHADER_REPO:-https://github.com/google/swiftshader.git}"
SWIFTSHADER_COMMIT="${SWIFTSHADER_COMMIT:-8c473a111d30c193683b93600b6f571940800d08}"
SWIFTSHADER_BACKEND="${SWIFTSHADER_BACKEND:-Subzero}"
SWIFTSHADER_STATIC_CXX="${SWIFTSHADER_STATIC_CXX:-auto}"

OUT_DIR="${1:-${VMIA_HOME:-$HOME/.vmia}/lib}"
WORK_DIR="${2:-/tmp/vmia-swiftshader-build}"

# Subzero supports x86_64, x86, 32-bit arm, and mipsel (not aarch64/arm64).
host_os=$(uname -s)
host_arch=$(uname -m)
if [ "$host_os" != "Linux" ]; then
    printf 'build_swiftshader.sh: Linux host required for libvk_swiftshader.so (got %s)\n' "$host_os" >&2
    exit 1
fi
case "$SWIFTSHADER_BACKEND" in
    Subzero|subzero)
        SWIFTSHADER_BACKEND=Subzero
        case "$host_arch" in
            x86_64|amd64|i386|i686|armv7*|mipsel) ;;
            *)
                printf 'build_swiftshader.sh: Subzero backend does not support arch %s (use SWIFTSHADER_BACKEND=LLVM)\n' "$host_arch" >&2
                exit 1
                ;;
        esac
        ;;
    LLVM|llvm)
        SWIFTSHADER_BACKEND=LLVM
        ;;
    *)
        printf 'build_swiftshader.sh: invalid SWIFTSHADER_BACKEND=%s (expected Subzero|LLVM)\n' "$SWIFTSHADER_BACKEND" >&2
        exit 2
        ;;
esac

for tool in git cmake; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        printf 'build_swiftshader.sh: required tool not found: %s\n' "$tool" >&2
        exit 1
    fi
done

cxx_bin="${CXX:-}"
if [ -z "$cxx_bin" ]; then
    if command -v c++ >/dev/null 2>&1; then
        cxx_bin=c++
    elif command -v g++ >/dev/null 2>&1; then
        cxx_bin=g++
    elif command -v clang++ >/dev/null 2>&1; then
        cxx_bin=clang++
    else
        printf 'build_swiftshader.sh: no C++ compiler found (install g++ or clang++)\n' >&2
        exit 1
    fi
fi

if [ -n "${JOBS:-}" ]; then
    jobs=$JOBS
elif command -v nproc >/dev/null 2>&1; then
    jobs=$(nproc)
else
    jobs=4
fi

mkdir -p "$OUT_DIR" "$WORK_DIR"
OUT_DIR=$(CDPATH= cd -- "$OUT_DIR" && pwd)
WORK_DIR=$(CDPATH= cd -- "$WORK_DIR" && pwd)

SRC_DIR="$WORK_DIR/src"
BUILD_DIR="$WORK_DIR/build-$SWIFTSHADER_BACKEND"

# 1. Shallow-fetch the pinned upstream commit without pulling test/LLVM submodules.
if [ ! -d "$SRC_DIR/.git" ]; then
    rm -rf "$SRC_DIR"
    mkdir -p "$SRC_DIR"
    git -C "$SRC_DIR" init -q
    git -C "$SRC_DIR" remote add origin "$SWIFTSHADER_REPO"
fi

cur_head=$(git -C "$SRC_DIR" rev-parse HEAD 2>/dev/null || true)
if [ "$cur_head" != "$SWIFTSHADER_COMMIT" ]; then
    printf 'build_swiftshader.sh: fetching SwiftShader %s...\n' "$SWIFTSHADER_COMMIT" >&2
    git -C "$SRC_DIR" fetch --depth 1 origin "$SWIFTSHADER_COMMIT"
    git -C "$SRC_DIR" checkout -q --detach FETCH_HEAD
fi

# Prevent SwiftShader's CMakeLists.txt from trying to download gerrit's commit-msg hook.
mkdir -p "$SRC_DIR/.git/hooks"
[ -f "$SRC_DIR/.git/hooks/commit-msg" ] || : > "$SRC_DIR/.git/hooks/commit-msg"

# Replace spirv-opt's full RegisterPerformancePasses() with the minimal specialization +
# function-inlining passes SwiftShader actually needs, avoiding multi-minute stalls in
# CCPPass::VisitPhi on complex translated Metal/VFX shaders.
if [ -f "$SRC_DIR/src/Vulkan/VkPipeline.cpp" ] && grep -q 'opt\.RegisterPerformancePasses();' "$SRC_DIR/src/Vulkan/VkPipeline.cpp"; then
    python3 - "$SRC_DIR/src/Vulkan/VkPipeline.cpp" << 'PYEOF'
import sys
p = sys.argv[1]
s = open(p, "r", encoding="utf-8").read()
old = "\t\topt.RegisterPerformancePasses();"
new = (
    "\t\topt.RegisterPass(spvtools::CreateFreezeSpecConstantValuePass());\n"
    "\t\topt.RegisterPass(spvtools::CreateFoldSpecConstantOpAndCompositePass());\n"
    "\t\topt.RegisterPass(spvtools::CreateInlineExhaustivePass());\n"
    "\t\topt.RegisterPass(spvtools::CreateEliminateDeadFunctionsPass());\n"
    "\t\topt.RegisterPass(spvtools::CreateEliminateDeadConstantPass());"
)
if old in s:
    open(p, "w", encoding="utf-8").write(s.replace(old, new, 1))
PYEOF
fi

# 2. Probe static libstdc++/libgcc support for a maximally self-contained .so.
shared_ldflags="-Wl,-z,noexecstack"
probe_static_cxx() {
    probe_out="$WORK_DIR/.cxx-probe.so"
    rm -f "$probe_out"
    if printf 'int vmia_probe(void) { return 0; }\n' \
        | "$cxx_bin" -x c++ - -shared -fPIC -static-libstdc++ -static-libgcc -Wl,-z,noexecstack -o "$probe_out" >/dev/null 2>&1; then
        rm -f "$probe_out"
        return 0
    fi
    rm -f "$probe_out"
    return 1
}

case "$SWIFTSHADER_STATIC_CXX" in
    1|yes|true)
        if ! probe_static_cxx; then
            printf 'build_swiftshader.sh: -static-libstdc++ -static-libgcc failed with %s (install libstdc++-static / libstdc++-dev)\n' "$cxx_bin" >&2
            exit 1
        fi
        shared_ldflags="-static-libstdc++ -static-libgcc -Wl,-z,noexecstack"
        ;;
    0|no|false)
        ;;
    auto)
        if probe_static_cxx; then
            shared_ldflags="-static-libstdc++ -static-libgcc -Wl,-z,noexecstack"
        else
            printf 'build_swiftshader.sh: note: libstdc++.a not available for %s; linking libstdc++.so dynamically (set SWIFTSHADER_STATIC_CXX=1 to require static)\n' "$cxx_bin" >&2
        fi
        ;;
    *)
        printf 'build_swiftshader.sh: invalid SWIFTSHADER_STATIC_CXX=%s (expected auto|1|0)\n' "$SWIFTSHADER_STATIC_CXX" >&2
        exit 2
        ;;
esac

# 3. Configure and build vk_swiftshader (headless).
gen_flag=
if command -v ninja >/dev/null 2>&1; then
    gen_flag="-G Ninja"
fi

# shellcheck disable=SC2086 # gen_flag is either empty or "-G Ninja"
cmake $gen_flag -S "$SRC_DIR" -B "$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE=Release \
    -DREACTOR_BACKEND="$SWIFTSHADER_BACKEND" \
    -DSWIFTSHADER_BUILD_TESTS=OFF \
    -DSWIFTSHADER_BUILD_BENCHMARKS=OFF \
    -DSWIFTSHADER_BUILD_PVR=OFF \
    -DSWIFTSHADER_BUILD_WSI_XCB=OFF \
    -DSWIFTSHADER_BUILD_WSI_WAYLAND=OFF \
    -DSWIFTSHADER_WARNINGS_AS_ERRORS=OFF \
    -DCMAKE_SHARED_LINKER_FLAGS="$shared_ldflags"

cmake --build "$BUILD_DIR" --target vk_swiftshader -j "$jobs"

built_so=
for candidate in \
    "$BUILD_DIR/libvk_swiftshader.so" \
    "$BUILD_DIR/Linux/libvk_swiftshader.so"
do
    if [ -f "$candidate" ]; then
        built_so=$candidate
        break
    fi
done
if [ -z "$built_so" ]; then
    printf 'build_swiftshader.sh: libvk_swiftshader.so not found under %s\n' "$BUILD_DIR" >&2
    exit 1
fi

out_so="$OUT_DIR/libvk_swiftshader.so"
tmp_so="$out_so.tmp.$$"
cp "$built_so" "$tmp_so"
if command -v strip >/dev/null 2>&1; then
    strip --strip-unneeded "$tmp_so"
fi
chmod 0755 "$tmp_so"
mv "$tmp_so" "$out_so"

printf 'build_swiftshader.sh: wrote %s\n' "$out_so"
ls -lh "$out_so"
if command -v ldd >/dev/null 2>&1; then
    ldd "$out_so" || true
fi
