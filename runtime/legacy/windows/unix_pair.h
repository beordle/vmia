#ifndef ELF_RUNTIME_WINDOWS_UNIX_PAIR_H
#define ELF_RUNTIME_WINDOWS_UNIX_PAIR_H

#include "../core/pipe.h"
#include "../core/socket.h"

enum { WINDOWS_UNIX_PAIR_HANDLES = 6 };

// Worker operations and resource callbacks enter with the guest FD table locked.

typedef struct {
    HANDLE handles[WINDOWS_UNIX_PAIR_HANDLES];
    unsigned side;
} WindowsUnixPairState;

typedef struct {
    HANDLE process, lease;
} WindowsUnixEscrow;

int windows_unix_pair_resource(GuestFdResource resource);
int windows_unix_packet_resource(GuestFdResource resource);
int windows_unix_pair_create(GuestFdTable *files, int type, unsigned flags, int fds[2]);
int64_t windows_unix_message(const GuestSockets *sockets, GuestFdResource resource, int writing,
                             uint64_t address, uint64_t flags, const KernelBlockHooks *hooks);
int64_t windows_unix_data(const GuestSockets *sockets, GuestFdResource resource, int writing,
                          const uint64_t args[6], const KernelBlockHooks *hooks);
int64_t windows_unix_packet_vectors(const GuestSockets *sockets, GuestFdResource resource,
                                    const GuestIOVec *vectors, size_t count, int writing,
                                    const KernelBlockHooks *hooks);
int windows_unix_pair_inherit(GuestFdResource resource, HANDLE child, BOOL inheritable,
                              WindowsUnixPairState *state);
int windows_unix_pair_restore(const WindowsUnixPairState *state, GuestFdResource *resource);
void windows_unix_close_pairs(GuestFdTable *files);
void windows_unix_reap_pairs(GuestFdTable *files, DWORD pid);

int windows_unix_escrow_inherit(WindowsUnixEscrow *state, int has_pair);
void windows_unix_escrow_restore(WindowsUnixEscrow state);
int windows_unix_escrow_run(HANDLE controller);

#endif
