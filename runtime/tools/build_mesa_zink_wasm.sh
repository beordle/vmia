#!/bin/sh
# Build and package upstream Mesa 24.3.4 (st_mesa + GLSL + Zink, no LLVM) + VMIA's
# Vulkan 1.1 ICD (vk_icd.c) and Wayland EGL 1.5 bridge (egl_zink.c) into two drop-in
# wasm32-vmia-musl static libraries:
#   $OUT_DIR/libEGL_zink.a
#   $OUT_DIR/libGL_zink.a
#
# Usage:
#   sh runtime/tools/build_mesa_zink_wasm.sh [SDK_DIR] [MESA_BUILD_DIR]
#
# Defaults:
#   SDK_DIR=/tmp/vmia-musl-sdk
#   MESA_BUILD_DIR=/tmp/mesa-build
#
# After running, any unmodified OpenGL/EGL app can link against capset 26 with:
#   -lEGL_zink -lGL_zink -ldrm -lm -Wl,--allow-multiple-definition \
#   -Wl,--export=vkGetInstanceProcAddr -Wl,--export=vkGetDeviceProcAddr

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
SDK_DIR="${1:-/tmp/vmia-musl-sdk}"
WORK_DIR="${2:-/tmp/mesa-build}"
OUT_DIR="$SDK_DIR/sysroot/usr/lib"
PKG_DIR="$OUT_DIR/pkgconfig"

CC="$SDK_DIR/bin/vmia-cc"
CXX="$SDK_DIR/bin/vmia-c++"
AR="$SDK_DIR/bin/vmia-ar"
RANLIB="$SDK_DIR/bin/vmia-ranlib"

if [ ! -x "$CC" ]; then
    echo "error: wasm32-vmia-musl SDK compiler not found at $CC" >&2
    echo "hint: build SDK first with runtime/tools/build_guest_wasm_sdk.sh" >&2
    exit 1
fi

MESA_VER="24.3.4"
LIBDRM_VER="2.4.124"
MESA_SRC="$WORK_DIR/mesa-$MESA_VER"
MESA_BUILD="$WORK_DIR/build-zink"
DRM_SRC="$WORK_DIR/libdrm-$LIBDRM_VER"
DRM_BUILD="$WORK_DIR/build-drm"

mkdir -p "$WORK_DIR" "$OUT_DIR" "$PKG_DIR"

# Locate meson (prefer /tmp/mesa-venv if present, else PATH)
MESON="${MESON:-}"
if [ -z "$MESON" ]; then
    if [ -x /tmp/mesa-venv/bin/meson ]; then
        MESON=/tmp/mesa-venv/bin/meson
    else
        MESON=$(command -v meson || true)
    fi
fi

# Generate Meson cross file for wasm32-vmia-musl
CROSS_FILE="$WORK_DIR/wasm32-vmia.ini"
cat > "$CROSS_FILE" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$AR'
strip = 'true'
pkg-config = '$SDK_DIR/bin/vmia-pkg-config'

[built-in options]
c_args = ['-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0']
cpp_args = ['-DUTIL_ARCH_LITTLE_ENDIAN=1', '-DUTIL_ARCH_BIG_ENDIAN=0']
default_library = 'static'

[host_machine]
system = 'linux'
cpu_family = 'wasm32'
cpu = 'wasm32'
endian = 'little'
EOF

# 1. Cross-compile libdrm if not already installed into SDK sysroot
if [ ! -f "$OUT_DIR/libdrm.a" ]; then
    [ -n "$MESON" ] || { echo "error: meson not found (install meson + mako + pyyaml)" >&2; exit 1; }
    if [ ! -d "$DRM_SRC" ]; then
        curl -fsSL -o "$WORK_DIR/libdrm-$LIBDRM_VER.tar.xz" \
            "https://dri.freedesktop.org/libdrm/libdrm-$LIBDRM_VER.tar.xz"
        tar -xf "$WORK_DIR/libdrm-$LIBDRM_VER.tar.xz" -C "$WORK_DIR"
    fi
    "$MESON" setup "$DRM_BUILD" "$DRM_SRC" --cross-file "$CROSS_FILE" \
        --prefix=/usr --default-library=static \
        -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled \
        -Dvmwgfx=disabled -Domap=disabled -Dexynos=disabled -Dfreedreno=disabled \
        -Dtegra=disabled -Dvc4=disabled -Detnaviv=disabled -Dcairo-tests=disabled \
        -Dman-pages=disabled -Dvalgrind=disabled -Dtests=false -Dudev=false
    ninja -C "$DRM_BUILD"
    DESTDIR="$SDK_DIR/sysroot" ninja -C "$DRM_BUILD" install
