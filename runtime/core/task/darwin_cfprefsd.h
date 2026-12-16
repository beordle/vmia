#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_CFPREFSD_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_CFPREFSD_H

// Portable built-in responder for Darwin's com.apple.cfprefsd.{daemon,agent} XPC
// preference services. Serves @XPC v5 read/batch/write requests using XML and binary
// property lists backed by guest VFS files when writable and per-process state otherwise.

#include <stddef.h>
#include <stdint.h>

struct KernelFiles;
struct KernelTask;
typedef struct DarwinCfprefsdState DarwinCfprefsdState;

DarwinCfprefsdState *darwin_cfprefsd_create(void);
void darwin_cfprefsd_destroy(DarwinCfprefsdState *state);

// Ensure standard Apple home-directory stores (Library/Application Support/com.apple.wallpaper/Store/Index.plist)
// exist when `home` is an existing writable directory in `files`. Never overwrites existing files.
void darwin_cfprefsd_seed_home(struct KernelFiles *files, uint32_t uid, uint32_t gid, const char *home);

// Populate `home_out[home_cap]` from `HOME=` in `envp[0..envc)` and seed Darwin home stores for
// Mach-O executables when `home_out` is an existing writable directory in `files`.
void darwin_cfprefsd_prepare_home(struct KernelFiles *files, uint32_t uid, uint32_t gid,
                                  int is_darwin_macho, char *const envp[], size_t envc,
                                  char *home_out, size_t home_cap);

// Handle one @XPC v5 message targeted at com.apple.cfprefsd.daemon (`is_daemon != 0`)
// or com.apple.cfprefsd.agent (`is_daemon == 0`). Writes the @XPC v5 reply payload
// into `out_buf` (up to `out_cap`) and returns its byte length, or 0 on malformed/empty input.
size_t darwin_cfprefsd_handle_xpc(DarwinCfprefsdState *state, struct KernelTask *task,
                                  const char *home, int is_daemon,
                                  const void *xpc_in, size_t xpc_len,
                                  void *out_buf, size_t out_cap);

#endif
