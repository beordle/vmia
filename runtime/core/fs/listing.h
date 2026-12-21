#ifndef ELF_RUNTIME_CORE_FS_LISTING_H
#define ELF_RUNTIME_CORE_FS_LISTING_H

// A host directory's listing as getdents64 and lseek show it to the guest, the part every host
// shares (refactor/18-path-resolution.md, "列目录"). core/ owns the listing: a batch buffer of
// linux_dirent64 records the host filled, the position the guest is at (d_off, what telldir and
// lseek(fd, 0, SEEK_CUR) say), seeking and rewinding, and handing whole records to the guest's
// buffer however small it is. A host provides one primitive that reads the next batch of entries
// and one that moves its own listing to a position:
//
//   Linux    getdents64 into the batch, as it is (the records are already Linux's, d_off the
//            host file system's cookies), and lseek on the directory's descriptor
//   macOS    readdir records, with telldir's cookie as d_off, and seekdir
//   Windows  NtQueryDirectoryFile batches (FileIdBothDirectoryInformation), "." and ".." and
//            then the host's entries numbered from 1 as d_off; a seek restarts the query and
//            skips as many
//
// d_off of a record is the cookie of the position after it: seeking there continues with the
// next record, as on Linux. Cookie 0 is the start.

#include "core/fd/owner.h"
#include "core/fs/fs.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    // Reads the next entries of the directory into `buffer` (`cap` bytes) as linux_dirent64
    // records (kernel_dirent64, core/fs/kernfs.h), whole records only; an entry that does not fit
    // waits for the next read. Returns the bytes written, 0 at the end, or a negative Linux errno
    // (-LINUX_EINVAL when not even one record fits).
    int64_t (*read)(void *object, void *buffer, size_t cap);
    // Moves the listing to `cookie`, a d_off this listing gave out, or 0 for its start.
    int (*seek)(void *object, int64_t cookie);
    // Optional, for a host directory (core/fs/hostfs.h): the metadata block of entry `name` of the
    // directory, or of the directory itself for "" (1 with *out, 0 when it has none, or a negative
    // errno). Where the directory's block says KERNEL_OWNER_DIR_NONLITERAL, a regular file's
    // record gives its d_type (a marker file's DT_FIFO or DT_SOCK); elsewhere the host's d_type
    // stands, and no record is read.
    int (*record)(void *object, const char *name, KernelOwner *out);
    // Optional: the host's own position in the directory, as a cookie, where it is the open file
    // description's that every process holding it moves (Linux: the descriptor's offset, which a
    // fork and SCM_RIGHTS share through the host). With it the listing reads no further ahead than
    // the guest asks, so that the host's position stays the guest's, and asks it where it is.
    int64_t (*tell)(void *object);
} KernelListingSource;

enum { KERNEL_LISTING_BATCH = 8192, KERNEL_LISTING_ONESHOT = 2 * KERNEL_LISTING_BATCH };

typedef struct {
    unsigned char *batch; // KERNEL_LISTING_BATCH bytes, at the first read
    size_t length;        // bytes of records in batch
    size_t cursor;        // the first record not given out yet
    int64_t position;     // d_off of the last record given out; 0 at the start
    int8_t nonliteral;    // the directory's KERNEL_OWNER_DIR_NONLITERAL: 0 not asked yet, 1 no, 2 yes
} KernelListing;

// getdents64: whole records, as many as fit in `buffer`, from the batch and else from the host.
// Returns bytes, 0 at the end, or a negative errno (-LINUX_EINVAL when the first does not fit).
int64_t kernel_listing_read(KernelListing *listing, const KernelListingSource *source, void *object, void *buffer,
                            size_t cap);
// lseek on the directory: SEEK_SET to a cookie, SEEK_CUR relative to the position (0: telldir).
// Returns the new position or a negative errno.
int64_t kernel_listing_seek(KernelListing *listing, const KernelListingSource *source, void *object, int64_t offset,
                            int whence);
void kernel_listing_release(KernelListing *listing);

// Every name in directory `dir`, from list_small when the full result fits, else the directory opened
// (KernelFsOps.open of "" with O_DIRECTORY) and read to its end with getdents, "." and ".." left
// out. `each` is given each name with its d_ino and d_type; a nonzero return stops the listing and
// is what this returns. Returns 0, or a negative errno from the file system.
int kernel_fs_list(const KernelFsOps *ops, void *fs, KernelFsNode dir,
                   int (*each)(void *context, const char *name, uint64_t ino, uint8_t type), void *context);
// The same for `directory`, an open directory, read from where it is.
int kernel_fs_list_open(const GuestFdResource *directory,
                        int (*each)(void *context, const char *name, uint64_t ino, uint8_t type), void *context);

#endif
