#ifndef ELF_RUNTIME_HOST_INSTANCE_LIMITS_H
#define ELF_RUNTIME_HOST_INSTANCE_LIMITS_H

// What this host gives the instance's shared pools (core/instance/instance_limits.h): the most
// they may hold. The instance's memory is shared memory that the host commits a page of when it is
// first touched (Linux and macOS: an anonymous MAP_SHARED mapping; Windows: a section, committed
// as it is used), so a pool's size costs only what is put in it: these are Linux-sized.

// Pipe buffers of the whole instance (core/event/shared_pipe.h): 2048 full pipes of 64 KiB.
#define HOST_PIPE_POOL_BYTES (128u << 20)
// AF_UNIX bytes in flight, in 1 KiB chunks: 16 MiB; the loopback TCP's: 64 MiB.
#define HOST_UNIX_CHUNKS 16384u
#define HOST_INET_CHUNKS 65536u
// Cross-process objects and decoupled subsystem pools (demand-paged shared memory).
#define HOST_PID_SLOTS 4096
#define HOST_PROC_WATCHES 4096
#define HOST_CHANNELS 16384
#define HOST_CHANNEL_SLOTS 4096
// A Mach transaction can carry a batch of surface rights and out-of-line data.
#define HOST_CHANNEL_OBJECTS 64
#define HOST_WAKE_DOORBELLS 4096
// Linux has no instance-wide count of open files short of fs.file-max. Wine's server keeps a memfd
// for each section a client maps and sends it with SCM_RIGHTS, several thousand at once under
// Chromium, each a shared tmpfs description, an object and a hold for each process that has it,
// and a right while it is in flight (refactor/14-unix-sockets.md, "Capacities").
#define HOST_OBJECTS 65536
#define HOST_OBJECT_HOLDS 262144
#define HOST_UNIX_RIGHTS 65536
#define HOST_PIPE_ENDS 4096
#define HOST_PIPES 2048
#define HOST_EVENTS 4096
#define HOST_TMPFS_DESCRIPTIONS 65536
#define HOST_INET_SOCKETS 1024
#define HOST_BROKER_SOCKETS 1024
#define HOST_PTY_ENDS 256
#define HOST_NETLINK_SOCKETS 128

// The index of the shadow engine's shared translations (core/instance/code_share.h).
#define HOST_CODE_SHARE_BYTES (256u << 20)

#endif
