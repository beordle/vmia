#include "run_spec.h"

#include <stdlib.h>
#include <string.h>

// Makes room for one more item of `size` bytes in *items, which holds `count`. Capacities are the
// powers of two, so the count alone says when to grow.
static int grow(void **items, size_t count, size_t size) {
    if (count && (count & (count - 1))) return 0;
    size_t capacity = count ? count * 2 : 1;
    void *grown = realloc(*items, capacity * size);
    if (!grown) return -1;
    *items = grown;
    return 0;
}

int run_strings_add(RunStrings *strings, const char *item) {
    void *items = strings->items;
    if (grow(&items, strings->count, sizeof(*strings->items))) return -1;
    strings->items = items;
    strings->items[strings->count++] = item;
    return 0;
}

int run_spec_add_mount(RunSpec *spec, const RunMount *mount) {
    void *items = spec->mounts;
    if (grow(&items, spec->mount_count, sizeof(*spec->mounts))) return -1;
    spec->mounts = items;
    spec->mounts[spec->mount_count++] = *mount;
    return 0;
}

int run_spec_add_serial(RunSpec *spec, const RunSerial *serial) {
    void *items = spec->serials;
    if (grow(&items, spec->serial_count, sizeof(*spec->serials))) return -1;
    spec->serials = items;
    spec->serials[spec->serial_count++] = *serial;
    return 0;
}

const char *run_spec_cpu(const RunSpec *spec, const char *portable_baseline) {
    if (spec->cpu) return strcmp(spec->cpu, "host") ? spec->cpu : NULL;
    return spec->name ? portable_baseline : NULL;
}

void run_spec_free(RunSpec *spec) {
    free(spec->mounts);
    free(spec->serials);
    free(spec->argv.items);
    free(spec->env.items);
    free(spec->publish.items);
    free(spec->debug.items);
    free(spec->remap.items);
    *spec = (RunSpec){0};
}
