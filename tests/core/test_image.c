// Program images an instance's processes share (core/task/image.c): the first load of a file copies
// it once into a host memory object that the broker holds, every later load maps that object
// copy-on-write; a file changed lately, or since its bytes were read, is copied for the process
// alone; without a broker that holds the images, every load copies.

#include "check.h"
#include "guest_calls.h"
#include "dir_fs.h"
#include "core/fs/imagefs.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/task/elf_format.h"
#include "core/task/image.h"
#include "core/task/elf_format.h"
#include "core/mm/mm.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <unistd.h>

enum { RW = GUEST_READ | GUEST_WRITE };

// ---- A host: mappings are the test's own, at the guest's addresses ---------------------------------
//
// As a worker's arena: the guest's addresses are a range the host reserved (SPACE_BYTES, where the
// host put it), mapped over and given back to the reservation. A range of the test's choosing
// would be one a sanitizer may hold for itself (ThreadSanitizer's shadow).

enum { SPACE_BYTES = 1 << 30 };

static int views; // private mappings of a host memory object: images shared

static int reserve(void *at, size_t size) {
    void *result = mmap(at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (at ? MAP_FIXED : 0), -1, 0);
    return result == MAP_FAILED || (at && result != at) ? -LINUX_ENOMEM : 0;
}

static int host_map(const MmSpace *space, uint64_t start, uint64_t size, unsigned access, unsigned flags,
                    const MmSource *source, uint64_t offset) {
    (void)space, (void)access;
    // Within the reservation: what the guest has there is mm's to know (MM_REPLACE).
    int map_flags = (flags & MM_SHARED ? MAP_SHARED : MAP_PRIVATE) | (source ? 0 : MAP_ANONYMOUS) | MAP_FIXED;
    void *want = (void *)(uintptr_t)start;
    void *result = mmap(want, (size_t)size, PROT_READ | PROT_WRITE, map_flags,
                        source ? (int)source->host_file : -1, (off_t)offset);
    if (result == MAP_FAILED) return -LINUX_ENOMEM;
    views += source != NULL;
    return 0;
}
static int host_unmap(const MmSpace *space, uint64_t start, uint64_t size) {
    (void)space;
    return reserve((void *)(uintptr_t)start, (size_t)size) ? -LINUX_EINVAL : 0;
}
static int host_protect(const MmSpace *space, uint64_t start, uint64_t size, unsigned access) {
    (void)space, (void)start, (void)size, (void)access;
    return 0;
}
static const MmHost mappings = {.map = host_map, .unmap = host_unmap, .protect = host_protect};
// A host that maps a file's pages wherever a page of it starts (MmHost.file_granule), as Linux.
static const MmHost page_mappings = {.map = host_map, .unmap = host_unmap, .protect = host_protect,
                                     .file_granule = 4096};
// A host that maps files only in granules of 64 KiB, as Windows.
static const MmHost granule_mappings = {.map = host_map, .unmap = host_unmap, .protect = host_protect,
                                        .file_granule = 65536};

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
// The machine of a host program the test loads (/usr/bin/true): x86-64 or AArch64, as the host is;
// a GuestMachine is the ELF header's e_machine.
static GuestMachine machine_of(const KernelFileBytes *bytes) {
    const unsigned char *data = bytes->data;
    return bytes->size > 19 ? (GuestMachine)(data[18] | data[19] << 8) : GUEST_ANY;
}

static const char *scratch_directory;
static Instance *instance;
static Instance copying; // the instance as a host without a broker that holds images sees it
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
    // A host directory of the test's own, where it writes a program as the host's file system
    // stamps it.
    static DirFs scratch;
    static char directory[] = "/tmp/test_image.XXXXXX";
    CHECK(mkdtemp(directory) != NULL);
    scratch_directory = directory;
    CHECK_EQ(dir_fs_init(&scratch, directory, NULL), 0);
    CHECK(kernel_files_mount(&files, "/scratch", &dir_fs_ops, &scratch, dir_fs_root(&scratch), 0) != NULL);

    KernelInstanceShared *shared =
        mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) abort();
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    instance = &local.instance;
    local.processes.self = kernel_ptable_add_process(&local.processes, 0, 0, SIGCHLD, getpid(), getpid(), "test");
    instance->hold_handle = hold;
    instance->fetch_handle = fetch;
    instance->release_handle = drop;
    copying = *instance;
    copying.hold_handle = NULL;

    guest = (GuestMemory){.page_size = 4096, .objects = instance->objects};
    void *arena = mmap(NULL, SPACE_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) abort();
    space = (MmSpace){.memory = &guest, .low = (uintptr_t)arena, .high = (uintptr_t)arena + SPACE_BYTES,
                      .use_window_arena = 1, .host = &mappings};
}

