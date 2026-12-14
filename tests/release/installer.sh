#!/bin/sh
# The one-line installer (install.sh at the repository's root, refactor/49-release.md) against a
# release directory: the archives and SHA256SUMS.txt the release workflow publishes. Installs this
# machine's archive into a temporary prefix, checks the installed vmia's version, reinstalls over
# it, and sees a tampered archive and a missing checksum line refused with nothing installed.
#
#   sh tests/release/installer.sh RELEASE_DIR VERSION COMMIT
set -eu
dir=$(CDPATH= cd -- "${1:?usage: installer.sh RELEASE_DIR VERSION COMMIT}" && pwd)
version=${2:?expected the release version}
commit=${3:?expected the release commit}
installer=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)/install.sh
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM
fail() { printf 'installer: %s\n' "$*" >&2; exit 1; }

sh "$installer" --from "$dir" --prefix "$work/p" --dry-run >"$work/log" || fail "dry run: $(cat "$work/log")"
[ ! -e "$work/p" ] || fail 'the dry run installed something'
sh "$installer" --from "$dir" --prefix "$work/p" >"$work/log" || fail "install: $(cat "$work/log")"
[ "$("$work/p/bin/vmia" --version)" = "vmia $version ($commit)" ] || fail "installed: $("$work/p/bin/vmia" --version)"
sh "$installer" --from "$dir" --prefix "$work/p" >"$work/log" || fail "reinstall: $(cat "$work/log")"
"$work/p/bin/vmia" --version >/dev/null

# A release directory whose archive is not the one SHA256SUMS.txt names, then one without its line.
archive=$(sed -n 's/^vmia install: \(vmia-[a-z0-9_-]*\.tar\.gz\) from .*/\1/p' "$work/log")
[ -n "$archive" ] || fail "which archive: $(cat "$work/log")"
mkdir "$work/bad"
cp "$dir/SHA256SUMS.txt" "$work/bad/"
cp "$dir/$archive" "$work/bad/"
printf 'x' >>"$work/bad/$archive"
if sh "$installer" --from "$work/bad" --prefix "$work/q" >"$work/log" 2>&1; then fail 'a tampered archive was installed'; fi
grep -q 'checksum mismatch' "$work/log" || fail "tampered: $(cat "$work/log")"
cp "$dir/$archive" "$work/bad/"
grep -v " $archive\$" "$dir/SHA256SUMS.txt" >"$work/bad/SHA256SUMS.txt" || true
if sh "$installer" --from "$work/bad" --prefix "$work/q" >"$work/log" 2>&1; then fail 'an archive without a checksum was installed'; fi
grep -q 'has no line' "$work/log" || fail "no line: $(cat "$work/log")"
[ ! -e "$work/q" ] || fail 'a refused install left files behind'

# --restore URL: https only; the host and the warning first; no terminal and no --yes is a
# refusal before anything is downloaded; with --yes (here a dry run) the vmia already in the prefix
# restores the URL itself, with --yes so that it does not ask again.
url=https://snapshots.example/s/abc
if sh "$installer" --from "$dir" --prefix "$work/q" --restore http://snapshots.example/s/abc --dry-run \
        >"$work/log" 2>&1; then fail 'an http snapshot URL was taken'; fi
grep -q 'takes an https URL' "$work/log" || fail "http URL: $(cat "$work/log")"
if command -v setsid >/dev/null 2>&1; then
    if setsid sh "$installer" --from "$dir" --prefix "$work/q" --restore "$url" </dev/null >"$work/log" 2>&1; then
        fail 'restored without a terminal or --yes'
    fi
    grep -q 'comes from snapshots.example' "$work/log" && grep -q "with your account's permissions" "$work/log" &&
        grep -q 'no terminal to ask on' "$work/log" || fail "no terminal: $(cat "$work/log")"
    [ ! -e "$work/q" ] || fail 'a refused restore installed vmia'
else
    echo 'installer: no setsid: the refusal without a terminal is not checked'
fi
sh "$installer" --from "$dir" --prefix "$work/p" --restore "$url" --yes --dry-run >"$work/log" 2>&1 ||
    fail "restore dry run: $(cat "$work/log")"
grep -q "using $work/p/bin/vmia" "$work/log" && grep -q "running: $work/p/bin/vmia restore --yes $url" "$work/log" ||
    fail "restore dry run: $(cat "$work/log")"
echo "installer: $archive installed, reinstalled, a tampered and an unlisted archive refused; --restore checked"
