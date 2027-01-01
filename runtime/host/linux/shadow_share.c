// The shared banks of the Linux shadow engines (shadow_share.h, ShadowSharedBanks).
//
// The instance's processes share translations of code that is the same in all of them
// (refactor/27-shared-translations.md) in banks at the same address in each: the first worker makes
// them before it forks the zygote (linux_shadow_share_reserve), and every worker of the instance
// descends from it, a guest fork's child as one the zygote started. Each bank, in one reservation:
//
// - Its header: the process's own, a bank of its own for the code above (CodeBank), which the engine
//   commits as it starts, so that a fork makes it the child's own as any bank's code.
// - Its code: one memfd for all the banks (vmia-code), mapped shared and read-execute in full,
//   and once more shared and read-write in full where the engine writes it. A fork does not make it
//   the process's own: it is the instance's. What it starts with of an earlier instance's kept
//   translations runs from their file instead, whose pages every instance of the program has in
//   common: the instance has a copy of its own in the memfd only of the parts it changes (own_code).
// - Its cells: a private, copy-on-write mapping of the template, another memfd (vmia-cells), whose
//   pages the engine fills with empty cells as it hands them out: a cell is the template's until the
//   process writes it, and the template's again once the engine gives its page back (reset_cells).
//
// They are reserved at the end of the guest's arena, where the engine opens its own banks for the
// guest's libraries and its interpreter (allocate_bank): within reach of their code and of every
// other bank. A program image at MM_ARENA_PROGRAMS is far from any bank, shared or not: the part of
// the window around it is the guest's alone (MmSpace.shared_low).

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
#include <sys/syscall.h>
#include <sys/random.h>
#include <sys/stat.h>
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

enum {
    SHARED_PLACES = 64,
    SHARED_VIEWS = 128,
    PAGE_BYTES = 4096,
    // What becomes the instance's own of code that runs from the file, at once: small, for the memory
    // the copy takes, but each is a mapping of its own.
    OWN_BYTES = 16384,
    OWN_CHUNKS = SHADOW_SHARED_BANK_BYTES / OWN_BYTES,
};
_Static_assert(OWN_CHUNKS <= SHADOW_SHARED_HEADER_BYTES, "a byte for each in the header's part of the memfd");

// The banks mapped again for another engine of this process (ShadowSharedBanks.view): a guest window's
// process other than the first one this process runs (refactor/22-single-process.md, section 15).
// Each, in one reservation as the banks at `base`: headers of its own (CodeBank, as there), the code
// memfd mapped read-execute, and a private mapping of the cells' template. An engine keeps its view
// for as long as the process lives, as it keeps its own banks' reservations (shadow_close), and so
// does a closed engine that open hands out again.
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
    int cache_fd;
    struct {
        uint64_t file_offset;
        size_t size;
    } cache_map[SHADOW_SHARED_MAX_BANKS];
    uint64_t own[SHADOW_SHARED_MAX_BANKS][OWN_CHUNKS / 64]; // the chunks this process runs from the memfd
} shared = {.code_fd = -1, .cells_fd = -1, .cache_fd = -1, .views_lock = PTHREAD_MUTEX_INITIALIZER};

// Where `address` is in the shared banks, at base or in a view: 0, with its offset from the banks'
// start in *offset, or -1 when it is in none.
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

int linux_shadow_share_readonly(const void *address) {
    size_t offset;
    if (shared.cache_fd < 0 || shared_offset((uintptr_t)address, &offset)) return 0;
    size_t bank = offset / (size_t)SHADOW_SHARED_BANK_BYTES;
    size_t in_bank = offset % (size_t)SHADOW_SHARED_BANK_BYTES;
    return bank < shared.count && shared.cache_map[bank].size &&
           in_bank >= (size_t)SHADOW_SHARED_HEADER_BYTES &&
           in_bank - (size_t)SHADOW_SHARED_HEADER_BYTES < shared.cache_map[bank].size;
}

static void shared_lock(void) { kernel_ptable_lock_word(shared.processes, &shared.area->lock); }
static int shared_try_lock(void) { return kernel_ptable_try_lock_word(shared.processes, &shared.area->lock); }
static void shared_unlock(void) { kernel_ptable_unlock_word(&shared.area->lock); }

// Which chunks of bank `bank`'s code the memfd holds, a byte for each: in the memfd itself, for the
// instance's processes, where the banks have their headers, which are each process's own memory.
static unsigned char *owned_chunks(size_t bank) { return shared.code + bank * (size_t)SHADOW_SHARED_BANK_BYTES; }

