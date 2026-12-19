// The snapshot seeds of tests/fuzz (seeds.py runs it): snapshots that core's own writer
// (kernel_snapshot_save) takes of a process of the restore harness's world (restore_world.h), so
// that each restores whole there and the fuzzer's mutations reach every section a restore reads.
//
//   make_snapshots DIR
//
// writes DIR/plain.snap (memory in raw pages), DIR/lz4.snap (the same with its pages compressed,
// SNAPSHOT_PAGES_COMPRESSED), and DIR/session.snap (a session envelope of two members,
// snapshot_session_write). The process has a mapping of data and code, a stack, two threads with
// their registers, signal dispositions and a pending signal, and files: a tmpfs file it wrote and
// holds open at an offset, a directory, both on descriptors, which the tmpfs section holds.

#include "restore_world.h"

#include "abi/isa_policy.h"
#include "abi/x86_64/context.h"
#include "core/fd/sys_file.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/snapshot/lazy.h"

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

static int take(SnapshotBuffer *out, int compress, SnapshotMemberRole role) {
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
                                   .isa = &isa, .threads = threads, .thread_count = 2, .compress_blocks = compress,
                                   .session_member = role};
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, out);
        int error = kernel_snapshot_save(&save, &writer);
        snapshot_writer_release(&writer);
        if (error) status = fail(save.message, error);
    }
    kernel_signal_queue_clear(&second.pending);
    world_end(&world);
    return status;
}

// A seed is only as good as how far it goes: each standalone snapshot must restore whole in the
// world the harness restores it in, from memory and through a source.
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
    for (int streamed = 0; streamed < 2; ++streamed) {
        World world;
        KernelSnapshotRestore restore;
        int error = world_start(&world);
        if (!error) {
            world_restore_init(&world, &restore);
            Exact exact = {snapshot->data, snapshot->size};
            SnapshotSource source = {.size = snapshot->size, .read = exact_read, .context = &exact};
            error = streamed ? kernel_snapshot_restore_source(&restore, &source)
                             : kernel_snapshot_restore(&restore, snapshot->data, snapshot->size);
            if (!error && world.thread_count != 2) error = -LINUX_EINVAL;
            if (error) fprintf(stderr, "make_snapshots: %s does not restore%s: %s (%d)\n", name,
                               streamed ? " through a source" : "", restore.message, error);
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
    SnapshotBuffer plain = {0}, lz4 = {0}, leader = {0}, peer = {0}, session = {0};
    int status = take(&plain, 0, SNAPSHOT_STANDALONE) || take(&lz4, 1, SNAPSHOT_STANDALONE) ||
                 take(&leader, 0, SNAPSHOT_SESSION_LEADER) || take(&peer, 1, SNAPSHOT_SESSION_PEER);
    if (!status) {
        // The member images whole, from their magic on: a leader (which holds the instance's tmpfs)
        // and a peer.
        SnapshotMember members[2] = {{WORLD_PID, {.data = leader.data, .size = leader.size}},
                                     {WORLD_PID + 1, {.data = peer.data, .size = peer.size}}};
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, &session);
        int error = snapshot_session_write(&writer, members, 2);
        snapshot_writer_release(&writer);
        if (error) status = fail("cannot write the session", error);
    }
    if (!status) status = check_restores("plain.snap", &plain) || check_restores("lz4.snap", &lz4);
    if (!status)
        status = write_file(argv[1], "plain.snap", plain.data, plain.size) ||
                 write_file(argv[1], "lz4.snap", lz4.data, lz4.size) ||
                 write_file(argv[1], "session.snap", session.data, session.size);
    free(plain.data);
    free(lz4.data);
    free(leader.data);
    free(peer.data);
    free(session.data);
    return status;
}
