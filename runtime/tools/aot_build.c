// vmia-aot-build: builds translations made ahead of time (refactor/39-aot.md; engine/shadow/share_aot.h)
// from a profile of the units that ran and the files they are of, with the translator of the guest's
// instruction set and the target's (engine/aot/aot.h).
//
//   vmia-aot-build -o OUT [--target ARCH] [--guest ARCH] [-p PROFILE]... [--cpu BASELINE] [--window MODE]
//                  (--root DIR | FILE...)
//
//   -o OUT           the image to write; an image of modules (WebAssembly) writes its modules into the
//                    directory OUT.d, each as HEX.wasm, HEX its SHA-256
//   --target ARCH    what the code runs on: aarch64 (default)
//   --guest ARCH     the guest's instruction set: x86_64 for wasm32, else the target's (default)
//   -p PROFILE       a profile (shadow_aot_profile_format: what an engine or the WebAssembly worker
//                    ran); several are joined. Default: the standard input
//   --cpu BASELINE   the CPU baseline the guest is held to (aarch64: armv8, armv8-crypto, ..., on a
//                    device that has all of it, default none held)
//   --window MODE    aarch64: the guest window the code runs in: none, linear, linear4g (default: a
//                    guest process's window on a device), chunked:SHIFT
//   --root DIR       the files are those under DIR (a base image's root, as packaged); or the FILEs
//
// Translators (guest on target): aarch64 on aarch64, the shadow translator (aarch64_shadow_aot).
//
// A file is matched to the profile's regions by its content (size and SHA-256), wherever it is:
// a file that changed since the profile was made matches nothing, and its units are left out.
// Prints what it built. Runs on any host: the translators are a library of the build machine.
//
// Exit status: 0, 1 when nothing could be built (a profile that is not one, no file, no memory),
// 2 for a command line it does not understand.

#define _POSIX_C_SOURCE 200809L

