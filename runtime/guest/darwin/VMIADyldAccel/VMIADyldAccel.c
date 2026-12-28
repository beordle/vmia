// VMIADyldAccel.c — O(log N) DYLD_INTERPOSE accelerator for iOS Simulator dyld_sim.
//
// In iOS 26.1 Simulator's dyld_sim, PrebuiltLoaderSet is compiled out and
// RuntimeState::PermanentRanges skips all dyld_shared_cache images. Every call to
// dyld_image_header_containing_address / _dyld_find_unwind_sections /
// dyld_image_path_containing_address / dladdr therefore falls back to an O(N*M)
// linear scan over all ~2,000 loaded JustInTimeLoaders and their Mach-O load commands.
//
// This interpose library uses the standard public _dyld_register_func_for_add_image
// / _dyld_register_func_for_remove_image callbacks to maintain a sorted segment
// interval table and answer lookups in O(log N) (~30 ns) with zero binary patching.

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct dyld_unwind_sections {
    const struct mach_header *mh;
    const void *dwarf_section;
    uintptr_t dwarf_section_length;
    const void *compact_unwind_section;
    uintptr_t compact_unwind_section_length;
};

extern const struct mach_header *dyld_image_header_containing_address(const void *addr);
extern const char *dyld_image_path_containing_address(const void *addr);
extern bool _dyld_find_unwind_sections(void *addr, struct dyld_unwind_sections *info);

typedef struct {
    const struct mach_header *mh;
    intptr_t slide;
    const void *dwarf_section;
    uintptr_t dwarf_section_length;
    const void *compact_unwind_section;
    uintptr_t compact_unwind_section_length;
    const char *path;
    int removed;
} ImageRec;

typedef struct {
    uintptr_t start;
    uintptr_t end;
    uint32_t img_idx;
} SegRec;

static pthread_rwlock_t g_lock = PTHREAD_RWLOCK_INITIALIZER;
static ImageRec *g_imgs = NULL;
static uint32_t g_img_count = 0;
static uint32_t g_img_cap = 0;
static SegRec *g_segs = NULL;
static uint32_t g_seg_count = 0;
static uint32_t g_seg_cap = 0;
static _Atomic int g_dirty = 0;
static _Atomic int g_ready = 0;

static int seg_cmp(const void *a, const void *b) {
    const SegRec *sa = (const SegRec *)a;
    const SegRec *sb = (const SegRec *)b;
    if (sa->start < sb->start) return -1;
    if (sa->start > sb->start) return 1;
    if (sa->end < sb->end) return -1;
    if (sa->end > sb->end) return 1;
    return 0;
}

