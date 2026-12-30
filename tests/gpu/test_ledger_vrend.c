// The ledger of a virgl context (core/gpu/virgl_ledger.h) against the renderer itself: random
// streams run in two contexts of virglrenderer on a GL that writes down what each draw depends
// on (gl_model.h). A second renderer, started anew, is given only the ledgers' replays; then the
// same commands go to both, and every draw must be the same.

#include "../core/check.h"
#include "../core/virgl_stream.h"
#include "core/gpu/virgl_ledger.h"
#include "gl_model.h"

// ---- A renderer with two contexts and the resources of the random streams --------------------------

enum { CONTEXTS = 2, LAST_VIEW_CONTEXT = 9, RESOURCES = RANDOM_TEXTURES + RANDOM_BUFFERS };
static char backing[RESOURCES][1 << 16];
static uint64_t fence;

static const HostGpu *renderer_start(void) {
    char why[128];
    gl_model_reset();
    const HostGpu *gpu = host_gpu_virgl_start(&gl_model, why, sizeof(why));
    if (!gpu) {
        fprintf(stderr, "no renderer: %s\n", why);
        exit(1);
    }
    gl_model_resources(1);
    for (uint32_t i = 0; i < RESOURCES; ++i) {
        int texture = i < RANDOM_TEXTURES;
        HostGpuResource info = {.target = texture ? 2 : 0, .format = texture ? 67 : 64, .bind = texture ? 2 | 8 : 16,
                                .width = texture ? 64 : 1 << 16, .height = texture ? 64 : 1, .depth = 1, .array_size = 1,
                                .last_level = texture ? 3 : 0};
        CHECK_EQ(gpu->resource_create(gpu->ctx, 1 + i, &info, backing[i], sizeof(backing[i])), 0);
    }
    gl_model_resources(0);
    for (uint32_t context = 1; context <= CONTEXTS; ++context) {
        CHECK_EQ(gpu->context_create(gpu->ctx, context, HOST_GPU_CAPSET_VIRGL2, "test"), 0);
        for (uint32_t i = 0; i < RESOURCES; ++i) gpu->context_attach(gpu->ctx, context, 1 + i);
    }
    return gpu;
}

static void renderer_stop(const HostGpu *gpu) {
    for (uint32_t i = 0; i < RESOURCES; ++i) gpu->resource_destroy(gpu->ctx, 1 + i);
    host_gpu_virgl_stop();
}

static int submit(const HostGpu *gpu, uint32_t context, const uint32_t *words, uint32_t count) {
    return gpu->submit(gpu->ctx, context, words, count * 4, ++fence);
}

// ---- The two runs ----------------------------------------------------------------------------------

static uint32_t views[RESOURCES + 1][VIRGL_VIEW_WORDS]; // the last view of each
static int pin(void *ctx, uint32_t resource) { return (void)ctx, resource && resource <= RESOURCES ? 0 : -1; }
static void unpin(void *ctx, uint32_t resource) { (void)ctx, (void)resource; }
static void viewed(void *ctx, uint32_t resource, const uint32_t view[VIRGL_VIEW_WORDS]) {
    (void)ctx;
    memcpy(views[resource], view, sizeof(views[resource]));
}

// Commands of the second half, for both runs.
typedef struct {
    uint32_t context, count, *words;
} Part;

static Stream stream;

static void step(Random *random, uint32_t draws_in, int arm) {
    stream.count = 0;
    if (arm) random_arm(random, &stream);
    else if (!random_of(random, draws_in)) random_draw(random, &stream);
    else random_command(random, &stream);
}

// The lines of `text` that `other` does not have.
static void say_missing(const char *mark, const char *text, const char *other) {
    for (size_t length; *text; text += length + (text[length] != 0)) {
        length = strcspn(text, "\n");
        char line[512];
        snprintf(line, sizeof(line), "%.*s", (int)length, text);
        if (!strstr(other, line)) fprintf(stderr, "  %s %s\n", mark, line);
    }
}

static int compare(uint32_t seed, const GlEvents *a, const GlEvents *b) {
    for (int i = 0; i < a->count && i < b->count; ++i) {
        const char *x = a->events[i], *y = b->events[i];
        if (!strcmp(x, y)) continue;
        fprintf(stderr, "seed %u: draw %d of %d is another:\n", seed, i, a->count);
        say_missing("-", x, y);
        say_missing("+", y, x);
        return 1;
    }
    if (a->count != b->count) fprintf(stderr, "seed %u: %d draws and %d\n", seed, a->count, b->count);
    return a->count != b->count;
}