// ---- Loading ------------------------------------------------------------------------------------

typedef struct {
    uint64_t base, span;
    KernelObjectId object;
    // How long before its bytes were read the file last changed, and its clock's tick
    // (KernelFileOps.time_granularity).
    int64_t age, tick;
} Loaded;

static int64_t nanoseconds(KernelTimespec time) { return time.sec * 1000000000 + time.nsec; }

// Loads guest file `path` as a loader does, through `with` (NULL: no instance), and checks that the
// memory holds its segments, each from the start of its first file page, with zeros elsewhere: but
// on the rest of a segment's last page when the file's own pages are mapped (`direct`), which hold
// the file's next bytes there unless the segment's memory goes on (its bss), as Linux's loader
// leaves them.
static Loaded load_as(const char *path, Instance *with, int change_after_read, int direct) {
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
        CHECK_EQ(call(KFILE_PWRITE, (uint64_t)fd, byte, 1, 0, 0), 1);
        close_fd(fd);
    }
    ElfImage plan = {0};
    const char *elf_error = elf_plan_executable(bytes.data, bytes.size, machine_of(&bytes), &plan);
    CHECK(elf_error == NULL);
    if (elf_error) goto release;
    uint64_t low, high;
    int error = kernel_image_span(&plan, guest.page_size, &low, &high);
    CHECK_EQ(error, 0);
    if (error) goto release;
    int64_t base = mm_place(&space, 0, high - low, RW, 0);
    CHECK(base > 0);
    if (base <= 0) goto release;
    KernelImageFile image = {.bytes = &bytes, .file = file};
    error = kernel_image_fill(&space, with, &image, &plan, (uint64_t)base);
    CHECK_EQ(error, 0);
    if (error) {
        mm_unmap(&space, (uint64_t)base, high - low);
        goto release;
    }
    const unsigned char *memory = (const unsigned char *)(uintptr_t)base;
    uint64_t at = 0;
    for (size_t i = 0; i < plan.region_count; ++i) {
        // From the start of the file page the segment begins on, as Linux maps it.
        uint64_t address = plan.regions[i].start.value, offset = plan.file_segments[i].offset;
        uint64_t filled = plan.file_segments[i].size, lead = address & (guest.page_size - 1);
        if (filled && (offset & (guest.page_size - 1)) == lead) address -= lead, offset -= lead, filled += lead;
        uint64_t start = address - low;
        // Between segments: what the caller unmaps (kernel_image_load); a view shows other bytes there.
        if (direct) at = start;
        for (; at < start; ++at) CHECK_EQ(memory[at], 0);
        CHECK_EQ(memcmp(memory + start, bytes.data + offset, (size_t)filled), 0);
        at = start + filled;
        uint64_t mask = guest.page_size - 1;
        if (direct && filled && plan.regions[i].size <= plan.file_segments[i].size) at = (at + mask) & ~mask;
    }
    for (; at < high - low; ++at) CHECK_EQ(memory[at], 0);
    size_t index;
    int region_found = mm_find_region(&guest, (uint64_t)base, &index);
    CHECK(region_found);
    if (!region_found) goto release;
    int64_t changed = nanoseconds(bytes.status.ctime) > nanoseconds(bytes.status.mtime) ? nanoseconds(bytes.status.ctime)
                                                                                         : nanoseconds(bytes.status.mtime);
    const GuestFdResource *resource = guest_file_resource(file);
    loaded = (Loaded){.base = (uint64_t)base, .span = high - low, .object = guest_region_at(&guest, index)->object,
                      .age = bytes.read_ns - changed,
                      .tick = resource->ops->time_granularity ? resource->ops->time_granularity(resource->metadata) : -1};
