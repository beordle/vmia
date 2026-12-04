#ifndef ELF_RUNTIME_DARWIN_UNIX_MESSAGE_H
#define ELF_RUNTIME_DARWIN_UNIX_MESSAGE_H

#include "../../core/socket.h"

int64_t darwin_unix_message(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]);

#endif
