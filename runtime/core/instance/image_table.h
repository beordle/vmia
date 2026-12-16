#ifndef ELF_RUNTIME_CORE_INSTANCE_IMAGE_TABLE_H
#define ELF_RUNTIME_CORE_INSTANCE_IMAGE_TABLE_H

// The instance's table of shared program images: the data the instance's shared memory holds
// (core/instance/instance.h). What it means, and the code that keeps it, are core/task/image.h's.

#include <stdatomic.h>
#include <stdint.h>

enum {
    // Images the table holds at once.
    KERNEL_IMAGES = 64,
    KERNEL_DARWIN_SIGNERS = 32,
};

// What an image is: its file's identity and its layout. Equal keys, equal bytes.
typedef struct {
    uint64_t dev, ino, size;
    int64_t mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
    uint64_t page_size, span;
} KernelImageKey;

typedef struct {
    uint32_t valid;
    uint32_t verified_ok;
    uint32_t apple_platform;
    uint32_t reserved;
    KernelImageKey key;
    uint8_t signer[32];
    uint8_t cdhash[20];
    char identifier[128];
} KernelDarwinSignerSlot;

typedef struct {
    uint32_t used;
    uint32_t generation; // bumped each time the slot is used again: the image object's key has it
    int64_t handle;      // the broker's hold of the host memory object (Instance.hold_handle)
    uint64_t last_use;   // KernelImageTable.clock when a process last mapped it
    // Whether the key names the file in every instance, not this one's alone: the file is a host
    // file, whose stat is the host's (a tmpfs's or an image file system's inode numbers are the
    // instance's). Persisted translations of the image's code need it
    // (refactor/30-persistent-translations.md).
    uint32_t persistent;
    // The image has no memory object: the processes map its file's pages themselves
    // (kernel_image_fill's direct way), and the slot only names the image (its object, its key).
    uint32_t direct;
    KernelImageKey key;
} KernelImageSlot;

// In the instance's shared memory (core/instance/instance.h); zeroed is empty. Host state: no
// snapshot saves it.
typedef struct KernelImageTable {
    _Atomic uint32_t lock; // kernel_ptable_lock_word
    uint32_t reserved;
    uint64_t clock;
    KernelImageSlot slots[KERNEL_IMAGES];
    uint32_t darwin_signer_next;
    KernelDarwinSignerSlot darwin_signers[KERNEL_DARWIN_SIGNERS];
} KernelImageTable;

#endif
