// The snapshot seeds of tests/fuzz (seeds.py runs it): snapshots that core's own writer
// (kernel_snapshot_save) takes of a process of the restore harness's world (restore_world.h), so
// that each restores whole there and the fuzzer's mutations reach every section a restore reads.
//
//   make_snapshots DIR
//
// writes DIR/plain.snap (as a worker writes it: sections of 4 KiB and more packed, the cold memory in
// a pool of LZ4 groups), DIR/open.snap (the same with no section packed, so that mutations reach what
// is in them, and the pool in small groups of every kind: raw, LZ4, Zstandard and the same as an
// earlier one), and DIR/session.snap (a session envelope of two members, snapshot_session_write). The
// process has a mapping of data and code, a stack, two threads with their registers, signal
// dispositions and a pending signal, and files: a tmpfs file it wrote and holds open at an offset, a
// directory, both on descriptors, which the tmpfs section holds.

#include "restore_world.h"

#include "abi/isa_policy.h"
#include "abi/x86_64/context.h"
#include "core/fd/sys_file.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/snapshot/codec.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/pool.h"

#include <stdio.h>

static int write_file(const char *dir, const char *name, const void *data, size_t size) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *file = fopen(path, "wb");
    if (!file || fwrite(data, 1, size, file) != size || fclose(file)) {
        fprintf(stderr, "make_snapshots: cannot write %s\n", path);
        return 1;
    }
    return 0;
}

static int fail(const char *what, int error) {
    fprintf(stderr, "make_snapshots: %s (%d)\n", what, error);
    return 1;
}

// A file of the root tmpfs, written and left open at `offset`, on descriptor `fd`.
static int open_file(World *world, const char *path, uint64_t flags, const char *text, int64_t offset, int fd) {
    GuestFileDescription *file;
    int error = kernel_files_open(&world->files, path, flags, &file);
    if (error) return fail(path, error);
    const GuestFdResource *resource = guest_file_resource(file);
    if (text && resource->ops->write(resource->metadata, text, strlen(text), 0) != (int64_t)strlen(text))
        return fail("cannot write the file", -1);
    if (resource->ops->lseek && resource->ops->lseek(resource->metadata, offset, 0) != offset) // SEEK_SET
        return fail("cannot seek", -1);
    error = guest_fd_install_file(&world->table, fd, file, 0);
    return error < 0 ? fail("cannot install a descriptor", error) : 0;
}

// The process of the seeds: its memory, its files and its signal state. Its threads' registers
// in `regs`, their XSAVE areas in `xsave`.
static int populate(World *world, GuestContext regs[2], unsigned char (*xsave)[1024]) {
    enum { PAGE = 4096 };
    uint64_t data = WORLD_LOW + 0x10000, code = WORLD_LOW + 0x40000, stack = WORLD_HIGH - 0x20000;
    int error = mm_record_map(&world->memory, data, 4 * PAGE, GUEST_READ | GUEST_WRITE);
    if (!error) error = mm_record_map(&world->memory, code, 2 * PAGE, GUEST_READ | GUEST_EXEC);
    if (error) return fail("cannot record the mappings", error);
    world->memory.stack = (GuestRegion){.start = {stack}, .size = 0x10000, .permissions = GUEST_READ | GUEST_WRITE};
    unsigned char *bytes = world->bytes;
    for (int i = 0; i < 3 * PAGE; ++i) bytes[data - WORLD_LOW + i] = (unsigned char)(i * 7 + (i >> 9));
    memcpy(bytes + data - WORLD_LOW + 3 * PAGE, bytes + data - WORLD_LOW, PAGE); // the last page is the first again
    memset(bytes + code - WORLD_LOW, 0x90, 300); // nops; the page's rest is zero
    memcpy(bytes + stack - WORLD_LOW + 0xff00, "stack of the main thread", 24);
    // Two threads, told apart by their registers.
    for (int t = 0; t < 2; ++t) {
        regs[t] = (GuestContext){.xsave = xsave[t], .xsave_size = 1024, .xsave_features = 3};
        uint64_t *general = &regs[t].r8;
        for (int n = 0; n < 16; ++n) general[n] = UINT64_C(0x1000) * (uint64_t)(t + 1) + (uint64_t)n;
        regs[t].rip = code + 16 * (uint64_t)t;
        regs[t].rsp = stack + 0xff00 - 0x100 * (uint64_t)t;
        regs[t].rflags = 0x202;
        memset(xsave[t], 0, 1024);
        for (int b = 160; b < 416; ++b) xsave[t][b] = (unsigned char)(b + t);
    }
    // A handler for SIGUSR1, SIGINT ignored, and a SIGUSR2 pending for the process.
    world->process.actions[9] = (LinuxSigAction){.handler = code + 64, .flags = 0x04000000, .restorer = code + 128};
    world->process.actions[1].handler = 1;
    LinuxSignalfdSiginfo info = {.ssi_signo = 12, .ssi_code = 0, .ssi_pid = WORLD_PID};
    (void)kernel_signal_queue_post(&world->process.shared_pending, &info);
    if (kernel_files_chdir(&world->files, "/")) return fail("cannot change directory", -1);
    if (open_file(world, "/notes", KOPEN_RDWR | KOPEN_CREAT, "first line\nsecond line\n", 6, 3) ||
        open_file(world, "/", KOPEN_RDONLY | KOPEN_DIRECTORY, NULL, 0, 4))
        return 1;
    return 0;
}