static int run(uint32_t seed) {
    enum { BEFORE = 150, AFTER = 60 };
    static Part parts[AFTER];
    VirglBudget budget = {.most = 1 << 24};
    VirglLedgerOps ops = {NULL, pin, unpin, viewed, &budget};
    VirglLedger *ledgers[CONTEXTS];
    Random randoms[CONTEXTS], order = {.seed = seed * 40503u + 1};
    memset(views, 0, sizeof(views));
    const HostGpu *gpu = renderer_start();
    for (int i = 0; i < CONTEXTS; ++i) {
        ledgers[i] = virgl_ledger_new(&ops);
        randoms[i] = (Random){.seed = (seed * 2 + (uint32_t)i) * 2654435761u | 1, .viewports = 1};
    }
    for (int i = 0; i < BEFORE; ++i) {
        int last = i - (BEFORE - CONTEXTS); // each context is armed, and then replayed
        uint32_t at = last >= 0 ? (uint32_t)last : random_of(&order, CONTEXTS);
        step(&randoms[at], 6, last >= 0);
        virgl_ledger_submit(ledgers[at], stream.words, stream.count, 0);
        if (submit(gpu, 1 + at, stream.words, stream.count)) {
            fprintf(stderr, "seed %u: the renderer refuses command %d, %08x\n", seed, i, stream.words[0]);
            exit(1);
        }
    }
    GlEvents before = gl_model_events(), first, second;
    int drawn = before.count;
    gl_events_free(&before);
    VirglWords replays[CONTEXTS];
    for (int i = 0; i < CONTEXTS; ++i) CHECK_EQ(virgl_ledger_replay(ledgers[i], &replays[i]), 0);
    for (int i = 0; i < AFTER; ++i) {
        uint32_t at = i < CONTEXTS ? (uint32_t)i : random_of(&order, CONTEXTS);
        step(&randoms[at], i < CONTEXTS ? 1 : 3, 0);
        parts[i] = (Part){1 + at, stream.count, malloc((size_t)stream.count * 4 + 4)};
        memcpy(parts[i].words, stream.words, (size_t)stream.count * 4);
        CHECK_EQ(submit(gpu, 1 + at, stream.words, stream.count), 0);
    }
    first = gl_model_events();
    renderer_stop(gpu);

    gpu = renderer_start();
    for (int i = 0; i < CONTEXTS; ++i) CHECK_EQ(submit(gpu, 1 + (uint32_t)i, replays[i].words, replays[i].count), 0);
    CHECK_EQ(gpu->context_create(gpu->ctx, LAST_VIEW_CONTEXT, HOST_GPU_CAPSET_VIRGL2, "views"), 0);
    for (uint32_t i = 1; i <= RESOURCES; ++i) {
        if (!views[i][0]) continue;
        gpu->context_attach(gpu->ctx, LAST_VIEW_CONTEXT, i);
        stream.count = 0;
        PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, 1, views[i][0], views[i][1], views[i][2], views[i][3], views[i][4]);
        PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 1);
        CHECK_EQ(submit(gpu, LAST_VIEW_CONTEXT, stream.words, stream.count), 0);
    }
    gpu->context_destroy(gpu->ctx, LAST_VIEW_CONTEXT);
    GlEvents none = gl_model_events();
    CHECK_EQ(none.count, 0); // a replay draws nothing
    gl_events_free(&none);
    for (int i = 0; i < AFTER; ++i) {
        CHECK_EQ(submit(gpu, parts[i].context, parts[i].words, parts[i].count), 0);
        free(parts[i].words);
    }
    second = gl_model_events();
    renderer_stop(gpu);
    int differ = compare(seed, &first, &second);
    CHECK(drawn > 10 && first.count > 10);
    gl_events_free(&first);
    gl_events_free(&second);
    for (int i = 0; i < CONTEXTS; ++i) {
        free(replays[i].words);
        virgl_ledger_free(ledgers[i]);
    }
    CHECK_EQ(budget.used, 0);
    return differ;
}

int main(int argc, char **argv) {
    uint32_t first = argc > 1 ? (uint32_t)atoi(argv[1]) : 1, count = argc > 2 ? (uint32_t)atoi(argv[2]) : 100;
    int differ = 0;
    for (uint32_t seed = first; seed < first + count; ++seed) differ += run(seed);
    printf("ledger against virglrenderer: %u seeds, %d differ\n", count, differ);
    return differ || check_result();
}
