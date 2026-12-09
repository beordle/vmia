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

#endif
