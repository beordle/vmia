// Linux binfmt_misc unit tests (core/task/binfmt_misc.h): rule parsing, magic/mask/offset,
// extension matching, status & rule lifecycle, VFS (/proc/sys/fs/binfmt_misc), and execve dispatch.

#include "check.h"
#include "core/fd/fd_table.h"
#include "core/fs/fs.h"
#include "core/linux_errno.h"
#include "core/fs/binfmt_misc.h"

#include <string.h>

static int register_rule(KernelBinfmtMisc *bm, const char *spec) {
    return kernel_binfmt_register(bm, spec, strlen(spec));
}

static void test_magic_and_extension(void) {
    KernelBinfmtMisc bm;
    memset(&bm, 0, sizeof(bm));

    // Register Windows PE (MZ) magic rule with hex escape and preserve-argv0 off.
    CHECK_EQ(register_rule(&bm, ":DOSWin:M::\\x4d\\x5a::/usr/bin/wine:\n"), 0);
    // Duplicate name fails with -EEXIST.
    CHECK_EQ(register_rule(&bm, ":DOSWin:M::MZ::/usr/bin/wine:"), -LINUX_EEXIST);
    // Reserved names fail with -EINVAL.
    CHECK_EQ(register_rule(&bm, ":register:M::MZ::/usr/bin/wine:"), -LINUX_EINVAL);
    CHECK_EQ(register_rule(&bm, ":status:M::MZ::/usr/bin/wine:"), -LINUX_EINVAL);
    // Relative interpreter path fails with -EINVAL.
    CHECK_EQ(register_rule(&bm, ":bad:M::MZ::wine:"), -LINUX_EINVAL);

    char interp[KERNEL_BINFMT_INTERP_MAX] = {0};
    uint32_t flags = 0;
    const unsigned char mz[] = {'M', 'Z', 0x90, 0x00};
    const unsigned char elf[] = {0x7f, 'E', 'L', 'F'};

    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/app.exe", mz, sizeof(mz), interp, &flags), 1);
    CHECK(strcmp(interp, "/usr/bin/wine") == 0);
    CHECK_EQ(flags, 0u);
    CHECK_EQ(kernel_binfmt_match(&bm, "/bin/busybox", elf, sizeof(elf), interp, &flags), 0);

    // Register masked magic at non-zero offset with P flag.
    CHECK_EQ(register_rule(&bm, ":Custom:M:2:\\xab\\x00:\\xff\\x0f:/usr/bin/runner:P"), 0);
    const unsigned char masked_ok[] = {0, 0, 0xab, 0xf0};
    const unsigned char masked_no[] = {0, 0, 0xab, 0xf1};
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/x", masked_ok, sizeof(masked_ok), interp, &flags), 1);
    CHECK(strcmp(interp, "/usr/bin/runner") == 0);
    CHECK_EQ(flags, KERNEL_BINFMT_PRESERVE_ARGV0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/x", masked_no, sizeof(masked_no), interp, &flags), 0);

    // Register extension rule.
    CHECK_EQ(register_rule(&bm, ":Bat:E::bat::/usr/bin/wineconsole:"), 0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/run.bat", elf, sizeof(elf), interp, &flags), 1);
    CHECK(strcmp(interp, "/usr/bin/wineconsole") == 0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/run.sh", elf, sizeof(elf), interp, &flags), 0);

    // Disable single rule, re-enable, then delete.
    CHECK_EQ(kernel_binfmt_write_rule(&bm, "DOSWin", "0\n", 2), 0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/app.exe", mz, sizeof(mz), interp, &flags), 0);
    CHECK_EQ(kernel_binfmt_write_rule(&bm, "DOSWin", "1\n", 2), 0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/app.exe", mz, sizeof(mz), interp, &flags), 1);

    // Global status disable/enable/flush.
    char status[32];
    kernel_binfmt_format_status(&bm, status, sizeof(status));
    CHECK(strcmp(status, "enabled\n") == 0);
    CHECK_EQ(kernel_binfmt_write_status(&bm, "0\n", 2), 0);
    kernel_binfmt_format_status(&bm, status, sizeof(status));
    CHECK(strcmp(status, "disabled\n") == 0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/app.exe", mz, sizeof(mz), interp, &flags), 0);
    CHECK_EQ(kernel_binfmt_write_status(&bm, "1\n", 2), 0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/app.exe", mz, sizeof(mz), interp, &flags), 1);
    CHECK_EQ(kernel_binfmt_write_status(&bm, "-1\n", 3), 0);
    CHECK_EQ(kernel_binfmt_match(&bm, "/tmp/app.exe", mz, sizeof(mz), interp, &flags), 0);
}

static void test_vfs(void) {
    KernelBinfmtMisc bm;
    memset(&bm, 0, sizeof(bm));
    GuestFdResource reg = {0}, st = {0}, rule = {0};
    KernelOpened opened = {0};

    char path[64] = {0};
    CHECK_EQ(kernel_binfmt_fs_ops.open(&bm, (KernelFsNode){0}, "", 0, 0, NULL, &opened), 0);
    CHECK_EQ(kernel_binfmt_fs_ops.describe_file(&bm, &opened.resource, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/"));
    kernel_opened_release(&opened);

    // register is write-only.
    CHECK_EQ(kernel_binfmt_fs_ops.open(&bm, (KernelFsNode){0}, "register", 0 /* O_RDONLY */, 0, NULL, &opened), -LINUX_EACCES);
    CHECK_EQ(kernel_binfmt_fs_ops.open(&bm, (KernelFsNode){0}, "register", 1 /* O_WRONLY */, 0, NULL, &opened), 0);
    reg = opened.resource;
    CHECK_EQ(kernel_binfmt_fs_ops.describe_file(&bm, &reg, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/register"));
    const char *spec = ":WinePE:M::MZ::/usr/bin/wine:P\n";
    CHECK_EQ(reg.ops->write(reg.metadata, spec, strlen(spec), 1), (int64_t)strlen(spec));
    reg.ops->close(reg.metadata);

    // Read back status and WinePE entry.
    CHECK_EQ(kernel_binfmt_fs_ops.open(&bm, (KernelFsNode){0}, "status", 0, 0, NULL, &opened), 0);
    st = opened.resource;
    CHECK_EQ(kernel_binfmt_fs_ops.describe_file(&bm, &st, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/status"));
    char buf[256];
    int64_t n = st.ops->read(st.metadata, buf, sizeof(buf) - 1, 0);
    CHECK(n > 0);
    buf[n > 0 ? n : 0] = '\0';
    CHECK(strcmp(buf, "enabled\n") == 0);
    st.ops->close(st.metadata);

    CHECK_EQ(kernel_binfmt_fs_ops.open(&bm, (KernelFsNode){0}, "WinePE", 2 /* O_RDWR */, 0, NULL, &opened), 0);
    rule = opened.resource;
    CHECK_EQ(kernel_binfmt_fs_ops.describe_file(&bm, &rule, path, sizeof(path)), 0);
    CHECK(!strcmp(path, "/WinePE"));
    n = rule.ops->read(rule.metadata, buf, sizeof(buf) - 1, 0);
    CHECK(n > 0);
    buf[n > 0 ? n : 0] = '\0';
    CHECK(strstr(buf, "enabled\ninterpreter /usr/bin/wine\nflags: P\noffset 0\nmagic 4d5a\n") != NULL);
    // Delete rule via VFS write "-1".
    CHECK_EQ(rule.ops->write(rule.metadata, "-1\n", 3, 2), 3);
    CHECK_EQ(kernel_binfmt_fs_ops.describe_file(&bm, &rule, path, 2), -LINUX_ENAMETOOLONG);
    rule.ops->close(rule.metadata);

    KernelStat ks;
    CHECK_EQ(kernel_binfmt_fs_ops.stat(&bm, (KernelFsNode){0}, "WinePE", 0, &ks), -LINUX_ENOENT);
}

int main(void) {
    test_magic_and_extension();
    test_vfs();
    return check_result();
}
