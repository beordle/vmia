#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_XPC_LAUNCH_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_XPC_LAUNCH_H

// Portable bundle .xpc service discovery (XML & binary plist Info.plist)
// for on-demand launch of embedded macOS XPC services inside core/.

#include <stddef.h>
#include <stdint.h>

struct KernelFiles;

// Extract CFBundleIdentifier and CFBundleExecutable from an XML or bplist00 Info.plist.
// Returns 1 if both keys were found and non-empty, 0 otherwise.
int darwin_xpc_plist_extract(const unsigned char *data, size_t len,
                             char *bundle_id, size_t id_cap,
                             char *executable, size_t exec_cap);

// Search the caller's enclosing .app bundle (Contents/XPCServices,
// Contents/Frameworks/*.framework/XPCServices, Contents/PlugIns/*.appex/Contents/XPCServices)
// via the guest VFS for an .xpc bundle whose CFBundleIdentifier matches `service_name`.
// On match, writes the guest executable path `<bundle>.xpc/Contents/MacOS/<CFBundleExecutable>`
// into `exec_out` and returns 1; otherwise returns 0.
int darwin_xpc_find_service_exec(struct KernelFiles *files,
                                 const char *caller_exe, const char *service_name,
                                 char *exec_out, size_t exec_cap);

#endif
