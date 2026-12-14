#!/bin/sh
# Install vmia from a GitHub Release, without root and without a build.
#
#   curl -fsSL https://play.wisp.me/install.sh | sh
#   curl -fsSL https://play.wisp.me/install.sh | sh -s -- --version v0.1.0 --prefix "$HOME/opt"
#   curl -fsSL https://play.wisp.me/install.sh | sh -s -- --restore https://play.wisp.me/s/ID
#
# Options:
#   --version TAG    a release tag (default: the newest release, prereleases included)
#   --prefix DIR     install into DIR/lib/vmia, with DIR/bin/vmia a link to it (default: ~/.local)
#   --repo OWNER/NAME  the GitHub repository whose releases to use (default: REPO below)
#   --from DIR|URL   take the archives and SHA256SUMS.txt from this directory or https URL
#                    instead of a GitHub Release (a local directory is the release workflow's
#                    own test of this script)
#   --target TARGET  the archive to install (default: this machine's: linux-x86_64,
#                    linux-aarch64 or macos-arm64)
#   --restore URL    then run `vmia restore URL` on this terminal (a snapshot saved by the browser
#                    page; https only). It names the URL's host, warns that the snapshot's program
#                    runs with your account's permissions, and asks (y/N) on the terminal; with
#                    no terminal it refuses. A vmia already on PATH or in PREFIX/bin is used as it
#                    is, when it is TAG's (--version) or no TAG was given; otherwise one is
#                    installed first
#   --yes            restore without asking
#   --dry-run        download and check the archive, say where it would go and what it would run,
#                    install and run nothing
#
# The archive must match its line in the release's SHA256SUMS.txt, or nothing is installed. Nothing
# is sent anywhere but the downloads themselves. Design: runtime/refactor/51-release.md.
set -eu

# The repository the releases come from: the one place it is named.
REPO=beordle/vmia

usage() {
    printf '%s\n' 'usage: install.sh [--version TAG] [--prefix DIR] [--repo OWNER/NAME] [--from DIR|URL] [--target TARGET]' \
        '                  [--restore URL [--yes]] [--dry-run]' \
        'Installs vmia from a GitHub Release into PREFIX/lib/vmia (default ~/.local), linked as PREFIX/bin/vmia.'
}
fail() {
    printf 'vmia install: %s\n' "$*" >&2
    exit 1
}

version=
prefix=${HOME:?HOME is not set}/.local
from=
target=
restore=
yes=0
dry_run=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --version|--prefix|--repo|--from|--target|--restore)
            [ "$#" -ge 2 ] || fail "$1 needs a value"
            case "$1" in
                --version) version=$2 ;;
                --prefix) prefix=$2 ;;
                --repo) REPO=$2 ;;
                --from) from=$2 ;;
                --target) target=$2 ;;
                --restore) restore=$2 ;;
            esac
            shift 2
            ;;
        --dry-run) dry_run=1; shift ;;
        --yes) yes=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done
