#!/bin/sh
# macOS host live integration tests for Darwin standalone guest compatibility:
#   1. AMX Tier 1 (Apple Silicon passthrough) & Tier 2 (--debug amx-emu) bit-exact vDSP FFT (lg=4..14)
#   2. VMIAMetal auto-install on fresh --upper + IOSurface-backed GPU clear & readback
#   3. Post-fork() IOSurface creation/rendering/release in child process (regression for fork() + leak)
#   4. Darwin syscalls & networking: guarded_kqueue_np/change_fdguard_np, TCP_KEEPALIVE options,
#      sysctl({CTL_HW, HW_AVAILCPU}), NET_RT_IFLIST + ifconfig, and built-in /var/run/mDNSResponder
#
# Offline, zero external DMG required. Usage:
#   sh tests/matrix/darwin_compat.sh [PATH_TO_VMIA]

set -eu

VMIA="${1:-.moon/cache/out/macos-arm64/vmia}"
if [ ! -x "$VMIA" ]; then
    echo "darwin_compat: vmia binary not found at $VMIA" >&2
    exit 1
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/vmia-darwin-compat.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/bin" "$WORK/upper" "$WORK/home"

# ---- 1. AMX Tier 1 & Tier 2 bit-exact vDSP FFT test (lg=4..14) ----
cat >"$WORK/test_amx_fft.c" <<'EOF'
#include <Accelerate/Accelerate.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static uint64_t fnv1a_floats(const float *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; ++i) {
        float v = (p[i] == 0.0f) ? 0.0f : p[i];
        uint8_t b[4];
        __builtin_memcpy(b, &v, 4);
        for (int k = 0; k < 4; ++k) {
            h ^= b[k];
            h *= 1099511628211ULL;
        }
    }
    return h;
}

int main(void) {
    for (vDSP_Length lg = 4; lg <= 14; ++lg) {
        size_t half = (size_t)1u << (lg - 1);
        FFTSetup setup = vDSP_create_fftsetup(lg, kFFTRadix2);
        if (!setup) return 2;
        size_t bytes = ((half * sizeof(float) + 63u) & ~(size_t)63u);
        float *in_r = aligned_alloc(64, bytes);
        float *in_i = aligned_alloc(64, bytes);
        float *out_r = aligned_alloc(64, bytes);
        float *out_i = aligned_alloc(64, bytes);
        if (!in_r || !in_i || !out_r || !out_i) return 3;
        __builtin_memset(out_r, 0, bytes);
        __builtin_memset(out_i, 0, bytes);
        for (size_t i = 0; i < half; ++i) {
            in_r[i] = (float)((int)(i * 17 % 251) - 125) * 0.03125f;
            in_i[i] = (float)((int)(i * 31 % 239) - 119) * 0.03125f;
        }
        DSPSplitComplex in = {in_r, in_i};
        DSPSplitComplex out = {out_r, out_i};
        vDSP_fft_zrop(setup, &in, 1, &out, 1, lg, kFFTDirection_Forward);
        printf("lg=%lu r=%016llx i=%016llx\n",
               (unsigned long)lg,
               (unsigned long long)fnv1a_floats(out_r, half),
               (unsigned long long)fnv1a_floats(out_i, half));
        vDSP_destroy_fftsetup(setup);
        free(in_r); free(in_i); free(out_r); free(out_i);
    }
    return 0;
}
EOF
cc -O2 -Wall -Wextra -Werror "$WORK/test_amx_fft.c" -framework Accelerate -o "$WORK/bin/test_amx_fft"

"$WORK/bin/test_amx_fft" >"$WORK/fft_native.out"
"$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_amx_fft" >"$WORK/fft_tier1.out"
"$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny --debug amx-emu \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_amx_fft" >"$WORK/fft_tier2.out"

cmp "$WORK/fft_native.out" "$WORK/fft_tier1.out"
cmp "$WORK/fft_native.out" "$WORK/fft_tier2.out"
echo "  [PASS] AMX Tier 1 & Tier 2 vDSP_fft_zrop (lg=4..14) bit-exact"

