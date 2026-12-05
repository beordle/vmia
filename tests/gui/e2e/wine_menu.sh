#!/bin/sh
# Exercise stock WineMine against the macOS foreground compositor.
set -eu

if [ "$#" -lt 2 ] || [ "$#" -gt 3 ]; then
    printf '%s\n' 'usage: sh tests/gui/e2e/wine_menu.sh VMIA ALPINE_X64 [WINE_HOME]' >&2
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
if [ "$#" -eq 3 ]; then cp -cR "$3" "$out/home"; else mkdir "$out/home"; fi
xcrun swiftc "$here/desktop.swift" -o "$out/desktop"
"$out/desktop" ready
unset VMIA_WINE_LEGACY_POPUPS
version=$("$1" run --platform linux/amd64 "$2" wine64 --version)
if [ "$version" != wine-11.8 ]; then
    printf 'Expected wine-11.8, got %s\n' "$version" >&2
    exit 1
fi
VMIA_NO_XWAYLAND=1 "$1" run --platform linux/amd64 --gui \
    -v "$out/home:/root:rw" -e WAYLAND_DEBUG=client -e WINEDEBUG=+waylanddrv \
    -e "WINEDLLOVERRIDES=${WINEDLLOVERRIDES:-mscoree,mshtml=}" "$2" \
    wine64 winemine.exe >"$out/stdout" 2>"$out/wayland.log" &
pid=$!

count_wire() {
    awk -v pattern="$1" '$0 ~ pattern { count++ } END { print count+0 }' "$out/wayland.log"
}

caption_minimize_restore() {
    minimize='xdg_toplevel[@#][0-9]+[.]set_minimized[(][)]'
    restore='waylanddrv:.*restoring from minimize'
    focus='wl_keyboard[@#][0-9]+[.]enter[(]'
    before_minimize=$(count_wire "$minimize")
    before_restore=$(count_wire "$restore")
    before_focus=$(count_wire "$focus")
    "$out/desktop" wine-caption-minimize-restore "$pid" WineMine
    for i in $(seq 1 30); do
        if [ "$(count_wire "$minimize")" -gt "$before_minimize" ] &&
           [ "$(count_wire "$restore")" -gt "$before_restore" ] &&
           [ "$(count_wire "$focus")" -gt "$before_focus" ]; then return; fi
        sleep 0.1
    done
    printf 'Wine did not request standard Wayland minimization and restore with keyboard focus\n' >&2
    exit 1
}

fixed_size_drag() {
    for attempt in 1 2 3; do
        if result=$("$out/desktop" wine-fixed-size "$pid" WineMine 2>&1); then
            printf '%s\n' "$result"
            return
        fi
        case "$result" in
            'Pointer moved before drag'|'Pointer moved during drag'|'Pointer moved before drop') ;;
            *) break ;;
        esac
    done
    printf '%s\n' "$result" >&2
    return 1
}

for i in $(seq 1 150); do
    kill -0 "$pid" 2>/dev/null || break
    if "$out/desktop" inspect "$pid" WineMine >"$out/initial" 2>/dev/null; then break; fi
    sleep 1
done
test -s "$out/initial"
fixed_size_drag
"$out/desktop" wine-window-state "$pid" WineMine
caption_minimize_restore
"$out/desktop" minimize-restore "$pid" WineMine
"$out/desktop" wine-difficulty "$pid" WineMine 0.58 496
fixed_size_drag
"$out/desktop" wine-window-state "$pid" WineMine
caption_minimize_restore
"$out/desktop" wine-difficulty "$pid" WineMine 0.48 272
"$out/desktop" wine-difficulty "$pid" WineMine 0.37 160
