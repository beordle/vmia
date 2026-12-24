#!/bin/sh
# What the IR's AArch64 front end cannot lift of the AArch64 programs under ROOT... (an unpacked
# Android image, a directory of an app's .so files): builds lift_coverage.c against the front end
# (sections ir, ir-aarch64, softfloat3, abi and aarch64-decode of runtime/sources.txt: insn_isa.c for what each
# instruction needs of the CPU), runs it, names each word it reports with llvm-mc and groups them by
# mnemonic and operand shape. The files are only read, never run.
#
#   sh tests/arch/aarch64/lift_coverage.sh OUT_DIR [--cpu BASELINE] ROOT...
#
# OUT_DIR/words.tsv holds every word not lifted, OUT_DIR/report.txt the groups: first those the
# guest's model advertises (the ones to implement), then those Linux would refuse on such a CPU
# too, and the words llvm-mc does not decode either (data in a code section, or unallocated). A
# word is advertised when arch/aarch64/insn_isa.c says the model has what it needs, it is defined at
# EL0, and llvm-mc decodes it with only the model's features (the second opinion on extensions the
# table does not know: FP8, LUT, CPA, THE, ...). Exits 1 when an advertised instruction is not
# lifted. Needs cc, python3 and llvm-mc (LLVM_MC, else
# llvm-mc-18 or llvm-mc on PATH).
set -eu

out=$1
shift
model=armv8-crypto
[ "${1:-}" = --cpu ] && model=$2
case $model in
armv8) attrs=+v8a,+fp-armv8,+neon ;;
armv8-crypto) attrs=+v8a,+fp-armv8,+neon,+aes,+sha2,+crc ;;
armv8-crypto-lse) attrs=+v8a,+fp-armv8,+neon,+aes,+sha2,+crc,+lse ;;
*) echo "lift_coverage: no llvm-mc features for --cpu $model" >&2; exit 2 ;;
esac
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
runtime=$(CDPATH= cd -- "$here/../../../runtime" && pwd)
mkdir -p "$out"
. "$runtime/tools/sources.sh"
cc=${CC:-cc}
mc=${LLVM_MC:-}
if [ -z "$mc" ]; then
    for name in llvm-mc-18 llvm-mc; do
        if command -v "$name" >/dev/null 2>&1; then
            mc=$name
            break
        fi
    done
fi
[ -n "$mc" ] || { echo "lift_coverage: needs llvm-mc (LLVM_MC)" >&2; exit 2; }

# shellcheck disable=SC2046 # one path per word; paths contain no spaces
"$cc" -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -I "$runtime" $(runtime_cflags "$runtime" ir ir-aarch64 abi softfloat3 test-support) \
    "$here/lift_coverage.c" \
    $(runtime_sources "$runtime" ir ir-aarch64 aarch64-decode abi softfloat3) -lm -o "$out/lift_coverage"
"$out/lift_coverage" "$@" >"$out/words.tsv" 2>"$out/summary.txt"
cat "$out/summary.txt"

# One line of bytes per word for llvm-mc; its output keeps the order, an undecodable word gives a
# warning instead of a line.
awk -F'\t' '{ w = $1; printf "0x%s 0x%s 0x%s 0x%s\n", substr(w, 7, 2), substr(w, 5, 2), substr(w, 3, 2), substr(w, 1, 2) }' \
    "$out/words.tsv" >"$out/words.bytes"
"$mc" --disassemble -triple=aarch64 -mattr=+all --show-encoding <"$out/words.bytes" >"$out/words.asm" 2>&1 || :
"$mc" --disassemble -triple=aarch64 -mattr="$attrs" --show-encoding <"$out/words.bytes" >"$out/words.model.asm" 2>&1 || :

python3 -I -B - "$out" "$model" <<'PY'
import collections, re, sys
out = sys.argv[1]
words = [l.rstrip('\n').split('\t') for l in open(out + '/words.tsv')]
def decoded(path):
    names = {}
    for line in open(path):
        m = re.match(r'\s*(\S[^/]*?)\s*//\s*encoding:\s*\[(0x..),(0x..),(0x..),(0x..)\]', line)
        if m:
            b = [int(x, 16) for x in m.group(2, 3, 4, 5)]
            names['%02x%02x%02x%02x' % (b[3], b[2], b[1], b[0])] = re.sub(r'\s+', ' ', m.group(1))
    return names
names = decoded(out + '/words.asm')
model = decoded(out + '/words.model.asm')

def shape(text):
    s = re.sub(r'#-?(0x[0-9a-f]+|[0-9.e+-]+)', '#i', text)
    s = re.sub(r'\b([vxwqdshbzp])[0-9]+\b', r'\1', s)
    s = re.sub(r'\b(sp|xzr|wzr)\b', 'r', s)
    return s

groups = {'yes': collections.defaultdict(lambda: [0, 0, set(), set()]),
          'no': collections.defaultdict(lambda: [0, 0, set(), set()])}
undecoded = [0, 0]
for w, status, feature, adv, el0, occ, nfiles, example in words:
    if w not in names:
        undecoded[0] += 1
        undecoded[1] += int(occ)
        continue
    if el0 == 'undef':
        feature = 'EL1'
    elif w not in model and adv != 'no':
        feature, adv = 'llvm: not in ' + sys.argv[2], 'no'
    key = shape(names[w]) + ('' if feature == '-' else '  [' + feature + ']')
    g = groups['no' if adv == 'no' or el0 == 'undef' else 'yes'][key]
    g[0] += 1
    g[1] += int(occ)
    g[2].add(example)
    g[3].add(w)
with open(out + '/report.txt', 'w') as f:
    for kind, title in (('yes', 'advertised, not lifted'),
                        ('no', 'not advertised by the model, or undefined at EL0 (Linux refuses them too)')):
        items = sorted(groups[kind].items(), key=lambda kv: -kv[1][1])
        f.write('== %s: %d shapes, %d distinct words, %d occurrences\n' % (
            title, len(items), sum(v[0] for _, v in items), sum(v[1] for _, v in items)))
        for key, (n, occ, ex, ws) in items:
            f.write('%8d %6d  %-48s e.g. %s %s\n' % (occ, n, key, sorted(ws)[0], sorted(ex)[0]))
    f.write('== not decoded by llvm-mc (data or unallocated): %d distinct words, %d occurrences\n' % tuple(undecoded))
adv = sum(len(v) for v in groups['yes'].values())
print('lift_coverage: %d advertised shapes not lifted; %s/report.txt' % (len(groups['yes']), out))
sys.exit(1 if groups['yes'] else 0)
PY
