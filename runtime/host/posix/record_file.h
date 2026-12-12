#ifndef VMIA_RECORD_FILE_H
#define VMIA_RECORD_FILE_H
#include "core/instance/record.h"

// Called by the launcher, before starting workers. Returns an errno.
int record_file_create(const char *path, unsigned full, unsigned tid, int *fd);
KernelRecording *record_file_map(int fd);
#endif
