// vmia-aot-build: builds an image of AArch64 translations made ahead of time (engine/shadow/share_aot.h;
// refactor/32-no-jit.md, M5) from a profile of the units that ran and the files they are of.
//
//   vmia-aot-build -o IMAGE [-p PROFILE]... [--cpu BASELINE] [--window MODE] (--root DIR | FILE...)
//
//   -o IMAGE         the image to write
//   -p PROFILE       a profile (shadow_aot_profile_format: what an engine ran, aarch64_shadow_profile);
//                    several are joined. Default: the standard input
//   --cpu BASELINE   the CPU baseline the guest is held to (armv8, armv8-crypto, armv8-crypto-lse,
//                    ...), on a device that has all of it; default: none held, as an engine without
//                    a CPU model translates (the engine tests)
//   --window MODE    the guest window the code runs in: none, linear, linear4g (default: linear4g,
//                    a guest process's window on a device), chunked:SHIFT
//   --root DIR       the files are those under DIR (a base image's root, as packaged); or the FILEs
//
// A file is matched to the profile's regions by its content (size and SHA-256), wherever it is:
// a file that changed since the profile was made matches nothing, and its units are left out.
// Prints what it built. Runs on any host: the translator is a library of the build machine.
//
// Exit status: 0, 1 when nothing could be built (a profile that is not one, no file, no memory),
// 2 for a command line it does not understand.

#include "arch/aarch64/insn_isa.h"
#include "arch/aarch64/shadow_emit.h"
#include "core/util/sha256.h"
#include "engine/shadow/aarch64_aot.h"
#include "engine/shadow/share_aot.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// shadow_entry.S is the device's: only aarch64_build_bank_header refers to it, which a build never
// calls (the engine writes a bank's header where it runs).
const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_direct[1], aarch64_shadow_bank_hit[1],
    aarch64_shadow_bank_miss[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_learn_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

static void usage(void) {
    fprintf(stderr, "usage: vmia-aot-build -o IMAGE [-p PROFILE]... [--cpu BASELINE] [--window MODE] "
                    "(--root DIR | FILE...)\n");
    exit(2);
}

static char *read_all(FILE *in, size_t *size) {
    size_t capacity = 1 << 16, used = 0;
    char *text = malloc(capacity);
    while (text) {
        size_t n = fread(text + used, 1, capacity - used, in);
        used += n;
        if (used < capacity) break;
        char *grown = realloc(text, capacity *= 2);
        if (!grown) free(text);
        text = grown;
    }
    *size = used;
    return text;
}

// The profile's units, and the regions they are of (each once).
static ShadowAotProfileUnit *units;
static size_t unit_count;
static AArch64AotRegion *regions;
static size_t region_count;
static unsigned char **region_bytes; // NULL until a file of its content is found

static int read_profile(FILE *in, const char *name) {
    size_t size, line;
    char *text = read_all(in, &size);
    ShadowAotProfileUnit *more;
    size_t count;
    if (!text || shadow_aot_profile_parse(text, size, &more, &count, &line)) {
        fprintf(stderr, "vmia-aot-build: %s: not a profile (line %zu)\n", name, line);
        free(text);
        return -1;
    }
    free(text);
    ShadowAotProfileUnit *all = realloc(units, (unit_count + count + 1) * sizeof(*all));
    if (!all) return -1;
    memcpy(all + unit_count, more, count * sizeof(*more));
    free(more);
    units = all;
    unit_count += count;
    return 0;
}

static int same_region(const ShadowShareRegionKey *a, const ShadowShareRegionKey *b) {
    return a->kind == b->kind && !memcmp(a->identity, b->identity, sizeof(a->identity)) && a->origin == b->origin &&
           a->start == b->start && a->end == b->end;
}

static int collect_regions(void) {
    for (size_t i = 0; i < unit_count; ++i) {
        size_t r = 0;
        while (r < region_count && !same_region(&regions[r].key, &units[i].key)) ++r;
        if (r < region_count) continue;
        AArch64AotRegion *grown = realloc(regions, (region_count + 1) * sizeof(*grown));
        unsigned char **bytes = realloc(region_bytes, (region_count + 1) * sizeof(*bytes));
        if (grown) regions = grown;
        if (bytes) region_bytes = bytes;
        if (!grown || !bytes) return -1;
        regions[region_count] = (AArch64AotRegion){.key = units[i].key};
        region_bytes[region_count++] = NULL;
    }
    return 0;
}

static size_t files_matched;

// The file `path`: the regions of its content get their bytes.
static void consider(const char *path) {
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) return;
    int wanted = 0;
    for (size_t r = 0; r < region_count; ++r) wanted |= !region_bytes[r] && regions[r].key.identity[0] == (uint64_t)st.st_size;
    if (!wanted) return;
    FILE *in = fopen(path, "rb");
    if (!in) return;
    size_t size;
    char *file = read_all(in, &size);
    fclose(in);
    if (!file) return;
    ShadowContentIdentity content = {.size = size};
    sha256(file, size, content.sha256);
    int matched = 0;
    for (size_t r = 0; r < region_count; ++r) {
        const ShadowShareRegionKey *key = &regions[r].key;
        ShadowShareRegionKey mine = shadow_share_content_key(&content, key->start, key->end - key->start,
                                                             key->start - key->origin);
        if (region_bytes[r] || !same_region(&mine, key)) continue;
        // The region as the guest maps it: the file from start - origin, zeros past its end.
        uint64_t length = key->end - key->start, from = key->start - key->origin;
        unsigned char *bytes = calloc(1, (size_t)length);
        if (!bytes) continue;
        if (from < size) memcpy(bytes, file + from, (size_t)(size - from < length ? size - from : length));
        region_bytes[r] = bytes;
        regions[r].bytes = bytes;
        matched = 1;
    }
    files_matched += (size_t)matched;
    if (matched) printf("vmia-aot-build: %s\n", path);
    free(file);
}