// Where chunk `chunk` of bank `bank`'s code is from the banks' start (*at), and its size.
static size_t chunk_place(size_t bank, size_t chunk, size_t *at) {
    size_t in_code = chunk * OWN_BYTES, left = shared.cache_map[bank].size - in_code;
    *at = bank * (size_t)SHADOW_SHARED_BANK_BYTES + (size_t)SHADOW_SHARED_HEADER_BYTES + in_code;
    return left < OWN_BYTES ? left : OWN_BYTES;
}

// This process runs chunk `chunk` of bank `bank` from the memfd, where it runs the file's now: 0, or -1.
// The bytes are the same, so a thread in them goes on.
static int run_own_chunk(size_t bank, size_t chunk) {
    size_t at, size = chunk_place(bank, chunk, &at);
    unsigned char *owned = &owned_chunks(bank)[chunk];
    if (!__atomic_load_n(owned, __ATOMIC_ACQUIRE)) {
        memcpy(shared.code + at, shared.base + at, size);
        __atomic_store_n(owned, 1, __ATOMIC_RELEASE); // whole, should the process die before
    }
    size_t views = __atomic_load_n(&shared.view_count, __ATOMIC_ACQUIRE);
    for (size_t i = 0; i <= views; ++i) {
        unsigned char *base = i ? shared.views[i - 1].base : shared.base;
        if (mmap(base + at, size, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, shared.code_fd, (off_t)at) == MAP_FAILED)
            return -1;
    }
    shared.own[bank][chunk / 64] |= UINT64_C(1) << (chunk % 64);
    return 0;
}

// A new view at `base`, which has the file's code: the chunks this process runs from the memfd.
static void map_own_chunks(unsigned char *base) {
    if (shared.cache_fd < 0) return;
    shared_lock();
    for (size_t bank = 0; bank < shared.count; ++bank)
        for (size_t chunk = 0; chunk * OWN_BYTES < shared.cache_map[bank].size; ++chunk) {
            if (!(shared.own[bank][chunk / 64] >> (chunk % 64) & 1)) continue;
            size_t at, size = chunk_place(bank, chunk, &at);
            if (mmap(base + at, size, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, shared.code_fd, (off_t)at) == MAP_FAILED)
                continue; // the view runs the file's code there, which is right as it is
        }
    shared_unlock();
}

// ShadowSharedBanks.own_code, under the instance's lock word.
static int shared_own_code(uintptr_t address, size_t size) {
    size_t offset;
    if (shared.cache_fd < 0 || !size || shared_offset(address, &offset)) return 0;
    size_t bank = offset / (size_t)SHADOW_SHARED_BANK_BYTES;
    size_t first = offset % (size_t)SHADOW_SHARED_BANK_BYTES - (size_t)SHADOW_SHARED_HEADER_BYTES, last = first + size - 1;
    for (size_t chunk = first / OWN_BYTES; chunk <= last / OWN_BYTES && chunk * OWN_BYTES < shared.cache_map[bank].size; ++chunk)
        if (!(shared.own[bank][chunk / 64] >> (chunk % 64) & 1) && run_own_chunk(bank, chunk)) return -1;
    return 0;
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

// The engine writes the pages through the writable view, and this process runs
// them where they are; another process that runs them later takes each page in once.
// Only a speed-up: the pages are there either way.
static int shared_prepare_code(uintptr_t address, size_t size) {
    size_t offset;
    if (!shared_offset(address, &offset) && !madvise(shared.code + offset, size, MADV_POPULATE_WRITE))
        (void)madvise((void *)address, size, MADV_POPULATE_READ);
    return 0;
}

// Pages of cells this process wrote are its own (anonymous) copies of the template's, which
// /proc/self/pagemap tells from the template's own pages (a file's) and from pages never touched.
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

// A memfd of `size` bytes, sparse. -1 when there is none.
static int sparse_memfd(const char *name, size_t size) {
    int fd = (int)syscall(SYS_memfd_create, name, 1u /* MFD_CLOEXEC */);
    if (fd >= 0 && ftruncate(fd, (off_t)size)) {
        close(fd);
        fd = -1;
    }
    return fd;
}

// ---- Persistent translation cache (refactor/30-persistent-translations.md) -----------------------

static uint64_t fnv1a(uint64_t hash, const void *bytes, size_t size) {
    for (size_t i = 0; i < size; ++i) hash = (hash ^ ((const unsigned char *)bytes)[i]) * UINT64_C(0x100000001b3);
    return hash;
}

// The worker's build, as its executable's identity says: any build, or another copy, is another.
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

// Bank `bank`'s first `size` bytes of code are the shared memory's again, not the kept file's. The
// file's are no translation of this instance's, so a worker that could not take them out would run them.
static void unmap_bank_file(size_t bank, size_t size) {
    size_t at = bank * (size_t)SHADOW_SHARED_BANK_BYTES + (size_t)SHADOW_SHARED_HEADER_BYTES;
    if (mmap(shared.base + at, size, PROT_READ | PROT_EXEC, MAP_SHARED | MAP_FIXED, shared.code_fd, (off_t)at) ==
        MAP_FAILED) {
        perror("vmia: shared translations");
        abort();
    }
    shared.cache_map[bank].size = 0;
}

// ShadowCacheBanks.map_bank: the code runs from the file, and is read there; the memfd has none of it
// until the instance changes it (own_code).
static int linux_map_bank(void *context, size_t bank_index, uint64_t file_offset, size_t size) {
    int fd = *(const int *)context;
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0 || (file_offset & ((uint64_t)ps - 1u)) || (size & ((size_t)ps - 1u)) ||
        bank_index >= SHADOW_SHARED_MAX_BANKS)
        return 1; // fall back to read
    size_t at = bank_index * (size_t)SHADOW_SHARED_BANK_BYTES + (size_t)SHADOW_SHARED_HEADER_BYTES;
    if (mmap(shared.base + at, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, (off_t)file_offset) ==
        MAP_FAILED)
        return 1;
    if (lseek(fd, (off_t)(file_offset + size), SEEK_SET) < 0) {
        unmap_bank_file(bank_index, size);
        return -1;
    }
    shared.cache_map[bank_index].file_offset = file_offset;
    shared.cache_map[bank_index].size = size;
    return 0;
}