# ---- 2. VMIAMetal auto-install + IOSurface GPU render + post-fork() child render ----
cat >"$WORK/test_metal_fork.m" <<'EOF'
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static int render_and_check(id<MTLDevice> dev, id<MTLCommandQueue> q, int iters) {
    for (int i = 0; i < iters; ++i) {
        @autoreleasepool {
            NSDictionary *props = @{
                (id)kIOSurfaceWidth: @64,
                (id)kIOSurfaceHeight: @64,
                (id)kIOSurfaceBytesPerElement: @4,
                (id)kIOSurfacePixelFormat: @(0x42475241), // 'BGRA'
            };
            IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
            if (!surf) {
                fprintf(stderr, "IOSurfaceCreate failed on iter %d\n", i);
                return 1;
            }
            MTLTextureDescriptor *desc =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                   width:64
                                                                  height:64
                                                               mipmapped:NO];
            desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:desc iosurface:surf plane:0];
            if (!tex) {
                fprintf(stderr, "newTextureWithDescriptor:iosurface failed\n");
                CFRelease(surf);
                return 2;
            }
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = tex;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            // Clear to R=1.0, G=0.2, B=0.1, A=1.0 -> BGRA8 approx 0xffff331a
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.2, 0.1, 1.0);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];

            IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
            const uint32_t *px = (const uint32_t *)IOSurfaceGetBaseAddress(surf);
            uint32_t p0 = px ? px[0] : 0;
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
            CFRelease(surf);

            uint8_t b = (uint8_t)(p0 & 0xff);
            uint8_t g = (uint8_t)((p0 >> 8) & 0xff);
            uint8_t r = (uint8_t)((p0 >> 16) & 0xff);
            uint8_t a = (uint8_t)((p0 >> 24) & 0xff);
            if (r < 250 || g < 45 || g > 58 || b < 20 || b > 32 || a < 250) {
                fprintf(stderr, "unexpected pixel 0x%08x (r=%u g=%u b=%u a=%u)\n", p0, r, g, b, a);
                return 3;
            }
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "--child") == 0) {
            id<MTLDevice> cdev = MTLCreateSystemDefaultDevice();
            if (!cdev) return 20;
            id<MTLCommandQueue> cq = [cdev newCommandQueue];
            if (!cq) return 21;
            return render_and_check(cdev, cq, 10);
        }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            fprintf(stderr, "MTLCreateSystemDefaultDevice returned nil\n");
            return 10;
        }
        NSString *name = dev.name;
        printf("METAL_DEVICE=%s\n", name.UTF8String);
        fflush(stdout);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return 11;
        int rc = render_and_check(dev, q, 3);
        if (rc) return rc;

        pid_t pid = fork();
        if (pid < 0) return 12;
        if (pid == 0) {
            char *cargv[] = {argv[0], "--child", NULL};
            execv(argv[0], cargv);
            _exit(22);
        }
        int status = 0;
        if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "child failed: status=0x%x\n", status);
            return 13;
        }
        printf("METAL_AND_FORK_OK\n");
        return 0;
    }
}
EOF
cc -O2 -Wall -Wextra -Werror -fobjc-arc "$WORK/test_metal_fork.m" \
    -framework Foundation -framework IOSurface -framework Metal -o "$WORK/bin/test_metal_fork"

# Fresh empty upper dir to verify VMIAMetal.bundle auto-installation in `vmia run`.
rm -rf "$WORK/upper_metal" && mkdir -p "$WORK/upper_metal"
METAL_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper_metal" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_metal_fork")"
echo "$METAL_OUT" | grep -q 'METAL_DEVICE=.*VMIA'
echo "$METAL_OUT" | grep -q '^METAL_AND_FORK_OK$'
echo "  [PASS] VMIAMetal auto-install + IOSurface render + post-fork() child render"

# ---- 3. Darwin syscalls, TCP options, sysctl HW_AVAILCPU / NET_RT_IFLIST, and mini mDNS ----
cat >"$WORK/test_darwin_syscalls.c" <<'EOF'
#include <arpa/inet.h>
#include <errno.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <fcntl.h>
#include <unistd.h>

extern int guarded_kqueue_np(const uint64_t *guard, unsigned int guardflags);
extern int change_fdguard_np(int fd, const uint64_t *guard, unsigned int guardflags,
                             const uint64_t *nguard, unsigned int nguardflags, int *fdflagsp);