fi

# 2. Cross-compile upstream Mesa 24.3.4 (st_mesa + GLSL + Zink, no LLVM, zero patches)
if [ ! -f "$MESA_BUILD/src/gallium/drivers/zink/libzink.a" ] || \
   [ ! -f "$MESA_BUILD/src/mesa/libmesa.a" ] || \
   [ ! -f "$MESA_BUILD/src/mapi/glapi/libglapi_static.a" ]; then
    [ -n "$MESON" ] || { echo "error: meson not found (install meson + mako + pyyaml)" >&2; exit 1; }
    if [ ! -d "$MESA_SRC" ]; then
        curl -fsSL -o "$WORK_DIR/mesa-$MESA_VER.tar.xz" \
            "https://archive.mesa3d.org/mesa-$MESA_VER.tar.xz"
        tar -xf "$WORK_DIR/mesa-$MESA_VER.tar.xz" -C "$WORK_DIR"
    fi
    if [ ! -f "$MESA_BUILD/build.ninja" ]; then
        "$MESON" setup "$MESA_BUILD" "$MESA_SRC" --cross-file "$CROSS_FILE" \
            --prefix=/usr --default-library=static \
            -Dplatforms= -Dglx=disabled -Degl=disabled -Dgles1=disabled -Dgles2=disabled \
            -Dopengl=true -Dshared-glapi=disabled -Dllvm=disabled \
            -Dgallium-drivers=zink -Dvulkan-drivers= -Dvideo-codecs= \
            -Dxmlconfig=disabled -Dzstd=disabled -Dzlib=disabled -Dlibunwind=disabled \
            -Dlmsensors=disabled -Dselinux=disabled -Dvalgrind=disabled -Dbuild-tests=false
    fi
    ninja -C "$MESA_BUILD" \
        src/mesa/libmesa.a \
        src/mapi/glapi/libglapi_static.a \
        src/compiler/glsl/libglsl.a \
        src/compiler/glsl/glcpp/libglcpp.a \
        src/gallium/drivers/zink/libzink.a \
        src/gallium/auxiliary/libgallium.a \
        src/compiler/nir/libnir.a \
        src/compiler/spirv/libvtn.a \
        src/compiler/libcompiler.a \
        src/vulkan/util/libvulkan_util.a \
        src/util/libmesa_util.a \
        src/util/libxmlconfig.a \
        src/util/blake3/libblake3.a \
        src/c11/impl/libmesa_util_c11.a
fi

# 3. Compile VMIA's Vulkan 1.1 ICD + Wayland EGL 1.5 bridge (resolved from runtime/sources.txt)
VK_ICD_SRC="$ROOT/runtime/$(sh "$ROOT/runtime/tools/sources.sh" guest-vulkan)"
EGL_ZINK_SRC="$ROOT/runtime/$(sh "$ROOT/runtime/tools/sources.sh" guest-vulkan-egl)"

"$CC" -O2 -I"$ROOT/runtime" \
    -c "$VK_ICD_SRC" -o "$WORK_DIR/vk_icd.o"

"$CC" -O2 \
    -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 \
    -DHAVE_PTHREAD=1 -DHAVE_STRUCT_TIMESPEC=1 \
    -I"$MESA_SRC/include" -I"$MESA_SRC/src" -I"$MESA_BUILD/src" \
    -I"$MESA_SRC/src/mesa" -I"$MESA_SRC/src/mapi" \
    -I"$MESA_SRC/src/gallium/include" -I"$MESA_SRC/src/gallium/auxiliary" \
    -c "$EGL_ZINK_SRC" -o "$WORK_DIR/egl_zink.o"

# 4. Package libEGL_zink.a
rm -f "$OUT_DIR/libEGL_zink.a"
"$AR" rcs "$OUT_DIR/libEGL_zink.a" "$WORK_DIR/egl_zink.o" "$WORK_DIR/vk_icd.o"
"$RANLIB" "$OUT_DIR/libEGL_zink.a"

