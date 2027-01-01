#include "worker_start.h"

#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char MAGIC[8] = "VMIAWS1";

void worker_start_of_instance(const RunSpec *spec, WorkerStart *start) {
    start->debug = spec->debug;
    start->trace = run_spec_trace(spec);
    start->cpu = spec->cpu;
    start->insn_policy = spec->insn_policy;
    start->engine = spec->engine;
    start->egress = spec->egress;
    start->dns = spec->dns;
    start->allow_setuid = spec->allow_setuid;
    start->gui = spec->gui;
    start->gpu = spec->gpu;
    start->audio = spec->audio;
    start->tty = spec->tty;
    start->unsafe = spec->unsafe;
    start->boot_darwin = spec->boot_darwin;
    start->tty_cols = (uint16_t)(spec->tty_cols > 0 ? spec->tty_cols : 0);
    start->tty_rows = (uint16_t)(spec->tty_rows > 0 ? spec->tty_rows : 0);
}

typedef struct {
    char *data;
    size_t size, capacity;
    int error;
} Writer;

static void put(Writer *out, const char *text, size_t length) {
    if (out->error) return;
    if (length > WORKER_START_BYTES - out->size) {
        out->error = -LINUX_E2BIG;
        return;
    }
    if (out->size + length > out->capacity) {
        size_t capacity = out->capacity ? out->capacity : 4096;
        while (capacity < out->size + length) capacity *= 2;
        char *grown = realloc(out->data, capacity);
        if (!grown) {
            out->error = -LINUX_ENOMEM;
            return;
        }
        out->data = grown;
        out->capacity = capacity;
    }
    memcpy(out->data + out->size, text, length);
    out->size += length;
}

static void pair(Writer *out, const char *key, const char *value) {
    if (!value) return;
    put(out, key, strlen(key) + 1);
    put(out, value, strlen(value) + 1);
}

static void each(Writer *out, const char *key, const RunStrings *items) {
    for (size_t i = 0; i < items->count; ++i) pair(out, key, items->items[i]);
}

int worker_start_encode(const WorkerStart *start, char **data, size_t *size) {
    *data = NULL;
    *size = 0;
    Writer out = {0};
    put(&out, MAGIC, sizeof(MAGIC));
    each(&out, "arg", &start->argv);
    each(&out, "env", &start->env);
    each(&out, "debug", &start->debug);
    each(&out, "publish", &start->publish);
    pair(&out, "cwd", start->cwd);
    pair(&out, "user", start->user);
    pair(&out, "trace", start->trace);
    pair(&out, "cpu", start->cpu);
    pair(&out, "platform", start->platform);
    pair(&out, "insn-policy", start->insn_policy);
    pair(&out, "engine", start->engine);
    pair(&out, "egress", start->egress);
    pair(&out, "dns", start->dns);
    pair(&out, "remap", start->remap);
    pair(&out, "restore-url", start->restore_url);
    pair(&out, "gui", start->gui);
    pair(&out, "root-url", start->root_url);
    char numbuf[32];
    if (start->restore_member_count > 1) {
        snprintf(numbuf, sizeof(numbuf), "%u", start->restore_member);
        pair(&out, "restore-member", numbuf);
        snprintf(numbuf, sizeof(numbuf), "%u", start->restore_member_count);
        pair(&out, "restore-member-count", numbuf);
        if (start->restore_member_pid > 0) {
            snprintf(numbuf, sizeof(numbuf), "%u", start->restore_member_pid);
            pair(&out, "restore-member-pid", numbuf);
        }
    }
    pair(&out, "allow-setuid", start->allow_setuid ? "1" : NULL);
    pair(&out, "restore", start->restore ? "1" : NULL);
    pair(&out, "pinned-pack", start->pinned_pack ? "1" : NULL);
    pair(&out, "standby", start->standby ? "1" : NULL);
    pair(&out, "restore-lazy", start->restore_lazy ? "1" : NULL);
    pair(&out, "saved-clock", start->saved_clock ? "1" : NULL);
    pair(&out, "ready", start->ready ? "1" : NULL);
    pair(&out, "gpu", start->gpu == RUN_GPU_ON ? "1" : start->gpu == RUN_GPU_OFF ? "0" : NULL);
    pair(&out, "audio", start->audio ? "1" : NULL);
    pair(&out, "unsafe", start->unsafe ? "1" : NULL);
    pair(&out, "boot-darwin", start->boot_darwin ? "1" : NULL);
    if (start->tty) {
        char tty_buf[32];
        snprintf(tty_buf, sizeof(tty_buf), "%ux%u", (unsigned)start->tty_cols, (unsigned)start->tty_rows);
        pair(&out, "tty", tty_buf);
    }
    if (out.error) {
        free(out.data);
        return out.error;
    }
    *data = out.data;
    *size = out.size;
    return 0;
}

// A once-only setting: 0 to set it, else -LINUX_EINVAL.
static int once(const char **field, const char *value) {
    if (*field) return -LINUX_EINVAL;
    *field = value;
    return 0;
}

