// Guest-to-core extensible control device (/dev/vmia, core/fs/vmia_ctl.h).

#include "vmia_ctl.h"
#include "cloudfs.h"
#include "../gpu/virtgpu.h"
#include "../instance/instance.h"
#include "../linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VMIA_CTL_RESP_CAP = 4096 };

typedef struct {
    Instance *instance;
    char resp[VMIA_CTL_RESP_CAP];
    size_t resp_len;
    size_t resp_pos;
} VmiaCtlHandle;

static void ctl_reply(VmiaCtlHandle *h, const char *text) {
    size_t n = strlen(text);
    if (n >= sizeof(h->resp)) n = sizeof(h->resp) - 1;
    memcpy(h->resp, text, n);
    h->resp[n] = '\0';
    h->resp_len = n;
    h->resp_pos = 0;
}

static void dispatch_cmd(VmiaCtlHandle *h, char *cmd) {
    // Trim trailing CR/LF/spaces
    size_t n = strlen(cmd);
    while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' ' || cmd[n - 1] == '\t'))
        cmd[--n] = '\0';
    while (*cmd == ' ' || *cmd == '\t') cmd++;

    if (!*cmd || strcmp(cmd, "help") == 0) {
        ctl_reply(h, "OK commands: version status commit gpu help\n");
        return;
    }
    if (strcmp(cmd, "version") == 0) {
        ctl_reply(h, "OK vmia 1\n");
        return;
    }
    if (strcmp(cmd, "gpu") == 0) {
        int online = (h->instance && h->instance->gpu && kernel_gpu_online(h->instance->gpu)) ? 1 : 0;
        char buf[128];
        snprintf(buf, sizeof(buf), "OK gpu=%s\n", online ? "online" : "offline");
        ctl_reply(h, buf);
        return;
    }
    if (strcmp(cmd, "status") == 0) {
        int gpu_on = (h->instance && h->instance->gpu && kernel_gpu_online(h->instance->gpu)) ? 1 : 0;
        KernelCloudFs *ws = h->instance ? h->instance->workspace : NULL;
        char buf[384];
        if (ws) {
            uint64_t dirty = 0;
            kernel_cloudfs_dirty_status(ws, &dirty);
            snprintf(buf, sizeof(buf), "OK ws=%s rev=%llu dirty=%llu mode=%s gpu=%s\n",
                     ws->ws_id, (unsigned long long)ws->head_rev, (unsigned long long)dirty,
                     ws->sync_mode == CLOUDFS_SYNC_WRITEBACK ? "writeback" : "explicit",
                     gpu_on ? "online" : "offline");
        } else {
            snprintf(buf, sizeof(buf), "OK ws=none rev=0 gpu=%s\n", gpu_on ? "online" : "offline");
        }
        ctl_reply(h, buf);
        return;
    }
    if (strcmp(cmd, "commit") == 0 || strncmp(cmd, "commit ", 7) == 0) {
        KernelCloudFs *ws = h->instance ? h->instance->workspace : NULL;
        if (!ws) {
            ctl_reply(h, "ERR no workspace attached\n");
            return;
        }
        char conflict_ws[CLOUDFS_ID_MAX];
        memset(conflict_ws, 0, sizeof(conflict_ws));
        int rc = kernel_cloudfs_commit(ws, NULL, conflict_ws, sizeof(conflict_ws));
        char buf[256];
        if (rc == 0) {
            snprintf(buf, sizeof(buf), "OK ws=%s rev=%llu\n", ws->ws_id, (unsigned long long)ws->head_rev);
        } else if (rc == 1) {
            snprintf(buf, sizeof(buf), "OK conflict_fork=%s rev=%llu\n",
                     conflict_ws, (unsigned long long)ws->head_rev);
        } else {
            snprintf(buf, sizeof(buf), "ERR commit failed (%d)\n", rc);
        }
        ctl_reply(h, buf);
        return;
    }
    char buf[256];
    snprintf(buf, sizeof(buf), "ERR unknown command: %.120s\n", cmd);
    ctl_reply(h, buf);
}

static int64_t ctl_read(void *meta, void *buf, size_t count, unsigned int flags) {
    (void)flags;
    VmiaCtlHandle *h = meta;
    if (h->resp_pos >= h->resp_len) return 0;
    size_t avail = h->resp_len - h->resp_pos;
    size_t take = avail < count ? avail : count;
    memcpy(buf, h->resp + h->resp_pos, take);
    h->resp_pos += take;
    return (int64_t)take;
}

static int64_t ctl_write(void *meta, const void *buf, size_t count, unsigned int flags) {
    (void)flags;
    VmiaCtlHandle *h = meta;
    char cmd[512];
    size_t n = count < sizeof(cmd) - 1 ? count : sizeof(cmd) - 1;
    memcpy(cmd, buf, n);
    cmd[n] = '\0';
    dispatch_cmd(h, cmd);
    return (int64_t)count;
}

static int ctl_stat_fd(void *meta, KernelStat *out) {
    (void)meta;
    kernel_vmia_ctl_stat(out);
    return 0;
}

static void ctl_close(void *meta) { free(meta); }

static const KernelFileOps vmia_ctl_fd_ops = {
    .scope = KSCOPE_INSTANCE,
    .concurrent = 1,
    .read = ctl_read,
    .write = ctl_write,
    .stat = ctl_stat_fd,
    .close = ctl_close,
};

void kernel_vmia_ctl_stat(KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = KERNEL_VMIA_CTL_INO;
    out->mode = 0020666u;
    out->nlink = 1;
    out->rdev_major = KERNEL_VMIA_CTL_MAJOR;
    out->rdev_minor = KERNEL_VMIA_CTL_MINOR;
    out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
}

int kernel_vmia_ctl_open(Instance *instance, uint64_t kflags, KernelOpened *out) {
    if (kflags & KOPEN_DIRECTORY) return -LINUX_ENOTDIR;
    VmiaCtlHandle *h = calloc(1, sizeof(*h));
    if (!h) return -LINUX_ENOMEM;
    h->instance = instance;
    *out = (KernelOpened){
        .resource = {.ops = &vmia_ctl_fd_ops, .metadata = h},
    };
    return 0;
}