// The instance's first worker, before anything runs: the file for `program` names this instance's
// file, and what it holds goes into the banks and `area`. The broker opens it (host/linux/broker.h,
// linux_broker_cache): the worker names no path in the state directory.
static void cache_load(const char *program, const LinuxShadowShare *settings, KernelCodeShareArea *area) {
    if (!program || !area || !settings || !settings->cache_directory || worker_build(shared.build)) return;
    const char *root = settings->root;
    uint64_t name = fnv1a(UINT64_C(0xcbf29ce484222325), shared.build, sizeof(shared.build));
    name = fnv1a(name, &shared.base, sizeof(shared.base));
    name = fnv1a(name, program, strlen(program) + 1);
    if (root) name = fnv1a(name, root, strlen(root) + 1);
    char file[32];
    snprintf(file, sizeof(file), "%016llx", (unsigned long long)name);
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_OPEN, LINUX_BROKER_CACHE_SHADOW, file);
    if (fd < 0 && errno != ENOENT) return; // nothing kept either
    shared.keeping = 1;
    snprintf(shared.cache, sizeof(shared.cache), "%s/%s", settings->cache_directory, file); // for messages
    if (fd < 0) return;
    int keep_fd = 0;
    struct stat status;
    if (!fstat(fd, &status)) {
        ShadowCacheBanks banks = cache_banks(area->bytes, no_lock, no_lock);
        banks.map_bank = linux_map_bank;
        shared.loaded = shadow_cache_load(&banks, read_all, &fd, (uint64_t)status.st_size);
        if (shared.loaded > 0) {
            for (size_t i = 0; i < shared.count; ++i)
                if (shared.cache_map[i].size) keep_fd = 1;
#if defined(__aarch64__)
            // Only flush I-cache for bytes copied into the memfd (tail after lazy file-backed mmap).
            const ShadowShareArea *sa = (const ShadowShareArea *)area->bytes;
            for (size_t i = 0; i < shared.count; ++i) {
                uint32_t handed = sa->banks[i].code;
                if (handed > SHADOW_SHARED_HEADER_BYTES) {
                    size_t bytes = (size_t)(handed - SHADOW_SHARED_HEADER_BYTES);
                    size_t mapped = shared.cache_map[i].size;
                    if (bytes > mapped) {
                        char *rx = (char *)shared.base + i * (size_t)SHADOW_SHARED_BANK_BYTES +
                                   SHADOW_SHARED_HEADER_BYTES + mapped;
                        __builtin___clear_cache(rx, rx + (bytes - mapped));
                    }
                }
            }
#endif
        } else {
            // Undo any partial file mappings on failed load.
            for (size_t i = 0; i < shared.count; ++i)
                if (shared.cache_map[i].size) unmap_bank_file(i, shared.cache_map[i].size);
        }
        linux_broker_cache(shared.loaded >= 0 ? LINUX_BROKER_CACHE_TAKEN : LINUX_BROKER_CACHE_REFUSED,
                           LINUX_BROKER_CACHE_SHADOW, NULL);
        if (debug_option("shadow-trace"))
            fprintf(stderr, "%s: %ld kept translations taken from %s%s\n", linux_shadow_share_layout.name,
                    shared.loaded, shared.cache, keep_fd ? " (lazy mmap)" : "");
    }
    if (keep_fd) shared.cache_fd = fd;
    else close(fd);
    if (shared.loaded < 0) shared.loaded = 0;
}

