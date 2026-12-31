#include "check.h"
#include "snapshot_pool.h"

#include "core/guest.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/snapshot/codec.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/lazy.h"
#include "host/posix/snapshot_lazy.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

// ---- Mock host & counting/fault-injecting SnapshotSource ----------------------------------------

typedef struct {
    const unsigned char *data;
    size_t size;
    int fail_next;      // fail this many reads with -LINUX_EIO before succeeding
    uint64_t read_calls;
    uint64_t read_bytes;
} CountingSource;

static int counting_read(void *ctx, uint64_t offset, size_t length, void *out) {
    CountingSource *s = ctx;
    s->read_calls++;
    if (s->fail_next > 0) {
        s->fail_next--;
        return -LINUX_EIO;
    }
    if (offset > s->size || length > s->size - offset) return -LINUX_EINVAL;
    memcpy(out, s->data + offset, length);
    s->read_bytes += length;
    return 0;
}

typedef struct {
    unsigned char *ram;
    uint64_t base;
    size_t size;
    uint64_t arm_calls;
    uint64_t fill_calls;
    uint64_t unarm_calls;
    unsigned last_fill_perms;
    int fatal_called;
} MockHost;

static int mock_arm(void *ctx, uint64_t start, size_t length, int shared) {
    (void)start;
    (void)length;
    (void)shared;
    MockHost *h = ctx;
    h->arm_calls++;
    return 0;
}

static void mock_unarm(void *ctx, uint64_t start, size_t length, unsigned perms, int shared) {
    (void)start;
    (void)length;
    (void)perms;
    (void)shared;
    MockHost *h = ctx;
    h->unarm_calls++;
}

static int mock_fill(void *ctx, uint64_t start, size_t length, const void *data, unsigned perms, int shared) {
    (void)shared;
    MockHost *h = ctx;
    if (start < h->base || start - h->base + length > h->size) return -LINUX_EFAULT;
    memcpy(h->ram + (start - h->base), data, length);
    h->fill_calls++;
    h->last_fill_perms = perms;
    return 0;
}

static void mock_fatal(void *ctx, uint64_t address, const char *reason) {
    (void)address;
    (void)reason;
    MockHost *h = ctx;
    h->fatal_called++;
}

static void fill_pattern(unsigned char *buf, size_t len, unsigned seed) {
    for (size_t i = 0; i < len; ++i) buf[i] = (unsigned char)((i * 131u + seed) & 0xFFu);
}

// Shared memory that a process may write is there before any of them runs. A read-only root's file mapped
// shared, which none can write, comes when it is read, if the host can serve that.
static void test_shared_memory_is_eager(int lazy_images) {
    enum { PAGE = 4096 };
    const uint64_t base = 0x30000000ULL;
    unsigned char backing[4 * PAGE], ram[4 * PAGE] = {0};
    fill_pattern(backing, sizeof(backing), 5);
    GuestMemory mem = {.page_size = PAGE};
    CHECK_EQ(mm_record_map(&mem, base, 2 * PAGE, GUEST_READ | GUEST_SHARED | GUEST_SHARED_NO_WRITE | GUEST_IMAGE_COPY), 0);
    CHECK_EQ(mm_record_map(&mem, base + 2 * PAGE, 2 * PAGE, GUEST_READ | GUEST_SHARED), 0);
    CountingSource cs = {.data = backing, .size = sizeof(backing)};
    SnapshotSource src = {.size = sizeof(backing), .read = counting_read, .context = &cs};
    MockHost host = {.ram = ram, .base = base, .size = sizeof(ram)};
    SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .fatal = mock_fatal, .lazy_images = lazy_images};
    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &host, 2 * PAGE);
    CHECK_EQ(snapshot_lazy_add(&lazy, base, sizeof(backing), 0, 1), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    CHECK_EQ(host.arm_calls, 2);
    CHECK_EQ(cs.read_bytes, lazy_images ? 2 * PAGE : 4 * PAGE);
    CHECK_EQ(memcmp(ram + 2 * PAGE, backing + 2 * PAGE, 2 * PAGE), 0);
    if (lazy_images) {
        CHECK_EQ(ram[1], 0);
        CHECK_EQ(snapshot_lazy_fault(&lazy, base + PAGE), 1);
        CHECK_EQ(host.last_fill_perms, GUEST_READ);
    }
    CHECK_EQ(memcmp(ram, backing, sizeof(ram)), 0);
    snapshot_lazy_destroy(&lazy);
    guest_regions_dispose(&mem);
}

// ---- Test 1: splitting, fault, ready, mprotect perms, retries -----------------------------------

