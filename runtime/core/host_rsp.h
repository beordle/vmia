#ifndef ELF_RUNTIME_CORE_HOST_RSP_H
#define ELF_RUNTIME_CORE_HOST_RSP_H

// The host's TCP transport of the GDB/LLDB remote serial protocol server (engine/shadow/gdb_rsp.c):
// one listening socket on 127.0.0.1 and at most one debugger connected to it.
// host/posix/gdb_rsp_host.c and host/win32/gdb_rsp_host.c implement it; a build that links
// gdb_rsp.c (section shadow-debug in sources.txt) links one through its host section.

#include <stddef.h>

// Listens on 127.0.0.1:port; says so on diagnostic_fd. 0, or -1 on an error.
int gdb_rsp_host_listen(int port, int diagnostic_fd);
// Non-zero while a debugger is connected.
int gdb_rsp_host_connected(void);
// Waits for a debugger. 0 once one is connected, -1 on an error.
int gdb_rsp_host_accept(void);
// One byte from the debugger. 0, or -1 when it went away.
int gdb_rsp_host_recv_byte(unsigned char *out);
// All of buf to the debugger. 0, or -1 when it went away.
int gdb_rsp_host_send_all(const void *buf, size_t len);
void gdb_rsp_host_close_client(void);
// In the child of a host fork: closes this process's copies of the socket and the connection,
// sending nothing.
void gdb_rsp_host_forget(void);
// Ends the process at the debugger's request.
_Noreturn void gdb_rsp_host_kill(void);

#endif
