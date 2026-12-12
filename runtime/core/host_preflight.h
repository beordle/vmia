#ifndef VMIA_HOST_PREFLIGHT_H
#define VMIA_HOST_PREFLIGHT_H

#include "core/snapshot/lazy.h"

typedef enum { CASE_UNKNOWN, CASE_SENSITIVE, CASE_INSENSITIVE } DirectoryCase;
// The host only sees explicit command-line inputs. The source is valid during visit.
int preflight_read_file(const char *path, int (*visit)(const SnapshotSource *, void *), void *context);
int preflight_directory(const char *path, DirectoryCase *behavior);

#endif
