// The specification a worker that is a program of its own is started with
// (core/instance/worker_spec.h; refactor/31-cli.md, section 4): what the launcher writes is what the
// worker reads, a RunSpec's environment is the one run_spec_environment makes, and the worker
// refuses bytes it does not know.

#include "check.h"
#include "instance/worker_spec.h"

#include <stdlib.h>
#include <string.h>

static int same(const RunStrings *a, const RunStrings *b) {
    if (a->count != b->count) return 0;
    for (size_t i = 0; i < a->count; ++i)
        if (strcmp(a->items[i], b->items[i])) return 0;
    return 1;
}

static int same_text(const char *a, const char *b) { return a == b || (a && b && !strcmp(a, b)); }

static void check_round_trip(void) {
    const char *debug[] = {"gdb=1234", "shadow-faults"}, *env[] = {"PATH=/bin", "A=b=c"},
               *argv[] = {"/bin/sh", "-c", "echo a=b", ""};
    WorkerSpec spec = {
        .user = "1000:100", .allow_setuid = true, .trace = "fs,net", .cpu = "x86-64-v2", .insn_policy = "strict",
        .egress = "socks5://127.0.0.1:1080", .dns = "a.example=10.0.0.1",
        .debug = {debug, 2}, .env = {env, 2}, .argv = {argv, 4},
    };
    char *bytes, message[160];
    size_t size;
    CHECK_EQ(worker_spec_encode(&spec, &bytes, &size), 0);
    WorkerSpec read;
    CHECK_EQ(worker_spec_decode(bytes, size, &read, message, sizeof(message)), 0);
    CHECK(same_text(read.user, spec.user) && read.allow_setuid && same_text(read.trace, spec.trace));
    CHECK(same_text(read.cpu, spec.cpu) && same_text(read.insn_policy, spec.insn_policy));
    CHECK(same_text(read.egress, spec.egress) && same_text(read.dns, spec.dns) && !read.restore);
    CHECK(same(&read.debug, &spec.debug) && same(&read.env, &spec.env) && same(&read.argv, &spec.argv));
    worker_spec_free(&read);
    free(bytes);

    // A restore: no program, and nothing it does not set but the mounts it remaps.
    const char *remap[] = {"/", "/data"};
    WorkerSpec restore = {.restore = true, .remap = {remap, 2}};
    CHECK_EQ(worker_spec_encode(&restore, &bytes, &size), 0);
    CHECK_EQ(worker_spec_decode(bytes, size, &read, message, sizeof(message)), 0);
    CHECK(read.restore && !read.argv.count && !read.user && !read.trace && !read.allow_setuid);
    CHECK(same(&read.remap, &restore.remap));
    char *joined;
    CHECK_EQ(run_strings_remap(&read.remap, &joined), 0);
    CHECK(same_text(joined, "/,/data"));
    free(joined);
    worker_spec_free(&read);
    free(bytes);

    // A variable is NAME=VALUE.
    const char *bare[] = {"TERM"};
    WorkerSpec wrong = {.env = {bare, 1}, .argv = {argv, 1}};
    CHECK_EQ(worker_spec_encode(&wrong, &bytes, &size), -1);
}

static void check_from_run(void) {
    const char *argv[] = {"/bin/true"}, *env[] = {"A=1", "HOME"}, *debug[] = {"gdb=9"};
    RunSpec run = {.argv = {argv, 1}, .env = {env, 2}, .debug = {debug, 1}, .trace = "", .user = "5", .egress = "deny"};
    char *caller[] = {"HOME=/Users/me", "TERM=xterm", NULL};
    WorkerSpec spec;
    CHECK_EQ(worker_spec_from_run(&run, caller, &spec), 0);
    CHECK(same_text(spec.trace, "all") && same_text(spec.user, "5") && same_text(spec.egress, "deny"));
    CHECK(spec.argv.count == 1 && spec.debug.count == 1 && !spec.restore);
    // The environment is run_spec_environment's: the guest's own PATH, the caller's HOME passed on.
    RunStrings expected = {0};
    CHECK_EQ(run_spec_environment(&run, caller, &expected), 0);
    CHECK(same(&spec.env, &expected));
    int home = 0;
    for (size_t i = 0; i < spec.env.count; ++i) home |= !strcmp(spec.env.items[i], "HOME=/Users/me");
    CHECK(home);
    free(expected.items);
    worker_spec_free(&spec);

    // A restore takes no environment: the snapshot has its own.
    const char *remap[] = {"/"};
    RunSpec restoring = {.restore = "app.snap", .remap = {remap, 1}};
    CHECK_EQ(worker_spec_from_run(&restoring, caller, &spec), 0);
    CHECK(spec.restore && !spec.env.count && !spec.argv.count && same(&spec.remap, &restoring.remap));
    worker_spec_free(&spec);
}

// What the worker refuses: each with its reason.
static void refused(const char *bytes, size_t size, const char *part) {
    char *data = malloc(size + 1), message[160] = "";
    memcpy(data, bytes, size);
    WorkerSpec spec;
    CHECK_EQ(worker_spec_decode(data, size, &spec, message, sizeof(message)), -1);
    if (!strstr(message, part)) {
        fprintf(stderr, "refused with \"%s\", expected \"%s\"\n", message, part);
        CHECK(0);
    }
    free(data);
}

static void check_refused(void) {
    static const char unknown[] = "arg=/bin/true\0colour=red";
    refused(unknown, sizeof(unknown), "no such key: colour");
    static const char twice[] = "arg=/bin/true\0user=1\0user=2";
    refused(twice, sizeof(twice), "a key twice");
    static const char bare_env[] = "arg=/bin/true\0env=TERM";
    refused(bare_env, sizeof(bare_env), "env");
    static const char valued_switch[] = "arg=/bin/true\0restore=1";
    refused(valued_switch, sizeof(valued_switch), "restore");
    static const char no_program[] = "user=1";
    refused(no_program, sizeof(no_program), "no program");
    static const char both[] = "arg=/bin/true\0restore";
    refused(both, sizeof(both), "a restore with a program");
    static const char stray_remap[] = "arg=/bin/true\0remap=/";
    refused(stray_remap, sizeof(stray_remap), "a remap without a restore");
    static const char unended[] = {'a', 'r', 'g', '=', 'x'};
    refused(unended, sizeof(unended), "not ended");
}

int main(void) {
    check_round_trip();
    check_from_run();
    check_refused();
    return check_result();
}
