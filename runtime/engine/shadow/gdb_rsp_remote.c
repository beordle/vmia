// Registers the debugger's forced access to guest memory with the RSP server (gdb_rsp.c), so a
// build with a host can read a guarded page (PROT_NONE) and write a read-only one (its code,
// KUSER_SHARED_DATA) for the debugger. The access is ptrace's FOLL_FORCE path, core/task/remote.h,
// which needs a host; the engine itself, and the engine unit tests (tests/arch/*/engine_*.c) that
// link gdb_rsp.c without a host and run no debugger, leave it unset. This translation unit is in a
// section of its own (sources.txt [shadow-debug-host]) linked only by the targets that have a host,
// so those tests never pull in kernel_remote_read / kernel_remote_write.
//
// The registration runs before main through a constructor, as host/darwin's own setup does; the
// build links every unit, so the constructor is always present (it is never garbage-collected).
#include "core/task/remote.h"
#include "gdb_rsp.h"

__attribute__((constructor)) static void register_gdb_remote_access(void) {
    gdb_rsp_set_remote_access(kernel_remote_read, kernel_remote_write);
}
