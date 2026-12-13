#!/bin/sh
# Writes the public source tree: the files of a commit, minus what public.manifest leaves out, with
# no git history (docs/launch/release-audit.md says why each path is left out).
#
#   sh runtime/tools/release/export_public.sh [--ref REF] [--manifest FILE] [--with-pending]
#       [--strict] [--list] OUT_DIR
#
#   --ref REF        the commit to export (default: HEAD). The export is of the commit, never of the
#                    working tree: uncommitted changes are not in it, and the same REF and manifest
#                    always give the same files.
#   --manifest FILE  the exclude list (default: public.manifest beside this script)
#   --with-pending   also leave out the manifest's "pending:" lines (paths that belong out of the
#                    public tree but whose removal still needs code changes)
#   --strict         fail when a "deny-text:" pattern matches a file of the exported tree
#   --list           print the paths that would be exported, one a line, and write nothing
#
# OUT_DIR must not exist or be empty. The script prints what it left out to OUT_DIR's sibling
# OUT_DIR.excluded.txt, never into the tree. It exits 1 when a manifest pattern matches no tracked
# file, when a left-out path is still in the tree, when the tree holds a .git, or (--strict) on a
# deny-text hit.
set -eu

usage() {
    sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//' >&2
    exit 2
}

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
manifest=$here/public.manifest
ref=HEAD
pending=0
strict=0
list=0
out=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --ref) shift; ref=${1:?--ref needs a commit} ;;
        --manifest) shift; manifest=${1:?--manifest needs a file} ;;
        --with-pending) pending=1 ;;
        --strict) strict=1 ;;
        --list) list=1 ;;
        -h | --help) usage ;;
        -*) printf 'export_public: unknown option %s\n' "$1" >&2; usage ;;
        *) [ -z "$out" ] || usage; out=$1 ;;
    esac
    shift
done
[ "$list" -eq 1 ] || [ -n "$out" ] || usage
[ -f "$manifest" ] || { printf 'export_public: no manifest %s\n' "$manifest" >&2; exit 2; }

top=$(git -C "$here" rev-parse --show-toplevel)
commit=$(git -C "$top" rev-parse --verify "$ref^{commit}")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT INT TERM