static void test_core_lazy_lifecycle(void) {
    const size_t page = 4096;
    const size_t chunk = 8192; // 2 pages per chunk
    const size_t total = 32768; // 8 pages = 4 chunks
    const uint64_t base = 0x20000000ULL;

    unsigned char *backing = malloc(total);
    unsigned char *ram = calloc(1, total);
    CHECK(backing && ram);
    fill_pattern(backing, total, 7);

    GuestMemory mem;
    memset(&mem, 0, sizeof(mem));
    mem.page_size = page;
    CHECK_EQ(mm_record_map(&mem, base, total, GUEST_READ | GUEST_WRITE), 0);

    CountingSource cs = {.data = backing, .size = total};
    SnapshotSource src = {.size = total, .read = counting_read, .context = &cs};
    MockHost host = {.ram = ram, .base = base, .size = total};
    SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .fatal = mock_fatal};

    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &host, chunk);
    mem.lazy = &lazy;

    // Register whole 32 KiB run; should split into 4 x 8 KiB chunks.
    CHECK_EQ(snapshot_lazy_add(&lazy, base, total, 0, 0), 0);
    CHECK_EQ(lazy.count, 4);
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    CHECK_EQ(host.arm_calls, 4);
    CHECK_EQ(cs.read_calls, 0); // zero bytes read before access

    // Address outside range returns 0 (not handled by lazy pager).
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + total + 16), 0);
    CHECK_EQ(cs.read_calls, 0);

    // Fault on chunk 2 (offset 16 KiB) with 2 transient read failures -> retries and succeeds.
    cs.fail_next = 2;
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + 2 * chunk + 123), 1);
    CHECK_EQ(lazy.stats.retries, 2);
    CHECK_EQ(lazy.stats.fault_fills, 1);
    CHECK_EQ(memcmp(ram + 2 * chunk, backing + 2 * chunk, chunk), 0);
    // Other chunks remain untouched (all zero).
    CHECK_EQ(ram[0], 0);
    CHECK_EQ(ram[3 * chunk], 0);

    // Simulate mprotect(PROT_READ) on chunk 3 before it fills, then ready [chunk 1 .. chunk 3].
    CHECK_EQ(mm_record_protect(&mem, base + 3 * chunk, chunk, GUEST_READ), 0);
    CHECK_EQ(guest_memory_ready(&mem, base + chunk + 100, 2 * chunk), 0);
    CHECK_EQ(host.last_fill_perms, GUEST_READ);
    CHECK_EQ(memcmp(ram + chunk, backing + chunk, 3 * chunk), 0);
    // Chunk 0 still missing until background step or drain.
    CHECK_EQ(snapshot_lazy_active(&lazy), 1);
    CHECK_EQ(snapshot_lazy_step(&lazy), 1);
    CHECK_EQ(snapshot_lazy_active(&lazy), 0);
    CHECK_EQ(memcmp(ram, backing, total), 0);
    // No more chunks left.
    CHECK_EQ(snapshot_lazy_step(&lazy), 0);

    snapshot_lazy_destroy(&lazy);
    guest_regions_dispose(&mem);
    free(ram);
    free(backing);
}

// ---- Test 2: a source that fails now and then, always, or for good ------------------------------

static void test_reads_that_fail(void) {
    enum { PAGE = 4096 };
    const uint64_t base = 0x30000000ULL;
    static unsigned char backing[2 * PAGE], ram[2 * PAGE];
    fill_pattern(backing, sizeof(backing), 42);
    GuestMemory mem = {.page_size = PAGE};
    CHECK_EQ(mm_record_map(&mem, base, sizeof(ram), GUEST_READ | GUEST_WRITE), 0);
    CountingSource cs = {.data = backing, .size = sizeof(backing), .fail_next = 1};
    SnapshotSource src = {.size = sizeof(backing), .read = counting_read, .context = &cs};
    MockHost host = {.ram = ram, .base = base, .size = sizeof(ram)};
    SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .fatal = mock_fatal};
    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &host, PAGE);
    CHECK_EQ(snapshot_lazy_add(&lazy, base, 2 * PAGE, 0, 0), 0);

    // Chunk 0 fails once and is there the second time.
    CHECK_EQ(snapshot_lazy_fault(&lazy, base), 1);
    CHECK_EQ(lazy.stats.retries, 1);
    CHECK_EQ(host.fatal_called, 0);
    CHECK_EQ(memcmp(ram, backing, PAGE), 0);

    // Chunk 1 fails as often as it is tried: the host is told, and nothing is put in its place.
    cs.fail_next = 100;
    cs.read_calls = 0;
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + PAGE), -LINUX_EIO);
    CHECK_EQ(cs.read_calls, 1 + SNAPSHOT_LAZY_RETRIES);
    CHECK_EQ(host.fatal_called, 1);
    CHECK_EQ(lazy.stats.errors, 1);
    CHECK_EQ(host.fill_calls, 1);

    // A source that has not got it is not asked again.
    cs.fail_next = 0;
    cs.read_calls = 0;
    cs.size = PAGE;
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + PAGE), -LINUX_EINVAL);
    CHECK_EQ(cs.read_calls, 1);
    CHECK_EQ(host.fatal_called, 2);

    // It is still missing, not lost.
    cs.size = sizeof(backing);
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + PAGE), 1);
    CHECK_EQ(memcmp(ram, backing, sizeof(ram)), 0);
    CHECK_EQ(snapshot_lazy_active(&lazy), 0);

    // What is not in the source at all is refused when it is named.
    CHECK_EQ(snapshot_lazy_add(&lazy, base + 2 * PAGE, PAGE, PAGE + 1, 0), -LINUX_EINVAL);
    CHECK_EQ(snapshot_lazy_add(&lazy, base + 2 * PAGE, PAGE, UINT64_MAX, 0), -LINUX_EINVAL);

    snapshot_lazy_destroy(&lazy);
    guest_regions_dispose(&mem);
}

// ---- Test 3: drop (full, left-trim, right-trim, middle-split) + prefetch + drain ----------------

