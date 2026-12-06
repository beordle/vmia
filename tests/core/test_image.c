// Program images an instance's processes share (core/mm/image.c): the first load of a file copies
// it once into a host memory object that the broker holds, every later load maps that object
// copy-on-write; a file changed lately, or since its bytes were read, is copied for the process
// alone; without an instance every load copies, as before.

#include "check.h"
#include "guest_calls.h"
#include "dir_fs.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/mm/image.h"
#include "core/mm/mm.h"

#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

enum { RW = GUEST_READ | GUEST_WRITE };

// ---- A host: mappings are the test's own, at the guest's addresses ---------------------------------

static int views; // private mappings of a host memory object: images shared

static int host_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    (void)space, (void)access;
    int map_flags = (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (source ? 0 : MAP_ANONYMOUS) |
                    (flags & MM_REPLACE ? MAP_FIXED : MAP_FIXED_NOREPLACE);
    void *want = (void *)(uintptr_t)start;
    void *result = mmap(want, (size_t)size, PROT_READ | PROT_WRITE, map_flags,
                        source ? (int)source->host_file : -1, (off_t)offset);
    if (result == MAP_FAILED) return -LINUX_ENOMEM;
    if (result != want) {
        munmap(result, (size_t)size);
        return -LINUX_EEXIST;
    }
    views += source != NULL;
    return 0;
}
static int host_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    return munmap((void *)(uintptr_t)start, (size_t)size) ? -LINUX_EINVAL : 0;
}
static int host_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)space, (void)start, (void)size, (void)access;
    return 0;
}
static const MmHost mappings = {.map = host_map, .unmap = host_unmap, .protect = host_protect};

// ---- The instance, with a broker that holds a duplicate of each handle --------------------------

static int holds, releases;
static int hold(Instance *self, int64_t handle, int64_t *id) {
    (void)self;
    *id = dup((int)handle);
    holds += *id >= 0;
    return *id < 0 ? -LINUX_EBADF : 0;
}
static int fetch(Instance *self, int64_t id, int release, int64_t *out) {
    (void)self, (void)release;
    *out = dup((int)id);
    return *out < 0 ? -LINUX_EBADF : 0;
}
static int drop(Instance *self, int64_t id) {
    (void)self;
    ++releases;
    return close((int)id) ? -LINUX_EBADF : 0;
}

static KernelLocalInstance local;
static Instance *instance;
static GuestMemory guest;
static MmSpace space;

static void setup(void) {
    guest_calls_init();
    static DirFs bin;
    static KernelTmpFs tmp;
    CHECK_EQ(dir_fs_init(&bin, "/usr/bin", NULL), 0);
    CHECK(kernel_files_mount(&files, "/", &dir_fs_ops, &bin, dir_fs_root(&bin), 0) != NULL);
    CHECK_EQ(kernel_tmpfs_init(&tmp), 0);
    CHECK(kernel_files_mount(&files, "/tmp", &kernel_tmpfs_ops, &tmp, (KernelFsNode){0}, 0) != NULL);

    KernelInstanceShared *shared =
        mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) abort();
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    instance = &local.instance;
    local.processes.self = kernel_ptable_add_process(&local.processes, 0, 0, SIGCHLD, getpid(), getpid(), "test");
    instance->hold_handle = hold;
    instance->fetch_handle = fetch;
    instance->release_handle = drop;

    guest = (GuestMemory){.page_size = 4096, .objects = instance->objects};
    space = (MmSpace){.memory = &guest, .low = UINT64_C(0x300000000000), .high = UINT64_C(0x310000000000),
                      .host = &mappings};
}

// ---- Loading ------------------------------------------------------------------------------------

typedef struct {
    uint64_t base, span;
    KernelObjectId object;
} Loaded;

