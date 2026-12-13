// Minimal C test harness for libvmia_ios.a (worker/ios_aarch64.h), intended to run under
// xcrun simctl spawn on an arm64 iOS Simulator with --debug engine=threaded (no JIT).
//
// Usage:
//   ios_smoke [--lifecycle] [--tty] [--threaded] --root ROOT_OR_PACK --state STATE_DIR -- PROG [ARG...]

#include "worker/ios_aarch64.h"

#include <pthread.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int exit_status;
    int saw_tick1;
    int exited;
    int want_snap;
    char tail[128];
    size_t tail_len;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} SmokeCtx;

static void on_output(void *context, int stream, const void *data, size_t size) {
    SmokeCtx *ctx = context;
    // The library serializes both callbacks on its reader thread.
    if (ctx->exited) abort();
    int fd = stream == 2 ? STDERR_FILENO : STDOUT_FILENO;
    const char *p = data;
    size_t left = size;
    while (left) {
        ssize_t n = write(fd, p, left);
        if (n <= 0) break;
        p += n;
        left -= (size_t)n;
    }
    if (ctx->want_snap && stream == 1 && size > 0) {
        pthread_mutex_lock(&ctx->lock);
        if (!ctx->saw_tick1) {
            size_t copy = size < sizeof(ctx->tail) - 1 ? size : sizeof(ctx->tail) - 1;
            if (ctx->tail_len + copy >= sizeof(ctx->tail)) {
                size_t drop = ctx->tail_len + copy - (sizeof(ctx->tail) - 1);
                if (drop < ctx->tail_len) memmove(ctx->tail, ctx->tail + drop, ctx->tail_len - drop);
                ctx->tail_len = drop < ctx->tail_len ? ctx->tail_len - drop : 0;
            }
            memcpy(ctx->tail + ctx->tail_len, (const char *)data + (size - copy), copy);
            ctx->tail_len += copy;
            ctx->tail[ctx->tail_len] = 0;
            if (strstr(ctx->tail, "tick 1\n")) {
                ctx->saw_tick1 = 1;
                pthread_cond_broadcast(&ctx->cond);
            }
        }
        pthread_mutex_unlock(&ctx->lock);
    }
}

static void on_exited(void *context, int status) {
    SmokeCtx *ctx = context;
    pthread_mutex_lock(&ctx->lock);
    if (ctx->exited) abort();
    ctx->exit_status = status;
    ctx->exited = 1;
    pthread_cond_broadcast(&ctx->cond);
    pthread_mutex_unlock(&ctx->lock);
}

static int run_once(int argc, char **argv, int missing) {
    const char *root = NULL;
    const char *state_dir = NULL;
    const char *gui = NULL;
    const char *trace = NULL;
    const char *restore = NULL;
    const char *snap_out = NULL;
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
        } else if (!strcmp(argv[i], "--restore") && i + 1 < argc) {
            restore = argv[++i];
        } else if (!strcmp(argv[i], "--snapshot-on-tick1") && i + 1 < argc) {
            snap_out = argv[++i];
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
    if (!root || !state_dir || (!restore && (arg_start < 0 || arg_start >= argc))) {
        fprintf(stderr,
                "usage: ios_smoke [--lifecycle] [--tty] [--threaded] [--restore SNAP] [--snapshot-on-tick1 SNAP] --root PATH "
                "--state DIR [-- PROG [ARG...]]\n");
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
    spec.restore = restore;
    spec.tty = tty != 0;
    spec.audio = audio != 0;
    spec.gpu = gpu != 0;
    spec.gui = gui;
    spec.trace = trace;
    if (tty) {
        spec.tty_cols = 100;
        spec.tty_rows = 30;
    }
    if (!restore) {
        spec.argv.items = (const char **)(argv + arg_start);
        spec.argv.count = (size_t)(argc - arg_start);
    }
    if (threaded) {
        spec.debug.items = debug_items;
        spec.debug.count = 1;
    }

    const char *invalid[] = {"/__vmia_missing_for_lifecycle_test__"};
    if (missing) {
        spec.argv.items = invalid;
        spec.argv.count = 1;
    }
    SmokeCtx ctx = {.exit_status = -1, .want_snap = snap_out != NULL};
    pthread_mutex_init(&ctx.lock, NULL);
    pthread_cond_init(&ctx.cond, NULL);
    VmiaIosCallbacks cbs = {.output = on_output, .exited = on_exited, .context = &ctx};
    VmiaIosInstance *inst = NULL;
    char message[256] = {0};
    int err = vmia_ios_start(&spec, &cbs, &inst, message, sizeof(message));
    if (err) {
        pthread_cond_destroy(&ctx.cond);
        pthread_mutex_destroy(&ctx.lock);
        if (missing && strstr(message, invalid[0])) return 0;
        fprintf(stderr, "ios_smoke: vmia_ios_start failed (%d): %s\n", err, message);
        return 125;
    }

    int snap_err = 0;
    if (snap_out) {
        pthread_mutex_lock(&ctx.lock);
        while (!ctx.saw_tick1 && !ctx.exited) pthread_cond_wait(&ctx.cond, &ctx.lock);
        int ready = ctx.saw_tick1;
        pthread_mutex_unlock(&ctx.lock);
        if (ready) {
            char smsg[256] = {0};
            snap_err = vmia_ios_snapshot(inst, snap_out, 1, smsg, sizeof(smsg));
            if (snap_err) fprintf(stderr, "ios_smoke: vmia_ios_snapshot failed (%d): %s\n", snap_err, smsg);
        } else {
            fprintf(stderr, "ios_smoke: guest exited before tick 1\n");
            snap_err = 1;
        }
    }

    int waited = -1;
    vmia_ios_wait(inst, &waited);
    vmia_ios_destroy(inst);
    if (!ctx.exited || ctx.exit_status != waited) abort();
    pthread_cond_destroy(&ctx.cond);
    pthread_mutex_destroy(&ctx.lock);
    return snap_err || missing ? 125 : waited;
}

static int count_descriptors(void) {
    int n = 0;
    for (int fd = 0; fd < 1024; ++fd) n += fcntl(fd, F_GETFD) >= 0;
    return n;
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "--lifecycle")) return run_once(argc, argv, 0);
    // Reuse the embedding process across failed starts and normal exits.
    // Warm up first so the loader's own persistent files are accounted for.
    int initial = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if (run_once(argc - 1, argv + 1, 1) || run_once(argc - 1, argv + 1, 0)) return 125;
        int n = count_descriptors();
        if (!i) initial = n;
        if (n > initial) {
            fprintf(stderr, "ios_smoke: descriptors grew from %d to %d\n", initial, n);
            return 125;
        }
    }
    return 0;
}
