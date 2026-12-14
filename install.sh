#!/bin/sh
# Install vmia from a release, without root and without a build.
#
#   curl -fsSL https://play.wisp.me/install.sh | sh
#   curl -fsSL https://play.wisp.me/install.sh | sh -s -- --version v0.1.0 --prefix "$HOME/opt"
#   curl -fsSL https://play.wisp.me/install.sh | sh -s -- --restore https://play.wisp.me/s/ID
#
# Options:
#   --version TAG    a release tag (default: the newest release, from the redirect of GitHub's
#                    https://github.com/REPO/releases/latest; no GitHub API call), or nightly: the
#                    prerelease built from main each night whose suites passed, from GitHub alone
#                    (never the default)
#   --prefix DIR     install into DIR/lib/vmia, with DIR/bin/vmia a link to it (default: ~/.local)
#   --repo OWNER/REPO  another GitHub repository whose releases to use (default: REPO below,
#                    beordle/vmia)
#   --from DIR|URL   take the archives and SHA256SUMS.txt from this directory or https URL
#                    instead of a release (a local directory is the release workflow's own test of
#                    this script)
#   --target TARGET  the archive to install (default: this machine's: linux-x86_64,
#                    linux-aarch64 or macos-arm64, whose universal vmia is Apple Silicon's and
#                    Intel's)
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
# Where the files come from: the release's archives and SHA256SUMS.txt from the wisp.me download
# mirror (MIRROR below, which the release workflow fills after it publishes on GitHub), else from
# the GitHub Release itself: a mirror without the version, or with only part of it, is passed over.
# The nightly is not mirrored (the mirror's files never change; the nightly's do every night). The archive must match its line in that SHA256SUMS.txt, or nothing is
# installed. Nothing is sent anywhere but the downloads themselves. Design:
# runtime/refactor/51-release.md, section 3.
#
# The whole script is the function main, called on its last line: a download cut short runs
# nothing.

# The GitHub repository the releases come from (https://github.com/beordle/vmia): the one place
# this script names it; --repo overrides it. It is also named in install.ps1,
# runtime/embed/package.json (repository.url, which npm-publish.yml checks),
# runtime/tools/release_artifact.sh (source_docs), tests/release/verify_archive.py, the npm trusted
# publisher in RELEASE_SUPPORT.md, and .github/CODEOWNERS: a rename changes them all.
REPO=beordle/vmia
# The download mirror: MIRROR/TAG/FILE (runtime/embed/web/cloudflare/downloads/).
MIRROR=https://wisp.me/downloads

usage() {
    printf '%s\n' 'usage: install.sh [--version TAG] [--prefix DIR] [--repo OWNER/REPO] [--from DIR|URL] [--target TARGET]' \
        '                  [--restore URL [--yes]] [--dry-run]' \
        'Installs vmia into PREFIX/lib/vmia (default ~/.local), linked as PREFIX/bin/vmia.'
}

fail() {
    printf 'vmia install: %s\n' "$*" >&2
    exit 1
}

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

# The tag of REPO's newest release: where https://github.com/REPO/releases/latest redirects to,
# .../releases/tag/TAG. A plain web request, not GitHub's API (whose unauthenticated limit is 60
# requests an hour per address). GitHub's "latest" is the newest release that is not marked a
# prerelease; the release workflow publishes each one so (release.yml, publish-github).
latest_tag() {
    url=https://github.com/$REPO/releases/latest
    if command -v curl >/dev/null 2>&1; then
        location=$(curl --proto '=https' --tlsv1.2 -fsS --retry 3 -o /dev/null -w '%{redirect_url}' "$url") ||
            fail "cannot reach $url"
    elif command -v wget >/dev/null 2>&1; then
        # wget exits non-zero on the redirect it is told not to follow: the headers are the answer.
        location=$(wget --https-only --max-redirect=0 -S -O /dev/null "$url" 2>&1 |
            awk 'tolower($1) == "location:" { print $2 }' | tr -d '\r' | tail -n 1)
    else
        fail 'curl or wget is needed'
    fi
    case "$location" in
        https://github.com/*/releases/tag/?*) tag=${location##*/releases/tag/} ;;
        *) fail "$REPO has no release yet ($url leads to ${location:-nothing})" ;;
    esac
    case "$tag" in
        v[0-9]*) ;;
        *) fail "unexpected release tag from GitHub: $tag" ;;
    esac
    case "$tag" in *[!A-Za-z0-9._-]*) fail "unexpected release tag from GitHub: $tag" ;; esac
    printf '%s\n' "$tag"
}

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

