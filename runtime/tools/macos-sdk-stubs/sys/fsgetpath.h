// Declaration stubs of <sys/fsgetpath.h> (README.md): what the runtime uses, with the macOS SDK's
// prototypes.
#ifndef VMIA_STUB_SYS_FSGETPATH_H
#define VMIA_STUB_SYS_FSGETPATH_H

#include <sys/types.h>
#include <sys/_types/_fsid_t.h>
#include <stdint.h>

ssize_t fsgetpath(char *buf, size_t bufsize, fsid_t *fsid, uint64_t objid);

#endif
