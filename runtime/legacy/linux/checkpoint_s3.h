#ifndef VMIA_LINUX_CHECKPOINT_S3_H
#define VMIA_LINUX_CHECKPOINT_S3_H

#include "memory.h"
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>

#ifdef VMIA_S3
int linux_s3_open(const char *object, uint64_t *size);
int linux_s3_read(void *buffer, size_t size, uint64_t offset, bool page);
void linux_s3_disconnect(void);

enum { LINUX_S3_PAGE_RANGES = 4 };
typedef struct LinuxS3Ranges LinuxS3Ranges;
LinuxS3Ranges *linux_s3_ranges_open(void);
void linux_s3_ranges_close(LinuxS3Ranges *ranges);
int linux_s3_ranges_start(LinuxS3Ranges *ranges, unsigned slot, void *buffer, size_t size, uint64_t offset);
int linux_s3_ranges_progress(LinuxS3Ranges *ranges, unsigned *completed);
int linux_s3_ranges_wait(LinuxS3Ranges *ranges, int fd, int timeout);

int linux_s3_pager_prepare(size_t page, unsigned regions);
int linux_s3_pager_map(LinuxMemory *memory, GuestRegion region, uint64_t offset);
int linux_s3_pager_start(void (*on_error)(int));
#else
static inline int linux_s3_open(const char *object, uint64_t *size) {
    (void)object; (void)size; return -ENOTSUP;
}
static inline int linux_s3_read(void *buffer, size_t size, uint64_t offset, bool page) {
    (void)buffer; (void)size; (void)offset; (void)page; return -ENOTSUP;
}
static inline void linux_s3_disconnect(void) {}
static inline int linux_s3_pager_prepare(size_t page, unsigned regions) {
    (void)page; (void)regions; return -ENOTSUP;
}
static inline int linux_s3_pager_map(LinuxMemory *memory, GuestRegion region, uint64_t offset) {
    (void)memory; (void)region; (void)offset; return -ENOTSUP;
}
static inline int linux_s3_pager_start(void (*on_error)(int)) {
    (void)on_error; return -ENOTSUP;
}
#endif

#endif