static void on_add_image(const struct mach_header *mh, intptr_t slide) {
    if (!mh || mh->magic != MH_MAGIC_64) return;
    const struct mach_header_64 *mh64 = (const struct mach_header_64 *)mh;

    ImageRec rec;
    memset(&rec, 0, sizeof(rec));
    rec.mh = mh;
    rec.slide = slide;

    SegRec local_segs[32];
    uint32_t nsegs = 0;

    const uint8_t *lc_ptr = (const uint8_t *)(mh64 + 1);
    const uint8_t *lc_end = lc_ptr + mh64->sizeofcmds;
    for (uint32_t i = 0; i < mh64->ncmds && lc_ptr + sizeof(struct load_command) <= lc_end; ++i) {
        const struct load_command *lc = (const struct load_command *)lc_ptr;
        if (lc->cmdsize < sizeof(struct load_command) || lc_ptr + lc->cmdsize > lc_end) break;
        if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (seg->vmsize > 0 && strcmp(seg->segname, "__PAGEZERO") != 0) {
                uintptr_t s = (uintptr_t)((int64_t)seg->vmaddr + (int64_t)slide);
                uintptr_t e = s + (uintptr_t)seg->vmsize;
                if (e > s && nsegs < 32u) {
                    local_segs[nsegs].start = s;
                    local_segs[nsegs].end = e;
                    nsegs++;
                }
                if (seg->nsects > 0 && strcmp(seg->segname, "__TEXT") == 0) {
                    const struct section_64 *sects = (const struct section_64 *)(seg + 1);
                    for (uint32_t si = 0; si < seg->nsects; ++si) {
                        if (strncmp(sects[si].sectname, "__unwind_info", 16) == 0) {
                            rec.compact_unwind_section = (const void *)(uintptr_t)((int64_t)sects[si].addr + (int64_t)slide);
                            rec.compact_unwind_section_length = (uintptr_t)sects[si].size;
                        } else if (strncmp(sects[si].sectname, "__eh_frame", 16) == 0) {
                            rec.dwarf_section = (const void *)(uintptr_t)((int64_t)sects[si].addr + (int64_t)slide);
                            rec.dwarf_section_length = (uintptr_t)sects[si].size;
                        }
                    }
                }
            }
        }
        lc_ptr += lc->cmdsize;
    }

    if (nsegs == 0) return;

    pthread_rwlock_wrlock(&g_lock);
    if (g_img_count == g_img_cap) {
        uint32_t ncap = g_img_cap ? g_img_cap * 2u : 512u;
        ImageRec *ni = (ImageRec *)realloc(g_imgs, (size_t)ncap * sizeof(*ni));
        if (!ni) { pthread_rwlock_unlock(&g_lock); return; }
        g_imgs = ni;
        g_img_cap = ncap;
    }
    uint32_t idx = g_img_count++;
    g_imgs[idx] = rec;

    if (g_seg_count + nsegs > g_seg_cap) {
        uint32_t ncap = g_seg_cap ? g_seg_cap * 2u : 2048u;
        while (ncap < g_seg_count + nsegs) ncap *= 2u;
        SegRec *ns = (SegRec *)realloc(g_segs, (size_t)ncap * sizeof(*ns));
        if (!ns) { pthread_rwlock_unlock(&g_lock); return; }
        g_segs = ns;
        g_seg_cap = ncap;
    }
    for (uint32_t i = 0; i < nsegs; ++i) {
        local_segs[i].img_idx = idx;
        g_segs[g_seg_count++] = local_segs[i];
    }
    atomic_store_explicit(&g_dirty, 1, memory_order_release);
    pthread_rwlock_unlock(&g_lock);
}

static void on_remove_image(const struct mach_header *mh, intptr_t slide) {
    (void)slide;
    if (!mh) return;
    pthread_rwlock_wrlock(&g_lock);
    for (uint32_t i = 0; i < g_img_count; ++i) {
        if (g_imgs[i].mh == mh && !g_imgs[i].removed) {
            g_imgs[i].removed = 1;
            uint32_t w = 0;
            for (uint32_t r = 0; r < g_seg_count; ++r) {
                if (g_segs[r].img_idx != i) g_segs[w++] = g_segs[r];
            }
            g_seg_count = w;
            atomic_store_explicit(&g_dirty, 1, memory_order_release);
            break;
        }
    }
    pthread_rwlock_unlock(&g_lock);
}

static int32_t lookup_locked(uintptr_t addr) {
    if (g_seg_count == 0) return -1;
    uint32_t lo = 0, hi = g_seg_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        if (g_segs[mid].start <= addr) lo = mid + 1u;
        else hi = mid;
    }
    if (lo == 0) return -1;
    uint32_t idx = lo - 1u;
    if (addr >= g_segs[idx].start && addr < g_segs[idx].end) {
        uint32_t img_idx = g_segs[idx].img_idx;
        if (img_idx < g_img_count && !g_imgs[img_idx].removed) return (int32_t)img_idx;
    }
    return -1;
}

static void lock_for_lookup(void) {
    pthread_rwlock_rdlock(&g_lock);
    if (atomic_load_explicit(&g_dirty, memory_order_acquire)) {
        pthread_rwlock_unlock(&g_lock);
        pthread_rwlock_wrlock(&g_lock);
        if (atomic_load_explicit(&g_dirty, memory_order_relaxed)) {
            if (g_seg_count > 1u) qsort(g_segs, g_seg_count, sizeof(SegRec), seg_cmp);
            atomic_store_explicit(&g_dirty, 0, memory_order_release);
        }
        pthread_rwlock_unlock(&g_lock);
        pthread_rwlock_rdlock(&g_lock);
    }
}