static void test_drop_and_split(void) {
    const size_t page = 4096;
    const size_t total = 6 * page;
    const uint64_t base = 0x40000000ULL;

    unsigned char *backing = malloc(total);
    unsigned char *ram = calloc(1, total);
    fill_pattern(backing, total, 99);

    GuestMemory mem;
    memset(&mem, 0, sizeof(mem));
    mem.page_size = page;
    CHECK_EQ(mm_record_map(&mem, base, total, GUEST_READ | GUEST_WRITE), 0);

    SnapshotMemorySource msrc;
    SnapshotSource src;
    snapshot_source_memory_init(&src, &msrc, backing, total);
    MockHost host = {.ram = ram, .base = base, .size = total};
    SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .fatal = mock_fatal};

    SnapshotLazy lazy;
    // Keep as one 6-page chunk so we can test left-trim, right-trim, and middle-split.
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &host, total);
    CHECK_EQ(snapshot_lazy_add(&lazy, base, total, 0, 0), 0);

    // Left trim page 0.
    snapshot_lazy_drop(&lazy, base, page);
    // Right trim page 5.
    snapshot_lazy_drop(&lazy, base + 5 * page, page);
    // Middle split: drop page 2..3 (2 pages), leaving page 1 and page 4.
    snapshot_lazy_drop(&lazy, base + 2 * page, 2 * page);

    // Faulting on dropped pages returns 0 (not missing).
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + 10), 0);
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + 2 * page + 10), 0);
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + 5 * page + 10), 0);

    // Prefetch page 1, then drain remaining (page 4).
    uint64_t pref[1] = {base + page + 4};
    CHECK_EQ(snapshot_lazy_prefetch(&lazy, pref, 1), 0);
    CHECK_EQ(lazy.stats.prefetch_fills, 1);
    CHECK_EQ(memcmp(ram + page, backing + page, page), 0);
    CHECK_EQ(ram[4 * page], 0); // page 4 not yet filled

    CHECK_EQ(snapshot_lazy_drain(&lazy), 0);
    CHECK_EQ(snapshot_lazy_active(&lazy), 0);
    CHECK_EQ(memcmp(ram + 4 * page, backing + 4 * page, page), 0);
    // Dropped pages were never written into RAM.
    CHECK_EQ(ram[0], 0);
    CHECK_EQ(ram[2 * page], 0);
    CHECK_EQ(ram[5 * page], 0);

    snapshot_lazy_destroy(&lazy);
    guest_regions_dispose(&mem);
    free(ram);
    free(backing);
}

// ---- Test 4: Real hardware PROT_NONE + SIGSEGV/SIGBUS fault via PosixSnapshotLazyHost -----------

static PosixSnapshotLazyHost *g_active_posix_host = NULL;

static void test_fault_signal_handler(int sig, siginfo_t *info, void *ucontext) {
    (void)sig;
    (void)ucontext;
    if (g_active_posix_host && info &&
        posix_snapshot_lazy_fault(g_active_posix_host, (uint64_t)(uintptr_t)info->si_addr) == 1) {
        return; // page filled; resume faulting instruction
    }
    _exit(99);
}

static void test_posix_hardware_fault_restore(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t total = 4 * page;

    unsigned char *expected = malloc(total);
    CHECK(expected != NULL);
    fill_pattern(expected, total, 2026);

    // Write expected bytes to a real temporary file backed by PosixSnapshotFileSource.
    char tmpl[] = "/tmp/vmia-lazy-test-XXXXXX";
    int fd = mkstemp(tmpl);
    CHECK(fd >= 0);
    unlink(tmpl);
    ssize_t written = write(fd, expected, total);
    CHECK_EQ(written, (ssize_t)total);

    void *mapped = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapped != MAP_FAILED);

    GuestMemory mem;
    memset(&mem, 0, sizeof(mem));
    mem.page_size = page;
    CHECK_EQ(mm_record_map(&mem, (uint64_t)(uintptr_t)mapped, total, GUEST_READ | GUEST_WRITE), 0);

    PosixSnapshotFileSource fsrc;
    SnapshotSource src;
    CHECK_EQ(posix_snapshot_source_file_init(&src, &fsrc, fd), 0);

    PosixSnapshotLazyHost phost;
    SnapshotLazyOps ops;
    CHECK_EQ(posix_snapshot_lazy_host_init(&phost, &mem, &ops), 0);
    phost.fatal_exit = 0;

    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &phost, page);
    mem.lazy = &lazy;

    CHECK_EQ(snapshot_lazy_add(&lazy, (uint64_t)(uintptr_t)mapped, total, 0, 0), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    CHECK_EQ(posix_snapshot_lazy_start(&phost, &lazy, 0), 0);

    // Install SIGSEGV + SIGBUS (macOS reports PROT_NONE access as SIGBUS).
    struct sigaction sa, old_segv, old_bus;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = test_fault_signal_handler;
    sa.sa_flags = SA_SIGINFO;
    g_active_posix_host = &phost;
    CHECK_EQ(sigaction(SIGSEGV, &sa, &old_segv), 0);
    CHECK_EQ(sigaction(SIGBUS, &sa, &old_bus), 0);

    // Directly dereference pages 2 and 0: real hardware faults -> service thread fills via vm_remap/mem -> resumes!
    volatile const unsigned char *p = (volatile const unsigned char *)mapped;
    CHECK_EQ(p[2 * page + 77], expected[2 * page + 77]);
    CHECK_EQ(p[19], expected[19]);
    CHECK_EQ(lazy.stats.fault_fills, 2);

    // Use guest_memory_ready on page 3 before reading it.
    CHECK_EQ(guest_memory_ready(&mem, (uint64_t)(uintptr_t)mapped + 3 * page, page), 0);
    CHECK_EQ(memcmp((unsigned char *)mapped + 3 * page, expected + 3 * page, page), 0);

    // Drain remaining page 1 and verify full buffer.
    CHECK_EQ(snapshot_lazy_drain(&lazy), 0);
    CHECK_EQ(memcmp(mapped, expected, total), 0);

    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
    g_active_posix_host = NULL;

    posix_snapshot_lazy_host_destroy(&phost);
    snapshot_lazy_destroy(&lazy);
    munmap(mapped, total);
    guest_regions_dispose(&mem);
    close(fd);
    free(expected);
}

