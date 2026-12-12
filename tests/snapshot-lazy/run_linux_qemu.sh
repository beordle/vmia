#!/bin/sh
# End-to-end Linux x86-64 kernel regression inside qemu-system-x86_64 (works on macOS & Linux hosts):
#   LX1: ELFROOT3 rootfs pack (`vmia run --root /alpine.pack`)
#   LX2: COS HTTP Range lazy rootfs pack (`vmia run --root http://127.0.0.1:18081/alpine.pack`)
#   LX3: Multi-process SNAPSHOT_SESSION save + `--lazy` restore on Linux x86-64
#   LX4: VMIAPC01 TCP Post-copy live migration (`tcp://127.0.0.1:19501`) on Linux x86-64
#   LX5: COS HTTP Range `--lazy` multi-process snapshot restore (`http://127.0.0.1:18081/mp.snap`)
#
# Environment (all optional):
#   QEMU_X86_64      qemu-system-x86_64 executable (default: qemu-system-x86_64 on PATH)
#   ZIG              zig 0.15.2 executable (default: ~/.local/bin/zig or zig on PATH)
#   VMIA_QEMU_CACHE  cache dir for Alpine vmlinuz-virt & minirootfs (default: ~/.cache/vmia-qemu)
#   LINUX_VMIA_BIN   prebuilt static Linux x86-64 vmia binary (built via build_linux.sh if unset)
#   ALPINE_PACK      ELFROOT3 rootfs pack (default: /tmp/vmia-web-demo/web/rootfs.pack)
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
QEMU=${QEMU_X86_64:-$(command -v qemu-system-x86_64 2>/dev/null || true)}
if [ -z "$QEMU" ] || [ ! -x "$QEMU" ]; then
    echo "run_linux_qemu: skipped (qemu-system-x86_64 not found)"
    exit 0
fi

ZIG=${ZIG:-$(command -v "$HOME/.local/bin/zig" 2>/dev/null || command -v zig 2>/dev/null || true)}
if [ -z "$ZIG" ] || [ ! -x "$ZIG" ]; then
    echo "run_linux_qemu: skipped (zig not found)"
    exit 0
fi

CACHE=${VMIA_QEMU_CACHE:-"$HOME/.cache/vmia-qemu"}
mkdir -p "$CACHE"

VMLINUZ="$CACHE/vmlinuz-virt-3.21.3"
ALPINE_TGZ="$CACHE/alpine-minirootfs-3.21.3-x86_64.tar.gz"
if [ ! -f "$VMLINUZ" ]; then
    curl -fsSL -o "$VMLINUZ.tmp" \
        "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/netboot/vmlinuz-virt"
    mv "$VMLINUZ.tmp" "$VMLINUZ"
fi
if [ ! -f "$ALPINE_TGZ" ]; then
    curl -fsSL -o "$ALPINE_TGZ.tmp" \
        "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz"
    mv "$ALPINE_TGZ.tmp" "$ALPINE_TGZ"
fi

OUT=$(mktemp -d /tmp/vmia-linux-qemu.XXXXXX)
trap 'rm -rf "$OUT"' EXIT

# Build static Linux x86-64 vmia binary (or reuse LINUX_VMIA_BIN).
if [ -n "${LINUX_VMIA_BIN:-}" ] && [ -x "$LINUX_VMIA_BIN" ]; then
    VMIA_BIN="$LINUX_VMIA_BIN"
else
    VMIA_OBJECT_CACHE=off ZIG="$ZIG" sh "$REPO/runtime/tools/build_linux.sh" "$OUT/linux-bin" >/dev/null
    VMIA_BIN="$OUT/linux-bin/vmia"
fi

PACK=${ALPINE_PACK:-/tmp/vmia-web-demo/web/rootfs.pack}
if [ ! -f "$PACK" ]; then
    mkdir -p "$OUT/rootfs"
    tar -xzf "$ALPINE_TGZ" -C "$OUT/rootfs"
    PACK="$OUT/alpine.pack"
    PYTHONPATH="$REPO/runtime/tools" python3 -c "from pathlib import Path; from pack_rootfs import pack_rootfs; pack_rootfs(Path('$OUT/rootfs'), Path('$PACK').resolve(), ('.',))" >/dev/null
fi

