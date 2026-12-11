// Standalone Mach-O 64 / Universal Fat loader, /usr/lib/dyld loader, Darwin stack builder,
// and CoW dyld_shared_cache_arm64e (v5 rebase + PAC) mapper for vtrace_darwin.
#include "vtrace.h"

#include <errno.h>
#include <fcntl.h>
#include <libkern/OSByteOrder.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach/vm_prot.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    VTRACE_PAGE_SIZE = 16384,
    VTRACE_STACK_SIZE = 8 * 1024 * 1024,
    VTRACE_CACHE_MAX_MAPPINGS = 512,
    VTRACE_CACHE_MAX_FILES = 64,
};

typedef struct {
    int32_t fd;
    uint32_t mapping_count;
    uint32_t max_slide;
} CacheFile;

typedef struct {
    uint64_t address, size, file_offset, slide_size, slide_address;
    uint32_t max_prot, init_prot;
} CacheMapping;

typedef struct {
    uint32_t version, page_size, page_count;
    uint64_t value_add;
    uint16_t page_start[];
} CacheSlideV5;

_Static_assert(sizeof(CacheFile) == 12, "shared_file_np");
_Static_assert(sizeof(CacheMapping) == 48, "shared_file_mapping_slide_np");

static int host_prot(vm_prot_t p) {
    // Keep guest code pages non-exec on host (DBT translates them); readable/writable as requested.
    return ((p & (VM_PROT_READ | VM_PROT_EXECUTE)) ? PROT_READ : 0) |
           ((p & VM_PROT_WRITE) ? PROT_WRITE : 0);
}

static uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }
static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

