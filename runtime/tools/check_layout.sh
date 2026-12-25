#!/bin/sh
# Checks the source layout (runtime/refactor/19-layout.md, section 1) without a compiler:
#
#   1. every #include "..." of a *.c, *.h, *.S or *.m under runtime/, resolved against the
#      including file's directory (else against runtime/, the -I every build has), names a file
#      that tools/layout_rules.txt lets that directory include;
#   2. under the directories layout_rules.txt calls standard-only, #include <...> names only the
#      C standard's and the compiler's headers: no host system headers;
#   3. tools/layout_known.txt lists what breaks 1 and 2 today, "FILE TARGET" a line (TARGET is the
#      included path, or <header>). What it does not list fails, and so does a line that no longer
#      breaks a rule: the list only shrinks;
#   4. every *.c, *.S and *.m in the shared runtime is in a section of sources.txt (but under a
#      directory layout_rules.txt calls vendored, whose files a unit of its own includes), and every
#      path sources.txt lists exists, and so does every section a target names; no script under
#      runtime/ or tests/ writes a compilation unit's path out by hand;
#   5. the directories of tracked and addable runtime files are listed in layout_rules.txt ("top"),
#      and no tracked or addable file is an ELF, Mach-O or PE executable;
#   6. worker/ holds no table of the host's interfaces for core/ (Host, HostThread, HostProc,
#      HostAsync, KernelFsOps, KernelFileOps, KernelBrokerHost): those are host/<os>/'s;
#   7. every variable of the caller's environment read in runtime/ (getenv, secure_getenv, _wgetenv,
#      GetEnvironmentVariable) is listed in tools/environment_known.txt, and every line there still
#      has its call: settings come from the command line (refactor/31-cli.md, section 3);
#   8. the files of core/ but Darwin's own (darwin_*) name the Darwin personality no more often than
#      tools/darwin_in_core.txt says, file by file (tools/darwin_in_core.py): the counts only shrink.
#
# The separate desktop and checkpoint builds use runtime/legacy and tests/legacy.
#
#   sh runtime/tools/check_layout.sh
#
# Prints what is wrong and exits 1, or exits 0 silently. Check A runs it.
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$runtime"
status=0
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

find . \( -path ./tools -o -path ./legacy \) -prune -o -type f \( -name '*.c' -o -name '*.h' -o -name '*.S' -o -name '*.m' \) -print |
    sed 's|^\./||' | LC_ALL=C sort >"$tmp/sources"

