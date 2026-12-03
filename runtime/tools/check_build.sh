#!/bin/sh
# Build checks that run on any Linux machine. Every refactoring step must pass them.
#
#   sh runtime/tools/check_build.sh [--only A,B,...] [OUT_DIR]
#
# A  core/ compiles with the host C compiler (Linux)
# B  core/, display/, arch/aarch64/ and macos/ compile for aarch64-macos (zig)
# C  Windows x64 shadow worker links (zig)
# D  Windows ARM64 worker links (zig)
# F  Windows x64 static-profile worker (windows/build.py) links (zig)
# G  macOS worker and launcher link (zig; unsigned, catches missing symbols)
# H  macOS worker compiles with every build-time profile option of the native engine (zig)
# E  core/ unit tests build and pass (host C compiler)
# W  Windows host layer tests (tests/windows) build (zig); tests/windows/run.sh also runs them under Wine
# X  x86-64 and aarch64 translator (arch/*/) unit tests build and pass (host C compiler; x86-64
#    Linux host, skipped on other machines)
# L  Linux x86-64 worker builds and runs guest programs with each engine (x86-64 Linux host; zig builds
#    the guest programs). Skipped on other machines.
# S  Windows x64 shadow worker runs the guest smoke test under wine (tools/wine_smoke.sh), with
#    the failures tests/windows/smoke_expected_failures.txt lists. Skipped where wine is missing.
# N  Windows x64 shadow worker sends guest sockets through a SOCKS5 server under wine
#    (tests/net/run.sh; L runs the same cases with the Linux worker). Skipped where wine or
#    python3 is missing.
# M  External conformance suites (tests/external): the vendored trees match their UPSTREAM digests,
#    and the smoke subsets of LTP and gVisor, built with zig, run on x86-64 linux-native (the
#    oracle), the Linux worker (aot and shadow) and, where wine is present, the Windows x64 worker
#    under wine, against the expectation files; the smoke subsets also build for aarch64. Needs an
#    x86-64 Linux host and python3; skipped on other machines. Builds and the native results are
#    kept in OUT_DIR/M, so a rerun with the same OUT_DIR is faster.
#
# Environment:
#   ZIG        zig executable (default: zig on PATH). Version 0.15.2 is known to work:
#                pip download ziglang==0.15.2 -d "$tmp/whl" --no-deps
#                pip install --target "$tmp/zigpkg" "$tmp"/whl/*.whl
#   CC         host C compiler for checks A, E, X and L (default: cc)
#   MACOS_SDK  path to a macOS SDK; when unset, check B uses the declaration stubs in
#              tools/macos-sdk-stubs for the few SDK headers zig does not ship
#   WINE       wine executable for checks S, N and M (default: wine on PATH); WINEPREFIX as for wine
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
only=ABCDEFGHWXLSNM
while [ "$#" -gt 0 ]; do
    case "$1" in
        --only) only=$(printf '%s' "$2" | tr -d ', '); shift 2 ;;
        -h|--help) sed -n '2,38p' "$0"; exit 0 ;;
        -*) printf 'unknown option: %s\n' "$1" >&2; exit 2 ;;
        *) break ;;
    esac
done
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)
zig=${ZIG:-zig}
cc=${CC:-cc}
failed=

. "$runtime/tools/sources.sh"

want() { case "$only" in *"$1"*) return 0 ;; esac; return 1; }
pass() { printf 'check %s: ok\n' "$1"; }
skip() { printf 'check %s: skipped (%s)\n' "$1" "$2"; }
fail() { printf 'check %s: FAILED (%s)\n' "$1" "$2"; failed="$failed $1"; }
need_zig() {
    if ! command -v "$zig" >/dev/null 2>&1; then
        fail "$1" "zig not found; set ZIG"
        return 1
    fi
}

# Files that cannot compile in a check yet, with the reason. Each entry is
# "check:path:reason". Remove an entry in the commit that fixes it.
known_failures='
'

known() { # check path -> prints reason or nothing
    printf '%s\n' "$known_failures" | awk -F: -v c="$1" -v p="$2" '$1 == c && $2 == p { sub(/^[^:]*:[^:]*:/, ""); print }'
}

