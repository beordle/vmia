// Exercise the grant itself, independently of the guest VFS's read-only checks.
#include "../core/check.h"
#include "host/win32/mount_io.h"
#include "host/win32/nt.h"
#include "core/linux_errno.h"

#include <string.h>

static void project_names(HANDLE dir) {
    wchar_t leaf[NT_NAME_MAX];
    NtDirectory project = {.handle = dir, .project = 1};
    const char *invalid[] = {"NUL.txt", "com1", "CONOUT$", "LPT2 .txt", "file:stream", "back\\slash",
                             "COM\xc2\xb9.log", "Lpt\xc2\xb3", "x.", "space ", "bad?", "bad\xff"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        CHECK_EQ(nt_host_name(project, invalid[i], strlen(invalid[i]), NT_EXISTING, leaf), -LINUX_ENOENT);
        CHECK_EQ(nt_host_name(project, invalid[i], strlen(invalid[i]), NT_DESTINATION, leaf), -LINUX_EINVAL);
    }
    const char *literal[] = {"Makefile", ".vx~4142", ".vc~zz", ".vu~hidden", ".VU~x", "COM10", "read me"};
    for (size_t i = 0; i < sizeof(literal) / sizeof(*literal); ++i) {
        size_t n = strlen(literal[i]);
        CHECK_EQ(nt_host_name(project, literal[i], n, NT_DESTINATION, leaf), n);
        char name[256];
        CHECK_EQ(nt_decode_name(1, leaf, n, name), n);
        CHECK(!strcmp(name, literal[i]));
    }
    char name[256];
    CHECK_EQ(nt_decode_name(0, L".vx~4142", 8, name), 2);
    CHECK(!strcmp(name, "AB"));
}

int main(void) {
    wchar_t base[MAX_PATH], root[MAX_PATH];
    if (!GetTempPathW(MAX_PATH, base) || !GetTempFileNameW(base, L"vmi", 0, root) ||
        !DeleteFileW(root) || !CreateDirectoryW(root, NULL)) return 2;
    WindowsDirFs fs;
    if (windows_dir_fs_init(&fs, root, NULL)) return 2;
    project_names(fs.root);
    WindowsMountGrant grants[WINDOWS_WORKER_MOUNTS] = {{.root = fs.root}};
    HANDLE self = GetCurrentProcess();
    WindowsMountRequest r = {.magic = WINDOWS_MOUNT_MAGIC, .slot = 1, .operation = MOUNT_LOOKUP};
    WindowsMountReply reply;
    windows_mount_serve(grants, NULL, &r, &reply);
    CHECK_EQ(reply.result, -LINUX_EPERM);
    r.slot = 2;
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, -LINUX_EPERM);
    r.slot = 1;
    const char *invalid[] = {"/file", "..", "./file", "a/"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        strcpy(r.path, invalid[i]);
        windows_mount_serve(grants, self, &r, &reply);
        CHECK_EQ(reply.result, -LINUX_EINVAL);
        CHECK(!reply.handle);
    }
    strcpy(r.path, "HEAD:Host Note.txt");
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, -LINUX_ENOENT);
    r.operation = MOUNT_OPEN;
    r.flags = KOPEN_CREAT | KOPEN_RDWR;
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, -LINUX_EINVAL);
    CHECK(!reply.handle);
    memset(r.path, 'x', sizeof(r.path));
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, -LINUX_ENAMETOOLONG);

    r = (WindowsMountRequest){.magic = WINDOWS_MOUNT_MAGIC, .slot = 1, .operation = MOUNT_OPEN,
                              .path = "file", .mode = 0644, .flags = KOPEN_CREAT | KOPEN_RDWR};
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, 0);
    DWORD n;
    CHECK(WriteFile(reply.handle, "ok", 2, &n, NULL) && n == 2);
    CloseHandle(reply.handle);
    r.operation = MOUNT_RENAME;
    strcpy(r.other, "../other");
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, -LINUX_EINVAL);

    grants[0].read_only = 1;
    const unsigned mutations[] = {MOUNT_CREATE, MOUNT_WRITE_RECORD, MOUNT_UNLINK, MOUNT_MKDIR, MOUNT_SYMLINK,
                                  MOUNT_RENAME, MOUNT_LINK, MOUNT_CHMOD, MOUNT_CHOWN, MOUNT_UTIMENS};
    for (size_t i = 0; i < sizeof(mutations) / sizeof(*mutations); ++i) {
        r.operation = mutations[i];
        windows_mount_serve(grants, self, &r, &reply);
        CHECK_EQ(reply.result, -LINUX_EROFS);
        CHECK(!reply.handle);
    }
    r.operation = MOUNT_OPEN;
    const unsigned writes[] = {KOPEN_CREAT, KOPEN_TRUNC, KOPEN_WRONLY, KOPEN_RDWR, KOPEN_TMPFILE_BIT};
    for (size_t i = 0; i < sizeof(writes) / sizeof(*writes); ++i) {
        r.flags = writes[i];
        windows_mount_serve(grants, self, &r, &reply);
        CHECK_EQ(reply.result, -LINUX_EROFS);
        CHECK(!reply.handle);
    }
    r.flags = KOPEN_RDONLY;
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, 0);
    char data[2];
    CHECK(ReadFile(reply.handle, data, 2, &n, NULL) && n == 2 && !memcmp(data, "ok", 2));
    CHECK(!WriteFile(reply.handle, "bad", 3, &n, NULL));
    CloseHandle(reply.handle);
    grants[0].read_only = 0;
    r.operation = MOUNT_UNLINK;
    windows_mount_serve(grants, self, &r, &reply);
    CHECK_EQ(reply.result, 0);
    windows_dir_fs_destroy(&fs);
    CHECK(RemoveDirectoryW(root));
    return check_result();
}