// How much of the kept file's code the instance has in the memfd, for it changed it (own_code).
static uint64_t changed_bytes(void) {
    uint64_t chunks = 0;
    for (size_t bank = 0; shared.cache_fd >= 0 && bank < shared.count; ++bank)
        for (size_t chunk = 0; chunk * OWN_BYTES < shared.cache_map[bank].size; ++chunk)
            chunks += __atomic_load_n(&owned_chunks(bank)[chunk], __ATOMIC_RELAXED);
    return chunks * OWN_BYTES;
}

static void trace_keep(const char *outcome) {
    if (debug_option("shadow-trace"))
        fprintf(stderr, "%s: translations kept in %s: %s\n", linux_shadow_share_layout.name, shared.cache, outcome);
}

void linux_shadow_share_keep(void) {
    if (!shared.base || !shared.area || !shared.keeping) return;
    shared.keeping = 0; // once
    ShadowCacheBanks banks = cache_banks(shared.banks.area, shared_lock, shared_unlock);
    if (!shadow_cache_outgrown(&banks, shared.loaded, changed_bytes())) {
        trace_keep("nothing new");
        return;
    }
    // Of the instances that took one file, one replaces it: what the others would add, those after
    // them add to that one.
    if (linux_broker_cache(LINUX_BROKER_CACHE_CLAIM, LINUX_BROKER_CACHE_SHADOW, NULL)) {
        trace_keep(errno == ESTALE || errno == EBUSY ? "left to another instance" : "failed");
        return;
    }
    // No more than any budget of the directory: the broker holds the directory to its own
    // (core/util/cache_budget.h), and drops this file if it alone is larger.
    const char *setting = debug_option("translation-cache-limit");
    uint64_t limit = setting ? strtoull(setting, NULL, 0) : CACHE_BUDGET_MOST;
    // A new file, which the broker puts in the old one's place (linux_broker_cache).
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_WRITE, LINUX_BROKER_CACHE_SHADOW, NULL);
    ShadowCacheSaved saved = SHADOW_CACHE_FAILED;
    if (fd >= 0) {
        // What the file gets of the banks is what this process runs: the parts of an earlier file
        // that another process changed come into it here.
        shared_lock();
        for (size_t bank = 0; shared.cache_fd >= 0 && bank < shared.count; ++bank)
            for (size_t chunk = 0; chunk * OWN_BYTES < shared.cache_map[bank].size; ++chunk)
                if (owned_chunks(bank)[chunk] && !(shared.own[bank][chunk / 64] >> (chunk % 64) & 1) &&
                    run_own_chunk(bank, chunk))
                    break;
        shared_unlock();
        banks.code = shared.base;
        saved = shadow_cache_save(&banks, limit, write_all, &fd);
        close(fd);
    }
    LinuxBrokerCache step = saved == SHADOW_CACHE_SAVED       ? LINUX_BROKER_CACHE_KEEP
                            : saved == SHADOW_CACHE_TOO_LARGE ? LINUX_BROKER_CACHE_DROP
                                                              : LINUX_BROKER_CACHE_DISCARD;
    if (linux_broker_cache(step, LINUX_BROKER_CACHE_SHADOW, NULL) && saved == SHADOW_CACHE_SAVED)
        saved = errno == EFBIG ? SHADOW_CACHE_TOO_LARGE : SHADOW_CACHE_FAILED;
    trace_keep(saved == SHADOW_CACHE_SAVED       ? "saved"
               : saved == SHADOW_CACHE_TOO_LARGE ? "too large, dropped"
                                                 : "failed");
}