static void walk(const char *dir, int depth) {
    if (depth > 64) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *entry;
    while ((entry = readdir(d))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        size_t length = strlen(dir) + strlen(entry->d_name) + 2;
        char *path = malloc(length);
        if (!path) continue;
        snprintf(path, length, "%s/%s", dir, entry->d_name);
        struct stat st;
        // Links are followed only to files: a root's links point anywhere on the build machine.
        if (!lstat(path, &st)) {
            if (S_ISDIR(st.st_mode)) walk(path, depth + 1);
            else if (S_ISREG(st.st_mode)) consider(path);
        }
        free(path);
    }
    closedir(d);
}

int main(int argc, char **argv) {
    const char *out = NULL, *root = NULL, *cpu_name = NULL;
    AArch64AotTarget target = {.window = AARCH64_WINDOW_LINEAR_4G};
    int profiles = 0, first_file = argc;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(arg, "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(arg, "--cpu") && i + 1 < argc) cpu_name = argv[++i];
        else if (!strcmp(arg, "-p") && i + 1 < argc) {
            const char *name = argv[++i];
            FILE *in = fopen(name, "r");
            if (!in) {
                fprintf(stderr, "vmia-aot-build: %s: %s\n", name, strerror(errno));
                return 1;
            }
            int bad = read_profile(in, name);
            fclose(in);
            if (bad) return 1;
            ++profiles;
        } else if (!strcmp(arg, "--window") && i + 1 < argc) {
            const char *mode = argv[++i];
            if (!strcmp(mode, "none")) target.window = AARCH64_WINDOW_NONE;
            else if (!strcmp(mode, "linear")) target.window = AARCH64_WINDOW_LINEAR;
            else if (!strcmp(mode, "linear4g")) target.window = AARCH64_WINDOW_LINEAR_4G;
            else if (!strncmp(mode, "chunked:", 8)) {
                char *end;
                unsigned long shift = strtoul(mode + 8, &end, 10);
                if (*end || shift < 12 || shift > 32) usage();
                target.window = AARCH64_WINDOW_CHUNKED;
                target.window_shift = (unsigned)shift;
            } else usage();
        } else if (arg[0] == '-') usage();
        else {
            first_file = i;
            break;
        }
    }
    if (!out || (!root && first_file == argc) || (root && first_file != argc)) usage();
    if (!profiles && read_profile(stdin, "standard input")) return 1;

    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    if (cpu_name) {
        int baseline = guest_cpu_baseline_parse(aarch64_isa_translator.machine, cpu_name);
        // A device with the whole baseline (none emulated): the policy the engine has there.
        const char *wrong = baseline < 0 ? "not a baseline"
                                         : guest_cpu_model_init(&cpu, aarch64_isa_translator.machine,
                                                                (GuestCpuBaseline)baseline, NULL, NULL);
        if (wrong || baseline == GUEST_CPU_HOST) {
            fprintf(stderr, "vmia-aot-build: --cpu %s: %s\n", cpu_name, wrong ? wrong : "not a named baseline");
            return 2;
        }
        guest_isa_policy_init(&isa, &cpu, NULL, &aarch64_isa_translator);
        target.cpu = &cpu;
        target.isa = &isa;
    }

    if (collect_regions()) return 1;
    if (root) walk(root, 0);
    for (int i = first_file; i < argc; ++i) consider(argv[i]);
    size_t found = 0;
    for (size_t r = 0; r < region_count; ++r) found += region_bytes[r] != NULL;
    if (!found) {
        fprintf(stderr, "vmia-aot-build: no file has the content of a region of the profile\n");
        return 1;
    }
    // Only the regions whose file was found.
    size_t kept = 0;
    for (size_t r = 0; r < region_count; ++r)
        if (region_bytes[r]) regions[kept++] = regions[r];

    unsigned char *image;
    size_t size;
    AArch64AotStats stats;
    const char *why;
    if (aarch64_aot_build(&target, regions, kept, units, unit_count, &image, &size, &stats, &why)) {
        fprintf(stderr, "vmia-aot-build: %s\n", why);
        return 1;
    }
    FILE *file = fopen(out, "wb");
    if (!file || fwrite(image, 1, size, file) != size || fclose(file)) {
        fprintf(stderr, "vmia-aot-build: %s: %s\n", out, strerror(errno));
        return 1;
    }
    printf("vmia-aot-build: %s: %zu of %zu regions found in %zu files; %zu units, %zu translated, %zu refused, "
           "%zu of no file found; %zu of %zu direct branches out linked; %zu bytes of code, %zu bytes\n",
           out, found, region_count, files_matched, stats.units, stats.translated, stats.refused, stats.missing,
           stats.linked, stats.exits, stats.code_bytes, size);
    free(image);
    for (size_t r = 0; r < region_count; ++r) free(region_bytes[r]);
    free(region_bytes);
    free(regions);
    free(units);
    return 0;
}