extern int guarded_close_np(int fd, const uint64_t *guard);

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int main(void) {
    // 1. guarded_kqueue_np(443) + change_fdguard_np(444)
    uint64_t g1 = 0xfeedfacecafebeefULL;
    uint64_t g2 = 0x0123456789abcdefULL;
    int kq = guarded_kqueue_np(&g1, 1 /* GUARD_CLOSE */);
    if (kq < 0) { perror("guarded_kqueue_np"); return 1; }
    uint64_t wrong = g1 + 1;
    if (change_fdguard_np(kq, &wrong, 1, &g2, 1, NULL) == 0 || errno != EPERM) {
        fprintf(stderr, "expected EPERM on wrong guard, got errno=%d\n", errno);
        return 2;
    }
    if (change_fdguard_np(kq, &g1, 1, &g2, 1, NULL) != 0) {
        perror("change_fdguard_np update");
        return 3;
    }
    if (guarded_close_np(kq, &g2) != 0) {
        perror("guarded_close_np");
        return 4;
    }

    // 2. TCP_KEEPALIVE + other Darwin IPPROTO_TCP options
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 5; }
    int val = 30;
    if (setsockopt(s, IPPROTO_TCP, TCP_KEEPALIVE, &val, sizeof(val)) != 0) {
        perror("setsockopt TCP_KEEPALIVE");
        return 6;
    }
    val = 10;
    if (setsockopt(s, IPPROTO_TCP, TCP_KEEPINTVL, &val, sizeof(val)) != 0) {
        perror("setsockopt TCP_KEEPINTVL");
        return 7;
    }
    val = 5;
    if (setsockopt(s, IPPROTO_TCP, TCP_KEEPCNT, &val, sizeof(val)) != 0) {
        perror("setsockopt TCP_KEEPCNT");
        return 8;
    }
    val = 1;
    if (setsockopt(s, IPPROTO_TCP, TCP_NOPUSH, &val, sizeof(val)) != 0) {
        perror("setsockopt TCP_NOPUSH");
        return 9;
    }
    close(s);

    // 3. sysctl({CTL_HW, HW_AVAILCPU}) -> >= 1
    int mib_cpu[2] = {CTL_HW, HW_AVAILCPU};
    int ncpu = 0;
    size_t ncpu_len = sizeof(ncpu);
    if (sysctl(mib_cpu, 2, &ncpu, &ncpu_len, NULL, 0) != 0 || ncpu < 1) {
        fprintf(stderr, "sysctl HW_AVAILCPU failed: ncpu=%d errno=%d\n", ncpu, errno);
        return 10;
    }

    // 4. sysctl({CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST, 0})
    int mib_if[6] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST, 0};
    size_t iflen = 0;
    if (sysctl(mib_if, 6, NULL, &iflen, NULL, 0) != 0 || iflen < 112) {
        fprintf(stderr, "sysctl NET_RT_IFLIST size failed: len=%zu errno=%d\n", iflen, errno);
        return 11;
    }
    uint8_t *ifbuf = malloc(iflen);
    if (!ifbuf || sysctl(mib_if, 6, ifbuf, &iflen, NULL, 0) != 0) {
        fprintf(stderr, "sysctl NET_RT_IFLIST read failed: errno=%d\n", errno);
        return 12;
    }
    if (ifbuf[2] != 5 || ifbuf[3] != RTM_IFINFO) {
        fprintf(stderr, "unexpected RTM header: ver=%u type=0x%x\n", ifbuf[2], ifbuf[3]);
        return 13;
    }
    free(ifbuf);

    // 5. Built-in /var/run/mDNSResponder IPC (offline literal IPv4 query)
    int mdns = socket(AF_UNIX, SOCK_STREAM, 0);
    if (mdns < 0) { perror("mdns socket"); return 14; }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strcpy(addr.sun_path, "/var/run/mDNSResponder");
    if (connect(mdns, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("connect /var/run/mDNSResponder");
        return 15;
    }
    uint8_t req[64];
    memset(req, 0, sizeof(req));
    put_be32(req + 0, 1);  // version
    put_be32(req + 4, 0);  // datalen
    put_be32(req + 12, 1); // connection_request
    if (write(mdns, req, 28) != 28) { perror("mdns write conn"); return 16; }
    uint8_t st[4] = {0xff, 0xff, 0xff, 0xff};
    if (read(mdns, st, 4) != 4 || get_be32(st) != 0) {
        fprintf(stderr, "mdns connection_request status failed: 0x%08x\n", get_be32(st));
        return 17;
    }
    const char *host = "127.0.0.1";
    uint32_t dlen = (uint32_t)(12 + strlen(host) + 1);
    memset(req, 0, sizeof(req));
    put_be32(req + 0, 1);
    put_be32(req + 4, dlen);
    put_be32(req + 12, 16); // addrinfo_request
    put_be32(req + 36, 1);  // IPv4
    memcpy(req + 40, host, strlen(host) + 1);
    if (write(mdns, req, 28 + dlen) != (ssize_t)(28 + dlen)) { perror("mdns write addrinfo"); return 18; }
    uint8_t rsp[256];
    ssize_t rn = read(mdns, rsp, sizeof(rsp));
    if (rn <= 28 || get_be32(rsp + 12) != 72) {
        fprintf(stderr, "mdns addrinfo reply invalid: rn=%zd op=%u\n", rn, rn >= 16 ? get_be32(rsp + 12) : 0);
        return 19;
    }
    close(mdns);

    // 5. Path-based xattr on overlayfs/proxy_fs/dir_fs (--upper)
    const char *xpath = "/var/tmp/vmia_xattr_test";
    int xfd = open(xpath, O_CREAT | O_TRUNC | O_RDWR, 0600);
    if (xfd < 0) { perror("open xattr test"); return 20; }
    close(xfd);
    if (setxattr(xpath, "com.apple.quarantine", "0081;test", 9, 0, XATTR_CREATE) != 0) {
        perror("setxattr create");
        return 21;
    }
    if (setxattr(xpath, "com.apple.quarantine", "dup", 3, 0, XATTR_CREATE) == 0 || errno != EEXIST) {
        fprintf(stderr, "expected EEXIST on duplicate XATTR_CREATE, errno=%d\n", errno);
        return 22;
    }
    if (setxattr(xpath, "com.apple.quarantine", "0082;upd", 8, 0, XATTR_REPLACE) != 0) {
        perror("setxattr replace");
        return 23;
    }
    char xval[32];
    memset(xval, 0, sizeof(xval));
    ssize_t xlen = getxattr(xpath, "com.apple.quarantine", xval, sizeof(xval), 0, 0);
    if (xlen != 8 || memcmp(xval, "0082;upd", 8) != 0) {
        fprintf(stderr, "getxattr mismatch: len=%zd val='%s'\n", xlen, xval);
        return 24;
    }
    char xlist[512];
    ssize_t lsz = listxattr(xpath, xlist, sizeof(xlist), 0);
    if (lsz <= 0) { perror("listxattr"); return 25; }
    int found_q = 0, found_internal = 0;
    for (ssize_t i = 0; i < lsz;) {
        if (!strcmp(xlist + i, "com.apple.quarantine")) found_q = 1;
        if (!strncmp(xlist + i, "user.vmia.", 10)) found_internal = 1;
        i += (ssize_t)strlen(xlist + i) + 1;
    }
    if (!found_q || found_internal) {
        fprintf(stderr, "listxattr invalid: found_q=%d found_internal=%d\n", found_q, found_internal);
        return 26;
    }
    if (removexattr(xpath, "com.apple.quarantine", 0) != 0) {
        perror("removexattr");
        return 27;
    }
    if (getxattr(xpath, "com.apple.quarantine", xval, sizeof(xval), 0, 0) >= 0 || errno != ENOATTR) {
        fprintf(stderr, "expected ENOATTR after removexattr, errno=%d\n", errno);
        return 28;
    }
    unlink(xpath);

    printf("DARWIN_SYSCALLS_OK ncpu=%d iflen=%zu\n", ncpu, iflen);
    return 0;
}
EOF
cc -O2 -Wall -Wextra -Werror "$WORK/test_darwin_syscalls.c" -o "$WORK/bin/test_darwin_syscalls"