// Maps the code and cells of `count` shared banks in the reservation at `base` from the memfds
// `code` and `cells`: 0, or -1.
static int map_banks(unsigned char *base, size_t count, int code, int cells) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    for (size_t i = 0; i < count; ++i) {
        size_t bank = i * (size_t)SHADOW_SHARED_BANK_BYTES;
        size_t at = bank + (size_t)SHADOW_SHARED_HEADER_BYTES;
        if (mmap(base + at, L->code_end - (size_t)SHADOW_SHARED_HEADER_BYTES, PROT_READ | PROT_EXEC,
                 MAP_SHARED | MAP_FIXED, code, (off_t)at) == MAP_FAILED)
            return -1;
        if (shared.cache_fd >= 0 && shared.cache_map[i].size &&
            mmap(base + at, shared.cache_map[i].size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, shared.cache_fd,
                 (off_t)shared.cache_map[i].file_offset) == MAP_FAILED)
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

// Reserves `size` bytes at `from`, or at one of the next bank-sized steps after it. NULL when all
// are taken, with errno ENOMEM when the last was beyond the address space.
static unsigned char *reserve_at(uint64_t from, size_t size) {
    for (size_t place = 0; place < SHARED_PLACES; ++place) {
        void *want = (void *)(uintptr_t)(from + place * (size_t)SHADOW_SHARED_BANK_BYTES);
        void *got = mmap(want, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
                         -1, 0);
        if (got == want) return got;
        if (got != MAP_FAILED) munmap(got, size); // a kernel without MAP_FIXED_NOREPLACE: only a hint
    }
    return NULL;
}

void linux_shadow_share_reserve(const char *program, const LinuxShadowShare *settings, KernelCodeShareArea *area) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    if (L->on_reserve) L->on_reserve();
    if (debug_option("shadow-no-share")) return;
    size_t count = L->banks, size = count * (size_t)SHADOW_SHARED_BANK_BYTES;
    unsigned char *base = reserve_at(MM_ARENA_END, size);
    // An address space that ends below the arena's end (39 bits, as some AArch64 kernels have),
    // or a kernel older than Linux 4.17 without MAP_FIXED_NOREPLACE (e.g. Android Linux 4.4):
    // every guest there lives in a window (refactor/22-single-process.md), so a low place is the
    // worker's own; the same one each run, for the kept translations' sake (cache_load names their
    // file by it), or any at all. Elsewhere such an address could be in the guest's arena.
    if (!base) {
        base = reserve_at(UINT64_C(0x5000000000), size);
        void *got = base ? base : mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        base = got == MAP_FAILED ? NULL : got;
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
    // Kept for views (shared_view_make), and with them by every worker a host fork makes.
    shared.code_fd = code;
    shared.cells_fd = cells;
    shared.base = base;
    shared.count = count;
    // Inherited by every worker that has these banks, and by no other.
    if (getrandom(&shared.token, sizeof(shared.token), 0) != (ssize_t)sizeof(shared.token) || !shared.token)
        shared.token = (uint64_t)(uintptr_t)base ^ (uint64_t)getpid() << 32 ^ (uint64_t)time(NULL);
    shared.code = code_view;
    shared.cells = cells_view;
    cache_load(program, settings, area);
}

void linux_shadow_share_start(const LinuxEngineConfig *config) {
    const LinuxShadowShareLayout *L = &linux_shadow_share_layout;
    // Once: a process whose program leaves the engine for another one's and whose next comes back
    // starts the engine again (LinuxEngine.init), and its spaces, closed or not, still have what
    // they wrote in the headers. Mapping them again would leave them empty.
    if (shared.ready) return;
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
        .own_code = shared_own_code,
        .written_cells = L->cell_bytes > 0 ? shared_written_cells : NULL,
        .image_identity = shared_image_identity,
    };
    shared.ready = 1;
}

// A new view of the shared banks (SharedView), NULL when there is none: right after the banks at base
// (or after the views there already), where it can, within reach of the code and banks near them.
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
        munmap(base, size); // the headers made, if any, stay listed, and are never found again
        base = NULL;
    }
    if (base) {
        SharedView *view = &shared.views[number];
        view->base = base;
        view->banks = shared.banks;
        view->banks.view = (uintptr_t)base;
        __atomic_store_n(&shared.view_count, number + 1, __ATOMIC_RELEASE);
        map_own_chunks(base);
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
