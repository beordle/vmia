// Shared translation banks for Linux shadow engines (shadow_share.h).

#include "shadow_share.h"

#include "../../core/instance/code_share.h"
#include "../../core/instance/instance.h"
#include "../../core/mm/mm.h"
#include "../../core/task/image.h"
#include "../../core/util/cache_budget.h"
#include "../../core/util/debug_options.h"
#include "../../engine/shadow/share_cache.h"
#include "broker.h"
#include "memory.h"
#include "process_table.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 23
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

enum {
    SHARED_BANKS = 16,
    SHARED_PLACES = 64,
    SHARED_VIEWS = 128,
    PAGE_BYTES = 4096,
};

typedef struct {
    unsigned char *base;
    ShadowSharedBanks banks;
} SharedView;

static struct {
    unsigned char *base; // NULL: none
    size_t count;
    unsigned char *code, *cells; // writable views of the banks' code and (optional) cells template
    int code_fd, cells_fd;       // their memfds, which views map
    SharedView views[SHARED_VIEWS];
    size_t view_count; // stored with views_lock held, read without it (shared_offset)
    pthread_mutex_t views_lock;
    uint64_t token;          // drawn as they were made (ShadowSharedBanks.token)
    ShadowSharedBanks banks; // for the engine (linux_shadow_share_start)
    int ready, taken;        // banks is set; an engine has them (linux_shadow_share_take)
    KernelCodeShare *area;
    KernelProcessTable *processes;
    struct Instance *instance;
    // Persistent translation cache state (refactor/30-persistent-translations.md).
    char cache[4096];
    int keeping;
    long loaded;
    uint64_t build[4];
} shared = {.code_fd = -1, .cells_fd = -1, .views_lock = PTHREAD_MUTEX_INITIALIZER};

static int shared_offset(uintptr_t address, size_t *offset) {
    size_t size = shared.count * (size_t)SHADOW_SHARED_BANK_BYTES;
    if (!shared.base) return -1;
    if (address - (uintptr_t)shared.base < size) {
        *offset = address - (uintptr_t)shared.base;
        return 0;
    }
    size_t views = __atomic_load_n(&shared.view_count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i < views; ++i)
        if (address - (uintptr_t)shared.views[i].base < size) {
            *offset = address - (uintptr_t)shared.views[i].base;
            return 0;
        }
    return -1;
}

unsigned char *linux_shadow_share_writable(const void *address) {
    size_t offset;
    if (shared_offset((uintptr_t)address, &offset)) return NULL;
    size_t in_bank = offset % (size_t)SHADOW_SHARED_BANK_BYTES;
    return in_bank >= (size_t)SHADOW_SHARED_HEADER_BYTES && in_bank < linux_shadow_share_layout.code_end
               ? shared.code + offset
               : NULL;
}

static unsigned char *shared_cells_template(uintptr_t address, size_t size) {
    (void)size;
    size_t offset;
    return shared_offset(address, &offset) ? NULL : shared.cells + offset;
}

static int shared_reset_cells(uintptr_t address, size_t size) {
    if (madvise((void *)address, size, MADV_DONTNEED)) {
        if (linux_shadow_share_layout.code_failure)
            linux_shadow_share_layout.code_failure("cannot empty shared cells");
        return -1;
    }
    return 0;
}

static int shared_prepare_code(uintptr_t address, size_t size) {
    size_t offset;
    if (!shared_offset(address, &offset) && !madvise(shared.code + offset, size, MADV_POPULATE_WRITE))
        (void)madvise((void *)address, size, MADV_POPULATE_READ);
    return 0;
}

static int shared_written_cells(uintptr_t address, size_t pages, unsigned char *written) {
    enum { PRESENT = 63, SWAPPED = 62, FILE_OR_SHARED = 61, BATCH = 512 };
    int error = 0;
    uint64_t entries[BATCH];
    for (size_t done = 0; done < pages && !error;) {
        size_t count = pages - done < BATCH ? pages - done : BATCH;
        error = linux_memory_pagemap(address / PAGE_BYTES + done, count, entries) != 0;
        for (size_t i = 0; i < count && !error; ++i) {
            uint64_t e = entries[i];
            written[done + i] = (e >> SWAPPED & 1) || ((e >> PRESENT & 1) && !(e >> FILE_OR_SHARED & 1));
        }
        done += count;
    }
    return error ? -1 : 0;
}