release:
    elf_plan_destroy(&plan);
    kernel_file_bytes_release(&bytes);
    guest_file_release(file);
    return loaded;
}

static Loaded load(const char *path, Instance *with, int change_after_read) {
    return load_as(path, with, change_after_read, 0);
}

// Whether the host has the file's pages at `address`, not memory of its own (/proc/self/maps).
static int file_pages_at(uint64_t address) {
    FILE *maps = fopen("/proc/self/maps", "r");
    char line[512];
    int found = 0;
    while (maps && fgets(line, sizeof(line), maps)) {
        unsigned long start, end, inode;
        // A memfd (a host memory object) has an inode too: its name tells it from a file.
        if (sscanf(line, "%lx-%lx %*s %*x %*s %lu", &start, &end, &inode) == 3 && address >= start && address < end)
            found = inode != 0 && !strstr(line, "/memfd:");
    }
    if (maps) (void)fclose(maps);
    return found;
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

// Android 10 executables use an execute-only AArch64 text segment.
static void executable_only_segment(void) {
    enum { TEXT_OFFSET = 4096, TEXT_ADDRESS = 0x20000 };
    unsigned char bytes[TEXT_OFFSET + 4] = {0};
    ElfHeader header = {
        .ident = {0x7f, 'E', 'L', 'F', 2, 1, 1},
        .version = 1, .machine = GUEST_AARCH64, .type = ELF_DYN, .entry = TEXT_ADDRESS,
        .ehsize = sizeof(header), .phoff = sizeof(header), .phentsize = sizeof(ElfProgramHeader), .phnum = 2,
    };
    ElfProgramHeader segments[] = {
        {.type = PT_LOAD, .flags = GUEST_READ, .vaddr = 0x10000, .filesz = 256, .memsz = 256},
        {.type = PT_LOAD, .flags = GUEST_EXEC, .offset = TEXT_OFFSET, .vaddr = TEXT_ADDRESS,
         .filesz = 4, .memsz = 4, .align = 4096},
    };
    memcpy(bytes, &header, sizeof(header));
    memcpy(bytes + header.phoff, segments, sizeof(segments));
    ElfImage plan;
    const char *error = elf_plan_executable(bytes, sizeof(bytes), GUEST_AARCH64, &plan);
    CHECK(error == NULL);
    if (!error) CHECK_EQ(plan.regions[1].permissions, GUEST_READ | GUEST_EXEC);
    elf_plan_destroy(&plan);

    segments[1].flags |= GUEST_WRITE;
    memcpy(bytes + header.phoff, segments, sizeof(segments));
    CHECK(elf_plan_executable(bytes, sizeof(bytes), GUEST_AARCH64, &plan) != NULL);
    elf_plan_destroy(&plan);
}

int main(void) {
    executable_only_segment();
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

    // tmpfs stamps its files with the guest clock to the nanosecond: a file written a moment ago
    // is settled once its bytes are read.
    copy_file("/true", "/tmp/true");
    CHECK_EQ(load("/tmp/true", &copying, 0).tick, 1);
    Loaded fresh = load("/tmp/true", instance, 0);
    CHECK_EQ(views, 4);
    CHECK_EQ(holds, 2);
    CHECK_EQ(kind_of(fresh.object), KERNEL_OBJECT_IMAGE);

    // A file that changed since its bytes were read is copied, as before images were shared.
    Loaded changed = load("/tmp/true", instance, 1);
    CHECK_EQ(views, 4);
    CHECK(!kernel_object_valid(changed.object));

    // A host file written within its file system's tick of the read may be written again in the
    // same tick, unseen: its copy is the process's alone. Written by the host, so it is stamped
    // by the host's file system clock; whether the read came within that tick decides.
    char host_path[64];
    snprintf(host_path, sizeof(host_path), "%s/true", scratch_directory);
    KernelFileBytes original;
    CHECK_EQ(kernel_files_load(&files, "/true", &original, NULL), 0);
    FILE *copy = fopen(host_path, "wb");
    CHECK(copy && fwrite(original.data, 1, original.size, copy) == original.size);
    CHECK(!copy || fclose(copy) == 0);
    chmod(host_path, 0755);
    kernel_file_bytes_release(&original);
    int held = holds;
    Loaded host = load("/scratch/true", instance, 0);
    CHECK(host.tick != 0);
    int settled = host.age > (host.tick < 0 ? (int64_t)KERNEL_IMAGE_UNKNOWN_GRANULARITY_NS : host.tick);
    CHECK_EQ(holds, held + settled);
    CHECK_EQ(kernel_object_valid(host.object), settled);
    unlink(host_path);
    rmdir(scratch_directory);

    // A host that maps files page by page maps a host file's own pages: no copy, no memory object
    // for the broker to hold, and the image still named in the instance, a slot of its own (direct).
    space.host = &page_mappings;
    int before = views;
    held = holds;
    Loaded direct = load_as("/true", instance, 0, 1);
    CHECK(views > before);
    CHECK_EQ(holds, held);
    CHECK(file_pages_at(direct.base));
    CHECK_EQ(kind_of(direct.object), KERNEL_OBJECT_IMAGE);
    Loaded again = load_as("/true", instance, 0, 1);
    CHECK(kernel_object_same(direct.object, again.object));
    KernelImageKey key;
    int persistent = 0;
    KernelObjectKey name_key_unused;
    CHECK_EQ(kernel_object_key(instance->objects, direct.object, &name_key_unused), 0);
    CHECK_EQ(kernel_image_identity(instance, name_key_unused.key[0], name_key_unused.key[1], &key, &persistent), 0);
    CHECK_EQ(persistent, 1);
    // Once no process maps it (`third` still did, from the copy), it is not live.
    CHECK_EQ(mm_unmap(&space, third.base, third.span), 0);
    CHECK_EQ(mm_unmap(&space, direct.base, direct.span), 0);
    CHECK(kernel_object_live(instance->objects, again.object));
    CHECK_EQ(mm_unmap(&space, again.base, again.span), 0);
    CHECK(!kernel_object_live(instance->objects, again.object));
    // A tmpfs file has no host file's pages: its image is the instance's memory object, as before.
    held = holds;
    Loaded copied = load_as("/tmp/true", instance, 0, 0);
    CHECK(!file_pages_at(copied.base));
    CHECK_EQ(kind_of(copied.object), KERNEL_OBJECT_IMAGE);
    CHECK_EQ(holds, held + 1); // the broker holds the copy
    space.host = &mappings;

    // What a loader that maps memory itself asks (kernel_image_direct): a host file's own bytes from
    // 0, its length, and no name without an instance; none at all, host_file -1, once a segment's
    // bytes do not start where its address does on a page, though the file has bytes to map.
    {
        KernelFileBytes bytes;
        GuestFileDescription *file = NULL;
        CHECK_EQ(kernel_files_load(&files, "/true", &bytes, &file), 0);
        ElfImage plan = {0};
        CHECK(elf_plan_executable(bytes.data, bytes.size, machine_of(&bytes), &plan) == NULL);
        KernelImageFile image = {.bytes = &bytes, .file = file};
        KernelImageDirect found;
        CHECK_EQ(kernel_image_direct(&guest, NULL, &image, &plan, guest.page_size, &found), 0);
        CHECK(found.host_file >= 0);
        CHECK_EQ(found.at, 0);
        CHECK_EQ(found.size, bytes.size);
        CHECK(!kernel_object_valid(found.object));
        for (size_t i = 0; i < plan.region_count; ++i) {
            KernelImageSegment segment;
            kernel_image_segment(&plan, i, guest.page_size, &segment);
            CHECK_EQ(segment.address & (guest.page_size - 1), 0);
            CHECK_EQ(segment.end, plan.regions[i].start.value + plan.regions[i].size);
        }
        size_t moved = 0;
        while (!plan.file_segments[moved].size) ++moved;
        plan.file_segments[moved].offset += 8;
        CHECK_EQ(kernel_image_direct(&guest, NULL, &image, &plan, guest.page_size, &found), -LINUX_ENOTSUP);
        CHECK_EQ(found.host_file, -1);
        elf_plan_destroy(&plan);
        kernel_file_bytes_release(&bytes);
        guest_file_release(file);
    }

    // With 64 KiB host mapping granules, map the pack once from its file's start.
    // The writable segment is one page ahead of its file offset, so copy it into place.
    enum { DATA = 65536, PAGE = 4096, PAYLOAD = 16 };
    const ElfHeader header_elf = {
        .ident = "\177ELF\2\1\1", .type = ELF_DYN, .machine = GUEST_X86_64, .version = 1,
        .entry = 512, .phoff = sizeof(ElfHeader), .ehsize = sizeof(ElfHeader),
        .phentsize = sizeof(ElfProgramHeader), .phnum = 2,
    };
    const ElfProgramHeader segments[] = {
        {.type = PT_LOAD, .flags = GUEST_READ | GUEST_EXEC, .filesz = PAGE, .memsz = PAGE, .align = PAGE},
        {.type = PT_LOAD, .flags = GUEST_READ | GUEST_WRITE, .offset = PAGE, .vaddr = 2 * PAGE,
         .filesz = PAYLOAD, .memsz = PAGE, .align = PAGE},
    };
    const size_t pack_size = 2 * DATA;
    unsigned char *pack = calloc(1, pack_size);
    CHECK(pack != NULL);
    if (!pack) return check_result();
    static const char name[] = "/program";
    memcpy(pack, "ELFROOT3", 8);
    uint64_t header[2] = {1, 24 + 40 + sizeof(name)};
    memcpy(pack + 8, header, sizeof(header));
    uint64_t record[3] = {24 + 40, DATA, PAGE + PAYLOAD};
    uint32_t record_mode[4] = {0100755, 0, 0, 0};
    memcpy(pack + 24, record, sizeof(record));
    memcpy(pack + 48, record_mode, sizeof(record_mode));
    memcpy(pack + 64, name, sizeof(name));
    memcpy(pack + DATA, &header_elf, sizeof(header_elf));
    memcpy(pack + DATA + sizeof(header_elf), segments, sizeof(segments));
    memset(pack + DATA + PAGE, 0x5a, PAYLOAD);
    char pack_path[64];
    snprintf(pack_path, sizeof(pack_path), "%s.pack", scratch_directory);
    int pack_fd = open(pack_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(pack_fd >= 0 && write(pack_fd, pack, pack_size) == (ssize_t)pack_size);
    free(pack);
    unlink(pack_path);
    const unsigned char *pack_view = mmap(NULL, pack_size, PROT_READ, MAP_SHARED, pack_fd, 0);
    static KernelImageFs image_fs;
    CHECK(pack_view != MAP_FAILED && kernel_imagefs_init(&image_fs, pack_view, pack_size) == 0);
    image_fs.host_file = pack_fd;
    CHECK(kernel_files_mount(&files, "/pack", kernel_indexfs_ops_of(&image_fs.index), &image_fs.index,
                             kernel_imagefs_root(&image_fs), KERNEL_MOUNT_READ_ONLY) != NULL);
    space.host = &granule_mappings;
    before = views;
    held = holds;
    Loaded packed = load_as("/pack/program", instance, 0, 1);
    CHECK_EQ(views, before + 1);
    CHECK_EQ(holds, held);
    CHECK(file_pages_at(packed.base));
    CHECK_EQ(kind_of(packed.object), KERNEL_OBJECT_IMAGE);
    CHECK_EQ(kernel_object_key(instance->objects, packed.object, &name_key_unused), 0);
    // Not a host file's identity: not kept for later instances.
    CHECK_EQ(kernel_image_identity(instance, name_key_unused.key[0], name_key_unused.key[1], &key, &persistent), 0);
    CHECK_EQ(persistent, 0);
    CHECK_EQ(mm_unmap(&space, packed.base, packed.span), 0);
    // Without the pack's handle, the file is copied.
    image_fs.host_file = -1;
    before = views;
    Loaded unmapped = load_as("/pack/program", instance, 0, 0);
    CHECK(!file_pages_at(unmapped.base));
    CHECK_EQ(views, before + 1); // the copy, mapped
    CHECK_EQ(mm_unmap(&space, unmapped.base, unmapped.span), 0);
    space.host = &mappings;

    // Without an instance, every load copies.
    int mapped = views;
    Loaded alone = load("/true", &copying, 0);
    CHECK_EQ(views, mapped);
    CHECK(!kernel_object_valid(alone.object));
    return check_result();
}