// ---- Test 5: Live HTTP/1.1 Range + If-Match ETag lazy restore over loopback TCP -----------------

typedef struct {
    int listen_fd;
    const unsigned char *data;
    size_t size;
    const char *etag;
    atomic_int stop;
    atomic_int requests;
} LoopbackRangeServer;

static int range_reply(int fd, const void *data, size_t size) {
    const unsigned char *bytes = data;
    while (size) {
        ssize_t sent = send(fd, bytes, size, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return -1;
        bytes += sent;
        size -= (size_t)sent;
    }
    return 0;
}

static void *range_server_main(void *arg) {
    LoopbackRangeServer *srv = arg;
    while (!atomic_load(&srv->stop)) {
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        char req[2048];
        ssize_t n = read(cfd, req, sizeof(req) - 1);
        if (n <= 0) {
            close(cfd);
            continue;
        }
        req[n] = 0;
        atomic_fetch_add(&srv->requests, 1);

        // Check If-Match if present.
        const char *im = strstr(req, "If-Match: ");
        if (im) {
            im += 10;
            const char *eol = strstr(im, "\r\n");
            size_t ilen = eol ? (size_t)(eol - im) : strlen(im);
            if (ilen != strlen(srv->etag) || memcmp(im, srv->etag, ilen) != 0) {
                const char *resp412 = "HTTP/1.1 412 Precondition Failed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                range_reply(cfd, resp412, strlen(resp412));
                close(cfd);
                continue;
            }
        }

        // Parse Range: bytes=START-END
        const char *rg = strstr(req, "Range: bytes=");
        unsigned long long s = 0, e = 0;
        if (rg && sscanf(rg + 13, "%llu-%llu", &s, &e) == 2 && s <= e && e < srv->size) {
            size_t len = (size_t)(e - s + 1);
            char hdr[512];
            int hlen = snprintf(hdr, sizeof(hdr),
                                "HTTP/1.1 206 Partial Content\r\n"
                                "Content-Range: bytes %llu-%llu/%zu\r\n"
                                "Content-Length: %zu\r\n"
                                "ETag: %s\r\n"
                                "Connection: close\r\n\r\n",
                                s, e, srv->size, len, srv->etag);
            if (hlen > 0 && (size_t)hlen < sizeof(hdr) && !range_reply(cfd, hdr, (size_t)hlen))
                range_reply(cfd, srv->data + s, len);
        } else {
            const char *resp400 = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            range_reply(cfd, resp400, strlen(resp400));
        }
        close(cfd);
    }
    return NULL;
}

static void test_http_range_source_lazy_restore(void) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t total = 4 * page;
    unsigned char *expected = malloc(total);
    CHECK(expected != NULL);
    fill_pattern(expected, total, 77);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK_EQ(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)), 0);
    CHECK_EQ(listen(lfd, 8), 0);
    socklen_t alen = sizeof(addr);
    CHECK_EQ(getsockname(lfd, (struct sockaddr *)&addr, &alen), 0);
    unsigned port = ntohs(addr.sin_port);

    LoopbackRangeServer srv = {
        .listen_fd = lfd,
        .data = expected,
        .size = total,
        .etag = "\"snap-v1\"",
        .stop = 0,
        .requests = 0,
    };
    pthread_t th;
    CHECK_EQ(pthread_create(&th, NULL, range_server_main, &srv), 0);

    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/app.snap", port);

    SnapshotHttpSource hsrc;
    SnapshotSource src;
    CHECK_EQ(snapshot_source_http_init(&src, &hsrc, NULL, url, 1), 0);
    CHECK_EQ(src.size, (uint64_t)total);
    CHECK_EQ(strcmp(hsrc.etag, "\"snap-v1\""), 0);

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
    snapshot_lazy_init(&lazy, &mem, &src, &ops, &phost, page);
    mem.lazy = &lazy;

    CHECK_EQ(snapshot_lazy_add(&lazy, (uint64_t)(uintptr_t)mapped, total, 0, 0), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    CHECK_EQ(posix_snapshot_lazy_start(&phost, &lazy, 0), 0);

    struct sigaction sa, old_segv, old_bus;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = test_fault_signal_handler;
    sa.sa_flags = SA_SIGINFO;
    g_active_posix_host = &phost;
    CHECK_EQ(sigaction(SIGSEGV, &sa, &old_segv), 0);
    CHECK_EQ(sigaction(SIGBUS, &sa, &old_bus), 0);

    // Hardware fault on page 2 -> served over live HTTP/1.1 206 Range + If-Match!
    volatile const unsigned char *p = (volatile const unsigned char *)mapped;
    CHECK_EQ(p[2 * page + 55], expected[2 * page + 55]);
    CHECK_EQ(lazy.stats.fault_fills, 1);

    // Simulate object overwrite on remote storage (ETag changes) -> direct read returns -LINUX_ESTALE.
    srv.etag = "\"snap-v2\"";
    unsigned char tmp[16];
    CHECK_EQ(src.read(src.context, 0, sizeof(tmp), tmp), -LINUX_ESTALE);

    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
    g_active_posix_host = NULL;

    posix_snapshot_lazy_host_destroy(&phost);
    snapshot_lazy_destroy(&lazy);
    snapshot_source_http_destroy(&hsrc);

    atomic_store(&srv.stop, 1);
    shutdown(lfd, SHUT_RDWR);
    close(lfd);
    pthread_join(th, NULL);

    munmap(mapped, total);
    guest_regions_dispose(&mem);
    free(expected);
}