static int shared_image_identity(uint64_t slot, uint64_t generation, uint64_t identity[7], int *persistent) {
    KernelImageKey key;
    if (kernel_image_identity(shared.instance, slot, generation, &key, persistent)) return -1;
    const uint64_t words[7] = {key.dev, key.ino, key.size, (uint64_t)key.mtime_sec, (uint64_t)key.mtime_nsec,
                               (uint64_t)key.ctime_sec, (uint64_t)key.ctime_nsec};
    memcpy(identity, words, sizeof(words));
    return 0;
}

static void shared_lock(void) { kernel_ptable_lock_word(shared.processes, &shared.area->lock); }
static int shared_try_lock(void) { return kernel_ptable_try_lock_word(shared.processes, &shared.area->lock); }
static void shared_unlock(void) { kernel_ptable_unlock_word(&shared.area->lock); }

static int sparse_memfd(const char *name, size_t size) {
    int fd = (int)syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (fd >= 0 && ftruncate(fd, (off_t)size)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

// ---- Persistent translation cache (refactor/30-persistent-translations.md) -----------------------

#define CACHE_LIMIT_DEFAULT (UINT64_C(64) << 20)

static uint64_t fnv1a(uint64_t hash, const void *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) hash = (hash ^ ((const unsigned char *)bytes)[i]) * UINT64_C(0x100000001b3);
    return hash;
}

static int worker_build(uint64_t build[4]) {
    struct stat self;
    if (stat("/proc/self/exe", &self)) return -1;
    build[0] = (uint64_t)self.st_dev;
    build[1] = (uint64_t)self.st_ino;
    build[2] = (uint64_t)self.st_size;
    build[3] = (uint64_t)self.st_ctim.tv_sec * 1000000000 + (uint64_t)self.st_ctim.tv_nsec;
    return 0;
}

static int read_all(void *context, void *to, size_t size) {
    int fd = *(const int *)context;
    for (size_t done = 0; done < size;) {
        ssize_t got = read(fd, (unsigned char *)to + done, size - done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        done += (size_t)got;
    }
    return 0;
}

static int write_all(void *context, const void *from, size_t size) {
    int fd = *(const int *)context;
    for (size_t done = 0; done < size;) {
        ssize_t put = write(fd, (const unsigned char *)from + done, size - done);
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return -1;
        done += (size_t)put;
    }
    return 0;
}

static void no_lock(void) {}

static ShadowCacheBanks cache_banks(void *area, void (*lock)(void), void (*unlock)(void)) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    ShadowCacheBanks banks = {
        .base = (uintptr_t)shared.base,
        .count = shared.count,
        .layout = {.code_end = L->code_end, .cell_bytes = L->cell_bytes},
        .empty_cell = L->empty_cell,
        .code = shared.code,
        .cells = shared.cells,
        .area = area,
        .lock = lock,
        .unlock = unlock,
    };
    memcpy(banks.build, shared.build, sizeof(banks.build));
    return banks;
}

static void cache_load(const char *program, const LinuxShadowShare *settings, KernelCodeShareArea *area) {
    if (!program || !area || !settings || !settings->cache_directory || worker_build(shared.build)) return;
    const char *root = settings->root;
    uint64_t name = fnv1a(UINT64_C(0xcbf29ce484222325), shared.build, sizeof(shared.build));
    name = fnv1a(name, &shared.base, sizeof(shared.base));
    name = fnv1a(name, program, strlen(program) + 1);
    if (root) name = fnv1a(name, root, strlen(root) + 1);
    char file[32];
    snprintf(file, sizeof(file), "%016llx", (unsigned long long)name);
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_OPEN, file);
    if (fd < 0 && errno != ENOENT) return;
    shared.keeping = 1;
    snprintf(shared.cache, sizeof(shared.cache), "%s/%s", settings->cache_directory, file);
    if (fd < 0) return;
    struct stat status;
    if (!fstat(fd, &status)) {
        ShadowCacheBanks banks = cache_banks(area->bytes, no_lock, no_lock);
        shared.loaded = shadow_cache_load(&banks, read_all, &fd, (uint64_t)status.st_size);
        linux_broker_cache(shared.loaded >= 0 ? LINUX_BROKER_CACHE_TAKEN : LINUX_BROKER_CACHE_REFUSED, NULL);
        if (debug_option("shadow-trace"))
            fprintf(stderr, "%s: %ld kept translations taken from %s\n", linux_shadow_share_layout.name,
                    shared.loaded, shared.cache);
    }
    close(fd);
    if (shared.loaded < 0) shared.loaded = 0;
}

