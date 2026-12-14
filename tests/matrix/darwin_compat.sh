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

# ---- 6. BSD syscall x1=0, fileport_makeport/makefd (OverlayDir+pipe), vm_remap(TEXT, copy=0), Mach port rights, CFPreferences ----
cat >"$WORK/test_abi_fixes.c" <<'EOF'
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

extern int fileport_makeport(int fd, mach_port_t *port);
extern int fileport_makefd(mach_port_t port);

__attribute__((aligned(16384)))
static int remapped_code_fn(void) { return 4242; }

static void raw_svc(int64_t num, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                    uint64_t *out_x0, uint64_t *out_x1) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register int64_t x16 __asm__("x16") = num;
    __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x16) : "memory", "cc");
    *out_x0 = x0;
    *out_x1 = x1;
}

int main(void) {
    // (a) BSD syscalls zero x1; Mach traps preserve x1.
    const uint64_t sentinel = 0x1122334455667788ULL;
    uint64_t r0 = 0, r1 = 0;
    raw_svc(20 /* getpid */, 0, sentinel, 0, 0, &r0, &r1);
    if ((int64_t)r0 <= 0 || r1 != 0) {
        fprintf(stderr, "getpid x0=%llu x1=%#llx\n", (unsigned long long)r0, (unsigned long long)r1);
        return 1;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return 2;
    raw_svc(133 /* sendto */, (uint64_t)sv[0], sentinel, 0, 0, &r0, &r1); // 0-len / null buf ok? test valid buf:
    char buf[4] = "abc";
    {
        register uint64_t x0 __asm__("x0") = (uint64_t)sv[0];
        register uint64_t x1 __asm__("x1") = (uint64_t)(uintptr_t)buf;
        register uint64_t x2 __asm__("x2") = 3;
        register uint64_t x3 __asm__("x3") = 0;
        register uint64_t x4 __asm__("x4") = 0;
        register uint64_t x5 __asm__("x5") = 0;
        register int64_t x16 __asm__("x16") = 133;
        __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1)
                         : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "memory", "cc");
        if ((int64_t)x0 != 3 || x1 != 0) {
            fprintf(stderr, "sendto x0=%lld x1=%#llx\n", (long long)x0, (unsigned long long)x1);
            return 3;
        }
    }
    close(sv[0]);
    close(sv[1]);
    raw_svc(-28 /* mach_task_self_trap */, 0, sentinel, 0, 0, &r0, &r1);
    if ((uint32_t)r0 != mach_task_self() || r1 != sentinel) {
        fprintf(stderr, "mach_task_self x0=%#llx x1=%#llx\n", (unsigned long long)r0, (unsigned long long)r1);
        return 4;
    }

    // (b) fileport_makeport / fileport_makefd for OverlayDir (/) and pipe.
    int dirfd = open("/", O_RDONLY | O_DIRECTORY);
    if (dirfd < 0) return 5;
    mach_port_t dfp = MACH_PORT_NULL;
    if (fileport_makeport(dirfd, &dfp) != 0 || !MACH_PORT_VALID(dfp)) return 6;
    int dirfd2 = fileport_makefd(dfp);
    if (dirfd2 < 0) return 7;
    struct stat st1, st2;
    if (fstat(dirfd, &st1) != 0 || fstat(dirfd2, &st2) != 0 || !S_ISDIR(st2.st_mode)) return 8;
    mach_port_deallocate(mach_task_self(), dfp);
    close(dirfd2);
    close(dirfd);

    int pfds[2];
    if (pipe(pfds) != 0) return 9;
    mach_port_t pfp = MACH_PORT_NULL;
    if (fileport_makeport(pfds[0], &pfp) != 0 || !MACH_PORT_VALID(pfp)) return 10;
    int rfd = fileport_makefd(pfp);
    if (rfd < 0) return 11;
    if (write(pfds[1], "OK", 2) != 2) return 12;
    char pbuf[2] = {0};
    if (read(rfd, pbuf, 2) != 2 || pbuf[0] != 'O' || pbuf[1] != 'K') return 13;
    mach_port_deallocate(mach_task_self(), pfp);
    close(rfd);
    close(pfds[0]);
    close(pfds[1]);

    // (c) libffi-style vm_remap(__TEXT, copy=FALSE, VM_INHERIT_SHARE).
    mach_vm_address_t arena = 0;
    if (mach_vm_allocate(mach_task_self(), &arena, 0x8000, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return 14;
    mach_vm_address_t dst = arena + 0x4000;
    uintptr_t fn_addr = (uintptr_t)&remapped_code_fn;
    uintptr_t src_page = fn_addr & ~0x3fffULL;
    uintptr_t fn_off = fn_addr & 0x3fffULL;
    vm_prot_t cur = 0, maxp = 0;
    kern_return_t kr = mach_vm_remap(mach_task_self(), &dst, 0x4000, 0,
                                     VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                     mach_task_self(), src_page,
                                     FALSE, &cur, &maxp, VM_INHERIT_SHARE);
    if (kr != KERN_SUCCESS || cur != (VM_PROT_READ | VM_PROT_EXECUTE) || maxp != (VM_PROT_READ | VM_PROT_EXECUTE)) {
        fprintf(stderr, "vm_remap(TEXT) kr=%d cur=0x%x max=0x%x\n", kr, cur, maxp);
        return 15;
    }
    int (*alias_fn)(void) = (int (*)(void))(uintptr_t)(dst + fn_off);
    if (alias_fn() != 4242) return 16;
    mach_vm_deallocate(mach_task_self(), arena, 0x8000);

    // (d) Mach port rights: deallocate(recv)=17, deallocate(portset)=0, deallocate(task_self)=0,
    // mod_refs(recv, DEAD, -1)=17, and request_notification previous send-once deallocates cleanly.
    mach_port_t rp = MACH_PORT_NULL, pset = MACH_PORT_NULL, prev = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &rp) != KERN_SUCCESS) return 17;
    if (mach_port_deallocate(mach_task_self(), rp) != KERN_INVALID_RIGHT) return 18;
    if (mach_port_mod_refs(mach_task_self(), rp, MACH_PORT_RIGHT_DEAD_NAME, -1) != KERN_INVALID_RIGHT) return 19;
    if (mach_port_deallocate(mach_task_self(), mach_task_self()) != KERN_SUCCESS) return 20;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &pset) != KERN_SUCCESS) return 21;
    if (mach_port_deallocate(mach_task_self(), pset) != KERN_SUCCESS) return 22;
    if (mach_port_request_notification(mach_task_self(), rp, MACH_NOTIFY_NO_SENDERS, 1,
                                       rp, MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev) != KERN_SUCCESS || prev != MACH_PORT_NULL)
        return 23;
    if (mach_port_request_notification(mach_task_self(), rp, MACH_NOTIFY_NO_SENDERS, 1,
                                       MACH_PORT_NULL, MACH_MSG_TYPE_MAKE_SEND_ONCE, &prev) != KERN_SUCCESS ||
        !MACH_PORT_VALID(prev) || prev == rp)
        return 24;
    if (mach_port_deallocate(mach_task_self(), prev) != KERN_SUCCESS) return 25;
    if (mach_port_destruct(mach_task_self(), rp, 0, 0) != KERN_SUCCESS) return 26;

    printf("ABI_FIXES_OK\n");
    return 0;
}
EOF
clang -O2 -Wall -Wextra -Werror "$WORK/test_abi_fixes.c" -o "$WORK/bin/test_abi_fixes"
ABI_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_abi_fixes")"
echo "$ABI_OUT" | grep -q '^ABI_FIXES_OK$'
echo "  [PASS] BSD x1=0, OverlayDir+pipe fileport, vm_remap(TEXT, copy=0), Mach dealloc & request_notification"