static unsigned char taken[WORLD_HIGH - WORLD_LOW]; // the memory of the process that was taken last

static int take(SnapshotBuffer *out, SnapshotMemberRole role) {
    World world;
    GuestContext regs[2];
    static _Alignas(64) unsigned char xsave[2][1024];
    int started = world_start(&world);
    int status = started ? fail("cannot start the world", started) : populate(&world, regs, xsave);
    KernelTask *tasks[2] = {&world.task, NULL};
    KernelTask second = {.process = &world.process};
    tasks[1] = &second;
    if (!status) {
        second.tid = kernel_ptable_add_thread(&world.local->processes, WORLD_PID, 0, 2);
        if (second.tid <= 0) status = fail("cannot add the second thread", second.tid);
    }
    if (!status) {
        GuestIsaPolicy isa;
        guest_isa_policy_init(&isa, &world.cpu, NULL, &world_translator);
        KernelSnapshotThread threads[2] = {{tasks[0], &regs[0], 0x7000, 0, 0}, {tasks[1], &regs[1], 0x7100, 0, 0x7200}};
        KernelSnapshotSave save = {.process = &world.process, .files = &world.files, .memory = &world.space,
                                   .brk_start = WORLD_LOW + 0x100000, .brk = WORLD_LOW + 0x100000, .cpu = &world.cpu,
                                   .isa = &isa, .threads = threads, .thread_count = 2,
                                   .session_member = role};
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, out);
        int error = kernel_snapshot_save(&save, &writer);
        snapshot_writer_release(&writer);
        if (error) status = fail(save.message, error);
        memcpy(taken, world.bytes, sizeof(taken));
    }
    kernel_signal_queue_clear(&second.pending);
    world_end(&world);
    return status;
}

// The bytes of a pool in groups of 4 KiB: the same as an earlier one, a run of one byte as a Zstandard frame,
// and of the others the first as it is, the rest in LZ4.
static int put_small_groups(SnapshotWriter *out, const SnapshotSource *bytes) {
    enum { SMALL = 4096, MOST = 64 };
    static unsigned char groups[MOST][SMALL], stored[MOST][SMALL];
    unsigned count = (unsigned)(bytes->size / SMALL), raw = 0;
    if (count > MOST) return fail("the pool is larger than was thought", (int)count);
    size_t size[MOST] = {0}, whole = 8 + (size_t)count * 4;
    uint32_t words[MOST];
    for (unsigned i = 0; i < count; ++i) {
        if (bytes->read(bytes->context, i * (uint64_t)SMALL, SMALL, groups[i])) return fail("cannot read the pool", (int)i);
        unsigned same = 0;
        while (same < i && ((words[same] >> 30) == SNAPSHOT_POOL_SAME || memcmp(groups[same], groups[i], SMALL))) ++same;
        if (same < i) {
            words[i] = (uint32_t)SNAPSHOT_POOL_SAME << 30 | same;
            continue;
        }
        unsigned codec = SNAPSHOT_CODEC_LZ4;
        if (!memcmp(groups[i], groups[i] + 1, SMALL - 1)) {
            // RFC 8878: the magic, a frame of one segment whose size is 256 and what the next two bytes say, and one
            // block, the last (1), a run (1 << 1) of SMALL bytes.
            const uint32_t block = 1 | 1 << 1 | SMALL << 3;
            const unsigned char frame[] = {0x28, 0xb5, 0x2f, 0xfd, 0x60, (SMALL - 256) & 255, (SMALL - 256) >> 8,
                                           block & 255, block >> 8 & 255, block >> 16, groups[i][0]};
            memcpy(stored[i], frame, size[i] = sizeof(frame));
            codec = SNAPSHOT_CODEC_ZSTD;
        } else if (!raw || snapshot_lz4_compress(groups[i], SMALL, stored[i], SMALL - 1, &size[i])) {
            memcpy(stored[i], groups[i], size[i] = SMALL);
            codec = SNAPSHOT_CODEC_RAW;
            raw = 1;
        }
        words[i] = (uint32_t)codec << 30 | (uint32_t)size[i];
        whole += size[i];
    }
    snapshot_section_header(out, SNAPSHOT_POOL, SNAPSHOT_REQUIRED, whole);
    for (unsigned i = 0; i < count + 2; ++i) {
        uint32_t word = i == 0 ? SMALL : i == 1 ? count : words[i - 2];
        const unsigned char le[4] = {word & 255, word >> 8 & 255, word >> 16 & 255, word >> 24};
        snapshot_section_chunk(out, le, sizeof(le));
    }
    for (unsigned i = 0; i < count; ++i) snapshot_section_chunk(out, stored[i], size[i]);
    return 0;
}