SYS_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_darwin_syscalls")"
echo "$SYS_OUT" | grep -q '^DARWIN_SYSCALLS_OK '
"$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    /sbin/ifconfig lo0 | grep -q '127.0.0.1'
echo "  [PASS] Darwin guarded fd, TCP_KEEPALIVE, HW_AVAILCPU, NET_RT_IFLIST/ifconfig, mini mDNSResponder"

# ---------------------------------------------------------------------------
# 4. Isolated Keychain (XPC listener check-in, bootstrap_register, vectored
#    bootstrap RPC, MACH_CHANNEL_BOOTSTRAP, guest trustd + securityd)
# ---------------------------------------------------------------------------
echo "[4/4] Isolated Keychain (trustd + securityd + SecItemCopyMatching + generic password)..."
cat > "$WORK/test_keychain.m" << 'EOF'
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <servers/bootstrap.h>
#include <xpc/xpc.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
    @autoreleasepool {
        // 1. XPC_CONNECTION_MACH_SERVICE_LISTENER check-in (0x40000325)
        xpc_connection_t listener = xpc_connection_create_mach_service(
            "org.vmia.test.listener", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
        xpc_connection_set_event_handler(listener, ^(xpc_object_t ev) { (void)ev; });
        xpc_connection_resume(listener);
        usleep(100000);
        mach_port_t lp = MACH_PORT_NULL;
        kern_return_t lkr = bootstrap_look_up(bootstrap_port, "org.vmia.test.listener", &lp);
        if (lkr != KERN_SUCCESS || lp == MACH_PORT_NULL) {
            fprintf(stderr, "xpc listener lookup failed: kr=%d port=0x%x\n", lkr, lp);
            return 1;
        }

        // 2. SecItemCopyMatching(certs) against guest securityd (vectored bootstrap + bootstrap_port transfer)
        NSDictionary *certQuery = @{
            (__bridge id)kSecClass: (__bridge id)kSecClassCertificate,
            (__bridge id)kSecMatchLimit: (__bridge id)kSecMatchLimitAll,
            (__bridge id)kSecReturnRef: @YES,
        };
        CFTypeRef certs = NULL;
        OSStatus sc = SecItemCopyMatching((__bridge CFDictionaryRef)certQuery, &certs);
        long count = certs ? (long)CFArrayGetCount(certs) : -1L;
        if (certs) CFRelease(certs);
        if (sc != errSecSuccess || count <= 0) {
            fprintf(stderr, "SecItemCopyMatching(certs) failed: status=%d count=%ld\n", (int)sc, count);
            return 2;
        }
        printf("KEYCHAIN_CERTS_OK count=%ld\n", count);
    }
    return 0;
}
EOF
clang -O2 -Wall -Wextra -Werror -framework Foundation -framework Security \
    "$WORK/test_keychain.m" -o "$WORK/bin/test_keychain"