# 5. Merge all Mesa static archives into a single drop-in libGL_zink.a (handling duplicate member basenames)
MERGE_DIR="$WORK_DIR/merge-gl-zink"
rm -rf "$MERGE_DIR" "$OUT_DIR/libGL_zink.a"
mkdir -p "$MERGE_DIR"

python3 - "$MESA_BUILD" "$MERGE_DIR" "$AR" "$RANLIB" "$OUT_DIR/libGL_zink.a" <<'PY'
import os, shutil, subprocess, sys

build_dir, merge_dir, ar_bin, ranlib_bin, out_lib = sys.argv[1:6]
archives = [
    "src/mesa/libmesa.a",
    "src/mapi/glapi/libglapi_static.a",
    "src/compiler/glsl/libglsl.a",
    "src/compiler/glsl/glcpp/libglcpp.a",
    "src/gallium/drivers/zink/libzink.a",
    "src/gallium/auxiliary/libgallium.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/spirv/libvtn.a",
    "src/compiler/libcompiler.a",
    "src/vulkan/util/libvulkan_util.a",
    "src/util/libmesa_util.a",
    "src/util/libmesa_util_sse41.a",
    "src/util/libxmlconfig.a",
    "src/util/blake3/libblake3.a",
    "src/c11/impl/libmesa_util_c11.a",
]
objs = []
for idx, rel in enumerate(archives):
    path = os.path.join(build_dir, rel)
    if not os.path.exists(path):
        continue
    with open(path, "rb") as f:
        magic = f.read(8)
    if magic == b"!<thin>\n":
        members = subprocess.check_output([ar_bin, "t", path], text=True).splitlines()
        base_dir = os.path.dirname(path)
        for j, m in enumerate(members):
            m = m.strip()
            if not m:
                continue
            src_o = m if os.path.isabs(m) else os.path.normpath(os.path.join(base_dir, m))
            if not os.path.exists(src_o):
                src_o = os.path.normpath(os.path.join(build_dir, m))
            dst = os.path.join(merge_dir, f"a{idx:02d}_{j:04d}_{os.path.basename(src_o)}")
            shutil.copy2(src_o, dst)
            objs.append(dst)
    else:
        sub = os.path.join(merge_dir, f"a{idx:02d}")
        os.makedirs(sub, exist_ok=True)
        subprocess.run([ar_bin, "x", path], cwd=sub, check=True)
        for fn in sorted(os.listdir(sub)):
            if fn.endswith(".o"):
                dst = os.path.join(merge_dir, f"a{idx:02d}_{fn}")
                os.rename(os.path.join(sub, fn), dst)
                objs.append(dst)

# Batch ar rcs to stay well under command-line length limits
chunk = 200
for i in range(0, len(objs), chunk):
    subprocess.run([ar_bin, "rcs", out_lib, *objs[i:i + chunk]], check=True)
subprocess.run([ranlib_bin, out_lib], check=True)
print(f"Packed {len(objs)} object files into {out_lib}")
PY

# 6. Install pkg-config descriptors for drop-in dual-track selection
cat > "$PKG_DIR/egl-zink.pc" <<EOF
prefix=/usr
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: egl-zink
Description: VMIA Wayland EGL 1.5 bridge over Mesa 24.3.4 Zink (capset 26)
Version: $MESA_VER
Libs: -L\${libdir} -lEGL_zink -Wl,--export=vkGetInstanceProcAddr -Wl,--export=vkGetDeviceProcAddr
EOF

cat > "$PKG_DIR/gl-zink.pc" <<EOF
prefix=/usr
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: gl-zink
Description: Upstream Mesa 24.3.4 OpenGL + GLSL + Zink static driver for VMIA (capset 26)
Version: $MESA_VER
Requires: egl-zink
Libs: -L\${libdir} -lGL_zink -ldrm -lm -Wl,--allow-multiple-definition
EOF

ls -lh "$OUT_DIR/libEGL_zink.a" "$OUT_DIR/libGL_zink.a" "$PKG_DIR/egl-zink.pc" "$PKG_DIR/gl-zink.pc"