# Build a tiny static musl HTTP 1.1 Range server (for LX2 & LX5 over loopback inside QEMU).
cat >"$OUT/cos_srv.c" <<'EOF'
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static void handle(int cfd, const char *root) {
    char req[4096];
    ssize_t n = read(cfd, req, sizeof(req) - 1);
    if (n <= 0) return;
    req[n] = 0;
    char method[16] = {0}, url[256] = {0};
    if (sscanf(req, "%15s %255s", method, url) != 2 || url[0] != '/') return;
    char path[512];
    snprintf(path, sizeof(path), "%s%s", root, url);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        const char *r404 = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)write(cfd, r404, strlen(r404));
        return;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) { close(fd); return; }
    long long size = (long long)st.st_size;
    long long start = 0, end = size - 1;
    int partial = 0;
    char *rng = strstr(req, "Range: bytes=");
    if (!rng) rng = strstr(req, "range: bytes=");
    if (rng) {
        rng += 13;
        char *dash = strchr(rng, '-');
        if (dash) {
            start = strtoll(rng, NULL, 10);
            if (dash[1] >= '0' && dash[1] <= '9') end = strtoll(dash + 1, NULL, 10);
            if (end >= size) end = size - 1;
            if (start < 0 || start > end) { close(fd); return; }
            partial = 1;
        }
    }
    long long len = (end >= start) ? (end - start + 1) : 0;
    char hdr[512];
    int hlen;
    if (partial) {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 206 Partial Content\r\nAccept-Ranges: bytes\r\nETag: \"qemu-etag\"\r\n"
            "Content-Range: bytes %lld-%lld/%lld\r\nContent-Length: %lld\r\nConnection: close\r\n\r\n",
            start, end, size, len);
    } else {
        hlen = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nAccept-Ranges: bytes\r\nETag: \"qemu-etag\"\r\n"
            "Content-Length: %lld\r\nConnection: close\r\n\r\n",
            size);
    }
    (void)write(cfd, hdr, (size_t)hlen);
    if (strcmp(method, "HEAD") != 0) {
        (void)lseek(fd, (off_t)start, SEEK_SET);
        char buf[65536];
        long long rem = len;
        while (rem > 0) {
            size_t want = rem > (long long)sizeof(buf) ? sizeof(buf) : (size_t)rem;
            ssize_t r = read(fd, buf, want);
            if (r <= 0) break;
            ssize_t off = 0;
            while (off < r) {
                ssize_t w = write(cfd, buf + off, (size_t)(r - off));
                if (w <= 0) { rem = 0; break; }
                off += w;
            }
            rem -= r;
        }
    }
    close(fd);
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    int port = atoi(argv[1]);
    const char *root = argv[2];
    int s = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(s, 32) < 0) return 1;
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        handle(c, root);
        close(c);
    }
}
EOF
"$ZIG" cc -target x86_64-linux-musl -O2 -static "$OUT/cos_srv.c" -o "$OUT/cos_srv"

# Assemble minimal initramfs (busybox + vmia + cos_srv + alpine.pack + /init).
INITRD="$OUT/initrd"
mkdir -p "$INITRD/bin" "$INITRD/lib" "$INITRD/proc" "$INITRD/sys" "$INITRD/dev" "$INITRD/tmp" "$INITRD/cos"
tar -xzf "$ALPINE_TGZ" -C "$INITRD" bin/busybox lib/ld-musl-x86_64.so.1
cp "$VMIA_BIN" "$INITRD/vmia"
cp "$OUT/cos_srv" "$INITRD/cos_srv"
cp "$PACK" "$INITRD/alpine.pack"
ln -s /alpine.pack "$INITRD/cos/alpine.pack"
chmod +x "$INITRD/vmia" "$INITRD/cos_srv" "$INITRD/bin/busybox"

cat >"$INITRD/init" <<'EOF'
#!/bin/busybox sh
set -eu
/bin/busybox --install -s /bin
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mount -t tmpfs tmpfs /tmp
mkdir -p /dev/shm /tmp/home
mount -t tmpfs tmpfs /dev/shm 2>/dev/null || true
ip link set lo up 2>/dev/null || ifconfig lo 127.0.0.1 up
export VMIA_HOME=/tmp/home
export HOME=/tmp/home

fail() { echo "LINUX_QEMU_FAIL: $1"; poweroff -f; }

# Start local HTTP 206 Range COS server on loopback.
/cos_srv 18081 /cos &
sleep 0.2

# LX1: ELFROOT3 rootfs pack
OUT1=$(/vmia run --root /alpine.pack /bin/busybox cat /etc/alpine-release)
[ "$OUT1" = "3.21.3" ] || fail "LX1 got '$OUT1'"
echo "LX1 (Linux x86-64 QEMU ELFROOT3 pack): PASS"

