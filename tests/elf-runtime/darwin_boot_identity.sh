#!/bin/sh
# An empty lower exercises platform setup without starting any system daemons.
set -eu
vm=$1
tmp=$(mktemp -d /private/tmp/vmia-identity.XXXXXX)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/lower" "$tmp/a" "$tmp/b"
attr=org.vmia.darwin.platform-uuid
attempt() {
    rc=0
    "$vm" boot-darwin "$tmp/lower" --upper "$tmp/$1" --control "$tmp/ctl" >"$tmp/log" 2>&1 || rc=$?
    if [ "$rc" != 125 ] || ! grep -Fq "$2" "$tmp/log"; then
        cat "$tmp/log" >&2
        exit 1
    fi
}
platform() {
    attempt "$1" "cannot run /sbin/launchd"
    /usr/bin/xattr -px "$attr" "$tmp/$1" | tr -d '[:space:]'
}
first=$(platform a)
test "${#first}" = 32
again=$(platform a)
other=$(platform b)
test "${#other}" = 32
test "$first" = "$again"
test "$first" != "$other"
if /usr/bin/xattr -p "$attr" "$tmp/lower" >/dev/null 2>&1; then exit 1; fi
for slot in org.vmia.darwin.vp-keystore org.vmia.darwin.vp-credential-manager; do
    /usr/bin/xattr -w "$slot" invalid "$tmp/b"
    attempt b "configure Darwin platform"
    test "$(/usr/bin/xattr -p "$slot" "$tmp/b")" = invalid
    /usr/bin/xattr -d "$slot" "$tmp/b"
    test "$(platform b)" = "$other"
done
for invalid in short 0000000000000000 00000000000000000; do
    /usr/bin/xattr -w "$attr" "$invalid" "$tmp/a"
    attempt a "configure Darwin platform"
    test "$(/usr/bin/xattr -p "$attr" "$tmp/a")" = "$invalid"
done
echo "Darwin platform persistence, isolation and corrupt metadata checks passed"
