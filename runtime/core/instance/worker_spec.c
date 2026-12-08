#include "core/instance/worker_spec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int worker_spec_from_run(const RunSpec *spec, char *const *caller, WorkerSpec *out) {
    *out = (WorkerSpec){
        .user = spec->user, .allow_setuid = spec->allow_setuid, .trace = run_spec_trace(spec), .cpu = spec->cpu,
        .insn_policy = spec->insn_policy, .egress = spec->egress, .dns = spec->dns, .restore = spec->restore != NULL,
    };
    for (size_t i = 0; i < spec->debug.count; ++i)
        if (run_strings_add(&out->debug, spec->debug.items[i])) goto fail;
    for (size_t i = 0; i < spec->argv.count; ++i)
        if (run_strings_add(&out->argv, spec->argv.items[i])) goto fail;
    for (size_t i = 0; out->restore && i < spec->remap.count; ++i)
        if (run_strings_add(&out->remap, spec->remap.items[i])) goto fail;
    if (!out->restore && run_spec_environment(spec, caller, &out->env)) goto fail;
    return 0;
fail:
    worker_spec_free(out);
    return -1;
}

// The bytes being written: grown as they come.
typedef struct {
    char *data;
    size_t used, capacity;
    int failed;
} Bytes;

static void put(Bytes *bytes, const char *key, const char *value) {
    size_t key_length = strlen(key), value_length = value ? strlen(value) + 1 : 0;
    size_t need = key_length + value_length + 1;
    if (bytes->failed) return;
    if (bytes->capacity - bytes->used < need) {
        size_t capacity = bytes->capacity ? bytes->capacity : 256;
        while (capacity - bytes->used < need) capacity *= 2;
        char *data = realloc(bytes->data, capacity);
        if (!data) {
            bytes->failed = 1;
            return;
        }
        bytes->data = data;
        bytes->capacity = capacity;
    }
    char *at = bytes->data + bytes->used;
    memcpy(at, key, key_length);
    if (value) {
        at[key_length] = '=';
        memcpy(at + key_length + 1, value, value_length - 1);
    }
    at[need - 1] = 0;
    bytes->used += need;
}

static void put_all(Bytes *bytes, const char *key, const RunStrings *strings) {
    for (size_t i = 0; i < strings->count; ++i) put(bytes, key, strings->items[i]);
}

int worker_spec_encode(const WorkerSpec *spec, char **out, size_t *size) {
    for (size_t i = 0; i < spec->env.count; ++i)
        if (!strchr(spec->env.items[i], '=')) return -1;
    Bytes bytes = {0};
    if (spec->user) put(&bytes, "user", spec->user);
    if (spec->allow_setuid) put(&bytes, "allow-setuid", NULL);
    if (spec->trace) put(&bytes, "trace", spec->trace);
    if (spec->cpu) put(&bytes, "cpu", spec->cpu);
    if (spec->insn_policy) put(&bytes, "insn-policy", spec->insn_policy);
    if (spec->egress) put(&bytes, "egress", spec->egress);
    if (spec->dns) put(&bytes, "dns", spec->dns);
    put_all(&bytes, "debug", &spec->debug);
    put_all(&bytes, "env", &spec->env);
    put_all(&bytes, "arg", &spec->argv);
    if (spec->restore) put(&bytes, "restore", NULL);
    put_all(&bytes, "remap", &spec->remap);
    if (bytes.failed) {
        free(bytes.data);
        return -1;
    }
    *out = bytes.data;
    *size = bytes.used;
    return 0;
}

static int refuse(char *message, size_t capacity, const char *why, const char *what) {
    snprintf(message, capacity, "the worker's specification: %s%s%.64s", why, what ? ": " : "", what ? what : "");
    return -1;
}

int worker_spec_decode(char *data, size_t size, WorkerSpec *out, char *message, size_t capacity) {
    *out = (WorkerSpec){0};
    if (size && data[size - 1]) return refuse(message, capacity, "its last string is not ended", NULL);
    for (char *entry = data, *next; entry < data + size; entry = next) {
        next = entry + strlen(entry) + 1;
        char *equals = strchr(entry, '=');
        const char *value = equals ? equals + 1 : NULL;
        if (equals) *equals = 0;
        // Each key once, but the lists; each with a value, but the switches.
        const char **single = !strcmp(entry, "user") ? &out->user
                              : !strcmp(entry, "trace") ? &out->trace
                              : !strcmp(entry, "cpu") ? &out->cpu
                              : !strcmp(entry, "insn-policy") ? &out->insn_policy
                              : !strcmp(entry, "egress") ? &out->egress
                              : !strcmp(entry, "dns") ? &out->dns : NULL;
        RunStrings *list = !strcmp(entry, "debug") ? &out->debug
                           : !strcmp(entry, "env") ? &out->env
                           : !strcmp(entry, "arg") ? &out->argv
                           : !strcmp(entry, "remap") ? &out->remap : NULL;
        bool *flag = !strcmp(entry, "allow-setuid") ? &out->allow_setuid : !strcmp(entry, "restore") ? &out->restore : NULL;
        int wrong;
        if (single) wrong = !value || *single;
        else if (list) wrong = !value || (list == &out->env && !strchr(value, '='));
        else if (flag) wrong = value || *flag;
        else {
            worker_spec_free(out);
            return refuse(message, capacity, "no such key", entry);
        }
        if (wrong) {
            worker_spec_free(out);
            return refuse(message, capacity, "a key twice, or its value missing or not wanted", entry);
        }
        if (single) *single = value;
        else if (flag) *flag = true;
        else if (run_strings_add(list, value)) {
            worker_spec_free(out);
            return refuse(message, capacity, "out of memory", NULL);
        }
    }
    if (out->restore == (out->argv.count != 0)) {
        worker_spec_free(out);
        return refuse(message, capacity, out->restore ? "a restore with a program" : "no program to run", NULL);
    }
    if (out->remap.count && !out->restore) {
        worker_spec_free(out);
        return refuse(message, capacity, "a remap without a restore", NULL);
    }
    return 0;
}

void worker_spec_free(WorkerSpec *spec) {
    free(spec->debug.items);
    free(spec->env.items);
    free(spec->argv.items);
    free(spec->remap.items);
    spec->debug = spec->env = spec->argv = spec->remap = (RunStrings){0};
}
