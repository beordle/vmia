#!/bin/sh
# The recompiler's lowest level against the IR's interpreter (runtime/refactor/63-recompiler.md,
# sections 0.4 and 0.8): guest.c, built by zig as a static x86-64 Linux program, runs natively, then
# on the interpreter, which writes the functions it called as C (runtime/recompiler), at each
# level; that C, compiled by the host's compiler, runs the program again, each block's first COMPARE runs of
# compiled code beside the interpreter from the same registers and memory. Fails when an output is
# not the native one, a function was not written, a run differs or a block was still interpreted.
#
#   sh tests/recompiler/run.sh [OUT_DIR]
#
# Needs an x86-64 Linux host (the guest's memory is the host's at the same addresses and its
# system calls the host's) and zig for the guest; says that it skipped without them. CC selects the
# host compiler (default: cc), ZIG the zig executable (default: zig on PATH).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../runtime" && pwd)
cc=${CC:-cc}
zig=${ZIG:-zig}
if [ "$#" -gt 0 ]; then
    out=$1
    mkdir -p "$out"
else
    out=$(mktemp -d)
    trap 'rm -rf "$out"' EXIT
fi
out=$(CDPATH= cd -- "$out" && pwd)

case $(uname -s)-$(uname -m) in
Linux-x86_64) ;;
*)
    echo "recompiler: skipped (needs an x86-64 Linux host)"
    exit 0
    ;;
esac
if ! command -v "$zig" >/dev/null 2>&1; then
    echo "recompiler: skipped (no zig to build the guest: $zig)"
    exit 0
fi