// A long incompressible prefix must not prevent finding later matches.
static void test_lz4_mixed_runs(void) {
    size_t size = 65536;
    unsigned char *raw = malloc(size), *comp = malloc(size + 512), *out = malloc(size);
    CHECK(raw && comp && out);
    uint32_t x = 1;
    for (size_t i = 0; i < size; ++i) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        raw[i] = (unsigned char)x;
    }
    const size_t lengths[] = {1023, 1024, 1025, 2048, 8192, 65535, 65536};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
        size_t n = lengths[i], written = 0;
        CHECK_EQ(snapshot_lz4_compress(raw, n, comp, size + 512, &written), 0);
        CHECK_EQ(snapshot_lz4_decompress(comp, written, out, n), 0);
        CHECK_EQ(memcmp(raw, out, n), 0);
        CHECK_EQ(snapshot_lz4_compress(raw, n, comp, written - 1, &written), -LINUX_ENOSPC);
    }
    memset(raw + 32771, 0x5a, size - 32771);
    size_t written = 0;
    CHECK_EQ(snapshot_lz4_compress(raw, size, comp, size, &written), 0);
    CHECK(written < 34000);
    CHECK_EQ(snapshot_lz4_decompress(comp, written, out, size), 0);
    CHECK_EQ(memcmp(raw, out, size), 0);
    free(raw);
    free(comp);
    free(out);
}

static void test_lz4_makes_it_smaller(void) {
    enum { SIZE = 65536 };
    static unsigned char raw[SIZE], packed[SIZE + 4096], out[SIZE];
    for (size_t i = 0; i < SIZE; ++i)
        raw[i] = i < 16384 ? (unsigned char)(i & 0x3f) : i < 49152 ? 0xaa : (unsigned char)((i * 37) & 0xff);
    size_t stored = 0;
    CHECK_EQ(snapshot_lz4_compress(raw, SIZE, packed, sizeof(packed), &stored), 0);
    CHECK(stored > 0 && stored < SIZE / 2);
    CHECK_EQ(snapshot_lz4_decompress(packed, stored, out, SIZE), 0);
    CHECK_EQ(memcmp(raw, out, SIZE), 0);
}

// Memory of a pool (core/snapshot/pool.h), whose groups are compressed: a chunk may be cut anywhere without being
// loaded, a fault brings one chunk, and the pagers of a process and its child keep the pool.
static void test_memory_of_a_pool(void) {
    enum { PAGE = 4096, GROUP = SNAPSHOT_POOL_GROUP, SIZE = 3 * GROUP };
    const uint64_t base = 0x100000;
    static unsigned char raw[SIZE], ram[SIZE], cram[SIZE];
    for (size_t i = 0; i < SIZE; ++i) raw[i] = (unsigned char)(i / 1000 + 1);
    pool_noise(raw + GROUP, GROUP, 4);
    PoolFile file;
    SnapshotPoolReader *pool = pool_file_of(&file, raw, SIZE);
    CHECK(pool != NULL);
    if (!pool) return;
    GuestRegion region = {.start = {base}, .size = SIZE, .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.page_size = PAGE, .regions = &region, .region_count = 1};
    MockHost host = {.ram = ram, .base = base, .size = SIZE}, chost = {.ram = cram, .base = base, .size = SIZE};
    SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .unarm = mock_unarm, .fatal = mock_fatal};
    SnapshotLazy lazy, child;
    snapshot_lazy_init(&lazy, &memory, NULL, &ops, &host, 2 * GROUP);
    snapshot_lazy_set_pool(&lazy, pool);
    snapshot_pool_release(pool); // the pager has it
    CHECK_EQ(snapshot_lazy_add(&lazy, base, SIZE, 0, 0), 0);
    CHECK_EQ(lazy.count, 2);
    CHECK_EQ(snapshot_lazy_add(&lazy, base + SIZE, PAGE, SIZE, 0), -LINUX_EINVAL); // past its end
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    // A page out of the middle of the first chunk, in the middle of a group.
    snapshot_lazy_drop(&lazy, base + 5 * PAGE, PAGE);
    CHECK_EQ(lazy.stats.source_reads, 0);
    CHECK_EQ(lazy.count, 3);
    CHECK_EQ(snapshot_lazy_fork(&child, &lazy, &memory, &ops, &chost), 1);
    CHECK_EQ(snapshot_lazy_fault(&lazy, base + 6 * PAGE), 1);
    CHECK_EQ(lazy.stats.source_bytes, 2 * GROUP - 6 * PAGE);
    CHECK_EQ(memcmp(ram + 6 * PAGE, raw + 6 * PAGE, 2 * GROUP - 6 * PAGE), 0);
    CHECK_EQ(ram[0], 0);
    CHECK_EQ(ram[2 * GROUP], 0);
    // What is missing is told with where it is in the pool, but has no address: nobody gave it one.
    SnapshotLazyMissing *missing;
    size_t count;
    CHECK_EQ(snapshot_lazy_missing(&lazy, &missing, &count), 0);
    CHECK_EQ(count, 2);
    if (count == 2) {
        CHECK(missing[0].pool == pool && !missing[0].url);
        CHECK_EQ(missing[0].chunk.length, 5 * PAGE);
        CHECK_EQ(missing[1].chunk.source_offset, 2 * GROUP);
    }
    free(missing);
    snapshot_lazy_destroy(&lazy);
    CHECK_EQ(snapshot_lazy_drain(&child), 0);
    CHECK_EQ(memcmp(cram, raw, 5 * PAGE), 0);
    CHECK_EQ(cram[5 * PAGE], 0);
    CHECK_EQ(memcmp(cram + 6 * PAGE, raw + 6 * PAGE, SIZE - 6 * PAGE), 0);
    snapshot_lazy_destroy(&child);
    CHECK_EQ(host.fatal_called | chost.fatal_called, 0);
    free(file.stream.data);
}

