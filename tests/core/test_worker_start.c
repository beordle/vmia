// The record a launcher starts a worker with on every host (core/instance/worker_start.h): what
// goes in comes out, in order; a restore needs no program; and bytes that are not a record are
// refused.

#include "check.h"
#include "core/linux_errno.h"
#include "core/instance/worker_start.h"

#include <stdlib.h>
#include <string.h>

static int same(const char *a, const char *b) { return a == b || (a && b && !strcmp(a, b)); }

static void test_round_trip(void) {
    const char *argv[] = {"/bin/sh", "-c", "echo hi"};
    const char *env[] = {"PATH=/bin", "HOME=/root"};
    const char *debug[] = {"window=linear", "shadow-stats"};
    const char *publish[] = {"8080:80", "127.0.0.1:5353:53/udp"};
    RunSpec spec = {.debug = {debug, 2}, .cpu = "x86-64-v3", .insn_policy = "strict", .egress = "deny",
                    .dns = "example.test nxdomain", .allow_setuid = true, .boot_darwin = true};
    WorkerStart start = {.argv = {argv, 3}, .env = {env, 2}, .cwd = "/root", .user = "1000:1000",
                         .remap = "/data", .platform = "linux/arm64", .ready = true};
    worker_start_of_instance(&spec, &start);
    start.publish = (RunStrings){publish, 2};
    CHECK(start.debug.items == debug && start.egress == spec.egress && start.allow_setuid);

    char *data = NULL;
    size_t size = 0;
    CHECK_EQ(worker_start_encode(&start, &data, &size), 0);
    WorkerStart out;
    CHECK_EQ(worker_start_decode(data, size, &out), 0);
    CHECK_EQ(out.argv.count, 3);
    CHECK_EQ(out.env.count, 2);
    CHECK_EQ(out.debug.count, 2);
    CHECK_EQ(out.publish.count, 2);
    for (size_t i = 0; i < 3 && out.argv.count == 3; ++i) CHECK(same(out.argv.items[i], argv[i]));
    for (size_t i = 0; i < 2 && out.env.count == 2; ++i) CHECK(same(out.env.items[i], env[i]));
    for (size_t i = 0; i < 2 && out.publish.count == 2; ++i) CHECK(same(out.publish.items[i], publish[i]));
    CHECK(same(out.cwd, "/root") && same(out.user, "1000:1000") && same(out.cpu, "x86-64-v3") && 
          same(out.platform, "linux/arm64"));
    CHECK(same(out.insn_policy, "strict") && same(out.egress, "deny") && same(out.dns, "example.test nxdomain"));
    CHECK(same(out.remap, "/data") && out.trace == NULL);
    CHECK(out.allow_setuid && out.ready && out.boot_darwin && !out.restore);
    worker_start_free(&out);
    free(data);
}

static void test_restore(void) {
    WorkerStart start = {.restore = true};
    char *data = NULL;
    size_t size = 0;
    CHECK_EQ(worker_start_encode(&start, &data, &size), 0);
    WorkerStart out;
    CHECK_EQ(worker_start_decode(data, size, &out), 0);
    CHECK(out.restore && !out.argv.count && !out.ready);
    worker_start_free(&out);
    free(data);
    // Without restore, a program is needed.
    start.restore = false;
    CHECK_EQ(worker_start_encode(&start, &data, &size), 0);
    CHECK_EQ(worker_start_decode(data, size, &out), -LINUX_EINVAL);
    free(data);
}

static void test_refused(void) {
    WorkerStart out;
    static const char magic_only[8] = "VMIAWS1";
    CHECK_EQ(worker_start_decode("VMIAWS2\0arg\0x", 14, &out), -LINUX_EINVAL); // another magic
    CHECK_EQ(worker_start_decode(magic_only, 4, &out), -LINUX_EINVAL);        // short
    static const char unknown[] = "VMIAWS1\0arg\0/bin/sh\0colour\0red";
    CHECK_EQ(worker_start_decode(unknown, sizeof(unknown), &out), -LINUX_EINVAL);
    static const char twice[] = "VMIAWS1\0arg\0/bin/sh\0cwd\0/\0cwd\0/tmp";
    CHECK_EQ(worker_start_decode(twice, sizeof(twice), &out), -LINUX_EINVAL);
    static const char bad_flag[] = "VMIAWS1\0arg\0/bin/sh\0ready\0yes";
    CHECK_EQ(worker_start_decode(bad_flag, sizeof(bad_flag), &out), -LINUX_EINVAL);
    static const char no_value[] = "VMIAWS1\0arg\0/bin/sh\0cwd";
    CHECK_EQ(worker_start_decode(no_value, sizeof(no_value), &out), -LINUX_EINVAL);
    static const char unended[] = {'V', 'M', 'I', 'A', 'W', 'S', '1', 0, 'a', 'r', 'g', 0, 'x'};
    CHECK_EQ(worker_start_decode(unended, sizeof(unended), &out), -LINUX_EINVAL);
}

int main(void) {
    test_round_trip();
    test_restore();
    test_refused();
    return check_result();
}