void linux_shadow_share_keep(void) {
    if (!shared.base || !shared.area || !shared.keeping) return;
    shared.keeping = 0;
    const char *setting = debug_option("translation-cache-limit");
    uint64_t limit = setting ? strtoull(setting, NULL, 0) : CACHE_BUDGET_MOST;
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_WRITE, NULL);
    ShadowCacheSaved saved = SHADOW_CACHE_FAILED;
    if (fd >= 0) {
        ShadowCacheBanks banks = cache_banks(shared.banks.area, shared_lock, shared_unlock);
        saved = shadow_cache_save(&banks, shared.loaded, limit, write_all, &fd);
        close(fd);
    }
    LinuxBrokerCache step = saved == SHADOW_CACHE_SAVED       ? LINUX_BROKER_CACHE_KEEP
                            : saved == SHADOW_CACHE_TOO_LARGE ? LINUX_BROKER_CACHE_DROP
                                                              : LINUX_BROKER_CACHE_DISCARD;
    if (linux_broker_cache(step, NULL) && saved == SHADOW_CACHE_SAVED)
        saved = errno == EFBIG ? SHADOW_CACHE_TOO_LARGE : SHADOW_CACHE_FAILED;
    if (debug_option("shadow-trace"))
        fprintf(stderr, "%s: translations kept in %s: %s\n", linux_shadow_share_layout.name, shared.cache,
                saved == SHADOW_CACHE_SAVED       ? "saved"
                : saved == SHADOW_CACHE_UNCHANGED ? "nothing new"
                : saved == SHADOW_CACHE_TOO_LARGE ? "too large, dropped"
                                                  : "failed");
}

static int map_banks(unsigned char *base, size_t count, int code, int cells) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    for (size_t i = 0; i < count; ++i) {
        size_t bank = i * (size_t)SHADOW_SHARED_BANK_BYTES;
        size_t at = bank + (size_t)SHADOW_SHARED_HEADER_BYTES;
        if (mmap(base + at, L->code_end - (size_t)SHADOW_SHARED_HEADER_BYTES, PROT_READ | PROT_EXEC,
                 MAP_SHARED | MAP_FIXED, code, (off_t)at) == MAP_FAILED)
            return -1;
        if (L->cell_bytes > 0) {
            size_t cells_at = bank + (size_t)SHADOW_SHARED_BANK_BYTES - L->cell_bytes;
            if (mmap(base + cells_at, L->cell_bytes, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, cells, (off_t)cells_at) == MAP_FAILED)
                return -1;
        }
    }
    return 0;
}

void linux_shadow_share_reserve(const char *program, const LinuxShadowShare *settings, KernelCodeShareArea *area) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    if (L->on_reserve) L->on_reserve();
    if (debug_option("shadow-no-share")) return;
    size_t count = SHARED_BANKS, size = count * (size_t)SHADOW_SHARED_BANK_BYTES;
    unsigned char *base = NULL;
    for (size_t place = 0; place < SHARED_PLACES && !base; ++place) {
        void *want = (void *)(uintptr_t)(MM_ARENA_END + place * (size_t)SHADOW_SHARED_BANK_BYTES);
        void *got = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                         -1, 0);
        if (got == want) base = got;
        else if (got != MAP_FAILED) munmap(got, size);
    }
    if (!base) {
        // Deterministic fallback for 39-bit VA Android ARM64 kernels so the persistent
        // translation cache (keyed by shared.base) hits across runs.
        const uint64_t low_va_base = UINT64_C(0x5000000000);
        for (size_t place = 0; place < SHARED_PLACES && !base; ++place) {
            void *want = (void *)(uintptr_t)(low_va_base + place * (size_t)SHADOW_SHARED_BANK_BYTES);
            void *got = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                             -1, 0);
            if (got == want) base = got;
            else if (got != MAP_FAILED) munmap(got, size);
        }
    }
    if (!base) {
        void *got = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (got != MAP_FAILED) base = got;
    }
    if (!base) return;
    int code = sparse_memfd("vmia-code", size);
    int cells = L->cell_bytes > 0 ? sparse_memfd("vmia-cells", size) : -1;
    void *code_view = code < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, code, 0);
    void *cells_view =
        L->cell_bytes > 0
            ? (cells < 0 ? MAP_FAILED : mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, cells, 0))
            : NULL;
    int failed = code_view == MAP_FAILED || (L->cell_bytes > 0 && cells_view == MAP_FAILED) ||
                 map_banks(base, count, code, cells);
    if (failed) {
        if (code >= 0) close(code);
        if (cells >= 0) close(cells);
        if (code_view != MAP_FAILED) munmap(code_view, size);
        if (L->cell_bytes > 0 && cells_view != MAP_FAILED) munmap(cells_view, size);
        munmap(base, size);
        return;
    }
    shared.code_fd = code;
    shared.cells_fd = cells;
    shared.base = base;
    shared.count = count;
    if (getrandom(&shared.token, sizeof(shared.token), 0) != (ssize_t)sizeof(shared.token) || !shared.token)
        shared.token = (uint64_t)(uintptr_t)base ^ (uint64_t)getpid() << 32 ^ (uint64_t)time(NULL);
    shared.code = code_view;
    shared.cells = cells_view;
    cache_load(program, settings, area);
}

