#ifndef ELF_RUNTIME_CORE_TASK_IMAGE_H
#define ELF_RUNTIME_CORE_TASK_IMAGE_H

// Program images the processes of an instance share (refactor/26-shared-images.md).
//
// A loader lays an ELF file out in memory as the guest sees it: each PT_LOAD segment at its
// address, zero between and after (bss). Without sharing, every process makes that copy itself,
// all of it, as it starts: a large program's startup is mostly that copy, and each process keeps
// its own. Here the copy is made once per instance, into a host memory object (core/host_memory.h),
// and every process maps the object copy-on-write at its image's address: pages a process never
// writes (code, read-only data) are one copy for the whole instance; the few the guest writes
// (relocations, .data) become its own as Linux's private file mappings do. One object per file
// image, mapped whole from the image's first page, so that a host that maps in larger granules
// than a page (Windows, 64 KiB) maps it as one view; the mapping is independent of the load bias.
//
// The table. Every process of the instance finds an image by what the file is: the identity its
// stat reports (dev, ino, size, mtime, ctime) and the layout (the page size and the span). The
// object's handle is the broker's (Instance.hold_handle), so that it outlives the process that
// made it. A slot is reused once no process maps its image and the table needs room, or the
// images no process maps hold more than KERNEL_IMAGE_IDLE_BYTES: until then a later process of
// the same program maps it again without copying anything.
//
// When an image is the file's. A slot's bytes are what the file held when it was copied; they are
// the file's for as long as its identity does not change, which a write changes (ctime). A write
// in the same tick of the file system's clock as the one before it would not, so an image is
// published only when the file's last change is older than its bytes' read by more than that tick
// (KernelFileOps.time_granularity, which the file system reports; as git treats a "racily clean"
// index entry), and only when its identity is the same before and after the copy (no write raced
// it). Otherwise the process maps its copy alone, as before.
//
// Ownership. A process holds an image's object (core/instance/object.h, KERNEL_OBJECT_IMAGE) while
// a region of its memory maps it: GuestRegion.object of a private mapping names the image its
// pages started as. Forks, unmaps and process ends let go of it as they do of shared mappings. A
// snapshot does not record it: the pages of a private mapping are saved by content, and restore
// as anonymous memory (core/snapshot/snapshot.c), so a snapshot stays the same on every host.
//
// Every host gets the same result: a host that cannot map the object copy-on-write
// (MmHost.map returns an error for a private mapping of a host handle) copies the image into
// the process, as every host did before.

#include "core/mm/mm.h"
#include "core/fd/sys_file.h"
#include "core/guest.h"
#include "core/instance/image_table.h"
#include "core/types.h"

#include <stdatomic.h>
#include <stdint.h>

struct Instance;
struct GuestFileDescription;

#define KERNEL_IMAGE_IDLE_BYTES (UINT64_C(256) << 20)
// How coarse the change times of a file whose file system does not say are taken to be
// (KernelFileOps.time_granularity): more than the coarsest clock of a file system that keeps them
// (FAT's, 2 s). Too long costs nothing but a cache miss: a file changed that lately is copied for
// its process alone, as every image was before.
#define KERNEL_IMAGE_UNKNOWN_GRANULARITY_NS (INT64_C(3) * 1000000000)

// The file a loader loads an image from: its bytes, with the stat it had when they were read
// (KernelFileBytes.status), which the image must still match, and the file open (NULL: the
// image is not shared).
typedef struct {
    const KernelFileBytes *bytes;
    struct GuestFileDescription *file;
} KernelImageFile;

// Attach the guest ELF file to the file-backed pages of each PT_LOAD,
// independently of how the host supplied the bytes.
int kernel_image_mappings(GuestMemory *memory, const KernelImageFile *file, const ElfImage *plan, uint64_t bias);

// Whether `status`, a file's stat, names one version of its bytes for good, as the table above
// asks of an image: every change to the file was more than one tick of its clock (`tick`,
// KernelFileOps.time_granularity: 0 for a file that never changes, negative where the file system
// does not say) before `read_ns`, on the host's wall clock, when its bytes began to be read. A
// later write then changes the stat. Also what the engine asks of a file whose code processes
// share (refactor/27-shared-translations.md).
int kernel_file_settled(const KernelStat *status, int64_t read_ns, int64_t tick);
int kernel_image_file_key(const GuestFileDescription *file, const KernelFileBytes *bytes,
                          uint64_t page_size, uint64_t span, KernelImageKey *out);
int kernel_image_key_equal(const KernelImageKey *a, const KernelImageKey *b);
void kernel_image_table_lock(struct Instance *instance);
void kernel_image_table_unlock(struct Instance *instance);

