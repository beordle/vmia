#include "worker_start.h"
#include "process.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char MAGIC[8] = "VMIAWS1";

typedef struct {
    char *data;
    size_t size, capacity;
    int error;
} Writer;

static void put(Writer *out, const char *text) {
    size_t length = strlen(text) + 1;
    if (out->error) return;
    if (length > WORKER_START_BYTES - out->size) {
        out->error = E2BIG;
        return;
    }
    if (out->size + length > out->capacity) {
        size_t capacity = out->capacity ? out->capacity : 4096;
        while (capacity < out->size + length) capacity *= 2;
        char *grown = realloc(out->data, capacity);
        if (!grown) {
            out->error = ENOMEM;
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
    put(out, key);
    put(out, value);
}

static void each(Writer *out, const char *key, const RunStrings *items) {
    for (size_t i = 0; i < items->count; ++i) pair(out, key, items->items[i]);
}

int worker_start_encode(const WorkerStart *start, char **data, size_t *size) {
    Writer out = {0};
    put(&out, MAGIC);
    each(&out, "arg", &start->argv);
    each(&out, "env", &start->env);
    each(&out, "debug", &start->debug);
    each(&out, "publish", &start->publish);
    pair(&out, "cwd", start->cwd);
    pair(&out, "user", start->user);
    pair(&out, "trace", start->trace);
    pair(&out, "cpu", start->cpu);
    pair(&out, "insn-policy", start->insn_policy);
    pair(&out, "egress", start->egress);
    pair(&out, "dns", start->dns);
    pair(&out, "allow-setuid", start->allow_setuid ? "1" : NULL);
    pair(&out, "restore", start->restore ? "1" : NULL);
    pair(&out, "ready", start->ready ? "1" : NULL);
    if (out.error) {
        free(out.data);
        return out.error;
    }
    *data = out.data;
    *size = out.size;
    return 0;
}

static int read_whole(int fd, char *bytes, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t count = pread(fd, bytes + done, size - done, (off_t)done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? errno : EINVAL;
        done += (size_t)count;
    }
    return 0;
}

// A once-only setting: NULL to set it, else EINVAL.
static int once(const char **field, const char *value) {
    if (*field) return EINVAL;
    *field = value;
    return 0;
}

int worker_start_read(int fd, char **bytes, WorkerStart *start) {
    *start = (WorkerStart){0};
    *bytes = NULL;
    struct stat status;
    if (fstat(fd, &status)) return errno;
    if (!S_ISREG(status.st_mode) || status.st_size < (off_t)sizeof(MAGIC) || status.st_size > WORKER_START_BYTES)
        return EINVAL;
    size_t size = (size_t)status.st_size;
    char *data = malloc(size);
    if (!data) return ENOMEM;
    int error = read_whole(fd, data, size);
    // Every string ends by its NUL inside the record, the last one at its end.
    if (!error && (memcmp(data, MAGIC, sizeof(MAGIC)) || data[size - 1])) error = EINVAL;
    for (size_t at = sizeof(MAGIC); !error && at < size;) {
        const char *key = data + at;
        at += strlen(key) + 1;
        if (at >= size) {
            error = EINVAL;
            break;
        }
        const char *value = data + at;
        at += strlen(value) + 1;
        if (!strcmp(key, "arg")) error = run_strings_add(&start->argv, value) ? ENOMEM : 0;
        else if (!strcmp(key, "env")) error = run_strings_add(&start->env, value) ? ENOMEM : 0;
        else if (!strcmp(key, "debug")) error = run_strings_add(&start->debug, value) ? ENOMEM : 0;
        else if (!strcmp(key, "publish")) error = run_strings_add(&start->publish, value) ? ENOMEM : 0;
        else if (!strcmp(key, "cwd")) error = once(&start->cwd, value);
        else if (!strcmp(key, "user")) error = once(&start->user, value);
        else if (!strcmp(key, "trace")) error = once(&start->trace, value);
        else if (!strcmp(key, "cpu")) error = once(&start->cpu, value);
        else if (!strcmp(key, "insn-policy")) error = once(&start->insn_policy, value);
        else if (!strcmp(key, "egress")) error = once(&start->egress, value);
        else if (!strcmp(key, "dns")) error = once(&start->dns, value);
        else if (!strcmp(key, "allow-setuid") && !strcmp(value, "1")) start->allow_setuid = true;
        else if (!strcmp(key, "restore") && !strcmp(value, "1")) start->restore = true;
        else if (!strcmp(key, "ready") && !strcmp(value, "1")) start->ready = true;
        else error = EINVAL;
    }
    if (!error && !start->restore && !start->argv.count) error = EINVAL;
    if (error) {
        worker_start_free(start);
        free(data);
        return error;
    }
    *bytes = data;
    return 0;
}

void worker_start_free(WorkerStart *start) {
    free(start->argv.items);
    free(start->env.items);
    free(start->debug.items);
    free(start->publish.items);
    *start = (WorkerStart){0};
}

void worker_start_ready(const WorkerStart *start) {
    static bool said;
    if (!start->ready || said) return;
    said = true;
    static const char ready = 1;
    while (write(WORKER_READY_FD, &ready, 1) < 0 && errno == EINTR) {}
    close(WORKER_READY_FD);
}
