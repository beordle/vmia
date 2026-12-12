#ifndef ELF_RUNTIME_HOST_INSTANCE_LIMITS_H
#define ELF_RUNTIME_HOST_INSTANCE_LIMITS_H

// Compact instance shared-state capacities for ESP32-S3 (8 MiB Octal PSRAM).
// Keeps sizeof(KernelInstanceShared) under ~700 KiB (vs ~101 MiB on desktop/Wasm)
// so the entire instance, IR cache, and guest RAM fit comfortably inside 8 MiB.

// Pipe buffers: 64 pages = 256 KiB (minimum multiple of 64 pages required by shared_pipe.h).
#define HOST_PIPE_MAX_CAPACITY (64u << 10)
#define HOST_PIPE_POOL_BYTES (256u << 10)
// AF_UNIX and loopback TCP chunk pools (1 KiB chunks): 32 KiB each.
#define HOST_UNIX_CHUNKS 32u
#define HOST_INET_CHUNKS 32u
// No shadow engine shared code index.
#define HOST_CODE_SHARE_BYTES 64u
// 4 KiB chunk alignment for memory objects (matches ESP32_CHUNK_BYTES).
#define HOST_OBJECT_ALIGN 4096u

// FUSE / message channels.
#define HOST_CHANNELS 2
#define HOST_CHANNEL_SLOTS 2
#define HOST_CHANNEL_DATA 4096
#define HOST_FUSE_FILES 8

// Process table & IPC transfer blocks (power of two).
#define HOST_PID_SLOTS 32
#define HOST_QUEUED_SIGNALS 32
#define HOST_TRANSFER_BLOCK 4096

// Wake doorbells, AF_UNIX, objects, locks, epoll, futex.
#define HOST_WAKE_DOORBELLS 64
#define HOST_UNIX_ENDPOINTS 16
#define HOST_UNIX_MESSAGES 32
#define HOST_UNIX_RIGHTS 32
#define HOST_UNIX_HOLDS 32
#define HOST_UNIX_NAME_BUCKETS 16
#define HOST_OBJECTS 64
#define HOST_PIPE_ENDS 64
#define HOST_PIPES 32
#define HOST_EVENTS 32
#define HOST_OBJECT_HOLDS 128
#define HOST_INSTANCE_FILE_LOCKS 32
#define HOST_INSTANCE_POSIX_LOCK_WAITERS 16
#define HOST_INSTANCE_EPOLL_WATCHES 64
#define HOST_INSTANCE_EPOLL_WAITERS 16
#define HOST_SHARED_FUTEX_WAITERS 32

// tmpfs, PTYs, DNS, netlink, UDP DNS stand-in.
#define HOST_TMPFS_NODES 256
#define HOST_TMPFS_ENTRIES 256
#define HOST_TMPFS_DESCRIPTIONS 64
#define HOST_PTYS 2
#define HOST_PTY_ENDS 8
#define HOST_NETLINK_SOCKETS 8
#define HOST_INET_SOCKETS 32
#define HOST_BROKER_SOCKETS 32
#define HOST_DNS_CACHE_ENTRIES 32
#define HOST_DNS_CACHE_BLOCKS 64
#define HOST_DNS_MAP_SLOTS 64
#define HOST_UDP_DNS_SLOTS 2
#define HOST_DNS_MESSAGE_MAX 1500
#define HOST_UDEV_PACKETS 2
#define HOST_NETLINK_PACKETS 8

// SysV IPC compact pools.
#define HOST_SYSV_MSGMNI 16
#define HOST_SYSV_SEMMNI 16
#define HOST_SYSV_SHMMNI 16

// Compact execve() argument/env scratch buffer (64 KiB vs 2 MiB desktop; saves ~3.9 MiB peak PSRAM).
#define HOST_EXEC_ARG_BYTES (64u << 10)
#define HOST_SYSV_SEMS 64
#define HOST_SYSV_UNDO_VALUES 64
#define HOST_SYSV_UNDOS 16
#define HOST_SYSV_MESSAGES 32
#define HOST_SYSV_UNITS 64
#define HOST_SYSV_WAITERS 16
#define HOST_SYSV_WAKES 16

// Keep Binder's tables small on a host with 8 MiB of PSRAM.
#define HOST_BINDER_PROCS 4
#define HOST_BINDER_NODES 8
#define HOST_BINDER_REFS 16
#define HOST_BINDER_EVENTS 16
#define HOST_BINDER_TRANSACTIONS 2
#define HOST_BINDER_PAYLOAD (4 * 1024)
#define HOST_BINDER_FDS 4
#define HOST_BINDER_THREADS 8
#define HOST_BINDER_TRACE_EVENTS 64
#define HOST_ASHMEM_RANGES 16
#define HOST_TMPFS_MOUNTS 8
#define HOST_TMPFS_XATTRS 16
#define HOST_TMPFS_XATTR_BYTES 4096

#endif
