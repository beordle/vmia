#!/bin/sh
# Install WineHQ's Linux AMD64 build into a disposable Alpine rootfs layer.
set -eu

if [ "$#" -ne 2 ] && { [ "$#" -ne 3 ] || [ "$3" != --wow64 ]; }; then
    printf 'Usage: %s ALPINE_X64_ROOTFS PACKAGE_CACHE [--wow64]\n' "$0" >&2
    exit 2
fi
variant=wine64
if [ "${3:-}" = --wow64 ]; then variant=wow64; fi
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$1" && pwd -P)
mkdir -p "$2"
cache=$(CDPATH= cd -- "$2" && pwd -P)
if [ "$root" = / ] || [ ! -f "$root/etc/alpine-release" ] ||
   ! file -b "$root/bin/busybox" | grep -q 'ELF 64-bit.*x86-64'; then
    printf 'Expected an Alpine x86-64 rootfs\n' >&2
    exit 2
fi

prefix=/opt/wine-11.8
loader=/lib64/ld-linux-x86-64.so.2
commands='wine wine64 wineserver wineboot winecfg wineconsole winefile winemine winepath msiexec notepad regedit regsvr32'
for destination in "$prefix" "$loader" $(for name in $commands; do printf '/usr/local/bin/%s\n' "$name"; done); do
    if [ -e "$root$destination" ] || [ -L "$root$destination" ]; then
        printf 'Already exists in the staged rootfs: %s\n' "$destination" >&2
        exit 2
    fi
done

mkdir -p "$root/opt" "$root/lib64" "$root/usr/local/bin"
stage=$(mktemp -d "$root/opt/.wine-11.8.XXXXXX")
trap 'rm -rf "$stage"' EXIT
mkdir "$stage/wine" "$stage/glibc"

while read -r repository package digest; do
    case "$repository" in
        wine64|wow64)
            [ "$repository" = "$variant" ] || continue
            base=${VMIA_WINEHQ_REPOSITORY:-https://dl.winehq.org/wine-builds/ubuntu}
            destination=wine
            ;;
        ubuntu|ubuntu-"$variant") base=https://archive.ubuntu.com/ubuntu; destination=glibc ;;
        ubuntu-*) continue ;;
        \#*|'') continue ;;
        *) exit 2 ;;
    esac
    archive="$cache/${package##*/}"
    if [ ! -f "$archive" ]; then
        curl -fLSs --retry 2 -o "$stage/download.deb" "$base/$package"
        printf '%s  %s\n' "$digest" "$stage/download.deb" | shasum -a 256 -c -
        mv "$stage/download.deb" "$archive"
    fi
    printf '%s  %s\n' "$digest" "$archive" | shasum -a 256 -c -
    member=$(ar -t "$archive" | awk '/^data[.]tar/{print}')
    ar -p "$archive" "$member" >"$stage/package.tar"
    tar -xf "$stage/package.tar" -C "$stage/$destination"
done <"$here/wine_alpine_x64.lock"

libdir=$prefix/glibc/usr/lib/x86_64-linux-gnu
mv "$stage/glibc" "$stage/wine/opt/wine-devel/glibc"
cat >"$stage/wine/opt/wine-devel/vmia-launch" <<'LAUNCH'
#!/bin/sh
export LD_LIBRARY_PATH=/opt/wine-11.8/glibc/usr/lib/x86_64-linux-gnu
case "${0##*/}" in
    wine|wine64) exec /opt/wine-11.8/bin/wine "$@" ;;
    wineserver) exec /opt/wine-11.8/bin/wineserver "$@" ;;
    *) exec /opt/wine-11.8/bin/wine "${0##*/}.exe" "$@" ;;
esac
LAUNCH
chmod 755 "$stage/wine/opt/wine-devel/vmia-launch"
mv "$stage/wine/opt/wine-devel" "$root$prefix"
ln -s "$libdir/ld-linux-x86-64.so.2" "$root$loader"
for name in $commands; do
    ln -s "$prefix/vmia-launch" "$root/usr/local/bin/$name"
done
