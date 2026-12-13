// End-to-end lazy snapshot restore integration test against local mini_cos.py.
//
// Usage: test_mini_cos_lazy BASE_URL OBJECT_KEY EXPECTED_FILE
//
// Exercises:
//   1. Zero-download before touch (probe reads 1 byte only)
//   2. Real hardware PROT_NONE + SIGBUS/SIGSEGV demand fault -> HTTP 206 Range + If-Match -> vm_remap/mem fill
//   3. Transient 503 fault injection -> SnapshotLazy retries and succeeds
//   4. guest_memory_ready + background sequential prefetch + drain -> full bit-exact verification
//   5. Mid-restore object overwrite (ETag rotation) -> 412 Precondition Failed -> -LINUX_ESTALE

#include "check.h"

#include "core/fetch/fetch_host.h"
#include "core/guest.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/lazy.h"
#include "host/posix/snapshot_lazy.h"

#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static PosixSnapshotLazyHost *g_host = NULL;

static void fault_handler(int sig, siginfo_t *info, void *ucontext) {
    (void)sig;
    (void)ucontext;
    if (g_host && info &&
        posix_snapshot_lazy_fault(g_host, (uint64_t)(uintptr_t)info->si_addr) == 1) {
        return;
    }
    _exit(99);
}

// Tiny helper to send a control request (POST /_fault or PUT /key) to mini_cos.py.
static int http_control(const char *host, unsigned port, const char *method, const char *path,
                        const void *body, size_t body_len) {
    char why[128];
    FetchSocket *sock = fetch_socket_connect(host, port, why, sizeof(why));
    if (!sock) return -1;
    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "%s %s HTTP/1.1\r\nHost: %s:%u\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                        method, path, host, port, body_len);
    int ok = fetch_socket_send(sock, hdr, (size_t)hlen, why, sizeof(why)) == hlen;
    if (ok && body_len) {
        ok = fetch_socket_send(sock, body, body_len, why, sizeof(why)) == (long)body_len;
    }
    char resp[512];
    long got = ok ? fetch_socket_receive(sock, resp, sizeof(resp) - 1, why, sizeof(why)) : -1;
    fetch_socket_close(sock);
    if (got <= 0) return -1;
    resp[got] = 0;
    return strstr(resp, " 200 ") ? 0 : -1;
}

static unsigned parse_port(const char *base_url) {
    const char *colon = strrchr(base_url, ':');
    return colon ? (unsigned)strtoul(colon + 1, NULL, 10) : 80u;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s BASE_URL OBJECT_KEY EXPECTED_FILE\n", argv[0]);
        return 2;
    }
    const char *base_url = argv[1];
    const char *key = argv[2];
    const char *expected_path = argv[3];
    unsigned port = parse_port(base_url);

    int efd = open(expected_path, O_RDONLY);
    CHECK(efd >= 0);
    struct stat st;
    CHECK_EQ(fstat(efd, &st), 0);
    size_t total = (size_t)st.st_size;
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t chunk = 64u * 1024u; // 64 KiB chunks (multiple of both 4K and 16K pages)
    CHECK(total >= 8 * chunk && total % chunk == 0);

    unsigned char *expected = malloc(total);
    CHECK(expected != NULL);
    CHECK_EQ(read(efd, expected, total), (ssize_t)total);
    close(efd);

    char url[512];
    snprintf(url, sizeof(url), "%s%s", base_url, key);

    SnapshotHttpSource hsrc;
    SnapshotSource src;
    CHECK_EQ(snapshot_source_http_init(&src, &hsrc, NULL, url, 1), 0);
    CHECK_EQ(src.size, (uint64_t)total);
    CHECK(hsrc.etag[0] == '"');

    void *mapped = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapped != MAP_FAILED);

    GuestMemory mem;
    memset(&mem, 0, sizeof(mem));
    mem.page_size = page;
    CHECK_EQ(mm_record_map(&mem, (uint64_t)(uintptr_t)mapped, total, GUEST_READ | GUEST_WRITE), 0);

    PosixSnapshotLazyHost phost;
    SnapshotLazyOps ops;
    CHECK_EQ(posix_snapshot_lazy_host_init(&phost, &mem, &ops), 0);
    phost.fatal_exit = 0;

    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &phost, chunk);
    mem.lazy = &lazy;

    CHECK_EQ(snapshot_lazy_add(&lazy, (uint64_t)(uintptr_t)mapped, total, 0, total,
                               SNAPSHOT_LAZY_CODEC_RAW, 0, NULL), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    CHECK_EQ(posix_snapshot_lazy_start(&phost, &lazy, 0), 0);

    // 1. Before any access: zero payload bytes fetched.
    CHECK_EQ(lazy.stats.source_bytes, 0);

    struct sigaction sa, old_segv, old_bus;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO;
    g_host = &phost;
    CHECK_EQ(sigaction(SIGSEGV, &sa, &old_segv), 0);
    CHECK_EQ(sigaction(SIGBUS, &sa, &old_bus), 0);

    // 2. Real hardware faults on chunk 5 and chunk 1: only those 2 chunks fetched over HTTP 206.
    volatile const unsigned char *p = (volatile const unsigned char *)mapped;
    CHECK_EQ(p[5 * chunk + 1234], expected[5 * chunk + 1234]);
    CHECK_EQ(p[1 * chunk + 77], expected[1 * chunk + 77]);
    CHECK_EQ(lazy.stats.fault_fills, 2);
    CHECK_EQ(lazy.stats.source_bytes, (uint64_t)(2 * chunk));

    // 3. Inject 2 transient 503 errors on Mini COS, then fault chunk 7 -> retries and succeeds.
    CHECK_EQ(http_control("127.0.0.1", port, "POST", "/_fault?fail_next=2", NULL, 0), 0);
    CHECK_EQ(p[7 * chunk + 999], expected[7 * chunk + 999]);
    CHECK_EQ(lazy.stats.retries, 2);
    CHECK_EQ(lazy.stats.fault_fills, 3);
    CHECK_EQ(lazy.stats.source_bytes, (uint64_t)(3 * chunk));

    // 4. guest_memory_ready on chunk 3, then drain the rest and verify full 1 MiB bit-exact.
    CHECK_EQ(guest_memory_ready(&mem, (uint64_t)(uintptr_t)mapped + 3 * chunk, chunk), 0);
    CHECK_EQ(memcmp((unsigned char *)mapped + 3 * chunk, expected + 3 * chunk, chunk), 0);
    CHECK_EQ(snapshot_lazy_drain(&lazy), 0);
    CHECK_EQ(snapshot_lazy_active(&lazy), 0);
    CHECK_EQ(memcmp(mapped, expected, total), 0);

    // 5. Overwrite remote object (rotates ETag) -> conditional Range read gets 412 -> -LINUX_ESTALE.
    const char *new_payload = "overwritten-snapshot-v2";
    CHECK_EQ(http_control("127.0.0.1", port, "PUT", key, new_payload, strlen(new_payload)), 0);
    unsigned char tmp[16];
    CHECK_EQ(src.read(src.context, 0, sizeof(tmp), tmp), -LINUX_ESTALE);

    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
    g_host = NULL;

    posix_snapshot_lazy_host_destroy(&phost);
    snapshot_lazy_destroy(&lazy);
    snapshot_source_http_destroy(&hsrc);
    munmap(mapped, total);
    guest_regions_dispose(&mem);
    free(expected);
    return check_result();
}
