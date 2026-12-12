// Unit tests for /dev/vmia guest-to-core extensible control device (core/fs/vmia_ctl.h).

#include "core/fs/cloudfs.h"
#include "core/fs/vmia_ctl.h"
#include "core/instance/instance.h"
#include "check.h"

#include <string.h>

typedef struct {
    int commits;
    uint64_t rev;
} DummyTransport;

static int dummy_blob_put(void *ctx, const char *key, const void *data, size_t len) {
    (void)ctx; (void)key; (void)data; (void)len;
    return 0;
}

static int dummy_manifest_commit(void *ctx, const char *ws_id, uint64_t base_rev, const char *lease,
                                 const char *manifest_key, const char *memory_blob, uint64_t *out_new_rev) {
    (void)ws_id; (void)base_rev; (void)lease; (void)manifest_key; (void)memory_blob;
    DummyTransport *d = ctx;
    d->commits++;
    d->rev++;
    *out_new_rev = d->rev;
    return 0;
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

    // Attach a live KernelCloudFs workspace and trigger commit through /dev/vmia!
    DummyTransport dt = {0, 0};
    HostWorkspaceTransport trans = {
        .ctx = &dt,
        .blob_put = dummy_blob_put,
        .manifest_commit = dummy_manifest_commit,
    };
    KernelCloudFs ws;
    CHECK_EQ(kernel_cloudfs_init(&ws, "ws-demo", "lease-1", (const uint8_t *)"s", 1, 4096, NULL, &trans), 0);
    CHECK_EQ(kernel_cloudfs_write(&ws, "/drive/hello.txt", 0, "hello", 5), 5);
    inst.workspace = &ws;

    run_cmd(&inst, "status\n", buf, sizeof(buf));
    CHECK(strstr(buf, "ws=ws-demo rev=0") != NULL);

    run_cmd(&inst, "commit\n", buf, sizeof(buf));
    CHECK(strstr(buf, "OK ws=ws-demo rev=1") != NULL);
    CHECK_EQ(dt.commits, 1);

    run_cmd(&inst, "bogus\n", buf, sizeof(buf));
    CHECK(strncmp(buf, "ERR unknown command", 19) == 0);

    kernel_cloudfs_destroy(&ws);
    return check_result();
}