static int add(RunStrings *strings, const char *value) { return run_strings_add(strings, value) ? -LINUX_ENOMEM : 0; }

// A flag: only "1" sets it, and only once.
static int flag(bool *field, const char *value) {
    if (*field || strcmp(value, "1")) return -LINUX_EINVAL;
    *field = true;
    return 0;
}

int worker_start_decode(const char *data, size_t size, WorkerStart *start) {
    *start = (WorkerStart){0};
    // Every string ends by its NUL inside the record, the last one at its end.
    if (size < sizeof(MAGIC) || size > WORKER_START_BYTES || memcmp(data, MAGIC, sizeof(MAGIC)) || data[size - 1])
        return -LINUX_EINVAL;
    int error = 0;
    for (size_t at = sizeof(MAGIC); !error && at < size;) {
        const char *key = data + at;
        at += strlen(key) + 1;
        if (at >= size) {
            error = -LINUX_EINVAL;
            break;
        }
        const char *value = data + at;
        at += strlen(value) + 1;
        if (!strcmp(key, "arg")) error = add(&start->argv, value);
        else if (!strcmp(key, "env")) error = add(&start->env, value);
        else if (!strcmp(key, "debug")) error = add(&start->debug, value);
        else if (!strcmp(key, "publish")) error = add(&start->publish, value);
        else if (!strcmp(key, "cwd")) error = once(&start->cwd, value);
        else if (!strcmp(key, "user")) error = once(&start->user, value);
        else if (!strcmp(key, "trace")) error = once(&start->trace, value);
        else if (!strcmp(key, "cpu")) error = once(&start->cpu, value);
        else if (!strcmp(key, "platform")) error = once(&start->platform, value);
        else if (!strcmp(key, "insn-policy")) error = once(&start->insn_policy, value);
        else if (!strcmp(key, "engine")) error = once(&start->engine, value);
        else if (!strcmp(key, "egress")) error = once(&start->egress, value);
        else if (!strcmp(key, "dns")) error = once(&start->dns, value);
        else if (!strcmp(key, "remap")) error = once(&start->remap, value);
        else if (!strcmp(key, "restore-url")) error = once(&start->restore_url, value);
        else if (!strcmp(key, "gui")) error = once(&start->gui, value);
        else if (!strcmp(key, "root-url")) error = once(&start->root_url, value);
        else if (!strcmp(key, "restore-member")) {
            char *end = NULL;
            unsigned long v = strtoul(value, &end, 10);
            if (!*value || (end && *end) || v > UINT32_MAX) error = -LINUX_EINVAL;
            else start->restore_member = (uint32_t)v;
        } else if (!strcmp(key, "restore-member-count")) {
            char *end = NULL;
            unsigned long v = strtoul(value, &end, 10);
            if (!*value || (end && *end) || v > UINT32_MAX) error = -LINUX_EINVAL;
            else start->restore_member_count = (uint32_t)v;
        } else if (!strcmp(key, "restore-member-pid")) {
            char *end = NULL;
            unsigned long v = strtoul(value, &end, 10);
            if (!*value || (end && *end) || v > UINT32_MAX) error = -LINUX_EINVAL;
            else start->restore_member_pid = (uint32_t)v;
        } else if (!strcmp(key, "allow-setuid")) error = flag(&start->allow_setuid, value);
        else if (!strcmp(key, "restore")) error = flag(&start->restore, value);
        else if (!strcmp(key, "pinned-pack")) error = flag(&start->pinned_pack, value);
        else if (!strcmp(key, "standby")) error = flag(&start->standby, value);
        else if (!strcmp(key, "restore-lazy")) error = flag(&start->restore_lazy, value);
        else if (!strcmp(key, "saved-clock")) error = flag(&start->saved_clock, value);
        else if (!strcmp(key, "ready")) error = flag(&start->ready, value);
        else if (!strcmp(key, "gpu")) {
            if (!strcmp(value, "1")) start->gpu = RUN_GPU_ON;
            else if (!strcmp(value, "0")) start->gpu = RUN_GPU_OFF;
            else error = -LINUX_EINVAL;
        }
        else if (!strcmp(key, "audio")) error = flag(&start->audio, value);
        else if (!strcmp(key, "unsafe")) error = flag(&start->unsafe, value);
        else if (!strcmp(key, "boot-darwin")) error = flag(&start->boot_darwin, value);
        else if (!strcmp(key, "tty")) {
            unsigned cols = 0, rows = 0;
            if (start->tty || sscanf(value, "%ux%u", &cols, &rows) != 2 || cols > 65535u || rows > 65535u)
                error = -LINUX_EINVAL;
            else {
                start->tty = true;
                start->tty_cols = (uint16_t)cols;
                start->tty_rows = (uint16_t)rows;
            }
        }
        else error = -LINUX_EINVAL;
    }
    if (!error && !start->restore && !start->argv.count) error = -LINUX_EINVAL;
    if (error) worker_start_free(start);
    return error;
}

void worker_start_free(WorkerStart *start) {
    free(start->argv.items);
    free(start->env.items);
    free(start->debug.items);
    free(start->publish.items);
    *start = (WorkerStart){0};
}
