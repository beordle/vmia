#!/bin/sh
# Lists the Linux system calls that core/syscall_table.c does not route, for each guest
# architecture: every number Linux's own table has (its UAPI <asm/unistd.h>, as zig ships it for
# the architecture) that the table has no entry for. A call answered ENOSYS on purpose has an
# entry, and is not listed. refactor/90-known-defects.md ("syscall 表的缺口") is kept from its output.
#
#   sh runtime/tools/syscall_gaps.sh [x86_64|aarch64]...
#
# Environment:
#   ZIG  zig executable (default: zig on PATH)
set -eu

runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
table=$runtime/core/syscall_table.c # data: the table is read, not compiled
zig=${ZIG:-zig}
[ "$#" -gt 0 ] || set -- x86_64 aarch64
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
printf '#include <asm/unistd.h>\n' >"$work/unistd.c"

for arch in "$@"; do
    case "$arch" in
        x86_64) column=X86 ;;
        aarch64) column=A64 ;;
        *) printf 'syscall_gaps: unknown architecture %s\n' "$arch" >&2; exit 2 ;;
    esac
    "$zig" cc -target "$arch-linux-musl" -E -dM "$work/unistd.c" >"$work/$arch.h"
    # "number name" for each of Linux's calls; an alias (__NR_lseek __NR3264_lseek) takes the
    # number of what it names.
    awk '$1 == "#define" && $2 ~ /^__NR/ { value[$2] = $3 }
         END {
             for (name in value) {
                 if (name !~ /^__NR_/ || name == "__NR_syscalls") continue
                 number = value[name]
                 while (number in value) number = value[number]
                 if (number ~ /^[0-9]+$/) print number, substr(name, 6)
             }
         }' "$work/$arch.h" | sort -n >"$work/$arch.linux"
    # The numbers the table lists for this architecture.
    awk -v column="$column" '
        $1 ~ /^(BOTH|X86|A64)\(/ {
            kind = substr($1, 1, index($1, "(") - 1)
            line = $0
            sub(/^[^(]*\(/, "", line)
            split(line, field, /, */)
            if (kind == "BOTH") print (column == "X86" ? field[2] : field[3])
            else if (kind == column) print field[2]
        }' "$table" | sort -n >"$work/$arch.listed"
    missing=$(awk 'NR == FNR { listed[$1] = 1; next } !($1 in listed) { printf "%s%s(%s)", sep, $2, $1; sep = ", " }' \
        "$work/$arch.listed" "$work/$arch.linux")
    printf '%s: %s of %s calls not routed:\n%s\n' "$arch" \
        "$(awk 'NR == FNR { listed[$1] = 1; next } !($1 in listed)' "$work/$arch.listed" "$work/$arch.linux" | wc -l | tr -d ' ')" \
        "$(wc -l <"$work/$arch.linux" | tr -d ' ')" "$missing"
done