mkdir -p "$WORK/upper/private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/0" \
         "$WORK/upper/private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/C" \
         "$WORK/upper/private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T" \
         "$WORK/home/Library/Keychains"

KC_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    /bin/sh -c '
        /usr/libexec/trustd & T=$!
        /usr/sbin/securityd -i & P=$!
        sleep 2
        '"$WORK"'/bin/test_keychain || { kill -9 $P $T 2>/dev/null; exit 11; }
        KC="'"$WORK"'/home/Library/Keychains/test.keychain-db"
        /usr/bin/security create-keychain -p test "$KC" || { kill -9 $P $T 2>/dev/null; exit 12; }
        /usr/bin/security unlock-keychain -p test "$KC" || { kill -9 $P $T 2>/dev/null; exit 13; }
        /usr/bin/security add-generic-password -s vmia-svc -a vmia-acct -w vmia-secret "$KC" || { kill -9 $P $T 2>/dev/null; exit 14; }
        GOT="$(/usr/bin/security find-generic-password -s vmia-svc -a vmia-acct -w "$KC")" || { kill -9 $P $T 2>/dev/null; exit 15; }
        echo "KEYCHAIN_SECRET=$GOT"
        kill -9 $P $T 2>/dev/null
        exit 0
    ')"
echo "$KC_OUT" | grep -q '^KEYCHAIN_CERTS_OK '
echo "$KC_OUT" | grep -q '^KEYCHAIN_SECRET=vmia-secret$'
echo "  [PASS] Isolated Keychain (XPC listener, guest trustd + securityd, SecItemCopyMatching, generic password)"