void linux_shadow_share_start(const LinuxEngineConfig *config) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    if (!shared.base || !config->code_share || !config->code_share_area || !config->processes) return;
    if (L->map_headers(shared.base, shared.count)) return;
    shared.area = config->code_share;
    shared.processes = config->processes;
    shared.instance = config->instance;
    shared.banks = (ShadowSharedBanks){
        .base = (uintptr_t)shared.base,
        .count = shared.count,
        .token = shared.token,
        .area = config->code_share_area->bytes,
        .area_bytes = sizeof(config->code_share_area->bytes),
        .lock = shared_lock,
        .try_lock = shared_try_lock,
        .unlock = shared_unlock,
        .cells_template = L->cell_bytes > 0 ? shared_cells_template : NULL,
        .reset_cells = L->cell_bytes > 0 ? shared_reset_cells : NULL,
        .prepare_code = shared_prepare_code,
        .written_cells = L->cell_bytes > 0 ? shared_written_cells : NULL,
        .image_identity = shared_image_identity,
    };
    shared.ready = 1;
}

static const ShadowSharedBanks *shared_view_make(void) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    size_t size = shared.count * (size_t)SHADOW_SHARED_BANK_BYTES;
    pthread_mutex_lock(&shared.views_lock);
    const ShadowSharedBanks *made = NULL;
    size_t number = shared.view_count;
    unsigned char *base = NULL;
    for (size_t place = 1; number < SHARED_VIEWS && place <= SHARED_PLACES && !base; ++place) {
        void *want = shared.base + (number + place) * size;
        void *got = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                         -1, 0);
        if (got == want) base = got;
        else if (got != MAP_FAILED) munmap(got, size);
    }
    if (number < SHARED_VIEWS && !base) {
        void *got = mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (got != MAP_FAILED) base = got;
    }
    if (base && (map_banks(base, shared.count, shared.code_fd, shared.cells_fd) ||
                 L->map_headers(base, shared.count))) {
        munmap(base, size);
        base = NULL;
    }
    if (base) {
        SharedView *view = &shared.views[number];
        view->base = base;
        view->banks = shared.banks;
        view->banks.view = (uintptr_t)base;
        __atomic_store_n(&shared.view_count, number + 1, __ATOMIC_RELEASE);
        made = &view->banks;
    }
    pthread_mutex_unlock(&shared.views_lock);
    return made;
}

const ShadowSharedBanks *linux_shadow_share_take(const LinuxAddressSpace *space) {
    if (!shared.ready) return NULL;
    if (!__atomic_exchange_n(&shared.taken, 1, __ATOMIC_ACQ_REL)) return &shared.banks;
    if (!guest_window_active(&space->window.view) || shared.code_fd < 0) return NULL;
    return shared_view_make();
}

void linux_shadow_share_release(const ShadowSharedBanks *banks) {
    if (banks == &shared.banks) __atomic_store_n(&shared.taken, 0, __ATOMIC_RELEASE);
}