. "$runtime/tools/sources.sh"
flags="-std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -UNDEBUG -I $runtime $(runtime_target_cflags "$runtime" recompiler-tests)"
mkdir -p "$out/runtime"
# shellcheck disable=SC2046,SC2086 # one flag or path per word; paths contain no spaces
(cd "$out/runtime" && "$cc" $flags -c $(runtime_target_sources "$runtime" recompiler-tests))
# shellcheck disable=SC2086
"$cc" $flags -rdynamic "$here/rc_guest.c" "$here/rc_pages.c" "$here/rc_reading.c" "$out"/runtime/*.o -lm -ldl -o "$out/rc_guest"

# What a run writes, by pages (rc_pages.h): what every comparison goes back from and looks at.
"$out/rc_guest" pages || { echo "recompiler: the page tracker failed" >&2; exit 1; }

# A conditional jump that only skips what follows is written as the conditional (skips.h): to the
# label in its block, and to the one reached when its block ends; not out of a loop, and not where
# a value declared among the skipped statements is named after them.
printf '%s\n' 'void f(void) {' '    if (a) { goto L_1; }' '    x = 1;' '    if (b) {' '        if (c) { goto L_2; }' '        y = 2;' '    }' \
    'L_2:;' '    z = 3;' 'L_1:;' '    for (;;) {' '        if (d) { goto L_3; }' '        w = 4;' '    }' 'L_3:;' \
    '    if (e) { goto L_4; }' '    const uint64_t v1 = 5;' 'L_4:;' '    u = v1;' '}' | "$out/rc_guest" skips >"$out/skips.out"
printf '%s\n' 'void f(void) {' '    if (!(a)) {' '        x = 1;' '        if (b) {' '            if (!(c)) {' '                y = 2;' '            }' '        }' \
    '        z = 3;' '    }' '    for (;;) {' '        if (d) { goto L_3; }' '        w = 4;' '    }' 'L_3:;' \
    '    if (e) { goto L_4; }' '    const uint64_t v1 = 5;' 'L_4:;' '    u = v1;' '}' | cmp - "$out/skips.out" ||
    { echo "recompiler: skipping jumps are not written as conditionals as expected" >&2; cat "$out/skips.out" >&2; exit 1; }

"$zig" cc -target x86_64-linux-musl -mcpu=x86_64 -O2 -fno-stack-protector -fno-sanitize=all -fno-builtin \
    -Wall -Wextra -Werror -DROUNDS=60 -nostdlib -static -fno-pie -no-pie -Wl,--image-base=0x1000000 \
    "$here/guest.c" -o "$out/guest"

"$out/guest" >"$out/native.out"
# Each level (recompiler/emit_c.h): the registers in the state, in C variables, and the flags
# computed where they are needed. The compiler's flags are the ones the emitted C is written for
# (63-recompiler.md, section 0.5). check_levels does the levels it is given one after another, in
# their own directories, so that several of it run at once.
check_levels() {
for level in "$@"; do
    dir=$out/level$level
    mkdir -p "$dir"
    "$out/rc_guest" emit "$level" "$dir" "$out/guest" >"$dir/interp.out" 2>"$out/emit.$level.log"
    cmp "$out/native.out" "$dir/interp.out"
    grep -q ' functions written (.*), 0 not$' "$out/emit.$level.log" || { cat "$out/emit.$level.log"; exit 1; }
    # The program (recompiler/program.h) holds every step the run took, callees before callers.
    grep -q ' (largest [0-9]*, 0 calls upward); [1-9][0-9]* steps of the run, 0 outside it; ' "$out/emit.$level.log" ||
        { cat "$out/emit.$level.log"; exit 1; }
    # A function's library is made again only when its C is newer (rc_guest leaves a file whose
    # text did not change).
    while read -r f; do
        [ "$dir/$f.so" -nt "$dir/$f.c" ] && continue
        # shellcheck disable=SC2046 # one flag per word
        "$cc" -std=c11 -O2 -shared -fPIC -fno-strict-aliasing -fwrapv -ffp-contract=off -Wall -Wextra -Werror \
            -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable -Wno-type-limits -I "$runtime" \
            $(runtime_target_cflags "$runtime" recompiler-tests) "$dir/$f.c" -o "$dir/$f.so"
    done <"$dir/functions.txt"
    "$out/rc_guest" run "$dir" "${COMPARE:-100}" "$out/guest" >"$dir/compiled.out" 2>"$out/run.$level.log"
    cmp "$out/native.out" "$dir/compiled.out"
    grep -q ' and [1-9][0-9]* direct calls, 0 blocks interpreted; [1-9][0-9]* runs compared ([1-9][0-9]* left by a failed access; [0-9]* without the flags), 0 differ$' \
        "$out/run.$level.log" ||
        { cat "$out/run.$level.log"; exit 1; }
    # What the front end's helpers say they touch of the state (IrHelper.reads, IrHelper.writes),
    # which the analyses go by, held at each call the compiled code made of one.
    grep -q '^rc_guest: [1-9][0-9]* calls of helpers tested against what they say they touch of the state, 0 failed$' "$out/run.$level.log" ||
        { cat "$out/run.$level.log"; exit 1; }
    # From the values (level 3) the flags are right only where somebody reads them: runs must have
    # left without them, and been compared without them.
    if [ "$level" -ge 6 ]; then # what the analysis of the stack says of calls and returns held each time
        grep -q '^rc_guest: [1-9][0-9]* checks of calls and returns, 0 failed$' "$out/run.$level.log" ||
            { cat "$out/run.$level.log"; exit 1; }
    fi
    if [ "$level" -ge 10 ]; then # the reading form's variables are held to the run: at each read of a register
        # A function makes the state whole for whoever it leaves to in one place, its end (63-recompiler.md,
        # section 0.72).
        # shellcheck disable=SC2046 # one file per word
        awk '/RC_OUT\(\);.*return;/ { n++ } END { exit n > 0 }' $(sed "s|.*|$dir/&.c|" "$dir/functions.txt") ||
            { echo "recompiler: level 10: a leave that makes the state whole by itself"; exit 1; }
        grep -q 'RC_NAMED([0-9]*, r_' "$dir"/f_*.c || { echo "recompiler: level 10: no variable of the reading form is tested"; exit 1; }
        grep -q 'RC_NAME([0-9]*, r_[a-z0-9]*);' "$dir"/f_*.c || { echo "recompiler: level 10: no variable of the reading form is written"; exit 1; }
        # A value the reading form gives its variable where it is computed is written there, and
        # tested where it is last read.
        grep -q 'RC_NAME([0-9]*, v[0-9]*);' "$dir"/f_*.c || { echo "recompiler: level 10: no variable of the reading form is written where its value is computed"; exit 1; }
        grep -q 'RC_NAMED([0-9]*, v[0-9]*, ' "$dir"/f_*.c || { echo "recompiler: level 10: no such variable is tested where its value is last read"; exit 1; }
    fi
    if [ "$level" -ge 9 ]; then # local cells nobody else can see are variables, in the code that runs and in the one to read
        grep -q 'saved registers are private, [1-9][0-9]* of them and [1-9][0-9]* of [0-9]* locals, in [1-9][0-9]* functions, may be variables;' \
            "$out/emit.$level.log" || { cat "$out/emit.$level.log"; exit 1; }
        grep -q '^ *local_[0-9]* = ' "$dir/reading.c" || { echo "recompiler: level 9: no local cell is a variable of the reading form"; exit 1; }
        grep -q 'held & UINT64_C(0x[0-9a-f]*) ? local_[0-9]* : rc_load(' "$dir"/f_*.c || { echo "recompiler: level 9: no load of a held local"; exit 1; }
    fi
    if [ "$level" -ge 8 ]; then # registers nobody is said to read are made something else, twice: nothing seen depends on them
        grep -q '^rc_guest: [1-9][0-9]* compared runs gave registers nobody is said to read a value, and ran again with another: [0-9]* bytes differed between the two and were not compared$' \
            "$out/run.$level.log" || { cat "$out/run.$level.log"; exit 1; }
    fi
    if [ "$level" -ge 7 ]; then # saved registers nobody else can see are not stored: all that differs
        grep -q '^rc_guest: [1-9][0-9]* stores to the stack not made; in the compared runs [1-9][0-9]* bytes of them were all that differed where they would have been$' \
            "$out/run.$level.log" || { cat "$out/run.$level.log"; exit 1; }
    fi
    if [ "$level" -ge 7 ]; then
        # The reading form of the same analyses (recompiler/reading.h): every function, C a compiler
        # takes, and what it still holds that nobody would have written. It is not run.
        grep -q '^rc_guest: reading form: 107 of 107 functions, 104 of them without a stack pointer$' "$out/emit.$level.log" || { cat "$out/emit.$level.log"; exit 1; }
        # A conversion between an address and a number, or between two structures' addresses, that is the
        # whole of what is assigned, handed or returned is not written: those two warnings are off.
        "$cc" -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -Wno-unused -Wno-type-limits -Wno-maybe-uninitialized -Wno-uninitialized \
            -Wno-int-conversion -Wno-incompatible-pointer-types -I "$runtime" -fsyntax-only "$dir/reading.c"
        if [ "$level" -eq 9 ]; then
            # The reading form run (63-recompiler.md, sections 0.54 and 0.55): each function is called
            # by itself where the interpreter is, with the functions it calls, from the same memory,
            # and what it gives and what it stores outside its frame is the interpreter's. Its
            # variables at constant addresses are the guest's (reading.ld). What a call needs that
            # is not there (a system call it did not make, where a called function's stack is) ends that
            # call uncompared; -finstrument-functions lets the support count how deep the calls
            # are (rc_reading.c). A function that does not return on every path is an error here.
            reading_flags="-std=c11 -D_GNU_SOURCE -O1 -shared -fPIC -fno-strict-aliasing -fwrapv -ffp-contract=off -Werror=return-type"
            # A variable the reading form gives no value on some path holds a fixed pattern, not
            # what the host's stack happens to hold: the run is the same every time.
            # (A compiler without the option is said, and the run may then differ from one time to the next.)
            reading_flags="$reading_flags -finstrument-functions"
            if echo 'int x;' | "$cc" -ftrivial-auto-var-init=pattern -x c -fsyntax-only - 2>/dev/null; then
                reading_flags="$reading_flags -ftrivial-auto-var-init=pattern"
            else
                echo "recompiler: $cc has no -ftrivial-auto-var-init: the reading form's unset variables hold what the stack does"
            fi
            reading_flags="$reading_flags -Wno-int-conversion -Wno-incompatible-pointer-types -I $runtime"
            # shellcheck disable=SC2086 # the flags are words
            (cd "$dir" && "$cc" $reading_flags reading_run.c reading.ld -o reading.so)
            # The same text once more with other bytes in what no statement gave a value: where
            # the two do different things the text depends on what it never set (rc_guest.c,
            # reading_unset), as padded() does, which copies a record with bytes between its fields.
            unset_flags=$(printf '%s' "$reading_flags" | sed 's/-ftrivial-auto-var-init=pattern/-ftrivial-auto-var-init=zero/')
            if [ "$unset_flags" != "$reading_flags" ]; then
                # shellcheck disable=SC2086
                (cd "$dir" && "$cc" $unset_flags reading_run.c reading.ld -o reading_unset.so)
            fi
            "$out/rc_guest" read "$dir" 20 "$out/guest" >"$dir/read.out" 2>"$out/read.log"
            cmp "$out/native.out" "$dir/read.out"
            grep -q ' reading form run: 93 of 107 functions compared (52 of them with calls or what the model does not say runs by itself; it says so of 76); [1-9][0-9]* calls compared, 0 differ; .*; 0 against what the model says; [1-9][0-9]* system calls given what the interpreter.s gave$' \
                "$out/read.log" || { cat "$out/read.log"; exit 1; }
            # A function that goes on to one of a variable number of arguments has them too, and hands
            # them on, those on the stack by where its caller put them; and an index counted from before
            # an array is counted from the array (section 0.78).
            tells=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . tells_on$/\1/p')
            grep -q "^uint32_t f_$tells(uint32_t p_rdi, uint64_t stack_args, \.\.\.) {\$" "$dir/reading.c" &&
                grep -q '(p_rdi, r_rax_2, stack_args, 0, p_rsi, p_rdx, p_rcx, p_r8, p_r9);$' "$dir/reading.c" ||
                { echo "recompiler: a jump to a function of a variable number of arguments does not hand them on" >&2; exit 1; }
            grep -q 'mem8((addr(frame_40) + r_rax_2 - 1ull)) = 0x2dull;$' "$dir/reading.c" ||
                { echo "recompiler: an index counted from before its array is not written against the array" >&2; exit 1; }
            # A call by address is a call of the function at that address, its arguments by position
            # (section 0.56): the one in the guest is run so, and no call is left for want of it.
            grep -q ' = rc_call(r_rdi, r_rdi, p_rsi, r_rdx[_0-9]*);$' "$dir/reading.c" ||
                { echo "recompiler: a call by address is not written with its arguments by position" >&2; exit 1; }
            ! grep -q 'needed [0-9]* times: a call by address' "$out/read.log" ||
                { echo "recompiler: a call by address in the reading form was not run" >&2; exit 1; }
            # What a call left in a register is no copy of anything (section 0.57): left_over reads
            # rdx where it is its second parameter again on one path and what the call left on
            # the other, and the parameter's variable is not given what the call left.
            grep -q '^    uint64_t r_rdx_2 = rc_left(rdx);$' "$dir/reading.c" && ! grep -q '^ *r_rsi = rc_left(' "$dir/reading.c" ||
                { echo "recompiler: what a call left in a register is written into another variable's place" >&2; exit 1; }
            # A function called by another has a stack of its own and reads the registers nobody
            # in the program writes as the first one was entered with them.
            grep -q '^const uint32_t rc_reading_unwritten\[\] = {[0-9]' "$dir/reading_run.c" ||
                { echo "recompiler: the reading form's table does not say which registers no function writes" >&2; exit 1; }
            ! grep -q 'needed [0-9]* times: the stack pointer as a called function was entered with it' "$out/read.log" ||
                { echo "recompiler: a called function of the reading form had no stack" >&2; exit 1; }
            # Function by function, what became of its calls.
            grep -q '^function [0-9a-f]*: 20 calls compared, 0 differ$' "$dir/reading_run.txt" &&
                grep -q '^function [0-9a-f]*: 0 calls compared, 0 differ; not compared: a register nobody keeps: ' "$dir/reading_run.txt" ||
                { echo "recompiler: the outcomes of the reading form's run are not written function by function" >&2; exit 1; }
            # Why a function is not said to run by itself stands beside it in the table.
            grep -q ', 0, 0x0}, // not: a system call or a trap$' "$dir/reading_run.c" && grep -q ', 0, 0x0}, // not: a call or jump by address$' "$dir/reading_run.c" ||
                { echo "recompiler: the table of the reading form's functions does not say why one does not run by itself" >&2; exit 1; }
            # A system call is written with its number, its arguments and its result, and the one
            # that fills a buffer of the function's own frame (named(), uname) is compared: the
            # kernel's bytes are put where the arguments lead in the reading form's frame.
            grep -q '^    uint64_t r_rax_2 = rc_syscall(r_rdi, r_rsi, r_rdx, r_rcx);$' "$dir/reading.c" && ! grep -q 'rc_syscall();' "$dir/reading.c" ||
                { echo "recompiler: the reading form does not write a system call with its number and arguments" >&2; exit 1; }
            named=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . named$/\1/p')
            grep -q "^function $named: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" && ! grep -q 'a system call' "$out/read.log" ||
                { echo "recompiler: the function whose system call writes its own frame was not compared" >&2; cat "$out/read.log"; exit 1; }
            # A function with a variable number of arguments (several()) is written with C's `...`
            # after its named parameters, reads the registers the others come in through va_arg,
            # is called with as many as each call wrote (one, three, and the five of six that are
            # in registers), with where its caller put those on the stack, and is compared.
            several=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . several$/\1/p')
            grep -q "^uint32_t f_$several(uint32_t a_rdi, uint8_t a_rax, uint64_t stack_args, int vectors, \.\.\.) {\$" "$dir/reading.c" &&
                [ "$(sed -n "/ f_$several(.*{\$/,/^}/p" "$dir/reading.c" | grep -c ' = va_arg(rest, uint64_t);$')" = 5 ] &&
                [ "$(grep -c " = f_$several([a-z0-9_]*, [a-z0-9_]*, r_rsp[0-9_]* + 8ull, 0, [a-z0-9_]*);\$" "$dir/reading.c")" = 1 ] &&
                [ "$(grep -c " = f_$several([a-z0-9_]*, [a-z0-9_]*, r_rsp[0-9_]* + 8ull, 0, [a-z0-9_]*, [a-z0-9_]*, [a-z0-9_]*);\$" "$dir/reading.c")" = 1 ] &&
                [ "$(grep -c " = f_$several([a-z0-9_]*, [a-z0-9_]*, r_rsp[0-9_]* + 8ull, 0, [a-z0-9_]*, [a-z0-9_]*, [a-z0-9_]*, [a-z0-9_]*, [a-z0-9_]*);\$" "$dir/reading.c")" = 1 ] &&
                grep -q "^function $several: .*; a variable number of arguments, in rcx rdx rsi r8 r9; " "$dir/stack.txt" &&
                grep -q "^function $several: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                { echo "recompiler: the function with a variable number of arguments is not read as one, or was not compared" >&2; exit 1; }
            # A result in two registers (pair()): the function says the second before it returns,
            # the caller reads it by name where the call returned, also where it is read only
            # through a meeting of paths (halves()); both are compared. A wrong second result is
            # found below.
            pair=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . pair$/\1/p')
            halves=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . halves$/\1/p')
            sed -n "/ f_$pair(.*{\$/,/^}/p" "$dir/reading.c" | grep -q '^    rc_give(rdx, r_rdx_2); return r_rax_2;$' &&
                sed -n "/ f_$halves(.*{\$/,/^}/p" "$dir/reading.c" | grep -q ' = rc_given(rdx);$' &&
                ! sed -n "/ f_$halves(.*{\$/,/^}/p" "$dir/reading.c" | grep -q 'rc_left(rdx)' &&
                grep -q "^function $pair: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" &&
                grep -q "^function $halves: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                { echo "recompiler: a result in two registers is not carried from the return to the caller, or was not compared" >&2; exit 1; }
            # What a register held is not read where only the part written after is read (a write
            # of its low byte, bits.h), and a word of the stack that is nothing but a callee's
            # argument is a variable.
            [ "$(grep -c 'ffffffffffffff00ull' "$dir/reading.c")" -le 2 ] && grep -q "; passed to a callee; a callee's argument, a variable\$" "$dir/frame.txt" ||
                { echo "recompiler: the reading form reads what a register held around a byte written, or keeps a callee's argument in the frame" >&2; exit 1; }
            # A jump by address goes where a run saw it go also when the switch does not own the
            # place (another way leads there): a case that goes there. And what is not compared
            # for bytes nobody set is said, and is padded() alone.
            shared=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . shared$/\1/p')
            padded=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . padded$/\1/p')
            sed -n "/ f_$shared(.*{\$/,/^}/p" "$dir/reading.c" | grep -q '^ *case UINT64_C(0x[0-9a-f]*): goto L_[0-9a-f]*;$' &&
                grep -q "^function $shared: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                { echo "recompiler: a case of a switch that another way leads to is not written or was not compared" >&2; exit 1; }
            # A byte read at a register's address plus one and used after the register moved on
            # is read through what the register was (digits()). A vector register given beside
            # the result is said before the return and read where the call returned (two_kinds()
            # and uses_two()).
            digits=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . digits$/\1/p')
            two_kinds=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . two_kinds$/\1/p')
            uses_two=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . uses_two$/\1/p')
            grep -q "^function $digits: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                { echo "recompiler: a byte read before its register moved on is read after it in the reading form" >&2; exit 1; }
            sed -n "/ f_$two_kinds(.*{\$/,/^}/p" "$dir/reading.c" | grep -q 'rc_give_vector(xmm0, r_xmm0); return ' &&
                sed -n "/ f_$uses_two(.*{\$/,/^}/p" "$dir/reading.c" | grep -q '^    r_xmm0 = rc_given_vector(xmm0);$' &&
                grep -q "^function $uses_two: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                { echo "recompiler: a vector register given beside a result does not reach the caller in the reading form" >&2; exit 1; }
            # The front end's helpers run on the state (section 0.64), and what each call of one says it
            # touches is what is put there and read back: a double handed on by a caller that does
            # not name its register, one its caller only hands to a helper, and the x87's top moved
            # by a called function. No function is left for want of a helper.
            for name in shifted root_of eighths passes_on rounds_root to_x87 on_x87; do
                at=$(nm "$out/guest" | sed -n "s/^0*\([0-9a-f]*\) . $name\$/\1/p")
                grep -q "^function $at: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                    { echo "recompiler: $name() of the reading form was not compared" >&2; cat "$out/read.log"; exit 1; }
            done
            root_of=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . root_of$/\1/p')
            ! grep -q ' times: a helper' "$out/read.log" && grep -q "^IrV128 f_$root_of(uint64_t r_rdi) {\$" "$dir/reading.c" &&
                grep -q "^function $root_of: .*; takes rdi; gives xmm0; " "$dir/stack.txt" ||
                { echo "recompiler: what only a helper reads or writes is not in a signature, or a helper did not run" >&2; exit 1; }
            # A helper that is a function of vector registers is written as one (section 0.66), and a word
            # everybody shares is read where it is used: the x87's check before an instruction is a line.
            eighths=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . eighths$/\1/p')
            [ "$(sed -n "/^uint32_t f_$eighths(IrV128 r_xmm0) {\$/,/^}/p" "$dir/reading.c" | grep -c '^    r_xmm0 = addsd(r_xmm0, r_xmm0);$')" = 3 ] &&
                [ "$(grep -c ' = (rc_helper("sse", ' "$dir/reading.c")" = 1 ] && # pcmpestri, which reads rax and rdx besides
                grep -q '^    if (u16((rc_load(st + 194, 2) & ~rc_load(st + 192, 2)) & 0x3full) != 0ull) { rc_trap(7, ' "$dir/reading.c" ||
                { echo "recompiler: a helper is not written as the function it is, or a shared word not where it is read" >&2; exit 1; }
            # What counts from where a table of the program's lies is no structure's address, though it
            # is added to a constant; a local's address handed over after the named arguments has left;
            # and a jump in place of a return gives what the function it goes to gives, and what the
            # function had that that one keeps (section 0.67).
            for name in same_letters has_filled both_at_once ends_there both_results; do
                at=$(nm "$out/guest" | sed -n "s/^0*\([0-9a-f]*\) . $name\$/\1/p")
                grep -q "^function $at: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                    { echo "recompiler: $name's reading form was not compared, or differs" >&2; exit 1; }
            done
            letters=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . same_letters$/\1/p')
            table=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . folded$/\1/p')
            sed -n "/ f_$letters(.*{\$/,/^}/p" "$dir/reading.c" | grep -q "g_$table\[r_" ||
                { echo "recompiler: an index of a table of the program's is not written as one" >&2; exit 1; }
            grep -q ' const uint64_t its = f_[0-9a-f]*(.*); rc_give(rdx, .*); return its;$' "$dir/reading.c" ||
                { echo "recompiler: a jump in place of a return loses its result" >&2; exit 1; }
            # A jump by address in place of a return is a call, its result the function's (section 0.76).
            pointer=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . jumps_by_address$/\1/p')
            sed -n "/ f_$pointer(.*{\$/,/^}/p" "$dir/reading.c" | grep -q '^ *return rc_call(r_[a-z0-9_]*, p_rdi, p_rsi);$' &&
                grep -q "^function $pointer: [1-9][0-9]* calls compared, 0 differ$" "$dir/reading_run.txt" ||
                { echo "recompiler: a jump by address in place of a return is not written as a call, or was not compared" >&2; exit 1; }
            # x compared equal with x is ones whatever x was (section 0.68): the function called before
            # does not give the register, and nothing is read of what it left there.
            ones=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . ones_after$/\1/p')
            leaves=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . leaves_vector$/\1/p')
            grep -q "^function $ones: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" &&
                sed -n "/ f_$ones(.*{\$/,/^}/p" "$dir/reading.c" | grep -q '(IrV128){~0ull, ~0ull}' &&
                ! sed -n "/ f_$ones(.*{\$/,/^}/p" "$dir/reading.c" | grep -q 'rc_given\|rc_left\|rc_entry' &&
                grep -q "^function $leaves: .*; gives rax; " "$dir/stack.txt" ||
                { echo "recompiler: a register filled with ones is read as what it held before" >&2; exit 1; }
            # Whose the frame's bytes are (section 0.70): words on the stack handed to a function that
            # hands their address on, and a local whose address meets another pointer, are not private.
            telling=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . telling$/\1/p')
            counted=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . counted$/\1/p')
            [ "$(awk -v of="$telling:" '/^function/ { in_it = $2 == of } in_it' "$dir/frame.txt" | grep -c ' may be passed to a callee')" -ge 4 ] ||
                { echo "recompiler: the words telling() pushes for told() are said to be its own" >&2; exit 1; }
            sed -n "/^function $counted:/,/object/p" "$dir/frame.txt" | grep -q '^  -24 8 bytes: .*; reachable$' ||
                { echo "recompiler: counted()'s record is said to be seen by nobody else" >&2; exit 1; }
            # What an instruction that writes a part of a register leaves of it is no read (section 0.69):
            # the functions called before such a one give their result and nothing else.
            for name in leaves_count leaves_half; do
                left=$(nm "$out/guest" | sed -n "s/^0*\\([0-9a-f]*\\) . $name\$/\\1/p")
                grep -q "^function $left: .*; takes rdi; gives rax; " "$dir/stack.txt" ||
                    { echo "recompiler: $name is said to give what its caller only leaves as it was" >&2; exit 1; }
            done
            # Arguments on the stack (section 0.65): read through the caller's stack pointer where the
            # caller does not know how far it has moved it; and of more than 8 bytes, a long double,
            # two words, which the called function changes as its own and the caller has as one thing.
            for name in weighs deepens twice_long long_twice; do
                at=$(nm "$out/guest" | sed -n "s/^0*\([0-9a-f]*\) . $name\$/\1/p")
                grep -q "^function $at: 20 calls compared, 0 differ\$" "$dir/reading_run.txt" ||
                    { echo "recompiler: $name() of the reading form was not compared" >&2; cat "$out/read.log"; exit 1; }
            done
            twice_long=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . twice_long$/\1/p')
            grep -q "^uint32_t f_$twice_long(uint64_t stack_0, uint64_t stack_8) {\$" "$dir/reading.c" &&
                grep -q '^    uint64_t r_rax[_0-9]* = f_[0-9a-f]*(r_rdi, mem64(r_rsp[_0-9]* + 8ull), mem64(r_rsp[_0-9]* + 16ull));$' "$dir/reading.c" &&
                ! grep -q 'rc_stack(' "$dir/reading.c" ||
                { echo "recompiler: arguments on the stack are not written as expected" >&2; exit 1; }
            if [ -f "$dir/reading_unset.so" ]; then
                grep -q "^function $padded: 0 calls compared, 0 differ; not compared: what no statement set: " "$dir/reading_run.txt" &&
                    [ "$(grep -c 'not compared: what no statement set: ' "$dir/reading_run.txt")" = 1 ] ||
                    { echo "recompiler: a copy of bytes nobody set is not told from a difference, or more than that is" >&2; exit 1; }
            fi
            # A wrong reading form is found: hash() with another multiplier gives
            # another result, fill() with another multiplier (of four steps at once,
            # as it is compiled) stores other bytes, named() asking for another system call,
            # pair() giving another second result, a word of memory shifted as the 32 bits it is in C.
            for wrong in 's/0x1000193ull/0x1000195ull/:its result' 's/0x979e791ull/0x979e793ull/:memory' 's/ = 0x3full;/ = 0x3eull;/:system call 62 where the interpreter made 63' \
                's/(uint64_t)u32s(r_rdi)/u32s(r_rdi)/:its result' \
                's/rc_give(rdx, r_rdx_2); return r_rax_2;/rc_give(rdx, r_rdx_2 ^ 0xffff00ull); return r_rax_2;/:its result'; do
                mkdir -p "$dir/wrong"
                sed "${wrong%%:*}" "$dir/reading.c" >"$dir/wrong/reading.c"
                cmp -s "$dir/reading.c" "$dir/wrong/reading.c" && { echo "recompiler: the reading form lacks the constant to change (${wrong%%:*})" >&2; exit 1; }
                cp "$dir/reading_run.c" "$dir/reading.ld" "$dir/wrong/"
                # shellcheck disable=SC2086
                (cd "$dir/wrong" && "$cc" $reading_flags reading_run.c reading.ld -o reading.so)
                if [ -f "$dir/reading_unset.so" ]; then # a wrong text is found with the second library there too
                    # shellcheck disable=SC2086
                    (cd "$dir/wrong" && "$cc" $unset_flags reading_run.c reading.ld -o reading_unset.so)
                fi
                if "$out/rc_guest" read "$dir/wrong" 20 "$out/guest" >/dev/null 2>"$out/read.wrong.log"; then
                    echo "recompiler: a wrong reading form (${wrong%%:*}) ran as the interpreter does" >&2; exit 1
                fi
                grep -q " differs in ${wrong#*:} " "$out/read.wrong.log" || { cat "$out/read.wrong.log"; exit 1; }
            done
            sed -n 's/^rc_guest: reading form run: /recompiler: reading form run: /p; s/^rc_guest:   needed /recompiler:   needed /p' "$out/read.log"
        fi
        if grep -q '^ *[^=]* = (uint64_t)&\?[a-z_][a-z0-9_]*\(->f_[0-9a-f]*\)*;$\|^ *[^=]* = S[0-9]*([a-z0-9_]*);$\|\bf_[0-9a-f]*((uint64_t)[a-z_][a-z0-9_]*[,)]' "$dir/reading.c"; then
            echo "recompiler: the reading form writes a conversion that is all of what is assigned or handed" >&2; exit 1
        fi
        # Parameters in the order the program's own functions take them (the most taken first), those on
        # the stack after them, at the call too; a call by address is read for its result and arguments.
        # With what they are (types.h): hash(p, n) takes an address and gives 32 bits.
        grep -q '^uint32_t f_[0-9a-f]*(ptr_t r_rdi, uint64_t r_rsi) {$' "$dir/reading.c" ||
            { echo "recompiler: the reading form has no function of an address and a count that gives 32 bits" >&2; exit 1; }
        grep -q '^[a-z0-9_]* f_[0-9a-f]*(.*int32_t [ar]_rdx.*) {$' "$dir/reading.c" && grep -q '^    uint64_t r_rdx = a_rdx;$' "$dir/reading.c" ||
            { echo "recompiler: the reading form has no parameter extended with its sign, or none that is a name apart from its register" >&2; exit 1; }
        grep -q ' types: [1-9][0-9]* of [0-9]* parameters in general registers are addresses, .* [1-9][0-9]* an address of mapped memory, 0 neither, and the results [0-9]*: 0 neither; ' \
            "$out/emit.$level.log" || { grep ' types: ' "$out/emit.$level.log" >&2; echo "recompiler: level $level: the run does not agree with the types" >&2; exit 1; }
        grep -q '^function [0-9a-f]*: takes rdi an address, rsi 64 bits,; gives 32 bits$' "$dir/types.txt" ||
            { echo "recompiler: level $level: types.txt lacks hash(p, n)" >&2; exit 1; }
        # The frame's objects by what they are made of: r[4] of the interpreter an array, indexed;
        # a record's fields by name; a buffer written a byte at a time bytes.
        grep -q '^    uint32_t frame_[0-9]*\[4\];$' "$dir/reading.c" && grep -q '^ *frame_[0-9]*\[[rv][a-z0-9_]*\] = ' "$dir/reading.c" ||
            { echo "recompiler: the reading form has no array of the frame indexed by a register" >&2; exit 1; }
        grep -q '^    struct { uint32_t f_0; uint32_t f_4; uint32_t f_8; } __attribute__((packed)) frame_[0-9]*;$' "$dir/reading.c" &&
            grep -q '^ *frame_[0-9]*\.f_4 = ' "$dir/reading.c" || { echo "recompiler: the reading form has no record of the frame with its fields" >&2; exit 1; }
        grep -q ' objects: of [0-9]*, [1-9][0-9]* are records, [1-9][0-9]* arrays of elements of 2, 4 or 8 bytes and [1-9][0-9]* of bytes; ' "$out/emit.$level.log" ||
            { grep ' objects: of' "$out/emit.$level.log" >&2; echo "recompiler: level $level: no record, array or bytes among the frames' objects" >&2; exit 1; }
        grep -q '^uint32_t f_[0-9a-f]*(uint32_t [ar]_rdi, uint32_t [ar]_rsi, uint32_t [ar]_rdx, uint32_t [ar]_rcx, uint32_t [ar]_r8, uint32_t [ar]_r9, uint64_t stack_0, uint64_t stack_8) {$' "$dir/reading.c" &&
            grep -q ' = f_[0-9a-f]*([a-z_0-9]*, [a-z_0-9]*, [a-z_0-9]*, [a-z_0-9]*, [a-z_0-9]*, [a-z_0-9]*, [a-z_0-9()-]*, [a-z_0-9()-]*);' "$dir/reading.c" &&
            grep -q 'u32(stack_0)\|= stack_8;' "$dir/reading.c" ||
            { echo "recompiler: the reading form has no arguments on the stack in a signature and at its call" >&2; exit 1; }
        grep -q ' r_rax[_0-9]* = rc_call([a-z_0-9]*, r_rdi[_0-9]*);' "$dir/reading.c" ||
            { echo "recompiler: the reading form's call by address has no result and argument" >&2; exit 1; }
        # A frame known whole has no stack pointer in it: its objects by name, calls without their return address.
        grep -q '^    unsigned char frame_[0-9]*\[[0-9]*\];$' "$dir/reading.c" && grep -q 'addr(frame_[0-9]*)' "$dir/reading.c" ||
            { echo "recompiler: level $level: the reading form names no object of a frame"; exit 1; }
        # (_start is entered with a stack nobody says anything of, and moves it for every call
        # with arguments on the stack; deepens moves it by what it is given: not counted.)
        start=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . _start$/\1/p')
        deepens=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . deepens$/\1/p')
        [ "$(sed "/ f_$start(.*{\$/,/^}/d; / f_$deepens(.*{\$/,/^}/d" "$dir/reading.c" | grep -c 'r_rsp[_0-9]* = ')" -lt 8 ] ||
            { echo "recompiler: level $level: the reading form still moves the stack pointer"; exit 1; }
        grep -q "; a call's return address\$" "$dir/frame.txt" && grep -q '^  object -[0-9]* [0-9]* bytes; an array of elements of 4 bytes; its address leaves$' "$dir/frame.txt" &&
            grep -q '^  object -[0-9]* [0-9]* bytes; a record; its address leaves$' "$dir/frame.txt" ||
            { echo "recompiler: level $level: frame.txt has no call's return address or no object"; exit 1; }
        # What nobody reads is not written: no register that only points into the frame, saved registers
        # that are only saved and restored are not there, and no RC_IN or RC_OUT: nothing of it runs.
        if grep -q 'r_rbp[_0-9]* = rc_frame(\|r_rbp[_0-9]* = (\?addr(frame_' "$dir/reading.c"; then
            echo "recompiler: level $level: the reading form assigns a register that only points into the frame"; exit 1
        fi
        [ "$(grep -c 'rc_entry(rbp\|rc_entry(rbx' "$dir/reading.c")" -le 4 ] && ! grep -q 'RC_OUT\|RC_IN' "$dir/reading.c" || # lost(), deepens and _start read rbp
            { echo "recompiler: level $level: the reading form keeps what nobody reads"; exit 1; }
        if grep -q 'rc_mem(\|rc_leave\|goto leave\|rc_check(\|rc_elided(\|flags_unspecified\|RC_FAULT\|RC_MAPPED\|RC_NAME\|RC_KEPT' "$dir/reading.c"; then
            echo "recompiler: the reading form holds what is for running beside the interpreter" >&2; exit 1
        fi
        if command -v python3 >/dev/null 2>&1; then
            python3 "$here/reading_stats.py" "$dir/reading.c" | sed 's/^/recompiler: /'
            # Nothing is given a value nobody reads (tidy.c).
            python3 "$here/reading_stats.py" "$dir/reading.c" | grep -q '^reading: 0 variables given a value nobody reads$' ||
                { echo "recompiler: the reading form gives a variable a value nobody reads" >&2; exit 1; }
            # One value has one name: which register held it is nothing a reader is told (the emitter's
            # variables: one that only copies another is that one; a value put into one is declared as it).
            python3 "$here/reading_stats.py" "$dir/reading.c" | grep -q '^reading: 0 lines not indented by their braces$' ||
                { echo "recompiler: the reading form is not indented by its braces, which the pass over its jumps goes by" >&2; exit 1; }
            python3 "$here/reading_stats.py" "$dir/reading.c" | grep -q '^reading: 0 values given a second name$' ||
                { echo "recompiler: the reading form gives a value a second name" >&2; exit 1; }
            # A value put into a variable with other writers is given to it where it is computed
            # (a counter is `r = r + 1`), but not where the variable's earlier value is still read
            # after that: relink_move's next node is a value of its own until the node at hand is done with.
            grep -Eq '^ *(r_[a-z0-9_]+) = \1 [-+] [0-9a-fx]+ull;$' "$dir/reading.c" ||
                { echo "recompiler: the reading form has no variable counted in place" >&2; exit 1; }
            # The call by address is given what the function a run saw it go to takes, and the
            # result nobody in handed_on names is a variable.
            grep -q '^ *uint64_t r_rax = rc_call(r_rdi, r_rdi, p_rsi, r_rdx_[0-9]*);$' "$dir/reading.c" && grep -A1 '= rc_call(r_rdi, r_rdi, p_rsi, ' "$dir/reading.c" | grep -q '^ *return r_rax;$' ||
                { echo "recompiler: the reading form's call by address lacks its arguments or its result" >&2; exit 1; }
            # A jump to another function is `return f(...)`: of the function that never names a
            # register of its own, with its parameter.
            grep -A1 '^uint32_t f_[0-9a-f]*(uint32_t p_rdi) {$' "$dir/reading.c" | grep -q '^    return f_[0-9a-f]*(p_rdi);$' &&
                grep -q '^    return f_[0-9a-f]*(r_rdi_[0-9]*);$' "$dir/reading.c" ||
                { echo "recompiler: the reading form's jump to another function is not a return of its call" >&2; exit 1; }
            # What a call left in a register that is read after it and is not its result is said
            # (`rc_left`), and the stack pointer after a call where the frame is not known; so no
            # variable is read before it has a value (clang says, where there is one).
            grep -q '^ *\(uint64_t \)\?r_[a-z0-9_]* = rc_left([a-z0-9]*);' "$dir/reading.c" &&
                grep -q '^ *r_rsp_[0-9]* = r_rsp_[0-9]* + 8ull;$' "$dir/reading.c" ||
                { echo "recompiler: the reading form does not say what a call left in a register read after it" >&2; exit 1; }
            if command -v clang >/dev/null 2>&1; then
                if clang -std=c11 -D_GNU_SOURCE -Wuninitialized -Wno-int-conversion -Wno-incompatible-pointer-types -I "$runtime" \
                    -fsyntax-only "$dir/reading.c" 2>&1 | grep -q 'is uninitialized when used here'; then
                    echo "recompiler: the reading form reads a variable that has no value yet" >&2; exit 1
                fi
            else
                echo "recompiler: no clang: the reading form's variables not checked for a read before a value"
            fi
            # handed_in stores its argument in its frame and gives the callee the address: the cell
            # is an object of the frame (not where a register is saved), the store is written, and
            # the callee is handed the address itself (a known address of the frame is written as
            # that, whichever register holds it).
            grep -A1 '^ *frame_16.f_0 = r_rsi;$' "$dir/reading.c" | grep -q ' = f_[0-9a-f]*(addr(frame_16));$' ||
                { echo "recompiler: the reading form loses the store to the frame's cell whose address a callee is given, or the address" >&2; exit 1; }
            # relink_move's loop starts at its first instruction: what the loop starts with is an
            # argument (stack.c, loop_starts_with), in the signature and where it is called.
            grep -q '^void f_[0-9a-f]*(struct s[0-9]* \*r_rdi, [a-z_0-9]* r_rsi) {$' "$dir/reading.c" ||
                { echo "recompiler: the reading form's relink_move does not take the list" >&2; exit 1; }
            if grep -q '^ *r_rdi = r_rdi->f_0;$' "$dir/reading.c" || ! grep -q '^ *struct s[0-9]* \*const v[0-9]* = r_rdi->f_0;$' "$dir/reading.c"; then
                echo "recompiler: the reading form gives relink_move's next node to the variable still read" >&2; exit 1
            fi
            grep -q '\b\([rv][a-z0-9_]*\) = \1;' "$dir/reading.c" &&
                { echo "recompiler: the reading form gives a name its own value" >&2; exit 1; }
            # A variable given its one value is declared there.
            grep -q '^ *uint64_t r_[a-z0-9_]* = ' "$dir/reading.c" ||
                { echo "recompiler: the reading form declares no variable where it is given its value" >&2; exit 1; }
            # The structure (recompiler/structure.h): the blocks are written from the entry down the
            # dominators, so few jumps are left to write; the interpreter's jump by address is a
            # switch of the addresses the run saw; a short block that returns is written again
            # where it is jumped to, so more returns than functions.
            gotos=$(grep -c 'goto L_' "$dir/reading.c")
            # (Two of them are several()'s: its loop is compiled as two turns at once, each with
            # two ways to fetch an argument, and the second turn is entered from both of the first's.)
            [ "$gotos" -le 17 ] || { echo "recompiler: the reading form has $gotos lines with a goto, more than 17" >&2; exit 1; }
            grep -q '^ *switch (v[0-9]*) {$' "$dir/reading.c" && grep -q '^ *default: return rc_jump(v[0-9]*);$' "$dir/reading.c" &&
                [ "$(grep -c '^ *case UINT64_C(0x[0-9a-f]*):;$' "$dir/reading.c")" -ge 6 ] ||
                { echo "recompiler: the reading form has no switch with its cases" >&2; exit 1; }
            [ "$(grep -c '^ *return' "$dir/reading.c")" -gt 19 ] ||
                { echo "recompiler: the reading form has no return written again where it is jumped to" >&2; exit 1; }
            # Made to be read (emit_c.c, tidy_reading): no line for an instruction's address, no
            # label nobody jumps to, lines indented by their braces, values numbered from 1 in each
            # function, a load read once written where it is read.
            if grep -q '^ *// [0-9a-f]*$' "$dir/reading.c"; then echo "recompiler: the reading form has a line for an instruction's address" >&2; exit 1; fi
            for label in $(grep -o '^ *L_[0-9a-f]*:;$' "$dir/reading.c" | tr -d ' :;'); do
                grep -q "goto $label;" "$dir/reading.c" || { echo "recompiler: the reading form has label $label and no jump to it" >&2; exit 1; }
            done
            grep -q '^            [a-z]' "$dir/reading.c" && grep -q '^    const uint64_t v1 = ' "$dir/reading.c" ||
                { echo "recompiler: the reading form is not indented, or its values are not numbered from 1" >&2; exit 1; }
            grep -q ' = mem[0-9]*(.*) [-+&|^] \|(mem[0-9]*(' "$dir/reading.c" ||
                { echo "recompiler: the reading form has no load written where it is read" >&2; exit 1; }
            # A load or a store through an address of a record is the field (records.h): the tree's node
            # is declared with its four fields, and its fields are read and written by name.
            tr -s ' \n' ' ' <"$dir/reading.c" | grep -q 'struct \(s[0-9]*\) { struct \1 \*f_0; struct \1 \*f_8; uint32_t f_10; uint32_t f_14; } __attribute__((packed));' ||
                { echo "recompiler: the reading form does not declare the tree's node" >&2; exit 1; }
            grep -q -- '^ *[a-z0-9_]*->f_8 = [a-z0-9_]*;$' "$dir/reading.c" && grep -q '^ *struct s[0-9]* \*\(const \)\?[a-z0-9_]* = [a-z0-9_]*->f_8;$' "$dir/reading.c" ||
                { echo "recompiler: the reading form does not read and write the node's fields by name" >&2; exit 1; }
                        # A register is a variable for each unrelated thing it holds; one that holds a structure's address, and a
            # parameter that is one, are declared so and their fields read through them.
            grep -q '^    uint64_t r_[a-z0-9]*_2[,;]' "$dir/reading.c" && grep -q '^[a-z_0-9]* f_[0-9a-f]*(struct s[0-9]* \*r_rdi' "$dir/reading.c" &&
                grep -q '[ (]r_[a-z0-9_]*->f_[0-9a-f]*\|struct s[0-9]* \*const v[0-9]* = r_[a-z0-9_]*;' "$dir/reading.c" ||
                { echo "recompiler: the reading form has no register split into variables, or no parameter declared a structure's address" >&2; exit 1; }
            # A function that returns a structure's address is declared so, returns the variable as it is and
            # is assigned to one without a conversion.
            grep -q '^struct s[0-9]* \*f_[0-9a-f]*(.*) {$' "$dir/reading.c" && grep -q '^ *return r_[a-z0-9_]*;$' "$dir/reading.c" &&
                grep -q '^ *r_[a-z0-9_]* = f_[0-9a-f]*(' "$dir/reading.c" ||
                { echo "recompiler: the reading form has no function declared to return a structure's address" >&2; exit 1; }
            # Nothing is written after a call that does not return.
            grep -q '); rc_never();$' "$dir/reading.c" ||
                { echo "recompiler: the reading form goes on after a call that does not return" >&2; exit 1; }
            # A structure's address is compared as it is, and one plus a field's place is that field's address.
            grep -q '[( ][vr][a-z0-9_]* [=!]= 0[) ]' "$dir/reading.c" && grep -q '[( ]&[vr][a-z0-9_]*->f_' "$dir/reading.c" ||
                { echo "recompiler: the reading form compares no address as one, or writes no field's address" >&2; exit 1; }