#include "core/util/sha256.h"
#include "engine/aot/aot.h"
#include "engine/aot/ir_wasm.h"
#include "engine/shadow/aarch64_aot.h"
#include "engine/shadow/share_aot.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// shadow_entry.S is the device's: only aarch64_build_bank_header refers to it, which a build never
// calls (the engine writes a bank's header where it runs).
const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_direct[1], aarch64_shadow_bank_hit[1],
    aarch64_shadow_bank_miss[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_learn_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

static const AotTranslator *const translators[] = {&aarch64_shadow_aot, &x86_64_wasm_aot};

static const struct {
    const char *name;
    unsigned arch;
} arches[] = {{"x86_64", SHADOW_ARCH_X86_64}, {"aarch64", SHADOW_ARCH_AARCH64}, {"wasm32", SHADOW_ARCH_WASM32}};

static unsigned arch_named(const char *name) {
    for (size_t i = 0; i < sizeof(arches) / sizeof(arches[0]); ++i)
        if (!strcmp(arches[i].name, name)) return arches[i].arch;
    return 0;
}

static void usage(void) {
    fprintf(stderr, "usage: vmia-aot-build -o OUT [--target ARCH] [--guest ARCH] [-p PROFILE]... [--cpu BASELINE] "
                    "[--window MODE] [--opt default|aggressive|max] [--wasm-opt PATH] (--root DIR | FILE...)\n");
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
static AotRegion *regions;
static size_t region_count;
static unsigned char **region_bytes; // NULL until a file of its content is found

static int read_profile(FILE *in, const char *name) {
    size_t size, line = 0;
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
        AotRegion *grown = realloc(regions, (region_count + 1) * sizeof(*grown));
        unsigned char **bytes = realloc(region_bytes, (region_count + 1) * sizeof(*bytes));
        if (grown) regions = grown;
        if (bytes) region_bytes = bytes;
        if (!grown || !bytes) return -1;
        regions[region_count] = (AotRegion){.key = units[i].key};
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

static int write_file(const char *path, const unsigned char *bytes, size_t size) {
    FILE *file = fopen(path, "wb");
    if (!file || fwrite(bytes, 1, size, file) != size || fclose(file)) {
        fprintf(stderr, "vmia-aot-build: %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

// The modules of `out` into the directory OUT.d, each named by its SHA-256.
static int write_modules(const char *out_path, const AotOutput *out) {
    size_t length = strlen(out_path) + 3 + 64 + 6;
    char *path = malloc(length);
    if (!path) return -1;
    snprintf(path, length, "%s.d", out_path);
    if (mkdir(path, 0777) && errno != EEXIST) {
        fprintf(stderr, "vmia-aot-build: %s: %s\n", path, strerror(errno));
        free(path);
        return -1;
    }
    for (size_t m = 0; m < out->module_count; ++m) {
        char *name = path + strlen(out_path) + 2;
        *name++ = '/';
        for (int b = 0; b < 32; ++b) snprintf(name + 2 * b, 3, "%02x", out->modules[m].sha256[b]);
        memcpy(name + 64, ".wasm", 6);
        if (write_file(path, out->modules[m].bytes, out->modules[m].size)) {
            free(path);
            return -1;
        }
        path[strlen(out_path) + 2] = 0;
    }
    free(path);
    return 0;
}

typedef struct {
    const char *tool;
    size_t modules;
    size_t bytes_before;
    size_t bytes_after;
} WasmOptCtx;

// Runs Binaryen `wasm-opt -O3` on one emitted Wasm module (for --opt=max), replacing *bytes/*size.
static int run_wasm_opt_o3(unsigned char **bytes, size_t *size, void *opaque) {
    WasmOptCtx *ctx = (WasmOptCtx *)opaque;
    char in_path[] = "/tmp/vmia-aot-in-XXXXXX";
    char out_path[] = "/tmp/vmia-aot-out-XXXXXX";
    int in_fd = mkstemp(in_path);
    if (in_fd < 0) {
        fprintf(stderr, "vmia-aot-build: mkstemp: %s\n", strerror(errno));
        return -1;
    }
    int out_fd = mkstemp(out_path);
    if (out_fd < 0) {
        close(in_fd);
        unlink(in_path);
        fprintf(stderr, "vmia-aot-build: mkstemp: %s\n", strerror(errno));
        return -1;
    }
    close(out_fd);
    FILE *in_f = fdopen(in_fd, "wb");
    if (!in_f || fwrite(*bytes, 1, *size, in_f) != *size || fclose(in_f)) {
        if (in_f) fclose(in_f);
        else close(in_fd);
        unlink(in_path);
        unlink(out_path);
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        unlink(in_path);
        unlink(out_path);
        fprintf(stderr, "vmia-aot-build: fork: %s\n", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        char *argv[] = {
            (char *)ctx->tool,
            "-O3",
            "--enable-simd",
            "--enable-tail-call",
            "--enable-bulk-memory",
            "--enable-sign-ext",
            "--enable-mutable-globals",
            "--enable-nontrapping-float-to-int",
            "--enable-multivalue",
            in_path,
            "-o",
            out_path,
            NULL,
        };
        execvp(ctx->tool, argv);
        fprintf(stderr, "vmia-aot-build: cannot run %s: %s (install binaryen or pass --wasm-opt PATH)\n", ctx->tool,
                strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    unlink(in_path);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        unlink(out_path);
        fprintf(stderr, "vmia-aot-build: %s -O3 failed (status %d)\n", ctx->tool,
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return -1;
    }
    struct stat st;
    FILE *out_f = fopen(out_path, "rb");
    if (!out_f || fstat(fileno(out_f), &st) || st.st_size <= 0) {
        if (out_f) fclose(out_f);
        unlink(out_path);
        return -1;
    }
    size_t nsz = (size_t)st.st_size;
    unsigned char *nbuf = malloc(nsz);
    if (!nbuf || fread(nbuf, 1, nsz, out_f) != nsz) {
        free(nbuf);
        fclose(out_f);
        unlink(out_path);
        return -1;
    }
    fclose(out_f);
    unlink(out_path);
    ctx->modules++;
    ctx->bytes_before += *size;
    ctx->bytes_after += nsz;
    free(*bytes);
    *bytes = nbuf;
    *size = nsz;
    return 0;
}

int main(int argc, char **argv) {
    const char *out = NULL, *root = NULL;
    AotOptions options = {0};
    WasmOptCtx wasm_opt_ctx = {.tool = "wasm-opt"};
    int opt_max = 0;
    unsigned target = SHADOW_ARCH_AARCH64, guest = 0;
    int profiles = 0, first_file = argc;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(arg, "--root") && i + 1 < argc) root = argv[++i];
        else if (!strcmp(arg, "--cpu") && i + 1 < argc) options.cpu = argv[++i];
        else if (!strcmp(arg, "--window") && i + 1 < argc) options.window = argv[++i];
        else if (!strcmp(arg, "--wasm-opt") && i + 1 < argc) wasm_opt_ctx.tool = argv[++i];
        else if (!strcmp(arg, "--opt") && i + 1 < argc) {
            const char *opt = argv[++i];
            if (!strcmp(opt, "default")) { options.aggressive = 0; opt_max = 0; }
            else if (!strcmp(opt, "aggressive")) { options.aggressive = 1; opt_max = 0; }
            else if (!strcmp(opt, "max")) { options.aggressive = 1; opt_max = 1; }
            else usage();
        } else if (!strncmp(arg, "--opt=", 6)) {
            const char *opt = arg + 6;
            if (!strcmp(opt, "default")) { options.aggressive = 0; opt_max = 0; }
            else if (!strcmp(opt, "aggressive")) { options.aggressive = 1; opt_max = 0; }
            else if (!strcmp(opt, "max")) { options.aggressive = 1; opt_max = 1; }
            else usage();
        } else if (!strcmp(arg, "--target") && i + 1 < argc) {
            if (!(target = arch_named(argv[++i]))) usage();
        } else if (!strcmp(arg, "--guest") && i + 1 < argc) {
            if (!(guest = arch_named(argv[++i]))) usage();
        } else if (!strcmp(arg, "-p") && i + 1 < argc) {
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
        } else if (arg[0] == '-') usage();
        else {
            first_file = i;
            break;
        }
    }
    if (!out || (!root && first_file == argc) || (root && first_file != argc)) usage();
    if (!guest) guest = target == SHADOW_ARCH_WASM32 ? SHADOW_ARCH_X86_64 : target;
    // The translator of (guest, target).
    const AotTranslator *translator = NULL;
    for (size_t t = 0; t < sizeof(translators) / sizeof(translators[0]); ++t)
        if (shadow_translator_guest(translators[t]->id) == guest && shadow_translator_target(translators[t]->id) == target)
            translator = translators[t];
    if (!translator) {
        fprintf(stderr, "vmia-aot-build: no translator of that guest for that target\n");
        return 2;
    }
    if (!profiles && read_profile(stdin, "standard input")) return 1;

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

    if (opt_max && target == SHADOW_ARCH_WASM32) {
        options.optimize_module = run_wasm_opt_o3;
        options.optimize_ctx = &wasm_opt_ctx;
    }

    AotOutput made = {0};
    AotStats stats = {0};
    const char *why = NULL;
    int built = translator->build(&options, regions, kept, units, unit_count, &made, &stats, &why);
    if (built != AOT_BUILT) {
        fprintf(stderr, "vmia-aot-build: %s: %s\n", translator->name, why ? why : "failed");
        return built == AOT_BAD_OPTION ? 2 : 1;
    }
    if (write_file(out, made.image, made.image_size) || (made.module_count && write_modules(out, &made))) return 1;
    printf("vmia-aot-build: %s: %s: %zu of %zu regions found in %zu files; %zu units, %zu translated, %zu refused, "
           "%zu of no file found; %zu of %zu direct branches out linked; %zu bytes of code, %zu bytes",
           out, translator->name, found, region_count, files_matched, stats.units, stats.translated, stats.refused,
           stats.missing, stats.linked, stats.exits, stats.code_bytes, made.image_size);
    if (made.module_count) printf(", %zu modules in %s.d", made.module_count, out);
    if (wasm_opt_ctx.modules) {
        printf(" (wasm-opt -O3: %zu -> %zu bytes)", wasm_opt_ctx.bytes_before, wasm_opt_ctx.bytes_after);
    }
    printf("\n");
    aot_output_destroy(&made);
    for (size_t r = 0; r < region_count; ++r) free(region_bytes[r]);
    free(region_bytes);
    free(regions);
    free(units);
    return 0;
}