static const struct mach_header *vmia_dyld_image_header_containing_address(const void *addr) {
    if (!addr) return NULL;
    if (!atomic_load_explicit(&g_ready, memory_order_acquire))
        return dyld_image_header_containing_address(addr);
    lock_for_lookup();
    int32_t idx = lookup_locked((uintptr_t)addr);
    const struct mach_header *mh = (idx >= 0) ? g_imgs[idx].mh : NULL;
    pthread_rwlock_unlock(&g_lock);
    return mh;
}

static bool vmia_dyld_find_unwind_sections(void *addr, struct dyld_unwind_sections *info) {
    if (!addr || !info) return false;
    if (!atomic_load_explicit(&g_ready, memory_order_acquire))
        return _dyld_find_unwind_sections(addr, info);
    lock_for_lookup();
    int32_t idx = lookup_locked((uintptr_t)addr);
    if (idx >= 0) {
        const ImageRec *r = &g_imgs[idx];
        info->mh = r->mh;
        info->dwarf_section = r->dwarf_section;
        info->dwarf_section_length = r->dwarf_section_length;
        info->compact_unwind_section = r->compact_unwind_section;
        info->compact_unwind_section_length = r->compact_unwind_section_length;
        pthread_rwlock_unlock(&g_lock);
        return true;
    }
    pthread_rwlock_unlock(&g_lock);
    return false;
}

static const char *vmia_dyld_image_path_containing_address(const void *addr) {
    if (!addr) return NULL;
    if (!atomic_load_explicit(&g_ready, memory_order_acquire))
        return dyld_image_path_containing_address(addr);
    lock_for_lookup();
    int32_t idx = lookup_locked((uintptr_t)addr);
    if (idx < 0) {
        pthread_rwlock_unlock(&g_lock);
        return NULL;
    }
    const char *cached = g_imgs[idx].path;
    const struct mach_header *mh = g_imgs[idx].mh;
    pthread_rwlock_unlock(&g_lock);
    if (cached) return cached;
    const char *resolved = dyld_image_path_containing_address(mh);
    if (resolved) {
        pthread_rwlock_wrlock(&g_lock);
        if ((uint32_t)idx < g_img_count && g_imgs[idx].mh == mh) g_imgs[idx].path = resolved;
        pthread_rwlock_unlock(&g_lock);
    }
    return resolved;
}

static int vmia_dladdr(const void *addr, Dl_info *info) {
    if (!addr) return 0;
    if (atomic_load_explicit(&g_ready, memory_order_acquire)) {
        lock_for_lookup();
        int32_t idx = lookup_locked((uintptr_t)addr);
        pthread_rwlock_unlock(&g_lock);
        if (idx < 0) return 0;
    }
    return dladdr(addr, info);
}

#define DYLD_INTERPOSE(_replacement, _replacee) \
    __attribute__((used)) static struct { const void *replacement; const void *replacee; } \
    _interpose_##_replacee __attribute__((section("__DATA,__interpose"))) = { \
        (const void *)(unsigned long)&_replacement, \
        (const void *)(unsigned long)&_replacee \
    };

DYLD_INTERPOSE(vmia_dyld_image_header_containing_address, dyld_image_header_containing_address)
DYLD_INTERPOSE(vmia_dyld_find_unwind_sections, _dyld_find_unwind_sections)
DYLD_INTERPOSE(vmia_dyld_image_path_containing_address, dyld_image_path_containing_address)
DYLD_INTERPOSE(vmia_dladdr, dladdr)

__attribute__((constructor))
static void vmia_dyld_accel_init(void) {
    _dyld_register_func_for_add_image(on_add_image);
    _dyld_register_func_for_remove_image(on_remove_image);
    atomic_store_explicit(&g_ready, 1, memory_order_release);
}