case "$REPO" in
    */*/*|/*|*/|*[!A-Za-z0-9._/-]*|'') fail "not a GitHub repository: $REPO" ;;
    */*) ;;
    *) fail "not a GitHub repository: $REPO" ;;
esac
case "$version" in
    ''|v[0-9]*.*[0-9]*) ;;
    *) fail "not a release tag: $version (one looks like v0.1.0 or v0.1.0-alpha.1)" ;;
esac
case "$version" in *[!A-Za-z0-9._-]*) fail "not a release tag: $version" ;; esac
# The snapshot's URL: https only, and no characters a shell or a terminal would read as anything
# but the URL.
case "$restore" in
    '') ;;
    *[!A-Za-z0-9._~:/?#@\&+,=%-]*) fail "not a URL this script restores: $restore" ;;
    https://?*) ;;
    *) fail "--restore takes an https URL: $restore" ;;
esac
if [ -n "$restore" ]; then
    # The same rule as vmia restore's own (runtime/refactor/31-cli.md, section 5.3), asked before
    # anything is downloaded: name the host, warn, and ask on the terminal, which under
    # `curl ... | sh` is /dev/tty, not this shell's input.
    restore_host=${restore#https://}
    restore_host=${restore_host%%[/?#]*}
    restore_host=${restore_host##*@}
    printf 'vmia install: the snapshot comes from %s\n' "$restore_host"
    printf '%s\n' "vmia install: this runs a program from a snapshot with your account's permissions; only restore snapshots you made or trust"
    if [ "$yes" = 0 ] && [ "$dry_run" = 0 ]; then
        (: </dev/tty) 2>/dev/null || fail 'no terminal to ask on; give --yes to restore it'
        printf 'Restore it? [y/N] ' >/dev/tty
        answer=
        read -r answer </dev/tty || answer=
        case "$answer" in
            y|Y|yes|YES|Yes) ;;
            *) fail 'not restored' ;;
        esac
    fi
fi

# This machine's archive.
host=
case "$(uname -s):$(uname -m)" in
    Linux:x86_64|Linux:amd64) host=linux-x86_64 ;;
    Linux:aarch64|Linux:arm64) host=linux-aarch64 ;;
    Darwin:arm64) host=macos-arm64 ;;
    Darwin:x86_64)
        # A shell under Rosetta on Apple Silicon says x86_64 too.
        if [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || echo 0)" = 1 ]; then host=macos-arm64; fi
        ;;
esac
if [ -z "$target" ]; then
    [ -n "$host" ] || fail "no vmia build for $(uname -s) $(uname -m); on Windows use install.ps1"
    target=$host
fi
case "$target" in
    linux-x86_64|linux-aarch64|macos-arm64|macos-rosetta-x86_64) ;;
    *) fail "not a target this script installs: $target" ;;
esac
archive=vmia-$target.tar.gz

need() { command -v "$1" >/dev/null 2>&1 || fail "$1 is needed"; }

# fetch URL FILE: https only, never a redirect to plain http.
fetch() {
    if command -v curl >/dev/null 2>&1; then
        curl --proto '=https' --tlsv1.2 -fsSL --retry 3 -o "$2" "$1"
    elif command -v wget >/dev/null 2>&1; then
        wget --https-only -q -O "$2" "$1"
    else
        fail 'curl or wget is needed'
    fi
}

work=$(mktemp -d 2>/dev/null || mktemp -d -t vmia-install)
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

# A vmia that is already there, for --restore: on PATH or in PREFIX/bin, and TAG's when --version
# names one. Its path, or nothing.
present() {
    for candidate in "$(command -v vmia 2>/dev/null || true)" "$prefix/bin/vmia"; do
        [ -n "$candidate" ] && [ -x "$candidate" ] || continue
        line=$("$candidate" --version 2>/dev/null) || continue
        # One older than restore's --yes cannot run what follows.
        if "$candidate" restore --yes 2>&1 | grep -q 'does not take'; then continue; fi
        case "$line" in
            "vmia $version "*|"vmia $version") printf '%s\n' "$candidate"; return 0 ;;
            "vmia "*) [ -z "$version" ] && { printf '%s\n' "$candidate"; return 0; } ;;
        esac
    done
    return 0
}

# Downloads, checks and installs the archive; sets vmia to the command it installed.
install_vmia() {
    need tar
    if command -v sha256sum >/dev/null 2>&1; then
        sha256() { sha256sum "$1" | cut -d' ' -f1; }
    elif command -v shasum >/dev/null 2>&1; then
        sha256() { shasum -a 256 "$1" | cut -d' ' -f1; }
    elif command -v openssl >/dev/null 2>&1; then
        sha256() { openssl dgst -sha256 "$1" | sed 's/.*= *//'; }
    else
        fail 'sha256sum, shasum or openssl is needed to check the download'
    fi

    # get NAME: the release's file NAME into $work.
    case "$from" in
        '')
            if [ -z "$version" ]; then
                # /releases/latest skips prereleases, and every Alpha release is one: ask for the newest.
                fetch "https://api.github.com/repos/$REPO/releases?per_page=1" "$work/releases.json" ||
                    fail "cannot list the releases of $REPO"
                version=$(sed -n 's/^ *"tag_name": *"\([^"]*\)".*/\1/p' "$work/releases.json" | head -n 1)
                case "$version" in
                    v[0-9]*) ;;
                    *) fail "$REPO has no release yet" ;;
                esac
                case "$version" in *[!A-Za-z0-9._-]*) fail "unexpected release tag from GitHub: $version" ;; esac
            fi
            base=https://github.com/$REPO/releases/download/$version
            get() { fetch "$base/$1" "$work/$1" || fail "cannot download $base/$1"; }
            ;;
        https://*)
            base=${from%/}
            get() { fetch "$base/$1" "$work/$1" || fail "cannot download $base/$1"; }
            ;;
        *://*) fail "--from takes a directory or an https URL: $from" ;;
        *)
            [ -d "$from" ] || fail "no such directory: $from"
            base=$(CDPATH= cd -- "$from" && pwd)
            get() { [ -f "$base/$1" ] || fail "$base has no $1"; cp "$base/$1" "$work/$1"; }
            ;;
    esac

    printf 'vmia install: %s from %s\n' "$archive" "$base"
    get SHA256SUMS.txt
    get "$archive"
    expected=$(awk -v name="$archive" '$2 == name || $2 == "*" name { print $1 }' "$work/SHA256SUMS.txt")
    case "$expected" in
        '') fail "SHA256SUMS.txt has no line for $archive" ;;
        *[!0-9a-f]*) fail "SHA256SUMS.txt has more than one line, or a malformed one, for $archive" ;;
    esac
    [ "${#expected}" -eq 64 ] || fail "SHA256SUMS.txt has a malformed line for $archive"
    actual=$(sha256 "$work/$archive")
    if [ "$actual" != "$expected" ]; then
        fail "checksum mismatch for $archive: expected $expected, got $actual; nothing was installed"
    fi

    mkdir "$work/x"
    tar -xzf "$work/$archive" -C "$work/x"
    package=$work/x/vmia-$target
    [ -f "$package/vmia" ] && [ -f "$package/BUILD-INFO" ] || fail "$archive does not hold vmia-$target/vmia"

    if [ "$dry_run" = 1 ]; then
        printf 'vmia install: %s checked; --dry-run: would install it in %s/lib/vmia, run as %s/bin/vmia\n' \
            "$(cat "$package/BUILD-INFO")" "$prefix" "$prefix"
        vmia=$prefix/bin/vmia
        return 0
    fi

    # Replace the previous installation as one step: a new directory beside it, then the renames.
    mkdir -p "$prefix/lib" "$prefix/bin"
    prefix=$(CDPATH= cd -- "$prefix" && pwd)
    dest=$prefix/lib/vmia
    rm -rf "$dest.new" "$dest.old"
    mv "$package" "$dest.new"
    if [ -e "$dest" ] || [ -L "$dest" ]; then mv "$dest" "$dest.old"; fi
    mv "$dest.new" "$dest"
    rm -rf "$dest.old"
    if [ -e "$prefix/bin/vmia" ] && [ ! -L "$prefix/bin/vmia" ]; then
        printf 'vmia install: replacing %s, which was not a link of this installer\n' "$prefix/bin/vmia"
    fi
    rm -f "$prefix/bin/vmia"
    ln -s ../lib/vmia/vmia "$prefix/bin/vmia"
    vmia=$prefix/bin/vmia

    printf 'vmia install: %s installed in %s, run as %s\n' "$(cat "$dest/BUILD-INFO")" "$dest" "$vmia"
    if [ "$target" = "$host" ]; then
        "$vmia" --version >/dev/null || fail "the installed vmia does not run on this machine"
    fi
    if grep -q 'cross-compiled on Linux' "$dest/README.md" 2>/dev/null; then
        printf '%s\n' 'vmia install: this macOS build was cross-compiled on Linux and has not been run on a Mac by' \
            'the project yet (compiled only); it has no window (--gui) and no GPU (--gpu). Please report what you find.'
    fi
}

