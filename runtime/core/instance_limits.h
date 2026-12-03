#ifndef ELF_RUNTIME_CORE_INSTANCE_LIMITS_H
#define ELF_RUNTIME_CORE_INSTANCE_LIMITS_H

// The fixed capacities of the instance's shared state (core/instance.h, KernelInstanceShared):
// every table in it is a fixed array, so that the struct holds no pointers and maps at any
// address in any process. Each limit, when reached, fails with the errno Linux gives when the
// matching resource of its own runs out (refactor/12-fuse.md, "Capacities").

enum {
    // Message channels (core/channel.h), one per FUSE connection: opening /dev/fuse beyond this
    // fails with ENFILE (the system's table of open files is full).
    KERNEL_CHANNELS = 16,
    // Messages in flight across all channels. A caller waits for a free one (Linux's requests
    // wait for the connection's background slots too); never an error.
    KERNEL_CHANNEL_SLOTS = 64,
    // Processes holding one channel's receiving end (/dev/fuse descriptions, which fork passes on):
    // ENFILE beyond.
    KERNEL_CHANNEL_HOLDERS = 16,
    // Processes waiting for a free message slot at one time; more wait by yielding.
    KERNEL_CHANNEL_SLOT_WAITERS = 16,
    // The largest message: 128 KiB of data and 4 KiB of headers and names. FUSE negotiates
    // max_write and max_read to the data part (Linux's default of 32 pages).
    KERNEL_CHANNEL_DATA = 128 * 1024,
    KERNEL_CHANNEL_PAYLOAD = KERNEL_CHANNEL_DATA + 4096,
    // Bytes a channel's user (core/fs/fuse/conn.h) keeps with it in shared memory.
    KERNEL_CHANNEL_USER = 1024,
    // FUSE open files (fh, offset, holders) shared by the processes that hold them: ENFILE beyond.
    KERNEL_FUSE_FILES = 256,
    // Processes holding one FUSE open file (fork passes it on): beyond, the fork child's
    // descriptors of it are closed (KernelFileOps.after_fork fails with ENFILE).
    KERNEL_FUSE_FILE_HOLDERS = 8,
    // Passthrough backing files of one FUSE connection: ENOMEM beyond, as Linux's id allocator.
    KERNEL_FUSE_BACKING = 16,
    // Mounts made at run time (mount(2)) in the instance's mount namespace: ENOSPC beyond, as
    // Linux's fs.mount-max.
    KERNEL_RUNTIME_MOUNTS = 8,
};

#endif