# A value that is a structure's address is declared as one, and its fields are read through it.
            grep -q '^ *struct s[0-9]* \*const v[0-9]* = .*;$' "$dir/reading.c" && grep -q '[ (][rv][a-z0-9_]*->f_[0-9a-f]*' "$dir/reading.c" ||
                { echo "recompiler: the reading form declares no value as a structure's address" >&2; exit 1; }
            # A load or a store at a constant address is the variable there, at a constant plus a
            # scaled value an element of the array there (globals.h): both are declared and used.
            grep -q '^extern uint32_t g_[0-9a-f]*;$' "$dir/reading.c" && grep -q '^extern uint64_t g_[0-9a-f]*\[\];$' "$dir/reading.c" ||
                { echo "recompiler: the reading form declares no variable or no array at a constant address" >&2; exit 1; }
            grep -v '^extern' "$dir/reading.c" | grep -q 'g_[0-9a-f]*\[[a-z_0-9]*\]' ||
                { echo "recompiler: the reading form reads no element of an array at a constant address" >&2; exit 1; }
        else
            echo "recompiler: the reading form's numbers skipped: no python3"
        fi
    fi
    if [ "$level" -ge 3 ]; then
        grep -q '; [1-9][0-9]* without the flags), 0 differ$' "$out/run.$level.log" || { cat "$out/run.$level.log"; exit 1; }
    fi
    # With structure (level 5) the function that hashes has its loop as a loop, left by a break.
    if [ "$level" = 5 ]; then
        grep -q '^for (;;) {$' "$dir"/f_*.c && grep -q '{ break; }' "$dir"/f_*.c ||
            { echo "recompiler: level 5: no loop written as one" >&2; exit 1; }
    fi
    # Where the stack pointer is (recompiler/stack.h): known for the functions that return, and
    # the run moved it between blocks by what the analysis says.
    # The records reached through addresses (records.h): the guest's tree node, two addresses and
    # two counters, is one of them, with its four fields and no other.
    # (One record has fields that overlap: padded()'s, whose first four bytes are a field and
    # are also read with the four nobody set after them, when the record is copied whole.)
    grep -q ' records: [1-9][0-9]* loads and stores through a value plus a constant, [1-9][0-9]* of them in the [1-9][0-9]* records of two or more fields (1 with fields that overlap' \
        "$out/emit.$level.log" || { cat "$out/emit.$level.log"; exit 1; }
    grep -A4 '^record [0-9]*: 4 fields, accessed in 1 functions; s[0-9]*$' "$dir/records.txt" | tr -s ' \n' ' ' |
        grep -q '+0 8 bytes: [0-9]* loads, [0-9]* stores +0x8 8 bytes: [0-9]* loads, [0-9]* stores +0x10 4 bytes: [0-9]* loads, [0-9]* stores +0x14 4 bytes: [0-9]* loads, [0-9]* stores' ||
        { echo "recompiler: level $level: records.txt has no record of the tree's node"; exit 1; }
    # Across a call it goes one way: the callers' values have the node's fields as "a callee's", and
    # the function that walks the tree takes its address in its first argument's register.
    node=$(sed -n 's/^record \([0-9]*\): 4 fields, accessed in 1 functions; s[0-9]*$/\1/p' "$dir/records.txt" | head -1)
    # The callers' values and the callee's argument are one structure: one layout for them all.
    [ "$(grep '^record [0-9]*: 4 fields, accessed in [01] functions; s[0-9]*$' "$dir/records.txt" | sed 's/.*; //' | sort -u | wc -l)" = 1 ] ||
        { echo "recompiler: level $level: the tree's node has more than one layout"; exit 1; }
    grep -q "^function [0-9a-f]* rdi: record $node\$" "$dir/records.txt" ||
        { echo "recompiler: level $level: no function takes the tree's node in rdi"; exit 1; }
    grep -A4 '^record [0-9]*: 4 fields, accessed in 0 functions; s[0-9]*$' "$dir/records.txt" | grep -c "a callee's" | grep -q '^[1-9]' ||
        { echo "recompiler: level $level: no caller's value has the node's fields from its callee"; exit 1; }
    grep -q ' stack: 104 of 107 functions return with the stack pointer moved by a known distance .* [1-9][0-9]* moves of the run checked, 0 differ$' \
        "$out/emit.$level.log" || { cat "$out/emit.$level.log"; exit 1; }
    grep -q ' stack: an unknown callee is taken to keep rbx rbp ' "$out/emit.$level.log" ||
        { echo "recompiler: level $level: the registers an unknown callee keeps were not found" >&2; exit 1; }
    # A jump to another function's entry leaves the function (func.h): jumps_on, jumps_only (and ends_there, to gives_one, by_call, to by_jump, jumps_with_vector, jumps_with_stack and tells_on) have
    # one block each, not jumped_to's too, and take and give what jumped_to does; the run's steps
    # there are the program's jumps (the "0 outside it" above).
    [ "$(grep -c '^  jumps to: [0-9a-f]*$' "$dir/program.txt")" = 7 ] ||
        { echo "recompiler: level $level: the jumps to another function are not seven of the program's" >&2; exit 1; }
    [ "$(awk '/^function /{one = / 1 blocks, 0 edges, 0 calls$/} /^  jumps to: [0-9a-f]*$/{n += one} END {print n + 0}' "$dir/program.txt")" = 7 ] ||
        { echo "recompiler: level $level: a function left by a jump to another has that one's blocks" >&2; exit 1; }
    [ "$(grep -c '^function [0-9a-f]*: returns with the stack pointer +8; takes rdi; gives rax; ' "$dir/stack.txt")" -ge 2 ] &&
        grep -q '^function [0-9a-f]*: returns with the stack pointer +8; takes rsi rdi; gives rax; keeps rcx rdx rbp rsi r8 ' "$dir/stack.txt" ||
        { echo "recompiler: level $level: a function left by a jump does not take, give and keep as the one it jumps to" >&2; exit 1; }
    # What a function takes is read by code a path reaches, and not by x ^ x: clears_vector clears
    # xmm0 before it reads it, and the bytes after gives_up's call of a function that never returns
    # read r12 and r13. Nothing else in the guest takes one of the three, but eighths, whose
    # argument is in xmm0, and the three that pass a double from one to the next.
    eighths=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . eighths$/\1/p')
    grep -q "^function $eighths: .*; takes xmm0; gives rax; " "$dir/stack.txt" ||
        { echo "recompiler: level $level: a vector register only a helper reads is not an argument" >&2; exit 1; }
    doubles=$(nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) . \(doubles\|whole_part\|jumps_with_vector\)$/^function \1: /p')
    if grep -v -e "^function $eighths: " -e "$doubles" "$dir/stack.txt" | grep -q 'takes[^;]*\b\(r12\|r13\|xmm0\)\b'; then
        echo "recompiler: level $level: a function takes a register only x ^ x or code no path reaches reads" >&2; exit 1
    fi
    # What unreached code leaves in a register says nothing where it jumps back to (loops_back
    # keeps rbp), and a register kept over a call has lost no address (kept_over's frame is known
    # whole: the count of frames above; the one frame given up is lost()'s).
    [ "$(grep -c '; takes rdi; gives rax; may use rbp; keeps rcx rdx rbp rsi rdi ' "$dir/stack.txt")" = 2 ] || # gives_up and loops_back
        { echo "recompiler: level $level: a function is not said to keep a register its unreached code restores" >&2; exit 1; }
    # A call by address and the functions a run saw it go to (stack.c): handed_to is only ever called
    # so, and takes and gives what it does; handed_on, which never touches its second argument,
    # takes it because handed_to does, and its result is the one handed_to left.
    grep -q '^function [0-9a-f]*: .*; takes rdx rsi; gives rax; ' "$dir/stack.txt" ||
        { echo "recompiler: level $level: the function only called by address has no arguments and result" >&2; exit 1; }
    grep -q '^function [0-9a-f]*: .*; takes rsi rdi; gives rax[ ;].* calls asked: seen to use rsi rdi$' "$dir/stack.txt" ||
        { echo "recompiler: level $level: handed_on does not take what the function it calls by address takes" >&2; exit 1; }
    # What the run saw the functions depend on (rc_guest.c, ask): handed_in only stores its second
    # argument in its frame, for a callee that is handed the address. By the code it takes it
    # (stack.h, placed), and called with another value there it returned another.
    grep -q '^function [0-9a-f]*: .*; takes rsi; gives rax; .*; [1-9][0-9]* calls asked: seen to use rsi$' "$dir/stack.txt" ||
        { echo "recompiler: level $level: handed_in does not take its second argument" >&2; exit 1; }
    # (On the run's word alone: what tells_on hands on to a function of a variable number of arguments.)
    grep -q " signatures: [1-9][0-9]* of 107 functions were asked what they depend on .* 5 more are taken on the run's word alone; " \
        "$out/emit.$level.log" || { grep ' signatures: ' "$out/emit.$level.log" >&2; exit 1; }
    # The frames (recompiler/frame.h): cells nobody else can see are found, saved registers among
    # them, and no call of the run changed one.
    # The frames' objects against the run: every access of a known frame the interpreter made lies in
    # one object, and a callee reaches only an object whose address left (or what it was passed).
    grep -q ' objects: [1-9][0-9]* accesses of known frames in the run ([1-9][0-9]* by callees) against [1-9][0-9]* objects: 0 reach across the end of their object, 0 by a callee where no address led, 0 at no known place; callees reached [1-9][0-9]* of the [1-9][0-9]* objects' \
        "$out/emit.$level.log" || { grep ' objects: ' "$out/emit.$level.log" >&2; echo "recompiler: level $level: the run does not agree with the frames' objects" >&2; exit 1; }
    grep -q ' frame: 104 of 107 functions have their frame known whole, .* [1-9][0-9]* of [0-9]* saved registers are private, [1-9][0-9]* of them and [0-9]* of [0-9]* locals, in [1-9][0-9]* functions, may be variables; over the calls of the run [1-9][0-9]* private cells were held, 0 changed$' \
        "$out/emit.$level.log" || { cat "$out/emit.$level.log"; exit 1; }
    # lost() reads its frame pointer after a callee that is not known to keep it: its frame is not known whole.
    grep -q '^function [0-9a-f]*: frame not known whole; a register that held an address of it is read after something not known to keep it$' "$dir/frame.txt" ||
        { echo "recompiler: level $level: frame.txt has no frame whose address was lost" >&2; exit 1; }
    grep -q '^  -8 8 bytes: saved rbp; .*; private, a variable$' "$dir/frame.txt" && grep -q '; reachable$' "$dir/frame.txt" ||
        { echo "recompiler: level $level: frame.txt lacks a private saved register or a reachable cell" >&2; exit 1; }
    # What passes between functions: hash(p, n) and insert(n, k) take their two arguments and give
    # their result (insert() clears a vector register, x ^ x, and stores it: it does not take it).
    [ "$(grep -c '; takes rsi rdi; gives rax; ' "$dir/stack.txt")" -ge 2 ] ||
        { echo "recompiler: level $level: stack.txt lacks the arguments and result of hash() or insert()" >&2; cat "$dir/stack.txt" >&2; exit 1; }
    # The program's values (recompiler/values.h): writes nothing needs are found, most of them
    # once a call and a return show the flags only where the other side reads them. (Three returns do:
    # by_guess's, after which in_data calls an address no run saw it call, and through_jumps's
    # and through_pointer's, after which _start calls what ends with a jump by address: whom that reaches nobody knows.)
    grep -q ' values: [1-9][0-9]* writes of registers and flags, [1-9][0-9]* not needed ([1-9][0-9]* when every leave shows the flags), .* [1-9][0-9]* of [0-9]* calls and the returns of 3 functions show the flags$' \
        "$out/emit.$level.log" || { cat "$out/emit.$level.log"; exit 1; }
    # What passes between functions (recompiler/values.h): insert() reads what its own call returned.
    grep -q 'to [0-9a-f]* reads: \(.* \)\?rax\( \|$\)' "$dir/values.txt" || { echo "recompiler: level $level: values.txt lacks a result read" >&2; exit 1; }
    # The functions no run called are found, each by what shows it (entries.h); the cases of a switch
    # the run did not take are none.
    for found in "untouched:the file's unwind table" "in_data:a guess: its address is in the data" "in_code:a guess: its address is in the code" \
        "by_guess:a guess: one that is a guess calls it" "by_call:a call" "by_jump:a jump of another function" "chooses:a run called it" "by_case:a call"; do
        at=$(nm "$out/guest" | sed -n "s/^0*\([0-9a-f]*\) . ${found%%:*}\$/\1/p")
        grep -A3 "^function $at\b" "$dir/program.txt" | grep -qx "  found by: ${found#*:}" ||
            { echo "recompiler: level $level: ${found%%:*} ($at) is not found by: ${found#*:}" >&2; exit 1; }
    done
    # Where a switch goes (recompiler/switch.h): three places of chooses' four words, and nowhere
    # else, by the check before it; two of chooses_unchecked's, which nothing says are all.
    for switch in "chooses:7:1, nowhere else: [0-9a-f]* [0-9a-f]* [0-9a-f]*" "chooses_unchecked:3:0: [0-9a-f]* [0-9a-f]*"; do
        at=$(nm "$out/guest" | sed -n "s/^0*\([0-9a-f]*\) . ${switch%%:*}\$/\1/p") places=${switch#*:}
        grep -A4 "^function $at\b.*, ${places%%:*} blocks" "$dir/program.txt" | grep -qx "  by address at [0-9a-f]*${places#*:[01]}" ||
            { echo "recompiler: level $level: the places ${switch%%:*} ($at) jumps to are not ${places#*:[01]}" >&2; grep -A4 "^function $at\b" "$dir/program.txt" >&2; exit 1; }
    done
    # A function that only jumps to another (section 0.75) takes what that one takes, in a vector
    # register and on the stack, and gives what it gives.
    # And what a call leaves in the rest of a register a byte of which is written is neither what it
    # gives nor what anybody takes, kept in the frame or handed on (section 0.77).
    for passes in "jumps_with_vector:xmm0; gives xmm0" "jumps_with_stack:rdi stack+0; gives rax" "jumps_by_address:rsi rdi; gives rax" \
        "picks_smaller:rsi rdi; gives rax" "smaller:rsi rdi; gives rax" \
        "seventh_kept:rdi stack+0; gives rax" "leaves_rest:rdi; gives rax" "byte_of_rest:rcx rdi; gives rax" "keeps_rest:rdi; gives rax"; do
        at=$(nm "$out/guest" | sed -n "s/^0*\([0-9a-f]*\) . ${passes%%:*}\$/\1/p")
        grep -q "^function $at: .*; takes ${passes#*:};" "$dir/stack.txt" ||
            { echo "recompiler: level $level: ${passes%%:*} ($at) does not take ${passes#*:}" >&2; grep "^function $at:" "$dir/stack.txt" >&2; exit 1; }
    done
    sed -n 's/^function \([0-9a-f]*\).*/\1/p' "$dir/program.txt" | sort >"$dir/found.list"
    nm "$out/guest" | sed -n 's/^0*\([0-9a-f]*\) [Tt] .*/\1/p' | sort >"$dir/real.list"
    [ -z "$(comm -23 "$dir/found.list" "$dir/real.list")" ] ||
        { echo "recompiler: level $level: found functions that are none: $(comm -23 "$dir/found.list" "$dir/real.list" | tr '\n' ' ')" >&2; exit 1; }
    # What is known of each function besides its code (RcFacts): here, the text print() points at and the system calls (write, uname, exit_group).
    grep -q '^  text: "0123456789abcdef"$' "$dir/program.txt" && grep -q '^  system calls seen: 63 1 231$' "$dir/program.txt" ||
        { echo "recompiler: level $level: program.txt lacks the facts" >&2; exit 1; }
    sed -n "s/^rc_guest: /recompiler: level $level: /p" "$out/emit.$level.log" "$out/run.$level.log"
done
}

