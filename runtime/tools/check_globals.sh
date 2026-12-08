#!/bin/sh
# Checks that every writable global of the Linux x86-64 worker says whose it is
# (runtime/refactor/22-single-process.md): tools/globals.txt lists each one, "SOURCE SYMBOL SCOPE"
# and why, and this fails on one it does not list and on a line that names none.
#
#   sh runtime/tools/check_globals.sh OBJ_DIR
#
# OBJ_DIR holds the worker's objects, as runtime/tools/build_linux.sh leaves them (OUT/obj). A
# writable global is an object in .data or .bss (thread-local ones are a thread's, and
# .data.rel.ro is written only as the program loads); a static of a function counts as its own
# name, without what the compiler adds to it: GCC's suffix (`var.N`), clang's prefix
# (`function.var`, as zig cc names it for the musl worker).
#
# Scopes:
#   host      the host process's own, right whatever guest processes it runs: a cache, a probe
#             of the host, a host resource (a thread, a descriptor, a code bank)
#   instance  one for the instance, which all of its guest processes share
#   process   a guest process's own, kept per host process because a host process is one guest
#             process: what a host process that runs several must keep per guest process instead
set -eu

objects=$1
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/.." && pwd)
known=$here/globals.txt
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# SOURCE SYMBOL of each writable global in the objects (objects.sh names an object after its
# source, path separators made underscores: the source is found by that name).
find "$runtime" -name '*.c' | sed "s|^$runtime/||" | while read -r source; do
    printf '%s %s\n' "$(printf '%s' "runtime/$source" | tr / _).o" "$source"
done | sort >"$tmp/sources"
for object in "$objects"/*.o; do
    name=${object##*/}
    source=$(awk -v name="$name" '$1 == name {print $2}' "$tmp/sources")
    [ -n "$source" ] || continue
    objdump -t "$object" | awk -v source="$source" '
        $3 == "O" && $4 ~ /^\.(data|bss)/ && $4 !~ /^\.data\.rel\.ro/ {
            symbol = $NF
            sub(/\.[0-9]+$/, "", symbol)
            sub(/^.*\./, "", symbol)
            print source, symbol
        }'
done | sort -u >"$tmp/found"

grep -v '^#' "$known" | awk 'NF {print $1, $2}' | sort >"$tmp/listed"
failed=0
bad_scope=$(grep -v '^#' "$known" | awk 'NF && $3 != "host" && $3 != "instance" && $3 != "process" {print $1, $2, $3}')
if [ -n "$bad_scope" ]; then
    printf '%s\n' "$bad_scope" | sed 's/^/check_globals: unknown scope: /'
    failed=1
fi
comm -23 "$tmp/found" "$tmp/listed" | sed 's/^/check_globals: no scope in tools\/globals.txt: /' | grep . && failed=1
comm -13 "$tmp/found" "$tmp/listed" | sed 's/^/check_globals: tools\/globals.txt names a global the worker no longer has: /' | grep . && failed=1
processes=$(grep -v '^#' "$known" | awk '$3 == "process"' | wc -l)
printf 'check_globals: %s writable globals, %s of them a guest process'"'"'s own\n' "$(wc -l <"$tmp/found")" "$processes"
exit "$failed"