// `from` with nothing packed, and its pool in small groups.
static int open_up(const SnapshotBuffer *from, SnapshotBuffer *out) {
    SnapshotSource file;
    SnapshotMemorySource memory;
    snapshot_source_memory_init(&file, &memory, from->data, from->size);
    SnapshotReader stream, section;
    int error = snapshot_reader_init(&stream, from->data, from->size), more = 0;
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, out);
    uint32_t type, flags;
    while (!error && (more = snapshot_next(&stream, &type, &flags, &section)) > 0) {
        if (type == SNAPSHOT_POOL) {
            SnapshotPoolReader *pool;
            error = snapshot_pool_open(&file, (uint64_t)(section.data - from->data), section.size, &pool);
            if (!error) error = put_small_groups(&writer, snapshot_pool_source(pool));
            snapshot_pool_release(pool);
            continue;
        }
        unsigned char *owned;
        if (!(error = snapshot_unpack(flags, &section, &owned)))
            snapshot_section(&writer, type, flags & ~(uint32_t)SNAPSHOT_PACKED, section.data, section.size);
        free(owned);
    }
    if (!error) error = more;
    if (!error) error = snapshot_writer_finish(&writer);
    snapshot_writer_release(&writer);
    return error ? fail("cannot unpack the snapshot", error) : 0;
}

// A seed is only as good as how far it goes: each standalone snapshot must restore whole in the
// world the harness restores it in, from memory, through a source, and leaving its memory for later:
// two threads, and the memory it was taken of.
typedef struct {
    const unsigned char *data;
    size_t size;
} Exact;

static int exact_read(void *context, uint64_t offset, size_t length, void *out) {
    const Exact *exact = context;
    if (offset > exact->size || length > exact->size - offset) return -LINUX_EINVAL;
    memcpy(out, exact->data + offset, length);
    return 0;
}

static int check_restores(const char *name, const SnapshotBuffer *snapshot) {
    static const char *const ways[] = {"", " through a source", " with its memory left for later"};
    for (int way = 0; way < 3; ++way) {
        World world;
        KernelSnapshotRestore restore;
        int error = world_start(&world);
        if (!error) {
            world_restore_init(&world, &restore);
            Exact exact = {snapshot->data, snapshot->size};
            SnapshotSource source = {.size = snapshot->size, .read = exact_read, .context = &exact};
            SnapshotLazy lazy;
            if (way == 2) world_lazy_init(&world, &lazy, &restore);
            error = way ? kernel_snapshot_restore_source(&restore, &source)
                        : kernel_snapshot_restore(&restore, snapshot->data, snapshot->size);
            if (way == 2) {
                int left = snapshot_lazy_active(&lazy), drained = world_lazy_end(&world, &lazy, !error);
                if (!error) error = left ? drained : -LINUX_EINVAL; // nothing was left for later
            }
            if (!error && (world.thread_count != 2 || memcmp(world.bytes, taken, sizeof(taken)))) error = -LINUX_EINVAL;
            if (error) fprintf(stderr, "make_snapshots: %s does not restore%s: %s (%d)\n", name, ways[way],
                               restore.message, error);
            kernel_snapshot_restore_release(&restore);
        }
        world_end(&world);
        if (error) return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: make_snapshots DIR\n");
        return 2;
    }
    // The images of a session: a leader (which holds the instance's tmpfs) and a peer.
    SnapshotBuffer plain = {0}, open = {0}, members[2] = {0}, session = {0};
    int status = take(&members[0], SNAPSHOT_SESSION_LEADER) || take(&members[1], SNAPSHOT_SESSION_PEER) ||
                 take(&plain, SNAPSHOT_STANDALONE) || open_up(&plain, &open);
    if (!status) {
        static const uint32_t pids[2] = {WORLD_PID, WORLD_PID + 1};
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, &session);
        int error = snapshot_session_write(&writer, pids, members, 2);
        snapshot_writer_release(&writer);
        if (error) status = fail("cannot write the session", error);
    }
    if (!status) status = check_restores("plain.snap", &plain) || check_restores("open.snap", &open);
    if (!status)
        status = write_file(argv[1], "plain.snap", plain.data, plain.size) ||
                 write_file(argv[1], "open.snap", open.data, open.size) ||
                 write_file(argv[1], "session.snap", session.data, session.size);
    free(plain.data);
    free(open.data);
    free(members[0].data);
    free(members[1].data);
    free(session.data);
    return status;
}
