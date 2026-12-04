#!/bin/sh
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    printf '%s\n' 'usage: sh runtime/build_macos_gpu.sh GPU_DIRECTORY [UTM.app]' >&2
    exit 2
fi
if [ "$(uname -s)" != Darwin ] || [ "$(uname -m)" != arm64 ]; then
    printf '%s\n' 'the Metal renderer builds on Apple Silicon macOS' >&2
    exit 2
fi

output=$1
utm=${2:-/Applications/UTM.app}
frameworks=$(CDPATH= cd -- "$utm/Contents/Frameworks" && pwd)
source=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -e "$output" ] || [ -L "$output" ]; then
    printf '%s\n' 'Choose a new GPU_DIRECTORY' >&2
    exit 2
fi
for framework in EGL GLESv2 epoxy.0; do
    test -f "$frameworks/$framework.framework/$framework"
done

mkdir -p "$(dirname -- "$output")"
parent=$(CDPATH= cd -- "$(dirname -- "$output")" && pwd)
stage=$(mktemp -d "$parent/.vmia-gpu.XXXXXX")
trap 'rm -rf "$stage"' EXIT
headers="$stage/include"
mkdir -p "$headers/epoxy" "$headers/EGL" "$headers/KHR" "$stage/pkgconfig" \
    "$stage/output/bin" "$stage/output/Frameworks" "$stage/output/Licenses"

checkout() {
    git init -q "$3"
    git -C "$3" fetch -q --depth 1 "$1" "$2"
    git -C "$3" checkout -q --detach FETCH_HEAD
}

checkout https://github.com/utmapp/virglrenderer.git 71a67414013f120c158729da7f56f29b55bf4f6c "$stage/virglrenderer"
checkout https://github.com/anholt/libepoxy.git c84bc9459357a40e46e2fec0408d04fbdde2c973 "$stage/libepoxy"
git -C "$stage/virglrenderer" apply "$source/gui/macos_gpu/virglrenderer.patch"
cp "$source/gui/macos_gpu/surface_wire.h" "$stage/virglrenderer/src/vmia_surface_wire.h"
python3 "$stage/libepoxy/src/gen_dispatch.py" --no-source --outputdir "$headers/epoxy" \
    "$stage/libepoxy/registry/gl.xml" "$stage/libepoxy/registry/egl.xml"

registry=https://raw.githubusercontent.com/KhronosGroup/EGL-Registry/aa39a34729e6d20b0b982e279c351976a5c91075/api
for header in EGL/eglplatform.h KHR/khrplatform.h; do
    curl --fail --silent --show-error --location --retry 2 --max-time 30 \
        "$registry/$header" -o "$headers/$header"
done

cat > "$stage/pkgconfig/epoxy.pc" <<EOF
Name: epoxy
Description: UTM's EGL-enabled libepoxy
Version: 1.5.10
epoxy_has_egl=1
epoxy_has_glx=0
Cflags: -I"$stage/libepoxy/include" -I"$headers"
Libs: -F"$frameworks" -framework epoxy.0 -Wl,-rpath,@executable_path/../Frameworks
EOF
export PKG_CONFIG_PATH="$stage/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
CC=/usr/bin/clang CXX=/usr/bin/clang++ OBJC=/usr/bin/clang \
    uv tool run --from meson==1.12.1 --with pyyaml --with mako meson setup \
    "$stage/build" "$stage/virglrenderer" -Dplatforms=egl -Dcheck-gl-errors=false \
    --default-library=static '-Dc_link_args=["-framework", "CoreFoundation", "-lobjc"]'
ninja -C "$stage/build" vtest/virgl_test_server

install -m 755 "$stage/build/vtest/virgl_test_server" "$stage/output/bin/virgl_test_server"
for framework in EGL GLESv2 epoxy.0; do
    /usr/bin/ditto --noextattr --norsrc --noqtn \
        "$frameworks/$framework.framework" "$stage/output/Frameworks/$framework.framework"
done
cp "$stage/virglrenderer/COPYING" "$stage/output/Licenses/virglrenderer.txt"
cp "$stage/libepoxy/COPYING" "$stage/output/Licenses/libepoxy.txt"
mv "$stage/output" "$output"
printf 'Built GPU support in %s\n' "$output"