static int find_arm64_slice(int fd, uint64_t *slice_off, uint64_t *slice_size) {
    struct stat st;
    if (fstat(fd, &st) < 0) return -1;
    uint32_t magic = 0;
    if (pread(fd, &magic, 4, 0) != 4) return -1;
    if (magic == MH_MAGIC_64) {
        *slice_off = 0;
        *slice_size = (uint64_t)st.st_size;
        return 0;
    }
    if (magic == FAT_CIGAM || magic == FAT_MAGIC) {
        struct fat_header fh;
        if (pread(fd, &fh, sizeof(fh), 0) != sizeof(fh)) return -1;
        uint32_t narch = OSSwapBigToHostInt32(fh.nfat_arch);
        if (narch > 32) narch = 32;
        struct fat_arch archs[32];
        if (pread(fd, archs, narch * sizeof(archs[0]), sizeof(fh)) != (ssize_t)(narch * sizeof(archs[0])))
            return -1;
        int best = -1;
        for (uint32_t i = 0; i < narch; ++i) {
            cpu_type_t ct = (cpu_type_t)OSSwapBigToHostInt32((uint32_t)archs[i].cputype);
            cpu_subtype_t cs = (cpu_subtype_t)OSSwapBigToHostInt32((uint32_t)archs[i].cpusubtype);
            if (ct == CPU_TYPE_ARM64) {
                if ((cs & ~CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E) { best = (int)i; break; }
                if (best < 0) best = (int)i;
            }
        }
        if (best < 0) return -1;
        *slice_off = OSSwapBigToHostInt32(archs[best].offset);
        *slice_size = OSSwapBigToHostInt32(archs[best].size);
        return 0;
    }
    return -1;
}

typedef struct {
    uint64_t load_bias;
    uint64_t header_addr;
    uint64_t entry_addr;
    int arm64e;
    char dylinker[256];
} LoadedMachO;

static int map_macho_file(const char *path, uint64_t hint_base, LoadedMachO *out) {
    memset(out, 0, sizeof(*out));
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "vtrace_darwin: open(%s): %s\n", path, strerror(errno));
        return -1;
    }
    uint64_t slice_off = 0, slice_size = 0;
    if (find_arm64_slice(fd, &slice_off, &slice_size) < 0) {
        fprintf(stderr, "vtrace_darwin: %s is not an arm64/arm64e Mach-O\n", path);
        close(fd);
        return -1;
    }
    struct mach_header_64 mh;
    if (pread(fd, &mh, sizeof(mh), (off_t)slice_off) != sizeof(mh) ||
        mh.magic != MH_MAGIC_64 || mh.cputype != CPU_TYPE_ARM64) {
        close(fd);
        return -1;
    }
    unsigned char *cmds = malloc(mh.sizeofcmds);
    if (!cmds || pread(fd, cmds, mh.sizeofcmds, (off_t)(slice_off + sizeof(mh))) != (ssize_t)mh.sizeofcmds) {
        free(cmds);
        close(fd);
        return -1;
    }

    uint64_t min_vm = UINT64_MAX, max_vm = 0;
    uint64_t entry_off = 0, entry_pc = 0;
    int has_entry_off = 0;
    size_t pos = 0;
    for (uint32_t i = 0; i < mh.ncmds && pos + sizeof(struct load_command) <= mh.sizeofcmds; ++i) {
        const struct load_command *lc = (const struct load_command *)(cmds + pos);
        if (lc->cmdsize < sizeof(*lc) || pos + lc->cmdsize > mh.sizeofcmds) break;
        if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0) {
                if (seg->vmaddr < min_vm) min_vm = seg->vmaddr;
                if (seg->vmaddr + seg->vmsize > max_vm) max_vm = seg->vmaddr + seg->vmsize;
            }
        } else if (lc->cmd == LC_LOAD_DYLINKER && lc->cmdsize >= sizeof(struct dylinker_command)) {
            const struct dylinker_command *dl = (const struct dylinker_command *)lc;
            uint32_t off = dl->name.offset;
            if (off < lc->cmdsize) {
                size_t n = lc->cmdsize - off;
                if (n >= sizeof(out->dylinker)) n = sizeof(out->dylinker) - 1;
                memcpy(out->dylinker, (const char *)lc + off, n);
                out->dylinker[n] = '\0';
            }
        } else if (lc->cmd == LC_MAIN && lc->cmdsize >= sizeof(struct entry_point_command)) {
            const struct entry_point_command *ep = (const struct entry_point_command *)lc;
            entry_off = ep->entryoff;
            has_entry_off = 1;
        } else if (lc->cmd == LC_UNIXTHREAD && lc->cmdsize >= 16 + 33 * 8) {
            // ARM_THREAD_STATE64: pc is at index 32 (offset 16 + 32*8).
            memcpy(&entry_pc, (const unsigned char *)lc + 16 + 32 * 8, 8);
        }
        pos += lc->cmdsize;
    }

    if (min_vm >= max_vm) {
        free(cmds);
        close(fd);
        return -1;
    }
    uint64_t map_start = align_down(min_vm, VTRACE_PAGE_SIZE);
    uint64_t map_end = align_up(max_vm, VTRACE_PAGE_SIZE);
    uint64_t span = map_end - map_start;

    void *region = mmap((void *)(uintptr_t)hint_base, (size_t)span, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (region == MAP_FAILED) {
        fprintf(stderr, "vtrace_darwin: reserve %s failed: %s\n", path, strerror(errno));
        free(cmds);
        close(fd);
        return -1;
    }
    uint64_t slide = (uintptr_t)region - map_start;

    pos = 0;
    for (uint32_t i = 0; i < mh.ncmds && pos + sizeof(struct load_command) <= mh.sizeofcmds; ++i) {
        const struct load_command *lc = (const struct load_command *)(cmds + pos);
        if (lc->cmdsize < sizeof(*lc) || pos + lc->cmdsize > mh.sizeofcmds) break;
        if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strcmp(seg->segname, "__PAGEZERO") != 0 && seg->vmsize > 0) {
                uint64_t seg_start = align_down(seg->vmaddr, VTRACE_PAGE_SIZE);
                uint64_t seg_end = align_up(seg->vmaddr + seg->vmsize, VTRACE_PAGE_SIZE);
                uint64_t seg_len = seg_end - seg_start;
                unsigned char *dst = (unsigned char *)(uintptr_t)(seg_start + slide);
                if (mmap(dst, (size_t)seg_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == MAP_FAILED) {
                    free(cmds);
                    close(fd);
                    return -1;
                }
                if (seg->filesize > 0) {
                    size_t done = 0;
                    while (done < seg->filesize) {
                        ssize_t r = pread(fd, dst + (seg->vmaddr - seg_start) + done,
                                          (size_t)(seg->filesize - done),
                                          (off_t)(slice_off + seg->fileoff + done));
                        if (r <= 0) break;
                        done += (size_t)r;
                    }
                }
                (void)mprotect(dst, (size_t)seg_len, host_prot(seg->initprot));
                vtrace_hv_track((uintptr_t)dst, (size_t)seg_len, seg->initprot & VM_PROT_EXECUTE, 0);
                if (seg->fileoff == 0 && seg->filesize >= sizeof(mh)) {
                    out->header_addr = seg->vmaddr + slide;
                }
            }
        }
        pos += lc->cmdsize;
    }

    out->load_bias = slide;
    out->arm64e = (mh.cpusubtype & ~CPU_SUBTYPE_MASK) == CPU_SUBTYPE_ARM64E;
    if (has_entry_off) out->entry_addr = out->header_addr + entry_off;
    else if (entry_pc) out->entry_addr = entry_pc + slide;

    free(cmds);
    close(fd);
    return 0;
}

