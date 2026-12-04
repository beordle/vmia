#ifndef ELF_RUNTIME_SOCKET_H
#define ELF_RUNTIME_SOCKET_H

#include "guest.h"

enum GuestLocalOperation { GUEST_LOCAL_BIND, GUEST_LOCAL_CONNECT, GUEST_LOCAL_NAME };
enum { GUEST_UNIX_PATH = 108 };

typedef struct {
    uint64_t name;
    uint32_t name_length, padding;
    uint64_t vectors, vector_count, control, control_length;
    uint32_t flags, end_padding;
} GuestSocketMessage;

_Static_assert(sizeof(GuestSocketMessage) == 56, "Linux socket message ABI");

typedef struct { uint64_t length; int32_t level, type; } GuestSocketControl;
_Static_assert(sizeof(GuestSocketControl) == 16, "Linux socket control ABI");

typedef struct {
    GuestMemory *memory;
    GuestFdTable *files;
    // Called with the guest memory and FD tables held. Blocking operations lease
    // the open socket and stage data before dropping these locks.
    void (*unlock)(void);
    void (*lock)(void);
    // Resolve pathname operations in the current instance.
    int (*local_path)(enum GuestLocalOperation op, int socket, const char *path, char *name);
} GuestSockets;

int guest_socket_resource(GuestFdResource resource);
int guest_socket_is_local(GuestFdResource resource);
uintptr_t guest_socket_handle(GuestFdResource resource);
int guest_socket_passcred(GuestFdResource resource);
int guest_socket_import(const GuestSockets *sockets, uintptr_t handle, unsigned flags);
#ifdef _WIN32
size_t guest_socket_fork_bytes(void);
int guest_socket_fork_save(GuestFdResource resource, uint32_t child, void *data);
int guest_socket_fork_restore(const void *data, GuestFdResource *resource);
#endif
int guest_socket_fcntl(GuestFdResource resource, unsigned command, uint64_t value);
uint32_t guest_socket_poll(GuestFdResource resource, uint32_t events);
short guest_socket_connect_events(GuestFdResource resource);
int guest_socket_connect_timeout(GuestFdResource resource);
int guest_socket_uses_proxy(GuestFdResource resource);
int64_t guest_socket_rw(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                        size_t size, int writing);
int64_t guest_socket_writev(const GuestSockets *sockets, GuestFdResource resource,
                            const GuestIOVec *vectors, size_t count);
int64_t guest_socket_readv(const GuestSockets *sockets, GuestFdResource resource,
                           const GuestIOVec *vectors, size_t count);
int64_t guest_socket_operation(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]);

#endif