# 1-3: the includes.
# shellcheck disable=SC2046 # one path per word; paths contain no spaces
if ! awk -v rules=tools/layout_rules.txt -v known=tools/layout_known.txt -v files="$tmp/sources" '
    function normal(path,    n, parts, out, i, k) {
        n = split(path, parts, "/")
        k = 0
        for (i = 1; i <= n; i++) {
            if (parts[i] == "" || parts[i] == ".") continue
            if (parts[i] == ".." && k > 0 && out[k] != "..") { k--; continue }
            out[++k] = parts[i]
        }
        path = ""
        for (i = 1; i <= k; i++) path = path (i > 1 ? "/" : "") out[i]
        return path
    }
    function dirname(path) { return sub(/\/[^\/]*$/, "", path) ? path : "." }
    # The rule of the longest "from" directory that holds dir, or "" when none does.
    function rule(dir,    d) {
        for (d = dir; ; d = dirname(d)) {
            if (d in allow) return d
            if (d == ".") return ""
        }
    }
    function matches(target, pattern,    re) {
        if (index(pattern, "*")) {
            re = pattern
            gsub(/\./, "\\.", re)
            gsub(/\*/, "[^/]*", re)
            return target ~ ("^" re "$")
        }
        return target == pattern || index(target, pattern "/") == 1
    }
    function allowed(from, target,    n, t, i) {
        if (dirname(target) == dirname(from)) return 1
        n = split(allow[rule(dirname(from))], t, " ")
        for (i = 1; i <= n; i++) if (matches(target, t[i])) return 1
        return 0
    }
    function standard_only(file,    n, d, i) {
        n = split(restricted, d, " ")
        for (i = 1; i <= n; i++) if (matches(file, d[i])) return 1
        return 0
    }
    function breaks(file, target) {
        key = file " " target
        if (key in listed) { seen[key] = 1; return }
        printf "check_layout: %s:%d includes %s, which %s may not (tools/layout_rules.txt)\n", file, FNR, target, (rule(dirname(file)) == "" ? "it" : rule(dirname(file)) "/") > "/dev/stderr"
        bad = 1
    }
    BEGIN {
        while ((getline line < rules) > 0) {
            if (line ~ /^[ \t]*(#|$)/) continue
            n = split(line, w, " ")
            if (w[1] == "from") {
                d = w[2]; sub(/:$/, "", d)
                allow[d] = ""
                for (i = 3; i <= n; i++) allow[d] = allow[d] " " w[i]
            } else if (w[1] == "standard-only") {
                for (i = 2; i <= n; i++) restricted = restricted " " w[i]
            } else if (w[1] == "standard") {
                for (i = 2; i <= n; i++) standard[w[i]] = 1
            }
        }
        while ((getline line < known) > 0) {
            if (line ~ /^[ \t]*(#|$)/) continue
            split(line, w, " ")
            listed[w[1] " " w[2]] = 1
        }
        while ((getline line < files) > 0) exists[line] = 1
    }
    FNR == 1 { file = FILENAME; restricted_file = standard_only(file) }
    /^[ \t]*#[ \t]*include[ \t]*"/ {
        name = $0; sub(/^[^"]*"/, "", name); sub(/".*/, "", name)
        target = normal(dirname(file) "/" name)
        if (!(target in exists)) target = normal(name)
        # Neither: an include path of the build alone (core/host_sync.h finds host_sync_host.h so).
        if (!(target in exists)) next
        if (!allowed(file, target)) breaks(file, target)
        next
    }
    restricted_file && /^[ \t]*#[ \t]*include[ \t]*</ {
        name = $0; sub(/^[^<]*</, "", name); sub(/>.*/, "", name)
        if (!(name in standard)) breaks(file, "<" name ">")
    }
    END {
        for (key in listed) if (!(key in seen)) {
            printf "check_layout: tools/layout_known.txt lists \"%s\", which no longer breaks a rule; remove the line\n", key > "/dev/stderr"
            bad = 1
        }
        exit bad
    }
' $(cat "$tmp/sources"); then
    status=1
fi

# 4: sources.txt and the compilation units.
grep -v '^[[:space:]]*\(#\|\[\|include[[:space:]]\|target[[:space:]]\|$\)' sources.txt | awk '{ print $1 }' |
    LC_ALL=C sort -u >"$tmp/listed"
grep '\.\(c\|S\|m\)$' "$tmp/sources" >"$tmp/units" || :
# Upstream's files, kept as they are: what is built of them is a unit beside them that includes them.
for vendored in $(awk '$1 == "vendored" { for (i = 2; i <= NF; i++) print $i }' tools/layout_rules.txt); do
    grep -v "^$vendored/" "$tmp/units" >"$tmp/units.kept" || :
    mv "$tmp/units.kept" "$tmp/units"
done
LC_ALL=C comm -23 "$tmp/units" "$tmp/listed" >"$tmp/unlisted"
while read -r path; do
    printf 'check_layout: %s is in no section of sources.txt\n' "$path" >&2
    status=1
done <"$tmp/unlisted"
awk '
    /^\[/ { sections[substr($1, 2, length($1) - 2)] = 1 }
    $1 == "target" { name = $2; sub(/:$/, "", name); for (i = 3; i <= NF; i++) used[$i] = name }
    END {
        for (s in used) if (!(s in sections)) {
            printf "check_layout: sources.txt: target %s names no section [%s]\n", used[s], s > "/dev/stderr"
            bad = 1
        }
        exit bad
    }
' sources.txt || status=1
while read -r path; do
    if [ ! -f "$path" ]; then
        printf 'check_layout: sources.txt lists %s, which does not exist\n' "$path" >&2
        status=1
    fi
done <"$tmp/listed"

# 4, the other side: the build and test scripts name compilation units only through sources.txt.
# A line that reads a source file as data says so with a comment "# data".
grep -rnE --exclude-dir=legacy --exclude-dir=vtrace_darwin --include='*.sh' --include='*.py' '(^|[^A-Za-z0-9_-])(\$runtime|runtime)/([A-Za-z0-9_-][A-Za-z0-9_.-]*/)*[A-Za-z0-9_-][A-Za-z0-9_.-]*\.(c|S|m)\b' \
        . ../tests 2>/dev/null | grep -vE '^[^:]*:[0-9]+:[[:space:]]*#|# data' >"$tmp/listed-by-hand" || :
while read -r line; do
    printf 'check_layout: %s: a compilation unit written out by hand; use a target of sources.txt\n' "$line" >&2
    status=1
done <"$tmp/listed-by-hand"

# 6: worker/ assembles a guest process; what implements the host's interfaces for core/ (Host and
# its tables, KernelFsOps, KernelFileOps, KernelBrokerHost) is in host/<os>/.
grep -nE '^[[:space:]]*(static[[:space:]]+)?const[[:space:]]+(Host|HostThread|HostProc|HostAsync|KernelFsOps|KernelFileOps|KernelBrokerHost)[[:space:]]+[A-Za-z_0-9]+[[:space:]]*=' \
        worker/*.c >"$tmp/worker-tables" 2>/dev/null || :
while read -r line; do
    printf 'check_layout: %s: a table of the host'"'"'s interfaces belongs in host/<os>/\n' "$line" >&2
    status=1
done <"$tmp/worker-tables"

# 7: the caller's environment. A call is "FILE VARIABLE", VARIABLE * when the name is not a literal.
grep -noE '\b(getenv|secure_getenv|_wgetenv|GetEnvironmentVariable[AW]?)[[:space:]]*\([[:space:]]*(L?"[A-Za-z0-9_]+"|[A-Za-z_][^,)]*)' \
        $(grep -v '^third_party/' "$tmp/sources") 2>/dev/null |
    sed -E 's/^([^:]*):[0-9]+:[^(]*\([[:space:]]*L?"?([A-Za-z0-9_]*).*$/\1 \2/' |
    awk '{ v = $2; if (v !~ /^[A-Z][A-Z0-9_]*$/) v = "*"; print $1, v }' | LC_ALL=C sort -u >"$tmp/environment"
sed -e 's/#.*//' -e '/^[[:space:]]*$/d' tools/environment_known.txt | awk '{ print $1, $2 }' | LC_ALL=C sort -u \
    >"$tmp/environment-known"
LC_ALL=C comm -23 "$tmp/environment" "$tmp/environment-known" >"$tmp/environment-unlisted"
while read -r file variable; do
    printf 'check_layout: %s reads %s from the environment; settings come from the command line (tools/environment_known.txt)\n' \
        "$file" "$variable" >&2
    status=1
done <"$tmp/environment-unlisted"
LC_ALL=C comm -13 "$tmp/environment" "$tmp/environment-known" >"$tmp/environment-stale"
while read -r file variable; do
    printf 'check_layout: tools/environment_known.txt: %s no longer reads %s; remove the line\n' "$file" "$variable" >&2
    status=1
done <"$tmp/environment-stale"

# 8: the Darwin personality in core/.
python3 tools/darwin_in_core.py || status=1

# 5: the directories of runtime/, and no executables. Empty directories and
# those containing only ignored files aren't part of the source layout.
in_git=0
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then in_git=1; fi
top=$(sed -n 's/^top[[:space:]]//p' tools/layout_rules.txt | tr '\n' ' ')
for dir in */; do
    dir=${dir%/}
    case " $top " in *" $dir "*) ;; *)
        if [ "$in_git" -eq 1 ]; then
            visible=$(git --literal-pathspecs ls-files --cached --others --exclude-standard -- "$dir/")
            [ -n "$visible" ] || continue
        fi
        printf 'check_layout: runtime/%s is not a directory of the layout (tools/layout_rules.txt, "top")\n' "$dir" >&2
        status=1 ;;
    esac
done
cd ..
# The files git keeps or would add (not ignored), or outside a git checkout every file; of them
# those that start as an executable does: ELF, Mach-O (both byte orders, 32 and 64 bits, universal)
# or PE ("MZ").
if [ "$in_git" -eq 1 ]; then
    git ls-files -z --cached --others --exclude-standard >"$tmp/repo"
else
    find . -name .git -prune -o -type f -print0 >"$tmp/repo"
fi
# One reader for all files. Preserve NUL-delimited paths, including newlines.
python3 - "$tmp/repo" <<'PYTHON' || status=1
import os
import sys

magic = tuple(bytes.fromhex(value) for value in (
    "7f454c46", "cffaedfe", "feedfacf", "cefaedfe", "feedface", "cafebabe", "4d5a"
))
bad = False
with open(sys.argv[1], "rb") as paths:
    for path in paths.read().split(b"\0"):
        if not path or os.path.islink(path) or not os.path.isfile(path):
            continue
        with open(path, "rb") as source:
            if source.read(4).startswith(magic):
                print(f"check_layout: {os.fsdecode(path)} is an executable; build outputs are not committed",
                      file=sys.stderr)
                bad = True
sys.exit(int(bad))
PYTHON
exit "$status"
