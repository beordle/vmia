#!/bin/sh
# Exercise stock WineMine against the macOS foreground compositor.
set -eu

if [ "$#" -ne 3 ]; then
    printf '%s\n' 'usage: sh tests/gui/e2e/wine_menu.sh VMIA ALPINE_X64 WAYLAND_WINE_HOME' >&2
    exit 2
fi

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
out=$(mktemp -d)
pid=
cleanup() {
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || :
        wait "$pid" 2>/dev/null || :
    fi
    rm -rf -- "$out/home"
}
trap cleanup EXIT
printf 'WineMine logs in %s\n' "$out"
cp -cR "$3" "$out/home"
xcrun swiftc "$here/desktop.swift" -o "$out/desktop"
VMIA_NO_XWAYLAND=1 VMIA_WINE_LEGACY_POPUPS=1 "$1" run --platform linux/amd64 --gui \
    -v "$out/home:/root:rw" -e WAYLAND_DEBUG=client \
    -e "WINEDLLOVERRIDES=${WINEDLLOVERRIDES:-mscoree,mshtml=}" "$2" \
    wine64 /usr/lib/wine/x86_64-windows/winemine.exe >"$out/stdout" 2>"$out/wayland.log" &
pid=$!

for i in $(seq 1 150); do
    kill -0 "$pid" 2>/dev/null || break
    if "$out/desktop" inspect "$pid" WineMine >"$out/initial" 2>/dev/null; then break; fi
    sleep 1
done
test -s "$out/initial"
"$out/desktop" wine-fixed-size "$pid" WineMine
"$out/desktop" wine-window-state "$pid" WineMine
"$out/desktop" minimize-restore "$pid" WineMine
"$out/desktop" wine-difficulty "$pid" WineMine 0.58 496
"$out/desktop" wine-fixed-size "$pid" WineMine
"$out/desktop" wine-window-state "$pid" WineMine
"$out/desktop" minimize-restore "$pid" WineMine
"$out/desktop" wine-difficulty "$pid" WineMine 0.48 272
"$out/desktop" wine-difficulty "$pid" WineMine 0.37 160