vmia=
if [ -n "$restore" ]; then vmia=$(present); fi
if [ -n "$vmia" ]; then
    printf 'vmia install: using %s (%s)\n' "$vmia" "$("$vmia" --version)"
else
    install_vmia
fi

if [ -n "$restore" ]; then
    # Asked above: vmia restore does not ask again.
    printf 'vmia install: running: %s restore --yes %s\n' "$vmia" "$restore"
    if [ "$dry_run" = 1 ]; then
        printf '%s\n' 'vmia install: --dry-run: nothing was run'
        exit 0
    fi
    # With `curl ... | sh` this shell's input is the pipe: the restored program gets the terminal.
    status=0
    if [ ! -t 0 ] && (: </dev/tty) 2>/dev/null; then
        "$vmia" restore --yes "$restore" </dev/tty || status=$?
    else
        "$vmia" restore --yes "$restore" || status=$?
    fi
    exit "$status"
fi

[ "$dry_run" = 0 ] || exit 0
case ":${PATH:-}:" in
    *":$prefix/bin:"*) vmia=vmia ;;
    *)
        printf '\n%s is not on your PATH. Add it, for example:\n  export PATH="%s:$PATH"\n' "$prefix/bin" "$prefix/bin"
        ;;
esac
case "$target" in
    linux-*)
        printf '\nTry it (the first run downloads Alpine Linux, about 3 MB, and checks its SHA-256):\n  %s shell -- uname -a\n' "$vmia"
        ;;
    macos-*)
        arch=aarch64
        [ "$target" = macos-arm64 ] || arch=x86_64
        printf '\nTry it with an Alpine Linux root for the guest:\n'
        printf '  curl -fsSLO https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/%s/alpine-minirootfs-3.21.3-%s.tar.gz\n' "$arch" "$arch"
        printf '  mkdir alpine && tar -xzf alpine-minirootfs-3.21.3-%s.tar.gz -C alpine\n' "$arch"
        printf '  %s run --root "$PWD/alpine" /bin/busybox uname -a\n' "$vmia"
        ;;
esac