cat >"$WORK/test_cfprefs.m" <<'EOF'
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        CFStringRef domain = CFSTR("com.vmia.compat.test");
        CFStringRef key = CFSTR("persistedKey");
        if (argc == 2 && !strcmp(argv[1], "write")) {
            CFPreferencesSetValue(key, CFSTR("persistedVal"), domain,
                                  kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            if (!CFPreferencesSynchronize(domain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost)) {
                fprintf(stderr, "CFPreferencesSynchronize failed\n");
                return 1;
            }
            printf("CFPREFS_WRITE_OK\n");
        } else {
            CFPropertyListRef v = CFPreferencesCopyValue(key, domain,
                                                         kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
            if (!v || CFGetTypeID(v) != CFStringGetTypeID() ||
                !CFEqual(v, CFSTR("persistedVal"))) {
                fprintf(stderr, "CFPreferencesCopyValue mismatch: %p\n", v);
                if (v) CFRelease(v);
                return 2;
            }
            CFRelease(v);
            printf("CFPREFS_READ_OK\n");
        }
    }
    return 0;
}
EOF
clang -O2 -fobjc-arc -Wall -Wextra -Werror -framework Foundation \
    "$WORK/test_cfprefs.m" -o "$WORK/bin/test_cfprefs"
CFW_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_cfprefs" write)"
echo "$CFW_OUT" | grep -q '^CFPREFS_WRITE_OK$'
CFR_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    "$WORK/bin/test_cfprefs" read)"
echo "$CFR_OUT" | grep -q '^CFPREFS_READ_OK$'
echo "  [PASS] Built-in cfprefsd CFPreferences persistence across runs"

