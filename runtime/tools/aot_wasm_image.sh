#!/bin/sh
# Makes the image of code made ahead of time that ships beside a root file system's pack for
# vmia.wasm (refactor/39-aot.md, section 7): runs a fixed set of guest commands in Node with
# vmia.wasm, each recording a profile of what the interpreter ran (--debug aot-profile), then
# builds of those profiles and the root's files (vmia-aot-build --target wasm32) NAME.aot and its
# modules NAME.aot.d/ beside NAME.pack.
#
#   sh runtime/tools/aot_wasm_image.sh [--opt default|aggressive|max] [--wasm-opt PATH] VMIA_WASM ROOT PACK
#
# VMIA_WASM is the module (tools/build_wasm.sh) and must be of this tree, as must the tool built
# here (the image holds the translator's digest; a module of another build refuses it). ROOT is the
# directory PACK was packed from (tools/pack_rootfs.py): the tool reads the files the profiles name
# there. Needs Node (NODE, default: node on PATH) and a C compiler for the tool (CC). The commands
# are the developer's, never a user's (refactor/32-no-jit.md, section 8, decision 5): add one
# here when a common command spends its time in the interpreter.
set -eu

aot_opt=default
wasm_opt=
while [ "$#" -gt 0 ]; do
    case "${1:-}" in
        --opt)
            [ "$#" -ge 2 ] || { printf '%s\n' 'aot_wasm_image: --opt requires default|aggressive|max' >&2; exit 2; }
            aot_opt=$2
            shift 2
            ;;
        --opt=*)
            aot_opt=${1#--opt=}
            shift
            ;;
        --wasm-opt)
            [ "$#" -ge 2 ] || { printf '%s\n' 'aot_wasm_image: --wasm-opt requires a path' >&2; exit 2; }
            wasm_opt=$2
            shift 2
            ;;
        *) break ;;
    esac
done
case "$aot_opt" in
    default|aggressive|max) ;;
    *) printf 'aot_wasm_image: --opt takes default, aggressive, or max, not %s\n' "$aot_opt" >&2; exit 2 ;;
esac
if [ "$#" -ne 3 ]; then
    printf '%s\n' 'usage: sh runtime/tools/aot_wasm_image.sh [--opt default|aggressive|max] [--wasm-opt PATH] VMIA_WASM ROOT PACK' >&2
    exit 2
fi
runtime=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
wasm=$1 root=$2 pack=$3
node=${NODE:-node}
case $pack in
    *.pack) image=${pack%.pack}.aot ;;
    *) image=$pack.aot ;;
esac
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

sh "$runtime/tools/aot_build.sh" "$work"

# The workload: the shell, the commands of busybox that compute, musl's string and stdio paths.
# No pipe carries more than a pipe holds (34-wasm.md, section 6: a writer that would wait for its
# reader is not there yet).
n=0
while IFS= read -r command; do
    [ -n "$command" ] || continue
    n=$((n + 1))
    "$node" "$runtime/embed/js/node.mjs" --wasm "$wasm" --image root="$pack" --aot-profile "$work/$n.profile" \
        run --debug aot-profile root /bin/busybox sh -c "$command" >/dev/null </dev/null
done <<'EOF'
ls -l / >/dev/null; ls / | wc -l; cat /etc/passwd /etc/group >/dev/null; echo "$PATH" | tr : '\n'
md5sum /bin/busybox; sha1sum /bin/busybox; sha256sum /bin/busybox; sha512sum /etc/services
gzip -c /bin/busybox >/tmp/b.gz; gunzip -c /tmp/b.gz >/tmp/b; cmp /bin/busybox /tmp/b; rm /tmp/b /tmp/b.gz
awk 'BEGIN { s = 0; for (i = 0; i < 2000; i++) s += i * i % 7; printf "%d %.3f\n", s, s / 3 }'
awk -F '[ \t]+' '{ n[$2]++ } END { for (k in n) c++; print c }' /etc/services
sed -e 's/tcp/TCP/g' -e '/^#/d' /etc/services | grep -c TCP; grep -E '^[a-z]+[0-9]' /etc/services | wc -l
sort /etc/services | uniq -c | sort -n | tail -n 3; cut -d : -f 1,7 /etc/passwd | tr a-z A-Z >/dev/null
tar -cf /tmp/t.tar /etc 2>/dev/null; tar -tf /tmp/t.tar | wc -l; rm /tmp/t.tar
find / -xdev -name '*.so*' 2>/dev/null | wc -l; du -s /lib /bin >/dev/null; od -A x -t x1z /bin/busybox | head -n 4
seq 1 5000 | xargs -n 100 echo | wc -l; printf '%s %d %x\n' a 1 255; expr 7 \* 6; i=0; while [ $i -lt 300 ]; do i=$((i + 1)); done
EOF

set -- --opt "$aot_opt"
if [ -n "$wasm_opt" ]; then set -- "$@" --wasm-opt "$wasm_opt"; fi
for profile in "$work"/*.profile; do set -- "$@" -p "$profile"; done
rm -rf "$image" "$image.d"
"$work/vmia-aot-build" -o "$image" --target wasm32 --guest x86_64 --root "$root" "$@"
