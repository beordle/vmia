#ifndef ELF_RUNTIME_WINDOWS_CONTENT_CACHE_H
#define ELF_RUNTIME_WINDOWS_CONTENT_CACHE_H

// The content cache (core/content_cache.h) of a Windows worker: the directory the launcher chose
// and opened for it (WindowsWorkerOptions.cache, windows/launcher.c), one subdirectory per kind
// and one file per entry, named by its key. The worker opens, creates and renames files only
// relative to that handle (windows/nt.h), which is all a sandboxed worker can do: it does not know
// the directory's path. An entry is loaded as a read-only view of its file. There is no
// ContentCache.map: a view cannot go into memory the engine has reserved for a code bank without
// placeholders (VirtualAlloc2, MapViewOfFile3), so the engine copies the code instead.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../core/content_cache.h"

// The cache in `directory`, an open directory handle the cache keeps; NULL when there is none
// (INVALID_HANDLE_VALUE).
const ContentCache *windows_content_cache(HANDLE directory);

#endif
