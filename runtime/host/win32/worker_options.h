#ifndef ELF_RUNTIME_WINDOWS_WORKER_OPTIONS_H
#define ELF_RUNTIME_WINDOWS_WORKER_OPTIONS_H

// How the launcher hands WindowsWorkerOptions (host/win32/worker.h) to the worker: in a section that
// the worker can only read, whose handle is on the worker's command line and in the list of
// handles it inherits. The handles in the options are inherited too, so their values stay valid.

#include "worker.h"

// Writes `options` into a new section. Returns an inheritable handle that grants FILE_MAP_READ and
// nothing else, or NULL with the Windows error in *error.
HANDLE windows_worker_options_write(const WindowsWorkerOptions *options, DWORD *error);

// Reads the options in `section` into *options, and closes `section`. Returns ERROR_SUCCESS or a
// Windows error. The strings and tables of *options are one allocation, which
// windows_worker_options_free releases; the handles are not closed.
DWORD windows_worker_options_read(HANDLE section, WindowsWorkerOptions *options);
void windows_worker_options_free(WindowsWorkerOptions *options);

// UTF-16 to UTF-8 and back, in memory the caller frees. Return NULL for text that is not valid
// UTF-16 or UTF-8, and when memory runs out.
char *windows_utf8_from_wide(const wchar_t *text);
wchar_t *windows_wide_from_utf8(const char *text);

#endif