# LX2: COS HTTP Range lazy rootfs pack
OUT2=$(/vmia run --root http://127.0.0.1:18081/alpine.pack /bin/busybox cat /etc/alpine-release)
[ "$OUT2" = "3.21.3" ] || fail "LX2 got '$OUT2'"
echo "LX2 (Linux x86-64 QEMU COS HTTP lazy rootfs pack): PASS"

# LX3: Multi-process SNAPSHOT_SESSION save + --lazy restore
/vmia run --cpu x86-64-v2 --name mp --root /alpine.pack /bin/busybox sh -c '
    (sleep 2; echo LX3_CHILD_OK) &
    echo LX3_READY
    wait
    echo LX3_PARENT_OK
' >/tmp/lx3.out 2>&1 &
P3=$!
i=0; while [ $i -lt 100 ]; do grep -q LX3_READY /tmp/lx3.out 2>/dev/null && break; sleep 0.1; i=$((i+1)); done
sleep 0.2
/vmia snapshot --exit mp /cos/mp.snap || { cat /tmp/lx3.out; fail "LX3 snapshot failed"; }
wait "$P3" || true
# Under TCG the guest can spend more than 20 seconds rebuilding a session.
# Allow the coordinator's 60-second peer wait to report its own errors.
timeout 80 /vmia restore --lazy --root /alpine.pack /cos/mp.snap >/tmp/lx3_res.out 2>&1 || {
    echo "[init] LX3 restore rc=$?; out:"
    cat /tmp/lx3_res.out
    fail "LX3 restore failed"
}
OUT3=$(cat /tmp/lx3_res.out)
echo "$OUT3" | grep -q LX3_CHILD_OK || fail "LX3 missing child: $OUT3"
echo "$OUT3" | grep -q LX3_PARENT_OK || fail "LX3 missing parent: $OUT3"
echo "LX3 (Linux x86-64 QEMU multi-process SNAPSHOT_SESSION --lazy): PASS"

# LX4: VMIAPC01 TCP Post-copy live migration (multi-process)
/vmia run --cpu x86-64-v2 --name pc --root /alpine.pack /bin/busybox sh -c '
    (sleep 1; echo LX4_CHILD_OK) &
    echo LX4_READY
    wait
    echo LX4_PARENT_OK
' >/tmp/lx4.out 2>&1 &
P4=$!
i=0; while [ $i -lt 60 ]; do grep -q LX4_READY /tmp/lx4.out 2>/dev/null && break; sleep 0.1; i=$((i+1)); done
sleep 0.15
/vmia snapshot --exit pc tcp://127.0.0.1:19501 >/tmp/lx4_srv.out 2>&1 &
SRV4=$!
i=0; while [ $i -lt 60 ]; do grep -q "postcopy serving" /tmp/lx4_srv.out 2>/dev/null && break; sleep 0.1; i=$((i+1)); done
OUT4=$(/vmia restore --lazy --root /alpine.pack tcp://127.0.0.1:19501)
wait "$SRV4" || true
wait "$P4" || true
echo "$OUT4" | grep -q LX4_CHILD_OK || fail "LX4 missing child: $OUT4"
echo "$OUT4" | grep -q LX4_PARENT_OK || fail "LX4 missing parent: $OUT4"
echo "LX4 (Linux x86-64 QEMU VMIAPC01 multi-process TCP post-copy): PASS"

# LX5: COS HTTP Range --lazy multi-process restore
OUT5=$(/vmia restore --lazy --root /alpine.pack http://127.0.0.1:18081/mp.snap)
echo "$OUT5" | grep -q LX3_CHILD_OK || fail "LX5 missing child: $OUT5"
echo "$OUT5" | grep -q LX3_PARENT_OK || fail "LX5 missing parent: $OUT5"
echo "LX5 (Linux x86-64 QEMU COS HTTP --lazy multi-process restore): PASS"

echo "VMIA_LINUX_QEMU_PASS"
poweroff -f
EOF
chmod +x "$INITRD/init"

(cd "$INITRD" && find . | cpio -o -H newc --quiet 2>/dev/null || find . | cpio -o -H newc 2>/dev/null) | gzip -1 >"$OUT/initramfs.cpio.gz"

# Boot real x86-64 Linux kernel in QEMU (TCG on Apple Silicon, KVM if available on x86-64 Linux).
ACCEL=""
if [ "$(uname -s)" = Linux ] && [ "$(uname -m)" = x86_64 ] && [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
    ACCEL="-enable-kvm"
fi

"$QEMU" $ACCEL -M q35 -cpu max -smp 2 -m 2048M -nographic -no-reboot \
    -kernel "$VMLINUZ" \
    -initrd "$OUT/initramfs.cpio.gz" \
    -append "console=ttyS0 quiet panic=1 rdinit=/init" >"$OUT/qemu.log" 2>&1 &
QPID=$!
T=0
while [ "$T" -lt 480 ]; do
    if ! kill -0 "$QPID" 2>/dev/null; then
        wait "$QPID" || true
        break
    fi
    sleep 0.5
    T=$((T + 1))
done
if kill -0 "$QPID" 2>/dev/null; then
    kill "$QPID" 2>/dev/null || true
    wait "$QPID" 2>/dev/null || true
    echo "run_linux_qemu: FAILED (timeout)" >&2
    tail -n 40 "$OUT/qemu.log" >&2
    exit 1
fi

grep -E "^(LX[0-9]|VMIA_LINUX_QEMU_PASS)" "$OUT/qemu.log" || true
if ! grep -q "VMIA_LINUX_QEMU_PASS" "$OUT/qemu.log"; then
    echo "run_linux_qemu: FAILED" >&2
    tail -n 50 "$OUT/qemu.log" >&2
    exit 1
fi
echo "tests/snapshot-lazy/run_linux_qemu.sh: ALL 5 LINUX X86-64 QEMU TESTS PASS"