# get_from BASE NAME: the release's file NAME from BASE (an https URL or a directory) into $work.
get_from() {
    case "$1" in
        https://*) fetch "$1/$2" "$work/$2" 2>/dev/null ;;
        *) [ -f "$1/$2" ] && cp "$1/$2" "$work/$2" ;;
    esac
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

    # The places to take the release from, in order, separated by spaces.
    case "$from" in
        '')
            if [ -z "$version" ]; then
                version=$(latest_tag)
            fi
            case "$version" in
                nightly) bases="https://github.com/$REPO/releases/download/nightly" ;;
                *) bases="$MIRROR/$version https://github.com/$REPO/releases/download/$version" ;;
            esac
            ;;
        https://*) bases=${from%/} ;;
        *://*) fail "--from takes a directory or an https URL: $from" ;;
        *)
            [ -d "$from" ] || fail "no such directory: $from"
            bases=$(CDPATH= cd -- "$from" && pwd)
            case "$bases" in *' '*) fail "--from: a directory whose path has no spaces, please: $bases" ;; esac
            ;;
    esac

    # The first place that has both files. A checksum that does not match is a refusal, not a
    # reason to try the next place.
    base=
    for candidate in $bases; do
        rm -f "$work/SHA256SUMS.txt" "$work/$archive"
        if get_from "$candidate" SHA256SUMS.txt && get_from "$candidate" "$archive"; then
            base=$candidate
            break
        fi
        printf 'vmia install: %s has no %s or SHA256SUMS.txt\n' "$candidate" "$archive" >&2
    done
    [ -n "$base" ] || fail "cannot download $archive"
    printf 'vmia install: %s from %s\n' "$archive" "$base"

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
    if [ "$version" = nightly ]; then
        printf '%s\n' 'vmia install: this is the nightly prerelease, built from main; run the installer again without' \
            '--version for the newest release.'
    fi
    if [ "$target" = "$host" ]; then
        "$vmia" --version >/dev/null || fail "the installed vmia does not run on this machine"
    fi
    case "$target" in
        macos-*)
            printf '%s\n' 'vmia install: the macOS build is compiled only: cross-built on Linux, run by the project only' \
                'on GitHub'"'"'s hosted macOS runners (virtual machines), not yet on a Mac of a user'"'"'s own. Its one' \
                'vmia runs AArch64 Linux programs on Apple Silicon, and x86-64 ones (and the browser page'"'"'s' \
                'snapshots) with its x86-64 part: under Rosetta on Apple Silicon' \
                '(softwareupdate --install-rosetta --agree-to-license), natively on an Intel Mac.' \
                'It has no window (--gui) and no GPU (--gpu). Please report what you find.'
            ;;
    esac
}

# What to type next, with the full path: PREFIX/bin is often not on PATH (~/.local/bin is not, on
# many systems, until the next login).
next_steps() {
    on_path=0
    case ":${PATH:-}:" in *":$prefix/bin:"*) on_path=1 ;; esac
    case "$target" in
        linux-x86_64)
            printf '\nNext, to go on with a session saved with "Download file" on play.wisp.me:\n'
            printf '  %s restore ~/Downloads/session.vmia-snap\n' "$vmia"
            printf 'or for a shell in Alpine Linux (the first run downloads it):\n'
            printf '  %s shell\n' "$vmia"
            ;;
        linux-*)
            printf '\nNext, for a shell in Alpine Linux (the first run downloads it):\n'
            printf '  %s shell\n' "$vmia"
            ;;
        macos-*)
            # The guest this Mac runs without Rosetta: AArch64 on Apple Silicon, x86-64 on Intel.
            arch=x86_64
            if [ "$target" = macos-arm64 ] && { [ "$(uname -m)" = arm64 ] ||
                    [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || echo 0)" = 1 ]; }; then
                arch=aarch64
            fi
            printf '\nNext, with an Alpine Linux root for the guest:\n'
            printf '  curl -fsSLO https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/%s/alpine-minirootfs-3.21.3-%s.tar.gz\n' "$arch" "$arch"
            printf '  mkdir alpine && tar -xzf alpine-minirootfs-3.21.3-%s.tar.gz -C alpine\n' "$arch"
            printf '  %s run --root "$PWD/alpine" /bin/busybox uname -a\n' "$vmia"
            ;;
    esac
    if [ "$on_path" = 0 ]; then
        case "${SHELL:-}" in
            */zsh) rc='~/.zshrc' ;;
            */bash) rc='~/.bashrc' ;;
            *) rc='~/.profile' ;;
        esac
        case "${SHELL:-}" in
            */fish)
                printf '\n%s is not on your PATH. To type just vmia, run once:\n  fish_add_path %s\n' \
                    "$prefix/bin" "$prefix/bin"
                ;;
            *)
                printf '\n%s is not on your PATH. To type just vmia, add this line to %s and open a new terminal:\n' \
                    "$prefix/bin" "$rc"
                # The line is for the user's file, so $PATH stays a word for their shell to expand.
                # shellcheck disable=SC2016
                printf '  export PATH="%s:$PATH"\n' "$prefix/bin"
                ;;
        esac
    fi
}

main() {
    set -eu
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
        ''|nightly|v[0-9]*.*[0-9]*) ;;
        *) fail "not a release tag: $version (one looks like v0.1.0 or v0.1.0-alpha.1, or is nightly)" ;;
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
            # One archive, whose vmia is universal (arm64 and x86_64): an Intel Mac runs its x86_64
            # part. A shell under Rosetta on Apple Silicon says x86_64 too.
            host=macos-arm64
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

    work=$(mktemp -d 2>/dev/null || mktemp -d -t vmia-install)
    trap 'rm -rf "$work"' EXIT
    trap 'exit 1' HUP INT TERM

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
    next_steps
}

main "$@"
