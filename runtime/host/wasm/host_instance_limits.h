#ifndef ELF_RUNTIME_HOST_INSTANCE_LIMITS_H
#define ELF_RUNTIME_HOST_INSTANCE_LIMITS_H

// What the WebAssembly host gives the instance's shared pools (core/instance/instance_limits.h).
// The instance's memory is part of the module's linear memory, which only grows: a browser counts
// all of it against the page (iOS ends a page whose memory passes a few hundred megabytes), and a
// wasm32 module has 4 GiB for everything, guest address spaces included. So the pools are sized
// for one person's shell, not for a server: a pool that is full fails as Linux's does when its
// own resource runs out (ENOBUFS, a pipe write that waits).

// Pipe buffers of the whole instance: 256 full pipes of 64 KiB.
#define HOST_PIPE_POOL_BYTES (16u << 20)
// AF_UNIX bytes in flight, in 1 KiB chunks: 4 MiB; the loopback TCP's: 8 MiB.
#define HOST_UNIX_CHUNKS 4096u
#define HOST_INET_CHUNKS 8192u
// No shadow engine here: its index of shared translations is never used.
#define HOST_CODE_SHARE_BYTES 64u

// Process table & cross-process transfer blocks: 256 concurrent processes (desktop/Electron/Wine
// typically uses 10-40), cutting KernelPidTable + transfers from ~175 MiB to ~40 MiB.
#define HOST_PID_SLOTS 256
#define HOST_QUEUED_SIGNALS 256
#define HOST_TRANSFER_BLOCK (16u << 10)
#define HOST_WAKE_DOORBELLS 512

// FUSE / Mach message channels: 32 in-flight 132 KiB slots = 4 MiB (vs 132 MiB desktop default).
#define HOST_CHANNELS 128
#define HOST_CHANNEL_SLOTS 32
#define HOST_FUSE_FILES 64

// Android Binder: sized for light IPC (~2.1 MiB vs 78 MiB desktop default).
#define HOST_BINDER_PROCS 32
#define HOST_BINDER_NODES 256
#define HOST_BINDER_REFS 256
#define HOST_BINDER_EVENTS 128
#define HOST_BINDER_TRANSACTIONS 32
#define HOST_BINDER_PAYLOAD (64u << 10)
#define HOST_BINDER_FDS 32
#define HOST_BINDER_THREADS 64
#define HOST_BINDER_TRACE_EVENTS 256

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