# ---------------------------------------------------------------------------
# 6. Extended FS syscalls (copyfile/ditto), fts_read/getattrlistbulk, non-platform
#    csops/Keychain add, and SIOCGIFAFLAG_IN6
# ---------------------------------------------------------------------------
echo "[6/6] Extended FS syscalls, fts_read/getattrlistbulk, non-platform Keychain, SIOCGIFAFLAG_IN6..."
cat > "$WORK/test_extended_and_net6.m" << 'EOF'
#import <Foundation/Foundation.h>
#import <Security/Security.h>
#include <copyfile.h>
#include <fcntl.h>
#include <fts.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet6/in6_var.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) return 2;
        const char *dir = argv[1];
        char src[512], dst1[512], dst2[512], mkd[512];
        snprintf(src, sizeof(src), "%s/src.txt", dir);
        snprintf(dst1, sizeof(dst1), "%s/dst1.txt", dir);
        snprintf(dst2, sizeof(dst2), "%s/dst2.txt", dir);
        snprintf(mkd, sizeof(mkd), "%s/subd", dir);

        filesec_t fs = filesec_init();
        filesec_set_property(fs, FILESEC_MODE, &(mode_t){0640});
        int fd1 = openx_np(src, O_CREAT | O_RDWR | O_TRUNC, fs);
        if (fd1 < 0) return 3;
        if (write(fd1, "hello-ext", 9) != 9) return 4;
        struct stat sb;
        if (fstatx_np(fd1, &sb, fs) != 0) return 5;
        filesec_set_property(fs, FILESEC_MODE, &(mode_t){0600});
        if (fchmodx_np(fd1, fs) != 0) return 6;
        lseek(fd1, 0, SEEK_SET);
        int fd2 = open(dst1, O_CREAT | O_RDWR | O_TRUNC, 0600);
        if (fd2 < 0 || fcopyfile(fd1, fd2, NULL, COPYFILE_ALL) != 0) return 7;
        close(fd1);
        close(fd2);
        if (chmodx_np(dst1, fs) != 0) return 8;
        if (copyfile(src, dst2, NULL, COPYFILE_ALL) != 0) return 9;
        filesec_set_property(fs, FILESEC_MODE, &(mode_t){0750});
        if (mkdirx_np(mkd, fs) != 0) return 10;
        filesec_free(fs);

        // Verify fts_read WITHOUT FTS_NOSTAT sees non-empty names in --upper dir
        char *paths[] = {(char *)dir, NULL};
        FTS *fts = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
        if (!fts) return 11;
        int seen_src = 0, seen_dst2 = 0, seen_subd = 0;
        FTSENT *ent;
        while ((ent = fts_read(fts)) != NULL) {
            if (ent->fts_level == 1) {
                if (!strcmp(ent->fts_name, "src.txt")) seen_src = 1;
                if (!strcmp(ent->fts_name, "dst2.txt")) seen_dst2 = 1;
                if (!strcmp(ent->fts_name, "subd")) seen_subd = 1;
            }
        }
        fts_close(fts);
        if (!seen_src || !seen_dst2 || !seen_subd) {
            fprintf(stderr, "fts_read missing entries: src=%d dst2=%d subd=%d\n",
                    seen_src, seen_dst2, seen_subd);
            return 12;
        }

        // Verify SIOCGIFAFLAG_IN6 on lo0 ::1
        int sock = socket(AF_INET6, SOCK_DGRAM, 0);
        struct in6_ifreq ifr = {0};
        strlcpy(ifr.ifr_name, "lo0", sizeof(ifr.ifr_name));
        ifr.ifr_ifru.ifru_addr.sin6_family = AF_INET6;
        ifr.ifr_ifru.ifru_addr.sin6_len = sizeof(struct sockaddr_in6);
        inet_pton(AF_INET6, "::1", &ifr.ifr_ifru.ifru_addr.sin6_addr);
        ifr.ifr_ifru.ifru_flags6 = 0x1234;
        if (ioctl(sock, SIOCGIFAFLAG_IN6, &ifr) != 0 || ifr.ifr_ifru.ifru_flags6 != 0) {
            fprintf(stderr, "SIOCGIFAFLAG_IN6 failed flags6=%d\n", ifr.ifr_ifru.ifru_flags6);
            close(sock);
            return 13;
        }
        close(sock);

        // Verify non-platform csops + SecKeychainAddGenericPassword / SecItemAdd
        unsigned cs_status = 0;
        char cs_buf[256] = {0};
        if (csops(0, 0, &cs_status, sizeof(cs_status)) != 0 || !(cs_status & 0x1u)) {
            fprintf(stderr, "csops status invalid: 0x%x\n", cs_status);
            return 14;
        }
        if (csops(0, 11, cs_buf, sizeof(cs_buf)) != 0 || !cs_buf[8]) {
            fprintf(stderr, "csops identity failed\n");
            return 15;
        }
        if (csops(0, 16, cs_buf, 8) != 0) {
            fprintf(stderr, "csops der entitlements failed\n");
            return 16;
        }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        OSStatus st_add = SecKeychainAddGenericPassword(NULL, 19, "Chrome Safe Storage", 6, "Chrome",
                                                        12, "vmiaoscrypt!", NULL);
        UInt32 pwLen = 0;
        void *pwData = NULL;
        OSStatus st_find = SecKeychainFindGenericPassword(NULL, 19, "Chrome Safe Storage", 6, "Chrome",
                                                          &pwLen, &pwData, NULL);
        if (st_add != errSecSuccess || st_find != errSecSuccess || pwLen != 12 ||
            memcmp(pwData, "vmiaoscrypt!", 12) != 0) {
            fprintf(stderr, "SecKeychainAdd/Find failed: add=%d find=%d len=%u\n",
                    (int)st_add, (int)st_find, (unsigned)pwLen);
            if (pwData) SecKeychainItemFreeContent(NULL, pwData);
            return 17;
        }
        SecKeychainItemFreeContent(NULL, pwData);
