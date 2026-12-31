#ifndef VMIA_SNAPSHOT_FORMAT_H
#define VMIA_SNAPSHOT_FORMAT_H

#include "snapshot.h"

// What a REGION maps, a u8 after the fields every region has (a record that ends before it, as
// every region record of older builds does, is REGION_MEMORY). Numbers are never reused.
enum {
    REGION_MEMORY = 0,    // memory whose pages the PAGES sections after it hold; nothing follows
    REGION_TMPFS_FILE = 1, // a shared mapping of a tmpfs file: the mount's name, the inode, the offset
    REGION_PATH_FILE = 2,  // a shared mapping reopened from the same regular file by guest path
    REGION_RO_FILE = 4,    // clean read-only private file mapping (e.g. dyld_shared_cache): guest path + offset
    REGION_RO_FILE_REBASED = 5, // read-only dyld_shared_cache segment with v5 slide rebase on restore
    REGION_RW_FILE_REBASED = 6, // writable dyld_shared_cache segment rebased on restore + dirty-page delta
    REGION_PERSONALITY_OBJECT = 7,  // a shared object of the personality (SNAPSHOT_PERSONALITY_OBJECTS)
    REGION_GPU_BACKING = 8,     // shared Virtio-GPU GEM/dma-buf backing (rebound via kernel_gpu_restore_backing)
};

int snapshot_section_supported(uint32_t type, uint32_t flags);
// Preflight retains only the prefixes needed to identify named session files.
int snapshot_session_read_metadata(const struct SnapshotSource *source, SnapshotSessionSource *out);
// Only where its members are: the objects are not read.
int snapshot_session_read_members(const struct SnapshotSource *source, SnapshotSessionSource *out);

#endif
