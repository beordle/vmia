#ifndef ELF_RUNTIME_HOST_INSTANCE_LIMITS_H
#define ELF_RUNTIME_HOST_INSTANCE_LIMITS_H

// What the WebAssembly host gives the instance's shared pools (core/instance/instance_limits.h).
// The instance's memory is part of the module's linear memory, which only grows: a browser counts
// all of it against the page (iOS ends a page whose memory passes a few hundred megabytes), and a
// wasm32 module has 4 GiB for everything, guest address spaces included. So the pools are sized
// for one person's shell, not for a server: a pool that is full fails as Linux's does when its
// own resource runs out (ENOBUFS, a pipe write that waits).

// Pipe buffers of the whole instance: 16 MiB logical capacity (256 full pipes of 64 KiB),
// allocated dynamically in 64 KiB chunks on first write so idle/light guests pay 0 bytes.
#define HOST_PIPE_POOL_BYTES (16u << 20)
#define HOST_PIPE_POOL_DYNAMIC 1
// AF_UNIX bytes in flight, in 1 KiB chunks: 2 MiB; the loopback TCP's: 2 MiB.
#define HOST_UNIX_CHUNKS 2048u
#define HOST_INET_CHUNKS 2048u
// No shadow engine here: its index of shared translations is never used.
#define HOST_CODE_SHARE_BYTES 64u

// Process table & cross-process transfer blocks: 256 concurrent process slots (matches
// snapshots captured by prior Wasm builds). Wasm is single-host-process so transfers are unused.
#define HOST_PID_SLOTS 256
#define HOST_QUEUED_SIGNALS 256
#define HOST_TRANSFER_BLOCK 256u
#define HOST_WAKE_DOORBELLS 512

// FUSE / Mach message channels: 8 in-flight 132 KiB slots = ~1 MiB.
#define HOST_CHANNELS 16
#define HOST_CHANNEL_SLOTS 8
#define HOST_FUSE_FILES 16

// Shared socket, pty, netlink, and lock tables sized for a single browser instance.
// Keep fd/object/unix endpoint counts at full desktop capacity (1024/4096) so multi-process
// Wine/Electron snapshots with hundreds of open pipes, eventfds, and AF_UNIX sockets never hit ENFILE.
#define HOST_INET_SOCKETS 256
#define HOST_BROKER_SOCKETS 256
#define HOST_PTY_ENDS 32
#define HOST_NETLINK_SOCKETS 32
#define HOST_INSTANCE_FILE_LOCKS 512
#define HOST_INSTANCE_POSIX_LOCK_WAITERS 256
#define HOST_INSTANCE_EPOLL_WAITERS 256
#define HOST_SHARED_FUTEX_WAITERS 512

// Android Binder: minimal placeholder on Wasm (unused by Linux ELF guests).
#define HOST_BINDER_PROCS 4
#define HOST_BINDER_NODES 16
#define HOST_BINDER_REFS 16
#define HOST_BINDER_EVENTS 16
#define HOST_BINDER_TRANSACTIONS 4
#define HOST_BINDER_PAYLOAD 4096u
#define HOST_BINDER_FDS 8
#define HOST_BINDER_THREADS 8
#define HOST_BINDER_TRACE_EVENTS 16

// System V IPC: sized for X11/MIT-SHM & Wine (~1.5 MiB vs 25 MiB desktop default).
#define HOST_SYSV_MSGMNI 32
#define HOST_SYSV_SEMMNI 64
#define HOST_SYSV_SHMMNI 128
#define HOST_SYSV_SEMS 256
#define HOST_SYSV_UNDO_VALUES 128
#define HOST_SYSV_UNDOS 64
#define HOST_SYSV_MESSAGES 64
#define HOST_SYSV_UNITS 256
#define HOST_SYSV_WAITERS 64
#define HOST_SYSV_WAKES 64

#endif
