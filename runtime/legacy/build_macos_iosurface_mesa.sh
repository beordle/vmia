#!/bin/sh
set -eu

if [ "$#" -ne 1 ] || [ -e "$1" ] || [ -L "$1" ]; then
    printf '%s\n' 'usage: sh runtime/build_macos_iosurface_mesa.sh NEW_MESA_DIRECTORY' >&2
    exit 2
fi

source=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mkdir -p "$(dirname -- "$1")"
parent=$(CDPATH= cd -- "$(dirname -- "$1")" && pwd)
output="$parent/$(basename -- "$1")"
stage=$(mktemp -d "$parent/.vmia-mesa.XXXXXX")
trap 'rm -rf "$stage"' EXIT

curl --fail --silent --show-error --location --retry 2 --max-time 120 \
    https://archive.mesa3d.org/mesa-24.2.8.tar.xz -o "$stage/mesa.tar.xz"
(cd "$stage" && printf '%s\n' '999d0a854f43864fc098266aaf25600ce7961318a1e2e358bff94a7f53580e30  mesa.tar.xz' | shasum -a 256 -c)
tar -xf "$stage/mesa.tar.xz" -C "$stage"
(cd "$stage/mesa-24.2.8" && patch -p1 < "$source/gui/macos_gpu/mesa-iosurface.patch")
(cd "$stage/mesa-24.2.8" && patch -p1 < "$source/gui/macos_gpu/mesa-virgl-recovery.patch")

image=$(docker build --platform linux/arm64 -q - <<'EOF'
FROM alpine:3.21@sha256:bc21487101ae47172509130ee1092cc273a831968d64b617776d1f69c81e42ab
RUN apk add --no-cache build-base meson ninja python3 py3-mako py3-yaml py3-packaging flex bison pkgconf wayland-dev wayland-protocols libdrm-dev expat-dev zlib-dev zstd-dev linux-headers
EOF
)
docker run --rm --platform linux/arm64 -v "$stage:/work" -w /work "$image" sh -ec '
    meson setup build mesa-24.2.8 --prefix=/opt/vmia-iosurface -Dbuildtype=release \
        -Dplatforms=wayland -Dglx=disabled -Degl=enabled -Dgallium-drivers=virgl,softpipe \
        -Dvulkan-drivers= -Dllvm=disabled -Dgallium-va=disabled -Dgallium-vdpau=disabled \
        -Dvideo-codecs= -Dgbm=disabled -Dgles1=disabled -Dgles2=enabled -Dvalgrind=disabled \
        -Dlibunwind=disabled
    ninja -C build
    DESTDIR=/work/install meson install -C build --no-rebuild
'
mv "$stage/install/opt/vmia-iosurface" "$output"
touch "$output/virgl-recovery"
printf 'Built the Alpine ARM64 Mesa driver in %s\n' "$output"