// What is noted is remembered in the order of the notes, however many they are.
static void test_trace_remembers_the_order(void) {
    enum { MORE = 1500 }; // more than it has room for at first
    SnapshotSourceTrace trace;
    snapshot_source_trace_init(&trace);
    static SnapshotTraceRead reads[MORE + 1];
    CHECK_EQ(snapshot_source_trace_reads(&trace, 0, reads, 1), 0);
    snapshot_source_trace_note(&trace, 8000, 600);
    for (uint64_t i = 0; i < MORE; ++i) snapshot_source_trace_note(&trace, i * 4, 2);
    CHECK_EQ(snapshot_source_trace_reads(&trace, 0, reads, 1), 1);
    CHECK_EQ(reads[0].offset, 8000);
    CHECK_EQ(reads[0].length, 600);
    CHECK_EQ(snapshot_source_trace_reads(&trace, 1, reads, MORE + 1), MORE);
    for (uint64_t i = 0; i < MORE; ++i) CHECK(reads[i].offset == i * 4 && reads[i].length == 2);
    CHECK_EQ(snapshot_source_trace_reads(&trace, MORE + 1, reads, 1), 0);
    snapshot_source_trace_destroy(&trace);
}

static void test_block_cache_hits_and_eviction(void) {
    unsigned char backing[4 * 4096];
    for (size_t i = 0; i < sizeof(backing); ++i) backing[i] = (unsigned char)((i * 13 + 7) & 0xff);
    SnapshotMemorySource msrc;
    SnapshotSource raw_src;
    snapshot_source_memory_init(&raw_src, &msrc, backing, sizeof(backing));

    SnapshotBlockCache cache;
    CHECK_EQ(snapshot_block_cache_init(&cache, &raw_src, 4096, 2), 0);
    unsigned char buf[4096];
    CHECK_EQ(cache.source.read(cache.source.context, 0, 4096, buf), 0);
    CHECK_EQ(memcmp(buf, backing, 4096), 0);
    CHECK_EQ(cache.misses, 1);
    CHECK_EQ(cache.hits, 0);

    // Second read of block 0 hits cache.
    CHECK_EQ(cache.source.read(cache.source.context, 128, 256, buf), 0);
    CHECK_EQ(memcmp(buf, backing + 128, 256), 0);
    CHECK_EQ(cache.hits, 1);

    // Read blocks 1 and 2 -> evicts block 0 (only 2 slots).
    CHECK_EQ(cache.source.read(cache.source.context, 4096, 4096, buf), 0);
    CHECK_EQ(cache.source.read(cache.source.context, 8192, 4096, buf), 0);
    CHECK_EQ(cache.misses, 3);
    CHECK_EQ(memcmp(buf, backing + 8192, 4096), 0);

    snapshot_block_cache_destroy(&cache);
}