static uint64_t push_string(uint64_t *sp, const char *s) {
    size_t len = strlen(s) + 1;
    *sp -= len;
    memcpy((void *)(uintptr_t)*sp, s, len);
    return *sp;
}

int vtrace_load_program(const char *path, int argc, char **argv, char **envp,
                        uint64_t *out_entry, uint64_t *out_sp, uint64_t *out_header) {
    LoadedMachO main_img = {0}, dyld_img = {0};
    if (map_macho_file(path, UINT64_C(0x5000000000), &main_img) < 0) return -1;
    const char *dyld_path = main_img.dylinker[0] ? main_img.dylinker : "/usr/lib/dyld";
    if (map_macho_file(dyld_path, UINT64_C(0x5010000000), &dyld_img) < 0) return -1;

    // Allocate guest stack (8 MiB + 16 KiB guard page at bottom).
    unsigned char *stack_raw = mmap((void *)UINT64_C(0x5020000000), VTRACE_PAGE_SIZE + VTRACE_STACK_SIZE,
                                    PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (stack_raw == MAP_FAILED) return -1;
    (void)mprotect(stack_raw, VTRACE_PAGE_SIZE, PROT_NONE);
    vtrace_hv_track((uintptr_t)stack_raw + VTRACE_PAGE_SIZE, VTRACE_STACK_SIZE, 0, 0);
    uint64_t sp = (uintptr_t)(stack_raw + VTRACE_PAGE_SIZE + VTRACE_STACK_SIZE - 64);

    // Push strings: apple[], envp[], argv[].
    char exec_path[1024];
    snprintf(exec_path, sizeof(exec_path), "executable_path=%s", path);
    const char *apple_strs[3] = {
        exec_path,
        "ptr_munge=0x1122334455667788",
        "main_stack=0x800000,0x800000",
    };
    uint64_t apple_ptrs[3];
    for (int i = 0; i < 3; ++i) apple_ptrs[i] = push_string(&sp, apple_strs[i]);

    int envc = 0;
    while (envp && envp[envc]) ++envc;
    uint64_t *env_ptrs = calloc((size_t)(envc + 1), sizeof(uint64_t));
    for (int i = envc - 1; i >= 0; --i) env_ptrs[i] = push_string(&sp, envp[i]);

    uint64_t *arg_ptrs = calloc((size_t)(argc + 1), sizeof(uint64_t));
    for (int i = argc - 1; i >= 0; --i) arg_ptrs[i] = push_string(&sp, argv[i]);

    // Align SP to 16 bytes for Darwin dyld entry layout:
    // [sp+0] = main_mach_header, [sp+8] = argc, argv..., 0, envp..., 0, apple..., 0
    size_t words = 2 + (size_t)argc + 1 + (size_t)envc + 1 + 3 + 1;
    sp &= ~(uint64_t)15;
    if (words & 1) sp -= 8;
    sp -= words * 8;

    uint64_t *slot = (uint64_t *)(uintptr_t)sp;
    *slot++ = main_img.header_addr;
    *slot++ = (uint64_t)argc;
    for (int i = 0; i < argc; ++i) *slot++ = arg_ptrs[i];
    *slot++ = 0;
    for (int i = 0; i < envc; ++i) *slot++ = env_ptrs[i];
    *slot++ = 0;
    for (int i = 0; i < 3; ++i) *slot++ = apple_ptrs[i];
    *slot++ = 0;

    free(env_ptrs);
    free(arg_ptrs);

    *out_entry = dyld_img.entry_addr;
    *out_sp = sp;
    *out_header = main_img.header_addr;
    g_vtrace.main_arm64e = main_img.arm64e;
    return 0;
}

// ---- CoW dyld_shared_cache_arm64e (v5 rebase + PAC) ----

static uint64_t sign_cache_pointer(uint64_t target, uint64_t modifier, int data_key) {
    if (data_key)
        __asm__ volatile(".arch armv8.3-a\n\tpacda %0, %1" : "+r"(target) : "r"(modifier));
    else
        __asm__ volatile(".arch armv8.3-a\n\tpacia %0, %1" : "+r"(target) : "r"(modifier));
    return target;
}

static int rebase_v5(unsigned char *segment, size_t size, const unsigned char *info, size_t info_size,
                     uint64_t first, uintptr_t mapped, uint64_t span) {
    CacheSlideV5 header;
    const size_t prefix = offsetof(CacheSlideV5, page_start);
    if (info_size < prefix) return -ENOEXEC;
    memcpy(&header, info, prefix);
    if (header.version != 5 || (header.page_size != 4096 && header.page_size != 16384) ||
        header.page_count > (info_size - prefix) / sizeof(uint16_t) ||
        header.page_count > size / header.page_size || header.value_add < first ||
        header.value_add - first >= span)
        return -ENOEXEC;
    for (uint32_t page = 0; page < header.page_count; ++page) {
        uint16_t start_offset;
        memcpy(&start_offset, info + prefix + page * sizeof(start_offset), sizeof(start_offset));
        if (start_offset == UINT16_MAX) continue;
        size_t offset = start_offset;
        unsigned char *start = segment + (size_t)page * header.page_size;
        for (;;) {
            if (offset > header.page_size - sizeof(uint64_t)) return -ENOEXEC;
            unsigned char *location = start + offset;
            uint64_t word;
            memcpy(&word, location, sizeof(word));
            uint64_t target_off = header.value_add - first + (word & ((UINT64_C(1) << 34) - 1));
            if (target_off >= span) return -ENOEXEC;
            uint64_t target = mapped + target_off;
            if (word >> 63) {
                uint64_t diversity = (word >> 34) & 0xffff;
                uint64_t modifier = diversity;
                if (word & (UINT64_C(1) << 50))
                    modifier = ((uintptr_t)location & UINT64_C(0x0000ffffffffffff)) | (diversity << 48);
                if (g_vtrace.opts.use_hv) {
                    vtrace_hv_queue_pac(location, target, modifier, (word >> 51) & 1);
                } else {
                    target = sign_cache_pointer(target, modifier, (word >> 51) & 1);
                    memcpy(location, &target, sizeof(target));
                }
            } else {
                target |= ((word >> 34) & 0xff) << 56;
                memcpy(location, &target, sizeof(target));
            }
            size_t next = (size_t)((word >> 52) & 0x7ff);
            if (!next) break;
            offset += next * sizeof(uint64_t);
        }
    }
    return 0;
}

typedef struct {
    CacheMapping mapping;
    int fd;
} CacheSegment;

static int cmp_seg(const void *a, const void *b) {
    uint64_t x = ((const CacheSegment *)a)->mapping.address;
    uint64_t y = ((const CacheSegment *)b)->mapping.address;
    return (x > y) - (x < y);
}

int vtrace_map_shared_cache(uint64_t files_count, uint64_t files_addr,
                            uint64_t mappings_count, uint64_t mappings_addr) {
    if (g_vtrace.shared_cache_base) return -EEXIST;
    if (!files_count || files_count > VTRACE_CACHE_MAX_FILES ||
        mappings_count < files_count || mappings_count > VTRACE_CACHE_MAX_MAPPINGS)
        return -EINVAL;

    const CacheFile *files = (const CacheFile *)(uintptr_t)files_addr;
    const CacheMapping *maps = (const CacheMapping *)(uintptr_t)mappings_addr;
    CacheSegment *segs = calloc((size_t)mappings_count, sizeof(*segs));
    if (!segs) return -ENOMEM;

    size_t idx = 0;
    for (size_t i = 0; i < (size_t)files_count; ++i) {
        for (uint32_t j = 0; j < files[i].mapping_count && idx < (size_t)mappings_count; ++j, ++idx) {
            segs[idx].mapping = maps[idx];
            segs[idx].fd = files[i].fd;
        }
    }
    if (idx != (size_t)mappings_count) {
        free(segs);
        return -EINVAL;
    }
    qsort(segs, idx, sizeof(*segs), cmp_seg);
    uint64_t first = segs[0].mapping.address;
    const CacheMapping *last = &segs[idx - 1].mapping;
    uint64_t span = last->address - first + last->size;

    unsigned char *region = mmap((void *)UINT64_C(0x3000000000), (size_t)span, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANON, -1, 0);
    if (region == MAP_FAILED) {
        int e = errno;
        free(segs);
        return -e;
    }

    int err = 0;
    for (size_t i = 0; i < idx && !err; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        int prot = host_prot((vm_prot_t)m->init_prot) | ((m->slide_size || segs[i].fd < 0) ? PROT_WRITE : 0);
        int flags = MAP_FIXED | MAP_PRIVATE | (segs[i].fd < 0 ? MAP_ANON : 0);
        unsigned char *dst = region + (m->address - first);
        off_t off = segs[i].fd < 0 ? 0 : (off_t)m->file_offset;
        if (mmap(dst, (size_t)m->size, prot, flags, segs[i].fd, off) == MAP_FAILED) {
            err = -errno;
            break;
        }
        if (segs[i].fd < 0) memcpy(dst, (const void *)(uintptr_t)m->file_offset, (size_t)m->size);
    }
    for (size_t i = 0; i < idx && !err; ++i) {
        const CacheMapping *m = &segs[i].mapping;
        unsigned char *dst = region + (m->address - first);
        if (m->slide_size) {
            const unsigned char *info = region + (m->slide_address - first);
            err = rebase_v5(dst, (size_t)m->size, info, (size_t)m->slide_size, first, (uintptr_t)region, span);
            vtrace_hv_flush_pac();
            if (err) break;
        }
        if ((m->slide_size || segs[i].fd < 0) &&
            mprotect(dst, (size_t)m->size, host_prot((vm_prot_t)m->init_prot)) < 0) {
            err = -errno;
            break;
        }
    }

    if (err) {
        munmap(region, (size_t)span);
    } else {
        for (size_t i = 0; i < idx; ++i) {
            const CacheMapping *m = &segs[i].mapping;
            vtrace_hv_track((uintptr_t)region + m->address - first, (size_t)m->size, m->init_prot & VM_PROT_EXECUTE, 0);
        }
        g_vtrace.shared_cache_base = (uintptr_t)region;
        g_vtrace.shared_cache_span = span;
    }
    free(segs);
    return err;
}
