// Minimal C test harness for libvmia_ios.a (worker/ios_aarch64.h), intended to run under
// xcrun simctl spawn on an arm64 iOS Simulator with --debug engine=threaded (no JIT).
//
// Usage:
//   ios_smoke [--tty] [--threaded] --root ROOT_OR_PACK --state STATE_DIR -- PROG [ARG...]

#include "worker/ios_aarch64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void on_output(void *context, int stream, const void *data, size_t size) {
    (void)context;
    int fd = stream == 2 ? STDERR_FILENO : STDOUT_FILENO;
    const char *p = data;
    size_t left = size;
    while (left) {
        ssize_t n = write(fd, p, left);
        if (n <= 0) break;
        p += n;
        left -= (size_t)n;
    }
}

static void on_exited(void *context, int status) {
    int *slot = context;
    *slot = status;
}

int main(int argc, char **argv) {
    const char *root = NULL;
    const char *state_dir = NULL;
    const char *gui = NULL;
    const char *trace = NULL;
    int tty = 0;
    int threaded = 0;
    int audio = 0;
    int gpu = 0;
    int arg_start = -1;

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--tty")) {
            tty = 1;
        } else if (!strcmp(argv[i], "--threaded")) {
            threaded = 1;
        } else if (!strcmp(argv[i], "--audio")) {
            audio = 1;
        } else if (!strcmp(argv[i], "--gpu")) {
            gpu = 1;
        } else if (!strcmp(argv[i], "--gui") && i + 1 < argc) {
            gui = argv[++i];
        } else if (!strcmp(argv[i], "--trace") && i + 1 < argc) {
            trace = argv[++i];
        } else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
            root = argv[++i];
        } else if (!strcmp(argv[i], "--state") && i + 1 < argc) {
            state_dir = argv[++i];
        } else if (!strcmp(argv[i], "--")) {
            arg_start = i + 1;
            break;
        } else {
            fprintf(stderr, "ios_smoke: unknown arg %s\n", argv[i]);
            return 2;
        }
    }
    if (!root || !state_dir || arg_start < 0 || arg_start >= argc) {
        fprintf(stderr, "usage: ios_smoke [--tty] [--threaded] --root PATH --state DIR -- PROG [ARG...]\n");
        return 2;
    }

    struct stat st;
    if (stat(root, &st) != 0) {
        perror(root);
        return 2;
    }
    const char *debug_items[1] = {"engine=threaded"};
    RunSpec spec = {0};
    spec.root_kind = S_ISDIR(st.st_mode) ? RUN_ROOT_DIRECTORY : RUN_ROOT_PACK;
    spec.root.host = root;
    spec.root.guest = "/";
    spec.state_dir = state_dir;
    spec.tty = tty != 0;
    spec.audio = audio != 0;
    spec.gpu = gpu != 0;
    spec.gui = gui;
    spec.trace = trace;
    if (tty) {
        spec.tty_cols = 100;
        spec.tty_rows = 30;
    }
    spec.argv.items = (const char **)(argv + arg_start);
    spec.argv.count = (size_t)(argc - arg_start);
    if (threaded) {
        spec.debug.items = debug_items;
        spec.debug.count = 1;
    }

    int exit_status = -1;
    VmiaIosCallbacks cbs = {.output = on_output, .exited = on_exited, .context = &exit_status};
    VmiaIosInstance *inst = NULL;
    char message[256] = {0};
    int err = vmia_ios_start(&spec, &cbs, &inst, message, sizeof(message));
    if (err) {
        fprintf(stderr, "ios_smoke: vmia_ios_start failed (%d): %s\n", err, message);
        return 125;
    }

    int waited = -1;
    vmia_ios_wait(inst, &waited);
    vmia_ios_destroy(inst);
    return waited;
}