static void test_lazy_fork_zero_pull_and_unarm_on_drop(void) {
    const size_t total = 3 * 4096;
    unsigned char data[3 * 4096];
    memset(data, 0x5a, sizeof(data));
    SnapshotMemorySource msrc;
    SnapshotSource src;
    snapshot_source_memory_init(&src, &msrc, data, sizeof(data));

    unsigned char pbuf[3 * 4096] = {0}, cbuf[3 * 4096] = {0};
    GuestRegion pregs[2] = {
        {.start = {0x200000}, .size = 2 * 4096, .permissions = GUEST_READ | GUEST_WRITE},
        {.start = {0x202000}, .size = 4096, .permissions = GUEST_READ | GUEST_WRITE | GUEST_WIPEONFORK},
    };
    GuestMemory pmem = {.page_size = 4096, .regions = pregs, .region_count = 2,
                        .fixed_backing = pbuf, .fixed_start = 0x200000, .fixed_end = 0x200000 + total};
    GuestMemory cmem = pmem;
    cmem.fixed_backing = cbuf;

    MockHost phost = {.ram = pbuf, .base = 0x200000, .size = total};
    MockHost chost = {.ram = cbuf, .base = 0x200000, .size = total};
    SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .unarm = mock_unarm};

    SnapshotLazy plazy, clazy;
    snapshot_lazy_init(&plazy, &pmem, &src, &ops, &phost, total);
    CHECK_EQ(snapshot_lazy_add(&plazy, 0x200000, total, 0, 0), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&plazy), 0);

    // Zero-pull fork: clones remaining missing descriptors with 0 source reads, trims WIPEONFORK tail.
    CHECK_EQ(snapshot_lazy_fork(&clazy, &plazy, &cmem, &ops, &chost), 1);
    CHECK_EQ(plazy.stats.source_reads, 0);
    CHECK_EQ(clazy.stats.source_reads, 0);
    CHECK_EQ(clazy.count, 1);
    CHECK_EQ(clazy.chunks[0].length, 2 * 4096);

    // Invariant 1: MADV_DONTNEED drop on parent must call ops->unarm on still-mapped page.
    size_t unarms_before = phost.unarm_calls;
    snapshot_lazy_drop(&plazy, 0x200000, 4096);
    CHECK(phost.unarm_calls > unarms_before);

    snapshot_lazy_destroy(&clazy);
    snapshot_lazy_destroy(&plazy);
}

// A child's pager reads what the parent had not loaded from the same sources, also once the parent's is gone; a
// source is closed when the last pager that has it goes.
static int bases_closed;
static void close_base(void *handle) { bases_closed += handle == &bases_closed; }

static void test_fork_shares_the_sources(void) {
    enum { PAGE = 4096 };
    unsigned char first[PAGE], second[PAGE], pram[2 * PAGE] = {0}, cram[2 * PAGE] = {0};
    fill_pattern(first, PAGE, 1);
    fill_pattern(second, PAGE, 2);
    PoolFile file[2];
    SnapshotPoolReader *primary = pool_file_of(&file[0], first, PAGE), *base = pool_file_of(&file[1], second, PAGE);
    CHECK(primary && base);
    if (!primary || !base) return;
    GuestRegion region = {.start = {0x200000}, .size = 2 * PAGE, .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.page_size = PAGE, .regions = &region, .region_count = 1};
    MockHost phost = {.ram = pram, .base = 0x200000, .size = sizeof(pram)}, chost = phost;
    chost.ram = cram;
    SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .fatal = mock_fatal};
    SnapshotLazy parent, child;
    snapshot_lazy_init(&parent, &memory, NULL, &ops, &phost, PAGE);
    snapshot_lazy_set_pool(&parent, primary);
    snapshot_pool_release(primary);
    CHECK_EQ(snapshot_lazy_set_primary_ref(&parent, "https://example.com/a", "v1"), 0);
    int index = snapshot_lazy_add_base(&parent, "https://example.com/b", "v2", base, &bases_closed, close_base);
    CHECK_EQ(index, 1);
    // The same one again is the one that is there; what came with it is let go.
    bases_closed = 0;
    CHECK_EQ(snapshot_lazy_add_base(&parent, "https://example.com/b", "v2", snapshot_pool_retain(base), &bases_closed, close_base), 1);
    CHECK_EQ(bases_closed, 1);
    CHECK_EQ(snapshot_lazy_add(&parent, 0x200000, PAGE, 0, 0), 0);
    CHECK_EQ(snapshot_lazy_add_from(&parent, (uint8_t)index, 0x200000 + PAGE, PAGE, 0, 0), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&parent), 0);
    bases_closed = 0;
    CHECK_EQ(snapshot_lazy_fork(&child, &parent, &memory, &ops, &chost), 1);
    snapshot_lazy_destroy(&parent);
    CHECK_EQ(bases_closed, 0);
    CHECK_EQ(snapshot_lazy_arm_all(&child), 0);
    SnapshotLazyMissing *missing;
    size_t count;
    CHECK_EQ(snapshot_lazy_missing(&child, &missing, &count), 0);
    CHECK_EQ(count, 2);
    CHECK_EQ(strcmp(missing[0].url, "https://example.com/a") | strcmp(missing[0].etag, "v1"), 0);
    CHECK(missing[0].pool == primary && missing[1].pool == base);
    CHECK_EQ(strcmp(missing[1].url, "https://example.com/b") | strcmp(missing[1].etag, "v2"), 0);
    free(missing);
    CHECK_EQ(snapshot_lazy_ready(&child, 0x200000, 2 * PAGE), 0);
    CHECK_EQ(memcmp(cram, first, PAGE) | memcmp(cram + PAGE, second, PAGE), 0);
    snapshot_lazy_destroy(&child);
    CHECK_EQ(bases_closed, 1);
    free(file[0].stream.data);
    free(file[1].stream.data);
}

// Advice that discards private memory leaves a shared mapping's bytes to come, and a mapping it is refused for.
static int take_advice(const MmSpace *space, uint64_t start, uint64_t size, uint64_t advice) {
    (void)space, (void)start, (void)size, (void)advice;
    return 0;
}

