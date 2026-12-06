#!/bin/sh
# Checks the objects of the no-vector zone (runtime/core/no_vector.h), x86-64 ELF objects as the
# Linux build makes them:
#
#   1. no instruction names a vector, x87 or mask register (xmm, ymm, zmm, mm, st, k0-k7);
#   2. no indirect call or jump, which no check could follow out of the zone;
#   3. every symbol they need is defined by one of them, or listed in tools/no_vector_symbols.txt.
#
#   sh runtime/tools/check_no_vector.sh OBJECT...
#
# Prints what is wrong and exits 1, or exits 0 silently. tools/build_linux.sh runs it on the
# objects of the sources that include core/no_vector.h.
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
status=0
objdump=${OBJDUMP:-objdump}
nm=${NM:-nm}
for object in "$@"; do
    found=$("$objdump" -d --no-show-raw-insn "$object" |
        grep -E '%([xyz]?mm[0-9]+|st\b|st\(|k[0-7]\b)|(call|jmp)[a-z]*[[:space:]]+\*' || true)
    if [ -n "$found" ]; then
        printf 'no-vector zone: %s uses a vector register or an indirect branch:\n%s\n' "$object" "$found" >&2
        status=1
    fi
done
defined=$("$nm" --defined-only "$@" | awk 'NF == 3 { print $3 }' | sort -u)
allowed=$(grep -v -e '^#' -e '^[[:space:]]*$' "$runtime/tools/no_vector_symbols.txt" | awk '{ print $1 }' | sort -u)
for symbol in $("$nm" -u "$@" | awk 'NF == 2 { print $2 }' | sort -u); do
    if ! printf '%s\n%s\n' "$defined" "$allowed" | grep -qxF "$symbol"; then
        printf 'no-vector zone: %s is neither the zone'"'"'s nor in tools/no_vector_symbols.txt\n' "$symbol" >&2
        status=1
    fi
done
exit "$status"