# ---------------------------------------------------------------------------
# 5. Built-in SCDynamicStore & NECP (NWPathMonitor)
# ---------------------------------------------------------------------------
echo "[5/5] Built-in SCDynamicStore & NECP (NWPathMonitor)..."
cat > "$WORK/test_sc.m" << 'EOF'
#import <Foundation/Foundation.h>
#import <Network/Network.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void sc_cb(SCDynamicStoreRef store, CFArrayRef keys, void *info) {
    (void)store; (void)keys; (void)info;
}

static void *mini_http_thread(void *arg) {
    int srv = *(int *)arg;
    const char *rsp = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nHELLO";
    for (int i = 0; i < 2; ++i) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) break;
        char req[512];
        (void)read(c, req, sizeof(req));
        (void)write(c, rsp, strlen(rsp));
        close(c);
    }
    return NULL;
}

int main(void) {
    @autoreleasepool {
        SCDynamicStoreContext ctx = {0};
        SCDynamicStoreRef s = SCDynamicStoreCreate(NULL, CFSTR("vmia-compat"), sc_cb, &ctx);
        if (!s || SCError() != 0) {
            fprintf(stderr, "SCDynamicStoreCreate failed: s=%p err=%d\n", s, SCError());
            return 1;
        }
        NSDictionary *ipv4 = (__bridge_transfer NSDictionary *)SCDynamicStoreCopyValue(s, CFSTR("State:/Network/Global/IPv4"));
        if (!ipv4 || ![ipv4[@"PrimaryInterface"] isEqualToString:@"en0"]) {
            fprintf(stderr, "IPv4 missing or invalid: %s\n", ipv4 ? ipv4.description.UTF8String : "(null)");
            return 2;
        }
        NSDictionary *dns = (__bridge_transfer NSDictionary *)SCDynamicStoreCopyValue(s, CFSTR("State:/Network/Global/DNS"));
        if (!dns || ![dns[@"ServerAddresses"] isKindOfClass:[NSArray class]]) {
            fprintf(stderr, "DNS missing or invalid\n");
            return 3;
        }
        CFDictionaryRef proxies = SCDynamicStoreCopyProxies(s);
        if (!proxies) {
            fprintf(stderr, "SCDynamicStoreCopyProxies failed\n");
            return 4;
        }
        CFRelease(proxies);
        NSArray *keys = @[@"State:/Network/Global/IPv4", @"State:/Network/Global/DNS"];
        if (!SCDynamicStoreSetNotificationKeys(s, (__bridge CFArrayRef)keys, NULL)) {
            fprintf(stderr, "SCDynamicStoreSetNotificationKeys failed: %d\n", SCError());
            return 5;
        }
        dispatch_queue_t q = dispatch_queue_create("vmia.sc", DISPATCH_QUEUE_SERIAL);
        if (!SCDynamicStoreSetDispatchQueue(s, q)) {
            fprintf(stderr, "SCDynamicStoreSetDispatchQueue failed: %d\n", SCError());
            return 6;
        }
        SCDynamicStoreSetDispatchQueue(s, NULL);
        CFRelease(s);

        // NECP / Network.framework path evaluation (satisfied + IPv4 + DNS)
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        __block nw_path_status_t st = nw_path_status_invalid;
        __block bool has_v4 = false;
        __block bool has_dns = false;
        nw_path_monitor_t mon = nw_path_monitor_create();
        nw_path_monitor_set_update_handler(mon, ^(nw_path_t path) {
            st = nw_path_get_status(path);
            has_v4 = nw_path_has_ipv4(path);
            has_dns = nw_path_has_dns(path);
            dispatch_semaphore_signal(sem);
        });
        nw_path_monitor_set_queue(mon, dispatch_queue_create("vmia.nw", DISPATCH_QUEUE_SERIAL));
        nw_path_monitor_start(mon);
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
        nw_path_monitor_cancel(mon);
        if (st != nw_path_status_satisfied || !has_v4 || !has_dns) {
            fprintf(stderr, "NWPathMonitor failed: status=%d has_v4=%d has_dns=%d\n",
                    (int)st, has_v4, has_dns);
            return 7;
        }

        // In-guest loopback HTTP server for offline NWConnection + NSURLSession tests
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sa.sin_port = 0;
        if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(srv, 4) != 0) {
            perror("loopback server bind/listen");
            return 8;
        }
        socklen_t slen = sizeof(sa);
        getsockname(srv, (struct sockaddr *)&sa, &slen);
        uint16_t port = ntohs(sa.sin_port);
        pthread_t th;
        pthread_create(&th, NULL, mini_http_thread, &srv);

        // 1. NWConnection end-to-end (connectx + EVFILT_SOCK + TCP_INFO)
        char port_str[16];
        snprintf(port_str, sizeof(port_str), "%u", port);
        dispatch_semaphore_t csem = dispatch_semaphore_create(0);
        __block bool nw_ok = false;
        nw_endpoint_t ep = nw_endpoint_create_host("127.0.0.1", port_str);
        nw_parameters_t params = nw_parameters_create_secure_tcp(NW_PARAMETERS_DISABLE_PROTOCOL,
                                                                 NW_PARAMETERS_DEFAULT_CONFIGURATION);
        nw_connection_t conn = nw_connection_create(ep, params);
        nw_connection_set_queue(conn, dispatch_queue_create("vmia.nwconn", DISPATCH_QUEUE_SERIAL));
        nw_connection_set_state_changed_handler(conn, ^(nw_connection_state_t state, nw_error_t err) {
            if (state == nw_connection_state_ready) {
                const char *req = "GET / HTTP/1.0\r\n\r\n";
                dispatch_data_t d = dispatch_data_create(req, strlen(req), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
                nw_connection_send(conn, d, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true, ^(nw_error_t serr) {
                    if (serr) { dispatch_semaphore_signal(csem); return; }
                    nw_connection_receive(conn, 1, 256, ^(dispatch_data_t content, nw_content_context_t cctx, bool is_complete, nw_error_t rerr) {
                        (void)cctx; (void)is_complete;
                        if (!rerr && content && dispatch_data_get_size(content) > 0) nw_ok = true;
                        dispatch_semaphore_signal(csem);
                    });
                });
            } else if (state == nw_connection_state_failed || state == nw_connection_state_waiting) {
                (void)err;
                dispatch_semaphore_signal(csem);
            }
        });
        nw_connection_start(conn);
        dispatch_semaphore_wait(csem, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC));
        nw_connection_cancel(conn);
        if (!nw_ok) {
            fprintf(stderr, "NWConnection loopback HTTP failed\n");
            return 9;
        }

        // 2. NSURLSession end-to-end HTTP GET via hostname ("localhost" -> com.apple.dnssd.service + Happy Eyeballs)
        dispatch_semaphore_t usem = dispatch_semaphore_create(0);
        __block long http_status = -1;
        __block NSString *http_body = nil;
        NSURLSession *sess = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration ephemeralSessionConfiguration]];
        NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"http://localhost:%u/", port]];
        [[sess dataTaskWithURL:url completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
            if (!e && [r isKindOfClass:[NSHTTPURLResponse class]]) {
                http_status = ((NSHTTPURLResponse *)r).statusCode;
                http_body = d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : @"";
            }
            dispatch_semaphore_signal(usem);
        }] resume];
        dispatch_semaphore_wait(usem, dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC));
        [sess invalidateAndCancel];
        pthread_join(th, NULL);
        close(srv);
        if (http_status != 200 || ![http_body isEqualToString:@"HELLO"]) {
            fprintf(stderr, "NSURLSession loopback HTTP failed: status=%ld body=%s\n",
                    http_status, http_body ? http_body.UTF8String : "(null)");
            return 10;
        }

        printf("SCDYNAMICSTORE_AND_NECP_OK\n");
    }
    return 0;
}
EOF
clang -O2 -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework Network -framework SystemConfiguration \
    "$WORK/test_sc.m" -o "$WORK/bin/test_sc"

SC_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_sc")"
echo "$SC_OUT" | grep -q '^SCDYNAMICSTORE_AND_NECP_OK$'
echo "  [PASS] Built-in SCDynamicStore, NECP (IPv4+DNS), dnssd.service, NWConnection & NSURLSession"

echo "ALL_DARWIN_COMPAT_OK"