static void test_advice_discards_private_memory_only(void) {
    enum { PAGE = 4096, DONTNEED = 4, FREE = 8, REMOVE = 9 };
    static const struct { uint64_t advice; size_t left; } cases[] = {{REMOVE, 3}, {FREE, 2}, {DONTNEED, 1}};
    unsigned char data[3 * PAGE], ram[3 * PAGE];
    fill_pattern(data, sizeof(data), 3);
    SnapshotMemorySource memory_source;
    SnapshotSource source;
    snapshot_source_memory_init(&source, &memory_source, data, sizeof(data));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        GuestMemory memory = {.page_size = PAGE};
        CHECK_EQ(mm_record_map(&memory, 0x200000, PAGE, GUEST_READ | GUEST_SHARED | GUEST_SHARED_NO_WRITE | GUEST_IMAGE_COPY), 0);
        CHECK_EQ(mm_record_map(&memory, 0x200000 + PAGE, PAGE, GUEST_READ), 0); // a file, private
        CHECK_EQ(mm_record_map(&memory, 0x200000 + 2 * PAGE, PAGE, GUEST_READ | GUEST_WRITE | GUEST_ANONYMOUS), 0);
        MockHost host = {.ram = ram, .base = 0x200000, .size = sizeof(ram)};
        SnapshotLazyOps ops = {.arm = mock_arm, .fill = mock_fill, .unarm = mock_unarm, .lazy_images = 1};
        SnapshotLazy lazy;
        snapshot_lazy_init(&lazy, &memory, &source, &ops, &host, PAGE);
        for (unsigned page = 0; page < 3; ++page)
            CHECK_EQ(snapshot_lazy_add(&lazy, 0x200000 + page * PAGE, PAGE, page * PAGE, !page), 0);
        CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
        memory.lazy = &lazy;
        const MmHost mm_host = {.advise = take_advice};
        const MmSpace space = {.memory = &memory, .host = &mm_host, .low = 0x100000, .high = 0x400000};
        CHECK_EQ(mm_advise(&space, 0x200000, 3 * PAGE, cases[i].advice), 0);
        CHECK_EQ(atomic_load(&lazy.missing_count), cases[i].left);
        memset(ram, 0, sizeof(ram));
        CHECK_EQ(snapshot_lazy_ready(&lazy, 0x200000, PAGE), 0);
        CHECK_EQ(memcmp(ram, data, PAGE), 0);
        memory.lazy = NULL;
        snapshot_lazy_destroy(&lazy);
        guest_regions_dispose(&memory);
    }
}

// What the host knows to be loaded is answered without the pager's lock, but only once the chunks are
// armed (before, the host has no marks to go by); "not known" has the chunks looked at.
static int asked_locks, asked_loaded, answer_loaded;
static void count_lock(void *ctx) { (void)ctx, ++asked_locks; }
static void count_unlock(void *ctx) { (void)ctx; }
static int say_loaded(void *ctx, uint64_t start, size_t length) {
    (void)ctx, (void)start, (void)length;
    ++asked_loaded;
    return answer_loaded;
}

static void test_ready_asks_the_host_first(void) {
    enum { PAGE = 4096 };
    static unsigned char data[2 * PAGE], ram[2 * PAGE];
    fill_pattern(data, sizeof data, 9);
    CountingSource cs = {.data = data, .size = sizeof data};
    SnapshotSource src = {.size = sizeof data, .read = counting_read, .context = &cs};
    MockHost host = {.ram = ram, .base = 0x40000000, .size = sizeof ram};
    SnapshotLazyOps ops = {.lock = count_lock, .unlock = count_unlock, .arm = mock_arm, .fill = mock_fill,
                           .loaded = say_loaded};
    SnapshotLazy lazy;
    snapshot_lazy_init(&lazy, NULL, &src, &ops, &host, PAGE);
    CHECK_EQ(snapshot_lazy_add(&lazy, 0x40000000, sizeof data, 0, 0), 0);
    answer_loaded = 1;
    CHECK_EQ(snapshot_lazy_ready(&lazy, 0x40000000, 8), 0); // not armed: loaded, whatever the host says
    CHECK_EQ(asked_loaded, 0);
    CHECK_EQ(cs.read_calls, 1);
    CHECK_EQ(memcmp(ram, data, PAGE), 0);
    CHECK_EQ(snapshot_lazy_arm_all(&lazy), 0);
    int locks = asked_locks;
    CHECK_EQ(snapshot_lazy_ready(&lazy, 0x40000000, 8), 0);
    CHECK_EQ(asked_loaded, 1);
    CHECK_EQ(asked_locks, locks);
    answer_loaded = 0;
    CHECK_EQ(snapshot_lazy_ready(&lazy, 0x40000000 + PAGE - 4, 8), 0);
    CHECK(asked_locks > locks);
    CHECK_EQ(cs.read_calls, 2);
    CHECK_EQ(memcmp(ram, data, sizeof data), 0);
    snapshot_lazy_destroy(&lazy);
}

int main(void) {
    test_ready_asks_the_host_first();
    test_shared_memory_is_eager(0);
    test_shared_memory_is_eager(1);
    test_fork_shares_the_sources();
    test_advice_discards_private_memory_only();
    test_core_lazy_lifecycle();
    test_reads_that_fail();
    test_drop_and_split();
    test_posix_hardware_fault_restore();
    test_http_range_source_lazy_restore();
    test_lz4_mixed_runs();
    test_lz4_makes_it_smaller();
    test_memory_of_a_pool();
    test_trace_remembers_the_order();
    test_block_cache_hits_and_eviction();
    test_lazy_fork_zero_pull_and_unarm_on_drop();
    return check_result();
}