# The manifest's patterns as extended regular expressions, one "KIND<TAB>PATTERN<TAB>REGEX" a line.
awk -v pending="$pending" '
    function glob2re(g,    re, i, c, n) {
        re = ""; n = length(g)
        for (i = 1; i <= n; i++) {
            c = substr(g, i, 1)
            if (c == "*") {
                if (substr(g, i + 1, 1) == "*") { re = re ".*"; i++ } else re = re "[^/]*"
            } else if (c == "?") re = re "[^/]"
            else if (index(".[]()+{}^$|\\", c)) re = re "\\" c
            else re = re c
        }
        if (substr(g, n, 1) == "/") return "^" re
        return "^" re "$"
    }
    { sub(/\r$/, "") }
    /^[ \t]*(#|$)/ { next }
    /^deny-text:/ { sub(/^deny-text:[ \t]*/, ""); print "deny\t-\t" $0; next }
    /^pending:/ {
        sub(/^pending:[ \t]*/, ""); sub(/[ \t]+$/, "")
        if (pending) print "exclude\t" $0 "\t" glob2re($0)
        else print "pending\t" $0 "\t" glob2re($0)
        next
    }
    { sub(/[ \t]+$/, ""); print "exclude\t" $0 "\t" glob2re($0) }
' "$manifest" >"$work/patterns"

git -C "$top" ls-tree -r --name-only -z "$commit" | tr '\0' '\n' >"$work/all"
if grep -q '[[:cntrl:]]' "$work/all"; then
    printf 'export_public: a tracked path holds a control character; this script cannot export it\n' >&2
    exit 1
fi

# Split the tracked files into kept and left out; count each pattern's matches.
awk -F '\t' -v patterns="$work/patterns" -v kept="$work/kept" -v left="$work/excluded" \
    -v counts="$work/counts" '
    BEGIN {
        while ((getline line < patterns) > 0) {
            split(line, f, "\t")
            if (f[1] == "deny") continue
            n++; kind[n] = f[1]; glob[n] = f[2]; re[n] = f[3]; hits[n] = 0
        }
    }
    {
        out = 0
        for (i = 1; i <= n; i++) if ($0 ~ re[i]) { hits[i]++; if (kind[i] == "exclude") out = 1 }
        if (out) print > left; else print > kept
    }
    END {
        for (i = 1; i <= n; i++) print kind[i] "\t" hits[i] "\t" glob[i] > counts
        close(kept); close(left); close(counts)
    }
' "$work/all"
touch "$work/kept" "$work/excluded"

status=0
while IFS="$(printf '\t')" read -r kind hits glob; do
    if [ "$hits" -eq 0 ]; then
        printf 'export_public: manifest pattern matches no tracked file: %s%s\n' \
            "$([ "$kind" = pending ] && echo 'pending: ')" "$glob" >&2
        status=1
    fi
done <"$work/counts"
[ "$status" -eq 0 ] || exit 1

if [ "$list" -eq 1 ]; then
    cat "$work/kept"
    exit 0
fi

if [ -e "$out" ] && [ -n "$(ls -A "$out" 2>/dev/null)" ]; then
    printf 'export_public: %s exists and is not empty\n' "$out" >&2
    exit 1
fi
mkdir -p "$out"
out=$(CDPATH= cd -- "$out" && pwd)

# git archive keeps modes and symbolic links and writes no .git. The left-out paths go after.
git -C "$top" archive --format=tar "$commit" | (cd "$out" && tar -xf -)
while read -r path; do
    rm -f "$out/$path"
done <"$work/excluded"
# Directories the removals emptied (deepest first; rmdir refuses one that still holds files).
find "$out" -depth -type d ! -path "$out" -exec rmdir {} \; 2>/dev/null || :

# The tree is exactly the kept list.
(cd "$out" && find . \( -type f -o -type l \) -print | sed 's|^\./||' | LC_ALL=C sort) >"$work/written"
LC_ALL=C sort "$work/kept" >"$work/kept.sorted"
if ! cmp -s "$work/written" "$work/kept.sorted"; then
    printf 'export_public: the exported tree differs from the kept list:\n' >&2
    diff "$work/kept.sorted" "$work/written" | sed -n '1,40p' >&2 || :
    status=1
fi
if [ -e "$out/.git" ]; then
    printf 'export_public: %s/.git exists\n' "$out" >&2
    status=1
fi

# The text the public tree must not hold. Vendored upstream trees are left to their own notices.
hits=0
while IFS="$(printf '\t')" read -r kind _ regex; do
    [ "$kind" = deny ] || continue
    found=$(cd "$out" && grep -r -I -l -E -e "$regex" \
        --exclude-dir=third_party --exclude-dir=external . 2>/dev/null | sed 's|^\./||' || :)
    if [ -n "$found" ]; then
        printf 'export_public: deny-text /%s/ in:\n' "$regex" >&2
        printf '%s\n' "$found" | sed 's/^/    /' >&2
        hits=1
    fi
done <"$work/patterns"
if [ "$hits" -eq 1 ] && [ "$strict" -eq 1 ]; then status=1; fi

report="$out.excluded.txt"
{
    printf '# export of %s (%s), manifest %s%s\n' "$commit" "$ref" "$manifest" \
        "$([ "$pending" -eq 1 ] && echo ', with pending lines')"
    cat "$work/excluded"
} >"$report"
printf 'export_public: %s: %s files from %s, %s left out (%s)\n' "$out" \
    "$(wc -l <"$work/kept" | tr -d ' ')" "$(git -C "$top" rev-parse --short "$commit")" \
    "$(wc -l <"$work/excluded" | tr -d ' ')" "$report"
exit "$status"