# compile_each CHECK LOG_DIR COMMAND... -- FILES : compile each file separately so one
# failure does not hide the others; known failures are reported but tolerated.
compile_each() {
    check=$1; dir=$2; shift 2
    mkdir -p "$dir"
    errors=0
    for file in $files; do
        rel=${file#"$runtime"/}
        log="$dir/$(printf '%s' "$rel" | tr / _).log"
        if "$@" -c "$file" -o "$log.o" >"$log" 2>&1; then
            if [ -n "$(known "$check" "$rel")" ]; then
                printf '  %s: listed as a known failure but compiles now; remove it from known_failures\n' "$rel"
                errors=$((errors + 1))
            fi
        else
            reason=$(known "$check" "$rel")
            if [ -n "$reason" ]; then
                printf '  %s: known failure (%s)\n' "$rel" "$reason"
            else
                printf '  %s: error\n' "$rel"
                sed 's/^/    /' "$log" | head -n 20
                errors=$((errors + 1))
            fi
        fi
    done
    return "$errors"
}

if want A; then
    files="$(ls "$runtime"/core/*.c "$runtime"/core/fs/*.c "$runtime"/core/net/*.c) $(runtime_sources "$runtime" host-linux)"
    # shellcheck disable=SC2046 # "-I DIR" pairs; paths contain no spaces
    if compile_each A "$out/A" "$cc" -std=c11 -D_GNU_SOURCE -O1 -Wall -Wextra -Werror -I "$runtime" \
            $(runtime_cflags "$runtime" host-linux); then
        pass A
    else
        fail A "core/ does not compile on Linux"
    fi
fi

if want B && need_zig B; then
    files=$(ls "$runtime"/core/*.c "$runtime"/core/fs/*.c "$runtime"/core/net/*.c "$runtime"/display/*.c "$runtime"/host/darwin/*.c "$runtime"/arch/aarch64/*.c "$runtime"/abi/aarch64/*.c "$runtime"/abi/*.c \
               "$runtime"/arch/aarch64/*.S "$runtime"/macos/*.c "$runtime"/macos/*.S)
    # shellcheck disable=SC2046
    set -- "$zig" cc -target aarch64-macos -std=c11 -O2 -Wall -Wextra -Werror -I "$runtime" \
        $(runtime_cflags "$runtime" host-darwin)
    if [ -n "${MACOS_SDK:-}" ]; then
        set -- "$@" -isysroot "$MACOS_SDK"
    else
        set -- "$@" -isystem "$runtime/tools/macos-sdk-stubs"
    fi
    if compile_each B "$out/B" "$@"; then pass B; else fail B "macOS objects"; fi
fi

if want G && need_zig G; then
    mkdir -p "$out/G"
    if [ -n "${MACOS_SDK:-}" ]; then sdk="-isysroot $MACOS_SDK"; else sdk="-isystem $runtime/tools/macos-sdk-stubs"; fi
    g_failed=
    for target in worker:"core core-macos host-darwin abi-aarch64 arch-aarch64 macos-worker" launcher:"core host-darwin macos-launcher"; do
        name=${target%%:*}
        sections=${target#*:}
        files=$(runtime_sources "$runtime" $sections)
        cflags=$(runtime_cflags "$runtime" $sections)
        # shellcheck disable=SC2086 # word lists; paths contain no spaces
        if ! "$zig" cc -target aarch64-macos -O2 -Wall -Wextra -Werror -I "$runtime" $cflags $sdk \
                $files -o "$out/G/$name" >"$out/G/$name.log" 2>&1; then
            sed 's/^/    /' "$out/G/$name.log" | tail -n 30
            g_failed="$g_failed $name"
        fi
    done
    if [ -z "$g_failed" ]; then pass G; else fail G "macOS link:$g_failed"; fi
fi

if want H && need_zig H; then
    # build.sh generates these headers from a real Alpine rootfs (macos/rewrite_x18.py). For a
    # compile check, one placeholder entry per profile is enough; the layout constants match the
    # generator's.
    mkdir -p "$out/H"
    {
        echo 'enum { x18_stub_offset = 0x180000, x18_cell_offset = 0x7fc000, guest_stack_region = 0x200000 };'
        echo 'enum { alpine_image_slot = 0x400000 };'
        for name in busybox musl pthread_tls; do
            echo "static const struct x18_site ${name}_sites[1];"
            echo "static const uint32_t ${name}_stubs[1];"
            echo "static const unsigned char ${name}_sha256[32];"
        done
        echo 'static const X18Profile musl_fixtures[] = { X18_PROFILE(pthread_tls) };'
    } >"$out/H/alpine_profile.h"
    placeholder_application() { # header libraries app...
        header=$1 libraries=$2; shift 2
        {
            echo "static const LibraryProfile ${libraries}_libraries[1];"
            for app in "$@"; do
                echo "static const struct x18_site ${app}_sites[1];"
                echo "static const uint32_t ${app}_stubs[1];"
                echo "static const unsigned char ${app}_sha256[32];"
                echo "static const ApplicationProfile ${app}_profile = { X18_PROFILE(${app}), 0, 0, 0, 0,"
                echo "    ${libraries}_libraries, 1 };"
            done
        } >"$out/H/$header"
    }
    placeholder_application node_profile.h node node
    placeholder_application python_profile.h python python
    placeholder_application cli_profile.h cli rg tmux vim
    placeholder_application install_tools_profile.h install_tools bash curl zstd
    if [ -n "${MACOS_SDK:-}" ]; then sdk="-isysroot $MACOS_SDK"; else sdk="-isystem $runtime/tools/macos-sdk-stubs"; fi
    # shellcheck disable=SC2046,SC2086
    if "$zig" cc -target aarch64-macos -std=c11 -O2 -Wall -Wextra -Werror -I "$runtime" -I "$out/H" \
            $(runtime_cflags "$runtime" host-darwin) $sdk \
            -DELF_RUNTIME_ALPINE -DELF_RUNTIME_MUSL_FIXTURES -DELF_RUNTIME_NODE -DELF_RUNTIME_PYTHON \
            -DELF_RUNTIME_CLI_TOOLS -DELF_RUNTIME_INSTALL_TOOLS -DELF_RUNTIME_INSTALL_ZSTD \
            -c "$runtime/macos/worker.c" -o "$out/H/worker.o" >"$out/H.log" 2>&1; then
        pass H
    else
        sed 's/^/    /' "$out/H.log" | head -n 30
        fail H "macOS worker with build-time profiles"
    fi
fi

if want C && need_zig C; then
    if sh "$runtime/windows/build_x86_64_shadow.sh" "$out/C" --zig "$zig" >"$out/C.log" 2>&1; then
        pass C
    else
        sed 's/^/    /' "$out/C.log" | tail -n 30
        fail C "Windows x64 shadow worker"
    fi
fi

if want D && need_zig D; then
    if sh "$runtime/windows/build_aarch64.sh" "$out/D" --zig "$zig" >"$out/D.log" 2>&1; then
        pass D
    else
        sed 's/^/    /' "$out/D.log" | tail -n 30
        fail D "Windows ARM64 worker"
    fi
fi

if want F && need_zig F; then
    # windows/build.py generates static_profile.h from real ELFs, which needs objdump and the
    # test fixtures. For a link check one empty profile is enough.
    mkdir -p "$out/F"
    cat >"$out/F/static_profile.h" <<'EOF'
/* Placeholder used by tools/check_build.sh: no rewrite profiles. */
static const unsigned char placeholder_sha256[32];
static const TrapSite placeholder_sites[1];
static const RewriteProfile profiles[] = {{placeholder_sha256, placeholder_sites, 0, 0}};
EOF
    sections="core host-win32 abi-x86_64 windows-common windows-x64"
    files=$(runtime_sources "$runtime" $sections)
    cflags=$(runtime_cflags "$runtime" $sections)
    # shellcheck disable=SC2086 # one path per word; paths contain no spaces
    if "$zig" cc -target x86_64-windows-gnu -municode -std=c11 -O2 -Wall -Wextra -Werror \
            -Wl,--stack,4194304 -I "$out/F" -I "$runtime" $cflags $files \
            -lbcrypt -luserenv -lole32 -ladvapi32 -lws2_32 -o "$out/F/elfrun.exe" >"$out/F.log" 2>&1; then
        pass F
    else
        sed 's/^/    /' "$out/F.log" | tail -n 30
        fail F "Windows x64 static-profile worker"
    fi
fi

if want E; then
    if [ -x "$runtime/../tests/core/run.sh" ] || [ -f "$runtime/../tests/core/run.sh" ]; then
        if CC="$cc" sh "$runtime/../tests/core/run.sh" "$out/E"; then pass E; else fail E "core unit tests"; fi
    else
        fail E "tests/core/run.sh is missing"
    fi
fi

if want W && need_zig W; then
    if ZIG="$zig" sh "$runtime/../tests/windows/run.sh" --build-only "$out/W" >"$out/W.log" 2>&1; then
        pass W
    else
        sed 's/^/    /' "$out/W.log" | tail -n 30
        fail W "Windows host layer tests"
    fi
fi

if want X; then
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip X "needs an x86-64 Linux host"
    elif CC="$cc" sh "$runtime/../tests/arch/run.sh" x86_64 "$out/X/x86_64" &&
        CC="$cc" sh "$runtime/../tests/arch/run.sh" aarch64 "$out/X/aarch64"; then
        pass X
    else
        fail X "translator unit tests"
    fi
fi

if want L; then
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip L "needs an x86-64 Linux host"
    elif need_zig L; then
        if ZIG="$zig" CC="$cc" sh "$runtime/../tests/linux/run.sh" "$out/L" >"$out/L.log" 2>&1; then
            pass L
        else
            sed 's/^/    /' "$out/L.log" | tail -n 40
            fail L "Linux worker engines"
        fi
    fi
fi

if want S; then
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip S "wine not found; set WINE"
    elif need_zig S; then
        if ZIG="$zig" sh "$runtime/tools/wine_smoke.sh" "$out/S" >"$out/S.log" 2>&1; then
            # Checks that pass now although they are listed are reported, not failed.
            grep 'passes now' "$out/S.log" | sed 's/^/  /' || true
            pass S
        else
            sed 's/^/    /' "$out/S.log" | tail -n 40
            fail S "wine smoke test"
        fi
    fi
fi

if want N; then
    if ! command -v "${WINE:-wine}" >/dev/null 2>&1; then
        skip N "wine not found; set WINE"
    elif ! command -v python3 >/dev/null 2>&1; then
        skip N "python3 not found"
    elif need_zig N; then
        if sh "$runtime/windows/build_x86_64_shadow.sh" "$out/N/build" --zig "$zig" --engine-test >"$out/N.log" 2>&1 &&
                ZIG="$zig" sh "$runtime/../tests/net/run.sh" wine "$out/N/build/elfrun-shadow-engine-test.exe" \
                    "$out/N" >>"$out/N.log" 2>&1; then
            pass N
        else
            sed 's/^/    /' "$out/N.log" | tail -n 40
            fail N "guest sockets under wine"
        fi
    fi
fi

if want M; then
    if [ "$(uname -s)" != Linux ] || [ "$(uname -m)" != x86_64 ]; then
        skip M "needs an x86-64 Linux host"
    elif ! command -v python3 >/dev/null 2>&1; then
        skip M "python3 not found"
    elif need_zig M; then
        set -- --cell x86_64-linux-native --cell x86_64-linux-worker-aot --cell x86_64-linux-worker-shadow
        if command -v "${WINE:-wine}" >/dev/null 2>&1; then
            set -- "$@" --cell x86_64-windows-wine-shadow
        else
            printf '  M: wine not found; the windows-wine cell is skipped\n'
        fi
        suite=$runtime/../tests/elf-runtime/suite.py
        m_failed=
        python3 "$runtime/../tests/external/import.py" --check >"$out/M.log" 2>&1 || m_failed="$m_failed vendored-trees"
        for name in ltp gvisor; do
            python3 "$suite" --suite "$name" --subset smoke "$@" --work "$out/M" --zig "$zig" \
                >>"$out/M.log" 2>&1 || m_failed="$m_failed $name"
            python3 "$suite" --suite "$name" --subset smoke --cell aarch64-linux-native --build-only \
                --work "$out/M" --zig "$zig" >>"$out/M.log" 2>&1 || m_failed="$m_failed $name-aarch64"
        done
        grep -E '^x86_64-[a-z0-9@-]+: [0-9]+/[0-9]+ valid' "$out/M.log" | sed 's/^/  /' || true
        if [ -z "$m_failed" ]; then
            pass M
        else
            sed 's/^/    /' "$out/M.log" | tail -n 40
            fail M "external suites:$m_failed"
        fi
    fi
fi

if [ -n "$failed" ]; then
    printf 'failed checks:%s\n' "$failed"
    exit 1
fi
printf 'all requested checks passed\n'
