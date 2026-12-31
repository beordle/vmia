// Unit tests for /dev/vmia guest-to-core extensible control device (core/fs/vmia_ctl.h).

#include "core/fs/vmia_ctl.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "check.h"

#include <stdio.h>
#include <string.h>

static int status(void *context, char *out, size_t capacity) {
    return snprintf(out, capacity, "ws=demo rev=%d", *(int *)context);
}

static int commit(void *context) {
    int *version = context;
    return *version < 0 ? -LINUX_EIO : (++*version, 0);
}

static void run_cmd(Instance *inst, const char *cmd, char *out, size_t cap) {
    out[0] = '\0';
    KernelOpened opened;
    int error = kernel_vmia_ctl_open(inst, KOPEN_RDWR, &opened);
    CHECK_EQ(error, 0);
    if (error) return;
    CHECK_EQ(opened.resource.ops->write(opened.resource.metadata, cmd, strlen(cmd), 0), (int64_t)strlen(cmd));
    int64_t n = opened.resource.ops->read(opened.resource.metadata, out, cap - 1, 0);
    CHECK(n > 0);
    if (n > 0) out[n] = '\0';
    kernel_opened_release(&opened);
}

int main(void) {
    Instance inst;
    memset(&inst, 0, sizeof(inst));

    char buf[512];
    run_cmd(&inst, "version\n", buf, sizeof(buf));
    CHECK(strcmp(buf, "OK vmia 1\n") == 0);

    run_cmd(&inst, "help\n", buf, sizeof(buf));
    CHECK(strstr(buf, "commit") != NULL);

    run_cmd(&inst, "status\n", buf, sizeof(buf));
    CHECK(strstr(buf, "ws=none") != NULL);

    run_cmd(&inst, "commit\n", buf, sizeof(buf));
    CHECK(strncmp(buf, "ERR ", 4) == 0);

    int version = 0;
    inst.workspace = (InstanceWorkspace){&version, status, commit};
    run_cmd(&inst, "status\n", buf, sizeof(buf));
    CHECK(strstr(buf, "OK ws=demo rev=0 gpu=offline") != NULL);
    run_cmd(&inst, "commit\n", buf, sizeof(buf));
    CHECK(strcmp(buf, "OK ws=demo rev=1\n") == 0);
    version = -1;
    run_cmd(&inst, "commit\n", buf, sizeof(buf));
    CHECK(strncmp(buf, "ERR commit failed", 17) == 0);

    run_cmd(&inst, "bogus\n", buf, sizeof(buf));
    CHECK(strncmp(buf, "ERR unknown command", 19) == 0);

    return check_result();
}