// [low, high): the pages of `plan` in the file's addresses. 0, or -LINUX_ENOEXEC for segments
// that overlap, are out of order or end past the address space.
int kernel_image_span(const ElfImage *plan, uint64_t page_size, uint64_t *low, uint64_t *high);

// The instance's image of `file` for `plan`, laid out for `memory`'s pages, made now when it has
// none: a host handle of it (*handle: the caller maps it privately, copy-on-write, from the image's
// first page, then closes it, host_memory_close) and a hold of its object (*object, none for an
// image this process made for itself alone), which the regions that map it name
// (GuestRegion.object; a hold no region names goes with kernel_objects_unlisted). 0, or a negative
// Linux errno: the caller copies the image (kernel_image_copy) instead. For a loader that maps
// memory itself; kernel_image_fill does it all through MmHost.
int kernel_image_acquire(GuestMemory *memory, struct Instance *instance, const KernelImageFile *file,
                         const ElfImage *plan, int64_t *handle, KernelObjectId *object);
// The key of the image whose object has key {slot, generation} (KERNEL_OBJECT_IMAGE), and whether
// it is persistent (KernelImageSlot.persistent). 0, or -LINUX_ENOENT when the slot holds another
// image now, or none.
int kernel_image_identity(struct Instance *instance, uint64_t slot, uint64_t generation, KernelImageKey *key,
                          int *persistent);
// Where segment `i` of `plan` lies, from the start of its first file page, as Linux maps it (a
// segment whose bytes start where its address does on a `page`): its address, in the file's
// addresses, from that page; its file offset from that page; its file bytes from it, 0 for none; and
// the end of its memory.
typedef struct {
    uint64_t address, offset, bytes, end;
} KernelImageSegment;
void kernel_image_segment(const ElfImage *plan, size_t i, uint64_t page, KernelImageSegment *segment);

// The direct way (refactor/26-shared-images.md, section 8): a loader maps `file`'s own pages
// privately, copy-on-write, for `plan` instead of copying it, where its bytes are a host file's
// from an offset on a multiple of `granule` (what the host maps a file in, MmHost.file_granule;
// `memory`'s page at least), every segment starts where its address does on a page, and the file is
// the one planned. 0, and what to map in *direct, or -LINUX_ENOTSUP. The image's name in the instance
// comes with it (*object: a hold of the image object for the regions that map it to name, none when
// the instance cannot name it; one no region names goes with kernel_objects_unlisted).
// kernel_image_fill takes this way itself; for a loader that maps memory itself.
typedef struct {
    int64_t host_file; // MmSource.host_file: the file's bytes are its own from `at` on, valid while the file is open
    uint64_t at, size; // size: the host file's whole length
    KernelObjectId object;
} KernelImageDirect;
int kernel_image_direct(GuestMemory *memory, struct Instance *instance, const KernelImageFile *file,
                        const ElfImage *plan, uint64_t granule, KernelImageDirect *direct);
// `plan`'s image laid out in `memory` from `base`, its first page, which is zeroed: each segment from
// the start of the file page it begins on, as Linux maps it.
void kernel_image_copy(const GuestMemory *memory, uint64_t base, const KernelImageFile *file, const ElfImage *plan);

// Fills [base, base + high - low) (kernel_image_span) with `plan`'s segments from `file`: the
// range is mapped and recorded readable and writable already (mm_place), and stays so. Replaces it
// with a copy-on-write view of the instance's image of `file` where it can, else copies the
// segments in. The caller then unmaps what lies between segments and gives each its permissions.
// 0 or a negative Linux errno.
int kernel_image_fill(const struct MmSpace *space, struct Instance *instance, const KernelImageFile *file,
                      const ElfImage *plan, uint64_t base);

// Loads `plan` from `file` into `space` as Linux's ELF loader does: one placement for its whole span
// (a fixed-address image at its own addresses; with `exact`, any other at `hint`, which must be
// free; else where the layout puts what a loader places, from `hint`: core/mm/mm.h), filled
// (kernel_image_fill), the gaps between segments unmapped, and each segment given its permissions.
// Moves plan's entry and phdr by the load bias, which it returns, or a negative Linux errno with
// nothing left mapped.
int64_t kernel_image_load(const struct MmSpace *space, struct Instance *instance, const KernelImageFile *file,
                          ElfImage *plan, uint64_t hint, int exact);

// The space of `view`, a program's of `machine`, with what the kernel keeps above its window: AArch32's
// vectors page (core/task/vdso.h, guest_aarch32_vectors_build). What empties the space takes this one.
struct MmSpace kernel_image_space(struct MmSpace view, GuestMachine machine);
// Maps that page. No system call of the program's reaches it, being above the window. 0 or a
// negative Linux errno.
int kernel_image_map_vectors(struct MmSpace view);

#endif