#pragma clang diagnostic pop
        NSDictionary *item = @{
            (__bridge id)kSecClass: (__bridge id)kSecClassGenericPassword,
            (__bridge id)kSecAttrService: @"Codex Safe Storage",
            (__bridge id)kSecAttrAccount: @"Codex",
            (__bridge id)kSecValueData: [@"codexsecret" dataUsingEncoding:NSUTF8StringEncoding],
        };
        if (SecItemAdd((__bridge CFDictionaryRef)item, NULL) != errSecSuccess) {
            fprintf(stderr, "SecItemAdd failed\n");
            return 18;
        }

        printf("EXT_FTS_KEYCHAIN_NET6_OK\n");
    }
    return 0;
}
EOF
clang -O2 -Wall -Wextra -Werror -framework Foundation -framework Security \
    "$WORK/test_extended_and_net6.m" -o "$WORK/bin/test_extended_and_net6"
EXT_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    -e HOME="$WORK/home" -e TMPDIR="$WORK/home" \
    /bin/sh -c '
        /usr/libexec/trustd & T=$!
        /usr/sbin/securityd -i & P=$!
        sleep 1
        KC="$HOME/Library/Keychains/login.keychain-db"
        /usr/bin/security create-keychain -p "" "$KC" || { kill -9 $P $T 2>/dev/null; exit 21; }
        /usr/bin/security default-keychain -s "$KC" || { kill -9 $P $T 2>/dev/null; exit 22; }
        /usr/bin/security unlock-keychain -p "" "$KC" || { kill -9 $P $T 2>/dev/null; exit 23; }
        mkdir -p /tmp/vmia_ext_work/sub || { kill -9 $P $T 2>/dev/null; exit 24; }
        "'"$WORK"'/bin/test_extended_and_net6" /tmp/vmia_ext_work || { kill -9 $P $T 2>/dev/null; exit 25; }
        mkdir -p /tmp/vmia_ditto_dst
        /usr/bin/ditto --noqtn /tmp/vmia_ext_work /tmp/vmia_ditto_dst || { kill -9 $P $T 2>/dev/null; exit 26; }
        cmp /tmp/vmia_ext_work/src.txt /tmp/vmia_ditto_dst/dst2.txt || { kill -9 $P $T 2>/dev/null; exit 27; }
        rm -rf /tmp/vmia_ext_work /tmp/vmia_ditto_dst || { kill -9 $P $T 2>/dev/null; exit 28; }
        kill -9 $P $T 2>/dev/null || true
    ')"
