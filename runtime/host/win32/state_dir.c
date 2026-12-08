// The state directory's files on Windows (core/instance/launch.h, refactor/31-cli.md section
// 6.1). Directories are made here; fetching and unpacking the default environment's image are not
// there yet: the image is put at $VMIA_HOME\images\default\rootfs by hand, a rootfs pack
// (tools/pack_rootfs.py), until vmia compile embeds it.

#include "core/instance/launch.h"
#include "host/win32/worker_options.h"

#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

int instance_path_exists(const char *path) {
    wchar_t *wide = windows_wide_from_utf8(path);
    int found = wide && GetFileAttributesW(wide) != INVALID_FILE_ATTRIBUTES;
    free(wide);
    return found;
}

int instance_make_directory(const char *path) {
    wchar_t *wide = windows_wide_from_utf8(path);
    int failed = !wide;
    // Each directory on the way, then the last; a drive or a share's name is there already.
    for (wchar_t *at = wide; !failed && at && *at; ++at) {
        if (*at != L'\\' && *at != L'/') continue;
        if (at == wide || at[-1] == L':' || at[-1] == L'\\' || at[-1] == L'/') continue;
        wchar_t kept = *at;
        *at = 0;
        failed = !CreateDirectoryW(wide, NULL) && GetLastError() != ERROR_ALREADY_EXISTS;
        *at = kept;
    }
    if (!failed) failed = !CreateDirectoryW(wide, NULL) && GetLastError() != ERROR_ALREADY_EXISTS;
    DWORD attributes = failed ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(wide);
    free(wide);
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY)) {
        fprintf(stderr, "vmia: cannot make the directory %s\n", path);
        return INSTANCE_FAILED;
    }
    return 0;
}

int instance_fetch(const char *url, const char *file) {
    (void)file;
    fprintf(stderr, "vmia: fetching %s is not available on this host yet\n", url);
    return INSTANCE_FAILED;
}

int instance_unpack(const char *archive, const char *directory) {
    fprintf(stderr, "vmia: unpacking %s is not available on this host yet; put a rootfs pack at %s\n", archive,
            directory);
    return INSTANCE_FAILED;
}