# The reading form as a program of its own (section 0.79): alone.c, which has a C library, emitted
# by one run, compiled with rc_alone.c and run without the runner prints what it prints natively,
# also with arguments the run that emitted it did not have.
check_alone() {
    dir=$out/alone
    mkdir -p "$dir"
    "$zig" cc -target x86_64-linux-musl -mcpu=x86_64 -O2 -fno-sanitize=all -Wall -Wextra -Werror \
        -static -fno-pie -no-pie -Wl,--image-base=0x1000000 "$here/alone.c" -o "$dir/native"
    "$out/rc_guest" emit 9 "$dir" "$dir/native" one 'two words' >"$dir/emit.out" 2>"$dir/emit.log" || [ $? = 3 ] ||
        { echo "recompiler: alone: the run that emits it failed" >&2; cat "$dir/emit.log" >&2; exit 1; }
    alone_flags="-std=c11 -D_GNU_SOURCE -O1 -DRC_ALONE -fno-strict-aliasing -fwrapv -ffp-contract=off -fno-pie -fno-builtin -I $runtime -I $runtime/host/posix"
    # shellcheck disable=SC2086,SC2046 # one flag per word
    (cd "$dir" && "$cc" $alone_flags -Wall -Wextra -Werror -URC_ALONE -c "$here/rc_alone.c" &&
        "$cc" $alone_flags -Wno-int-conversion -Wno-incompatible-pointer-types -c reading_run.c alone_data.c &&
        "$cc" -no-pie $(cat alone.flags) rc_alone.o reading_run.o alone_data.o reading.ld "$out"/runtime/*.o -lm -o alone) ||
        { echo "recompiler: alone: the text does not build" >&2; exit 1; }
    for n in 0 2 3; do
        set --
        [ "$n" -lt 2 ] || set -- one 'two words'
        [ "$n" -lt 3 ] || set -- "$@" three
        want=0 got=0
        "$dir/native" "$@" >"$dir/native.out" 2>&1 || want=$?
        "$dir/alone" "$@" >"$dir/alone.out" 2>&1 || got=$?
        [ "$want" = 3 ] && [ "$got" = 3 ] && cmp "$dir/native.out" "$dir/alone.out" ||
            { echo "recompiler: alone: with $n arguments it is not the native program (exit status $got, native $want)" >&2; diff "$dir/native.out" "$dir/alone.out" | head -20 >&2; exit 1; }
    done
    echo "recompiler: alone: the C text by itself prints what the program does"
}
# As many at once as there are processors, each every so manieth level, from the last one down
# (the highest take the longest). What each says is printed whole, in turn.
lanes=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
[ "$lanes" -le 11 ] || lanes=11
pids=
lane=0
while [ "$lane" -lt "$lanes" ]; do
    levels=
    level=$((10 - lane))
    while [ "$level" -ge 0 ]; do
        levels="$levels $level"
        level=$((level - lanes))
    done
    # shellcheck disable=SC2086 # one level per word
    (check_levels $levels) >"$out/lane.$lane.log" 2>&1 &
    pids="$pids $!"
    lane=$((lane + 1))
done
failed=0
(check_alone) || failed=1
lane=0
for pid in $pids; do
    wait "$pid" || failed=1
    cat "$out/lane.$lane.log"
    lane=$((lane + 1))
done
[ "$failed" = 0 ] || { echo "recompiler: a check failed (above)" >&2; exit 1; }