echo "$EXT_OUT" | grep -q '^EXT_FTS_KEYCHAIN_NET6_OK$'
echo "  [PASS] *_extended (copyfile/ditto), fts_read/getattrlistbulk, non-platform csops/Keychain, SIOCGIFAFLAG_IN6"

echo "[7/7] Built-in opendirectoryd.libinfo, LaunchServices/openURL & com.apple.dock defaults..."
cat > "$WORK/test_libinfo_lsd_dock.m" << 'EOF'
#import <AppKit/AppKit.h>
#import <CoreServices/CoreServices.h>
#import <Foundation/Foundation.h>
#include <grp.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    @autoreleasepool {
        struct passwd *pw = getpwuid(getuid());
        if (!pw || !pw->pw_name || strcmp(pw->pw_name, "vmiauser") != 0 ||
            !pw->pw_dir || !strstr(pw->pw_dir, "/vmiauser") || !pw->pw_shell || !pw->pw_shell[0]) {
            fprintf(stderr, "getpwuid(%u) unexpected: name=%s dir=%s shell=%s\n",
                    (unsigned)getuid(), pw ? pw->pw_name : "(null)",
                    pw ? pw->pw_dir : "(null)", pw ? pw->pw_shell : "(null)");
            return 1;
        }
        struct passwd *pw_byname = getpwnam("vmiauser");
        if (!pw_byname || pw_byname->pw_uid != getuid()) {
            fprintf(stderr, "getpwnam(vmiauser) failed\n");
            return 2;
        }
        struct group *gr = getgrgid(20);
        if (!gr || !gr->gr_name || strcmp(gr->gr_name, "staff") != 0) {
            fprintf(stderr, "getgrgid(20) failed\n");
            return 3;
        }
        NSDictionary *dock = [[NSUserDefaults standardUserDefaults] persistentDomainForName:@"com.apple.dock"];
        if (![dock isKindOfClass:[NSDictionary class]] || ![dock[@"persistent-apps"] isKindOfClass:[NSArray class]]) {
            fprintf(stderr, "com.apple.dock persistentDomainForName invalid: %p\n", dock);
            return 4;
        }
        OSStatus lst = LSSetDefaultHandlerForURLScheme(CFSTR("codex"), CFSTR("com.openai.codex"));
        if (lst != noErr) {
            fprintf(stderr, "LSSetDefaultHandlerForURLScheme failed: %d\n", (int)lst);
            return 5;
        }
        if (![[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"https://example.com/oauth"]]) {
            fprintf(stderr, "openURL(https) returned NO\n");
            return 6;
        }
        if ([[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"vmia-unknown-scheme://test"]]) {
            fprintf(stderr, "openURL(unknown) unexpectedly returned YES\n");
            return 7;
        }
        printf("LIBINFO_LSD_DOCK_OK\n");
    }
    return 0;
}
EOF
clang -O2 -Wall -Wextra -Werror -fobjc-arc -framework Foundation -framework AppKit -framework CoreServices \
    "$WORK/test_libinfo_lsd_dock.m" -o "$WORK/upper/test_libinfo_lsd_dock"
chmod 0755 "$WORK/upper/test_libinfo_lsd_dock"
mkdir -p "$WORK/upper/vmiauser"
chmod 0755 "$WORK/upper/vmiauser"
LSD_OUT="$("$VMIA" run --root /:ro --upper "$WORK/upper" --egress deny \
    --user 501:20 -e HOME=/vmiauser /test_libinfo_lsd_dock)"
echo "$LSD_OUT" | grep -q '^LIBINFO_LSD_DOCK_OK$'
echo "  [PASS] Built-in libinfo (getpwuid/getpwnam/getgrgid), LaunchServices/openURL, com.apple.dock defaults"

echo "ALL_DARWIN_COMPAT_OK"
