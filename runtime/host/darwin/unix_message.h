#ifndef ELF_RUNTIME_DARWIN_UNIX_MESSAGE_H
#define ELF_RUNTIME_DARWIN_UNIX_MESSAGE_H

#include "core/net/socket.h"
#include <sys/types.h>

// Takes ownership of each received nonsocket descriptor.
typedef int (*DarwinUnixImport)(int fd, mode_t mode, GuestFdResource *resource);
int64_t darwin_unix_message(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6],
                            DarwinUnixImport import);

#endif
