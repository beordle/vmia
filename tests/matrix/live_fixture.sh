#!/bin/sh
# Single x86-64 userland for both workers. apk runs in vMIA without host privileges.
set -eu
out=$1
mkdir -p "$out/public" "$out/root"
python3 tests/matrix/live_handoff.py identity linux "$out" openssl
python3 tests/matrix/live_pages.py >"$out/native-pages.log"
cp tests/matrix/live_pages.py tests/matrix/handoff_soak.py tests/matrix/crash_after_commit.py tests/matrix/live_handoff.py runtime/tools/handoff.py "$out/public/"
sh runtime/tools/build_linux.sh "$out/linux" --arch x86_64
EXTRA_CFLAGS=-DVMIA_HANDOFF_PROFILE sh runtime/tools/build_windows.sh "$out/win"
cp "$out/win/vmia.exe" "$out/public/"
curl --retry 3 -fsSL -o "$out/base.tar.gz" \
    https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz
echo "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239  $out/base.tar.gz" | sha256sum -c -
tar -xzf "$out/base.tar.gz" -C "$out/root"
VMIA_HOME="$out/build-home" "$out/linux/vmia" run --root "$out/root:rw" \
    /sbin/apk add --no-cache --no-scripts python3 nodejs
test -x "$out/root/usr/bin/python3"
test -x "$out/root/usr/bin/node"
"${ZIG:-zig}" cc -target x86_64-linux-musl -O2 -fPIE -static -pie -Wl,-z,max-page-size=4096 \
    tests/matrix/counter.c -o "$out/root/usr/bin/counter"
cp tests/matrix/live_writer.* "$out/root/"
python3 runtime/tools/pack_rootfs.py "$out/root" "$out/public/guest.pack"
sha256sum "$out/public/guest.pack"