// Loads guest file `path` as a loader does, through `with` (NULL: no instance), and checks that the
// memory holds its segments, each from the start of its first file page, with zeros elsewhere.
static Loaded load(const char *path, Instance *with, int change_after_read) {
    KernelFileBytes bytes;
    GuestFileDescription *file = NULL;
    Loaded loaded = {0};
    CHECK_EQ(kernel_files_load(&files, path, &bytes, &file), 0);
    if (!file) return loaded;
    if (change_after_read) {
        int64_t fd = open_path(path, KOPEN_WRONLY, 0);
        CHECK(fd >= 0);
        uint64_t byte = guest_alloc(1);
        *(unsigned char *)host(byte) = 0x7f;
        CHECK_EQ(call(GUEST_PWRITE, (uint64_t)fd, byte, 1, 0, 0), 1);
        close_fd(fd);
    }
    ElfImage plan = {0};
    CHECK(elf_plan_executable(bytes.data, bytes.size, GUEST_X86_64, &plan) == NULL);
    uint64_t low, high;
    CHECK_EQ(kernel_image_span(&plan, guest.page_size, &low, &high), 0);
    int64_t base = mm_place(&space, 0, high - low, RW, 0);
    CHECK(base > 0);
    KernelImageFile image = {.bytes = &bytes, .file = file};
    CHECK_EQ(kernel_image_fill(&space, with, &image, &plan, (uint64_t)base), 0);
    const unsigned char *memory = (const unsigned char *)(uintptr_t)base;
    uint64_t at = 0;
    for (size_t i = 0; i < plan.region_count; ++i) {
        // From the start of the file page the segment begins on, as Linux maps it.
        uint64_t address = plan.regions[i].start.value, offset = plan.file_segments[i].offset;
        uint64_t filled = plan.file_segments[i].size, lead = address & (guest.page_size - 1);
        if (filled && (offset & (guest.page_size - 1)) == lead) address -= lead, offset -= lead, filled += lead;
        uint64_t start = address - low;
        for (; at < start; ++at) CHECK_EQ(memory[at], 0);
        CHECK_EQ(memcmp(memory + start, bytes.data + offset, (size_t)filled), 0);
        at = start + filled;
    }
    for (; at < high - low; ++at) CHECK_EQ(memory[at], 0);
    size_t index;
    CHECK(mm_find_region(&guest, (uint64_t)base, &index));
    loaded = (Loaded){.base = (uint64_t)base, .span = high - low, .object = guest.regions[index].object};
    elf_plan_destroy(&plan);
    kernel_file_bytes_release(&bytes);
    guest_file_release(file);
    return loaded;
}

static unsigned kind_of(KernelObjectId object) {
    KernelObjectKey key = {0};
    return kernel_object_key(instance->objects, object, &key) ? KERNEL_OBJECT_NONE : key.kind;
}

static void copy_file(const char *from, const char *to) {
    KernelFileBytes bytes;
    CHECK_EQ(kernel_files_load(&files, from, &bytes, NULL), 0);
    int64_t fd = open_path(to, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, 0755);
    CHECK(fd >= 0);
    uint64_t buffer = guest_alloc(bytes.size);
    memcpy(host(buffer), bytes.data, bytes.size);
    CHECK_EQ(transfer(fd, buffer, bytes.size, 1), (int64_t)bytes.size);
    close_fd(fd);
    kernel_file_bytes_release(&bytes);
}

int main(void) {
    setup();

    // The first load copies the file once, and the broker holds the copy; the second maps it.
    Loaded first = load("/true", instance, 0);
    CHECK_EQ(views, 1);
    CHECK_EQ(holds, 1);
    CHECK_EQ(kind_of(first.object), KERNEL_OBJECT_IMAGE);
    Loaded second = load("/true", instance, 0);
    CHECK_EQ(views, 2);
    CHECK_EQ(holds, 1);
    CHECK(kernel_object_same(first.object, second.object));

    // Once nothing maps it, the image stays for the next process of the program.
    CHECK_EQ(mm_unmap(&space, first.base, first.span), 0);
    CHECK(kernel_object_live(instance->objects, second.object));
    CHECK_EQ(mm_unmap(&space, second.base, second.span), 0);
    CHECK(!kernel_object_live(instance->objects, second.object));
    Loaded third = load("/true", instance, 0);
    CHECK_EQ(views, 3);
    CHECK_EQ(holds, 1);
    CHECK_EQ(releases, 0);
    CHECK_EQ(kind_of(third.object), KERNEL_OBJECT_IMAGE);

    // A file written a moment ago may be written again within its clock's tick, unseen: its copy
    // is the process's alone.
    copy_file("/true", "/tmp/true");
    Loaded fresh = load("/tmp/true", instance, 0);
    CHECK_EQ(views, 4);
    CHECK_EQ(holds, 1);
    CHECK(!kernel_object_valid(fresh.object));

    // A file that changed since its bytes were read is copied, as before images were shared.
    Loaded changed = load("/tmp/true", instance, 1);
    CHECK_EQ(views, 4);
    CHECK(!kernel_object_valid(changed.object));

    // Without an instance, every load copies.
    Loaded alone = load("/true", NULL, 0);
    CHECK_EQ(views, 4);
    CHECK(!kernel_object_valid(alone.object));
    return check_result();
}
