#!/bin/sh
# The one-line installer (install.sh at the repository's root, refactor/51-release.md) against a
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

# A download cut short runs nothing: the script is one function, called on its last line.
size=$(wc -c <"$installer")
for cut in 200 2000 $((size / 2)) $((size - 12)); do
    head -c "$cut" "$installer" | HOME="$work/cut" sh >/dev/null 2>&1 || :
    [ ! -e "$work/cut" ] || fail "install.sh cut after $cut of $size bytes ran"
done

sh "$installer" --from "$dir" --prefix "$work/p" --dry-run >"$work/log" || fail "dry run: $(cat "$work/log")"
[ ! -e "$work/p" ] || fail 'the dry run installed something'
PATH=/usr/bin:/bin sh "$installer" --from "$dir" --prefix "$work/p" >"$work/log" || fail "install: $(cat "$work/log")"
[ "$("$work/p/bin/vmia" --version)" = "vmia $version ($commit)" ] || fail "installed: $("$work/p/bin/vmia" --version)"
# Off PATH, the next command is given with the full path, and how to put it on PATH.
grep -q "^  $work/p/bin/vmia " "$work/log" && grep -q "$work/p/bin is not on your PATH" "$work/log" &&
    grep -qF "export PATH=\"$work/p/bin:\$PATH\"" "$work/log" || fail "next steps: $(cat "$work/log")"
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
# Without --from: the newest release's tag from the redirect of github.com/REPO/releases/latest
# (no API), the files from the wisp.me mirror, else from the GitHub Release. A curl on PATH stands
# for the network: the mirror has the release's SHA256SUMS.txt but not its archive (an upload cut
# short), GitHub has the release directory as release v0.0.0-test and as the nightly prerelease.
tag=v0.0.0-test
mkdir "$work/net"
cat >"$work/net/curl" <<EOF
#!/bin/sh
out= format= url=
while [ "\$#" -gt 0 ]; do
    case "\$1" in
        -o) out=\$2; shift ;;
        -w) format=\$2; shift ;;
        --proto|--retry) shift ;;
        -*) ;;
        *) url=\$1 ;;
    esac
    shift
done
printf '%s\n' "\$url" >>"$work/net/log"
case "\$url" in
    https://github.com/test/vmia/releases/latest)
        [ "\$format" = '%{redirect_url}' ] || exit 2
        printf 'https://github.com/test/vmia/releases/tag/$tag' ;;
    https://github.com/test/vmia/releases/download/$tag/*|https://github.com/test/vmia/releases/download/nightly/*)
        cp "$dir/\${url##*/}" "\$out" ;;
    https://wisp.me/downloads/$tag/SHA256SUMS.txt) cp "$dir/SHA256SUMS.txt" "\$out" ;;
    *) exit 22 ;;
esac
EOF
chmod +x "$work/net/curl"
# Without --repo the releases are beordle/vmia's (here GitHub has none: the network refuses).
if PATH="$work/net:$PATH" sh "$installer" --prefix "$work/r" --dry-run >"$work/log" 2>&1; then
    fail 'installed without a release'
fi
grep -q '^https://github.com/beordle/vmia/releases/latest$' "$work/net/log" ||
    fail "default repository: $(cat "$work/log" "$work/net/log")"
rm -f "$work/net/log"
# --repo takes OWNER/REPO and nothing else, refused before any download.
for repo in vmia beordle/vmia/x /vmia beordle/ 'beordle/v mia' 'beordle/vmia;x'; do
    if PATH="$work/net:$PATH" sh "$installer" --repo "$repo" --prefix "$work/r" --dry-run >"$work/log" 2>&1; then
        fail "--repo $repo was taken"
    fi
    grep -q 'not a GitHub repository' "$work/log" || fail "--repo $repo: $(cat "$work/log")"
done
[ ! -e "$work/net/log" ] || fail "a refused --repo asked the network: $(cat "$work/net/log")"
[ ! -e "$work/r" ] || fail 'a refused install left files behind'
PATH="$work/net:$PATH" sh "$installer" --repo test/vmia --prefix "$work/r" >"$work/log" 2>&1 ||
    fail "latest: $(cat "$work/log")"
[ "$("$work/r/bin/vmia" --version)" = "vmia $version ($commit)" ] || fail "latest installed: $("$work/r/bin/vmia" --version)"
grep -q "^https://wisp.me/downloads/$tag/SHA256SUMS.txt\$" "$work/net/log" &&
    grep -q "from https://github.com/test/vmia/releases/download/$tag\$" "$work/log" &&
    ! grep -q 'api.github.com' "$work/net/log" || fail "latest: $(cat "$work/log" "$work/net/log")"
# --version nightly: the prerelease from GitHub alone, never the mirror (whose files do not change)
# and never asked for the newest release. A name that is neither a tag nor nightly is refused.
rm -f "$work/net/log"
PATH="$work/net:$PATH" sh "$installer" --repo test/vmia --version nightly --prefix "$work/n" >"$work/log" 2>&1 ||
    fail "nightly: $(cat "$work/log")"
[ "$("$work/n/bin/vmia" --version)" = "vmia $version ($commit)" ] || fail "nightly installed: $("$work/n/bin/vmia" --version)"
grep -q "from https://github.com/test/vmia/releases/download/nightly\$" "$work/log" &&
    grep -q 'nightly prerelease' "$work/log" &&
    ! grep -q -e 'wisp.me' -e 'releases/latest' "$work/net/log" || fail "nightly: $(cat "$work/log" "$work/net/log")"
for bad in Nightly latest nightly-1 0.1.0; do
    if PATH="$work/net:$PATH" sh "$installer" --repo test/vmia --version "$bad" --prefix "$work/z" >"$work/log" 2>&1; then
        fail "--version $bad was taken"
    fi
    grep -q 'not a release tag' "$work/log" || fail "--version $bad: $(cat "$work/log")"
done

echo "installer: $archive installed, reinstalled, a tampered and an unlisted archive refused; --restore," \
    "a cut download, the default repository, --repo's validation, the newest release (a partial mirror, then GitHub)" \
    "and the nightly (GitHub alone) checked"
