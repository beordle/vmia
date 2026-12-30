// The ledger of a virgl context (core/gpu/virgl_ledger.h): each rule of the renderer's that it
// follows, that what it names stays pinned and is let go of, and that a ledger given a replay
// writes the same one. tests/gpu/test_ledger_vrend.c asks the renderer itself.

#include "check.h"
#include "core/gpu/virgl_ledger.h"
#include "core/linux_errno.h"
#include "virgl_stream.h"

enum { RESOURCES = 32 };

typedef struct {
    int pins[RESOURCES];
    uint32_t viewed[RESOURCES][VIRGL_VIEW_WORDS];
    VirglBudget budget;
} Device;

static int pin(void *ctx, uint32_t resource) {
    if (resource >= RESOURCES) return -LINUX_ENOENT;
    ++((Device *)ctx)->pins[resource];
    return 0;
}
static void unpin(void *ctx, uint32_t resource) { --((Device *)ctx)->pins[resource]; }
static void viewed(void *ctx, uint32_t resource, const uint32_t view[VIRGL_VIEW_WORDS]) {
    memcpy(((Device *)ctx)->viewed[resource], view, sizeof(((Device *)ctx)->viewed[0]));
}

static VirglLedger *ledger_new(Device *device) {
    *device = (Device){.budget.most = 1 << 20};
    return virgl_ledger_new(&(VirglLedgerOps){device, pin, unpin, viewed, &device->budget});
}

// Frees `ledger`, which must hold nothing after.
static void ledger_end(VirglLedger *ledger, const Device *device) {
    virgl_ledger_free(ledger);
    for (int i = 0; i < RESOURCES; ++i) CHECK_EQ(device->pins[i], 0);
    CHECK_EQ(device->budget.used, 0);
}

static Stream stream, joined;

static const Stream *replay_of(VirglLedger *ledger) {
    VirglWords words;
    CHECK_EQ(virgl_ledger_replay(ledger, &words), 0);
    memcpy(joined.words, words.words, (size_t)words.count * 4);
    joined.count = words.count;
    free(words.words);
    return &joined;
}

// A command of the replay that begins with `args`, or NULL.
static const uint32_t *find(const Stream *s, int command, const uint32_t *args, uint32_t count) {
    VirglCommand each;
    for (uint32_t at = 0; virgl_next(s->words, s->count, &at, &each) > 0;)
        if (each.command == command && each.length >= count && !memcmp(each.args, args, (size_t)count * 4)) return each.args;
    return NULL;
}
#define HAS(s, command, ...) \
    (find(s, command, (const uint32_t[]){__VA_ARGS__}, sizeof((const uint32_t[]){__VA_ARGS__}) / 4) != NULL)

static void run(VirglLedger *ledger) {
    virgl_ledger_submit(ledger, stream.words, stream.count, 0);
    stream.count = 0;
}

static void blend(uint32_t handle, uint32_t mark) {
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_BLEND, handle, mark, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}
static void rasterizer(uint32_t handle, uint32_t bits) {
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_RASTERIZER, handle, bits, FLOAT_1, 0, 0, FLOAT_1, 0, 0, 0);
}
static void view(uint32_t handle, uint32_t resource, uint32_t level) {
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_VIEW, handle, resource, 67, 0, level, 0);
}
static void sampler(uint32_t handle) {
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_SAMPLER_STATE, handle, 0, 0, 0, 0, 0, 0, 0, 0);
}

static void test_objects(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    // One set of handles for every type; a create takes the name of what had it.
    blend(5, 1);
    view(5, 3, 0);
    run(ledger);
    CHECK_EQ(device.pins[3], 1);
    view(5, 4, 0);
    run(ledger);
    CHECK_EQ(device.pins[3], 0);
    CHECK_EQ(device.pins[4], 1);
    // Destroyed while a slot holds them: the create is there, under a name nothing has, and gone at
    // the end. The type a destroy says does not matter.
    blend(6, 0x11);
    PUT_OBJECT(&stream, VIRGL_BIND_OBJECT, VIRGL_BLEND, 6);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, VIRGL_SURFACE, 6);
    sampler(6);
    run(ledger);
    const Stream *s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_CREATE_OBJECT, UINT32_MAX, 0x11));
    CHECK(HAS(s, VIRGL_BIND_OBJECT, UINT32_MAX));
    CHECK(HAS(s, VIRGL_DESTROY_OBJECT, UINT32_MAX));
    CHECK(HAS(s, VIRGL_CREATE_OBJECT, 6));
    s = replay_of(ledger); // and again: a replay leaves nothing behind in the ledger
    CHECK(HAS(s, VIRGL_CREATE_OBJECT, UINT32_MAX, 0x11));
    // Let go of by the slot, it is gone.
    PUT_OBJECT(&stream, VIRGL_BIND_OBJECT, VIRGL_BLEND, 0);
    run(ledger);
    s = replay_of(ledger);
    CHECK(!HAS(s, VIRGL_CREATE_OBJECT, UINT32_MAX) && !HAS(s, VIRGL_BIND_OBJECT));
    blend(7, 0x12);
    PUT_OBJECT(&stream, VIRGL_BIND_OBJECT, VIRGL_BLEND, 7);
    run(ledger);
    s = replay_of(ledger);
    CHECK(!HAS(s, VIRGL_CREATE_OBJECT, UINT32_MAX) && HAS(s, VIRGL_BIND_OBJECT, 7));
    // Named when the last replay was written, and destroyed since.
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, VIRGL_BLEND, 7);
    run(ledger);
    CHECK(HAS(replay_of(ledger), VIRGL_CREATE_OBJECT, UINT32_MAX, 0x12));
    // A depth and stencil state, and vertex elements, leave their slots.
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_DSA, 8, 1, 0, 0, 0);
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_VERTEX_ELEMENTS, 9, 0, 0, 0, 31);
    PUT_OBJECT(&stream, VIRGL_BIND_OBJECT, VIRGL_DSA, 8);
    PUT_OBJECT(&stream, VIRGL_BIND_OBJECT, VIRGL_VERTEX_ELEMENTS, 9);
    run(ledger);
    s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_BIND_OBJECT, 8) && HAS(s, VIRGL_BIND_OBJECT, 9));
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 8);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 9);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 999); // nothing has it
    run(ledger);
    s = replay_of(ledger);
    CHECK(!HAS(s, VIRGL_CREATE_OBJECT, UINT32_MAX - 1));
    CHECK(!HAS(s, VIRGL_CREATE_OBJECT, 8) && !HAS(s, VIRGL_CREATE_OBJECT, 9));
    CHECK(!virgl_ledger_lost(ledger));
    ledger_end(ledger, &device);
}

static void test_samplers(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    for (uint32_t handle = 1; handle <= 4; ++handle) sampler(handle);
    PUT(&stream, VIRGL_BIND_SAMPLER_STATES, 1, 0, 1, 2, 1, 3, 4);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, VIRGL_SAMPLER_STATE, 1);
    run(ledger);
    CHECK(HAS(replay_of(ledger), VIRGL_BIND_SAMPLER_STATES, 1, 0, 2, 3, 4)); // the others moved down
    PUT(&stream, VIRGL_BIND_SAMPLER_STATES, 1, 1, 55); // unknown: empty, and no error
    run(ledger);
    CHECK(HAS(replay_of(ledger), VIRGL_BIND_SAMPLER_STATES, 1, 0, 2, 0, 4));
    CHECK(!virgl_ledger_lost(ledger));
    ledger_end(ledger, &device);
}

static void test_views(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    // Two views of one texture: whichever was set last says what the texture's levels are, for all.
    view(1, 3, 0), view(2, 3, 1), view(3, 4, 0);
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 1, 3);
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 1, 0, 2);
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 1, 3); // set again: nothing
    run(ledger);
    CHECK_EQ(device.viewed[3][0], 3);
    CHECK_EQ(device.viewed[3][3], 1); // the second's level
    CHECK_EQ(device.viewed[4][0], 4);
    const Stream *s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 1, 3) && HAS(s, VIRGL_SET_SAMPLER_VIEWS, 1, 0, 2));
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 3, 2);
    // What a command does not reach past its end is cleared, what is before its start stays.
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 0, 1);
    run(ledger);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 2);
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 1, 0);
    run(ledger);
    s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 3) && !HAS(s, VIRGL_SET_SAMPLER_VIEWS, 1));
    CHECK_EQ(device.pins[3], 1);
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 77);
    run(ledger);
    CHECK(virgl_ledger_lost(ledger));
    ledger_end(ledger, &device);
}

static void test_slots(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    PUT(&stream, VIRGL_SET_VERTEX_BUFFERS, 4, 0, 1, 8, 16, 2, 12, 0, 3);
    PUT(&stream, VIRGL_SET_INDEX_BUFFER, 2, 2, 6);
    PUT(&stream, VIRGL_SET_UNIFORM_BUFFER, 1, 3, 256, 64, 5);
    PUT(&stream, VIRGL_SET_UNIFORM_BUFFER, 1, 4, 256, 64, 6);
    PUT(&stream, VIRGL_SET_UNIFORM_BUFFER, 1, 4, 0, 0, 0);
    run(ledger);
    CHECK_EQ(device.pins[2], 2);
    CHECK_EQ(device.pins[6], 0);
    PUT(&stream, VIRGL_SET_VERTEX_BUFFERS, 4, 32, 1);
    run(ledger);
    CHECK_EQ(device.pins[3], 0);
    const Stream *s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_SET_VERTEX_BUFFERS, 4, 32, 1) && !HAS(s, VIRGL_SET_VERTEX_BUFFERS, 4, 32, 1, 8));
    CHECK(HAS(s, VIRGL_SET_INDEX_BUFFER, 2, 2, 6) && HAS(s, VIRGL_SET_UNIFORM_BUFFER, 1, 3, 256, 64, 5));
    // Constants: fewer leave the tail of more, and more than ever leave nothing.
    PUT(&stream, VIRGL_SET_CONSTANTS, 0, 0, 10, 11, 12);
    PUT(&stream, VIRGL_SET_CONSTANTS, 0, 9, 20);
    run(ledger);
    s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_SET_CONSTANTS, 0, 0, 20, 11, 12) && HAS(s, VIRGL_SET_CONSTANTS, 0, 0, 20));
    PUT(&stream, VIRGL_SET_CONSTANTS, 0, 0, 1, 2, 3, 4);
    run(ledger);
    CHECK(HAS(replay_of(ledger), VIRGL_SET_CONSTANTS, 0, 0, 1, 2, 3, 4));
    // State of one command, and of slots of their own.
    PUT(&stream, VIRGL_SET_STENCIL, 0x102);
    PUT(&stream, VIRGL_SET_STENCIL, 0x103);
    PUT(&stream, VIRGL_SET_SCISSORS, 1, 1, 2, 3, 4);
    PUT(&stream, VIRGL_SET_SCISSORS, 2, 5, 6);
    PUT(&stream, VIRGL_SET_TWEAK, 2, 1000);
    run(ledger);
    s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_SET_STENCIL, 0x103) && !HAS(s, VIRGL_SET_STENCIL, 0x102));
    CHECK(HAS(s, VIRGL_SET_SCISSORS, 1, 1, 2) && HAS(s, VIRGL_SET_SCISSORS, 2, 5, 6));
    CHECK(HAS(s, VIRGL_SET_TWEAK, 2, 1000));
    CHECK(!virgl_ledger_lost(ledger));
    PUT(&stream, VIRGL_SET_INDEX_BUFFER, RESOURCES, 2, 0); // not the context's
    run(ledger);
    CHECK(virgl_ledger_lost(ledger));
    VirglWords words;
    CHECK_EQ(virgl_ledger_replay(ledger, &words), -LINUX_ENOTSUP);
    ledger_end(ledger, &device);
}

// A viewport's depth range is worked out with the rasterizer of the moment.
static void test_viewports(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    rasterizer(1, VIRGL_RASTERIZER_HALF_Z), rasterizer(2, 0);
    PUT_OBJECT(&stream, VIRGL_BIND_OBJECT, VIRGL_RASTERIZER, 1);
    PUT(&stream, VIRGL_SET_VIEWPORTS, 0, 1, 1, 1, 1, 1, 1);
    PUT_OBJECT(&stream, VIRGL_BIND_OBJECT, VIRGL_RASTERIZER, 2);
    PUT(&stream, VIRGL_SET_VIEWPORTS, 1, 2, 2, 2, 2, 2, 2);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 1);
    run(ledger);
    const Stream *s = replay_of(ledger);
    const uint32_t *flat = find(s, VIRGL_SET_VIEWPORTS, (uint32_t[]){1}, 1), *half = find(s, VIRGL_SET_VIEWPORTS, (uint32_t[]){0}, 1);
    const uint32_t *made = find(s, VIRGL_BIND_OBJECT, (uint32_t[]){UINT32_MAX}, 1), *own = find(s, VIRGL_BIND_OBJECT, (uint32_t[]){2}, 1);
    CHECK(flat && half && made && own && flat < made && made < half && half < own);
    CHECK(HAS(s, VIRGL_CREATE_OBJECT, UINT32_MAX, VIRGL_RASTERIZER_HALF_Z) && HAS(s, VIRGL_DESTROY_OBJECT, UINT32_MAX));
    ledger_end(ledger, &device);
}

static void test_framebuffer(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_SURFACE, 1, 3, 67, 0, 0);
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_SURFACE, 2, 4, 67, 0, 0);
    PUT(&stream, VIRGL_SET_FRAMEBUFFER, 2, 2, 0, 1);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 1);
    run(ledger);
    CHECK_EQ(device.pins[3], 1);
    CHECK(HAS(replay_of(ledger), VIRGL_SET_FRAMEBUFFER, 2, 2, 0, UINT32_MAX));
    PUT(&stream, VIRGL_SET_FRAMEBUFFER, 1, 0, 2);
    run(ledger);
    CHECK_EQ(device.pins[3], 0);
    CHECK(!virgl_ledger_lost(ledger));
    PUT(&stream, VIRGL_SET_FRAMEBUFFER, 1, 0, 0);
    run(ledger);
    CHECK(virgl_ledger_lost(ledger));
    ledger_end(ledger, &device);
}

static void test_shaders(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    // In parts, over submissions, with other commands between: whole again, and no snapshot meanwhile.
    put_shader(&stream, 1, 0, 200, 20, 0, 0);
    PUT(&stream, VIRGL_BIND_SHADER, 1, 0);
    run(ledger);
    CHECK(virgl_ledger_unsaved(ledger) != NULL);
    put_shader(&stream, 1, 0, 200, 20, 1, UINT32_MAX);
    run(ledger);
    CHECK(!virgl_ledger_unsaved(ledger) && !virgl_ledger_lost(ledger));
    put_shader(&stream, 1, 0, 200, 1000, 0, 0);
    CHECK(HAS(replay_of(ledger), VIRGL_CREATE_OBJECT, stream.words[1], stream.words[2], stream.words[3], stream.words[4],
              stream.words[5], stream.words[6], stream.words[55]) ||
          find(&joined, VIRGL_CREATE_OBJECT, stream.words + 1, stream.count - 1));
    stream.count = 0;
    // Of another stage, or not there: the binding stays.
    PUT(&stream, VIRGL_BIND_SHADER, 1, 1);
    PUT(&stream, VIRGL_BIND_SHADER, 50, 0);
    run(ledger);
    CHECK(HAS(replay_of(ledger), VIRGL_BIND_SHADER, 1, 0) && !HAS(&joined, VIRGL_BIND_SHADER, 1, 1));
    // Longer than one command.
    put_shader(&stream, 2, 1, 300000, 60000, 0, UINT32_MAX);
    run(ledger);
    const Stream *s = replay_of(ledger);
    CHECK(HAS(s, VIRGL_CREATE_OBJECT, 2, 1, 300000));
    CHECK(HAS(s, VIRGL_CREATE_OBJECT, 2, 1, VIRGL_SHADER_CONTINUES | (VIRGL_COMMAND_WORDS_MAX - VIRGL_SHADER_HEAD) * 4));
    // A part that is not the next one.
    put_shader(&stream, 3, 1, 200, 20, 0, 0);
    put_shader(&stream, 3, 1, 200, 20, 2, 2);
    run(ledger);
    CHECK(virgl_ledger_lost(ledger));
    ledger_end(ledger, &device);
}

static void test_subs(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    blend(1, 1);
    PUT(&stream, VIRGL_CREATE_SUB_CONTEXT, 7); // which selects it
    blend(1, 2);
    PUT(&stream, VIRGL_SET_SUB_CONTEXT, 0);
    PUT(&stream, VIRGL_CREATE_SUB_CONTEXT, 7); // there already: nothing
    blend(2, 3);
    PUT(&stream, VIRGL_SET_SUB_CONTEXT, 9); // nor this
    PUT(&stream, VIRGL_SET_SUB_CONTEXT, 7);
    run(ledger);
    const Stream *s = replay_of(ledger);
    const uint32_t *made = find(s, VIRGL_CREATE_SUB_CONTEXT, (uint32_t[]){7}, 1);
    CHECK(find(s, VIRGL_CREATE_OBJECT, (uint32_t[]){2, 3}, 2) < made && find(s, VIRGL_CREATE_OBJECT, (uint32_t[]){1, 2}, 2) > made);
    CHECK_EQ(s->words[s->count - 1], 7); // the current one, at the end
    PUT(&stream, VIRGL_DESTROY_SUB_CONTEXT, 7);
    PUT(&stream, VIRGL_DESTROY_SUB_CONTEXT, 0); // never
    run(ledger);
    s = replay_of(ledger);
    CHECK(!HAS(s, VIRGL_CREATE_SUB_CONTEXT) && HAS(s, VIRGL_CREATE_OBJECT, 1, 1));
    CHECK_EQ(s->words[s->count - 1], 0);
    ledger_end(ledger, &device);
}

// What no replay makes again is said, for as long as it is so.
static void test_unsaved(void) {
    Device device;
    VirglLedger *ledger = ledger_new(&device);
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_QUERY, 1, 0, 0, 3);
    run(ledger);
    CHECK(!virgl_ledger_unsaved(ledger));
    PUT(&stream, VIRGL_BEGIN_QUERY, 1);
    run(ledger);
    CHECK(virgl_ledger_unsaved(ledger) != NULL);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 1);
    PUT_OBJECT(&stream, VIRGL_CREATE_OBJECT, VIRGL_STREAMOUT_TARGET, 2, 3, 0, 64);
    PUT(&stream, VIRGL_SET_STREAMOUT_TARGETS, 0, 2);
    run(ledger);
    CHECK(!virgl_ledger_unsaved(ledger));
    CHECK(HAS(replay_of(ledger), VIRGL_SET_STREAMOUT_TARGETS, 0, 2));
    PUT(&stream, VIRGL_DRAW, 0, 3, 4, 0, 1, 0, 0, 0, 0, 0, 0, 0);
    PUT(&stream, VIRGL_SET_STREAMOUT_TARGETS, 0);
    run(ledger);
    CHECK(virgl_ledger_unsaved(ledger) != NULL);
    PUT_OBJECT(&stream, VIRGL_DESTROY_OBJECT, 0, 2);
    run(ledger);
    CHECK(!virgl_ledger_unsaved(ledger));
    virgl_ledger_submit(ledger, (uint32_t[]){VIRGL_HEADER(VIRGL_RESOURCE_CREATE, 0, 0)}, 1, 1);
    CHECK(!virgl_ledger_unsaved(ledger));
    // Too much: what it holds stays pinned, the guest goes on, and only the snapshot is refused.
    device.budget.most = device.budget.used + 8;
    view(3, 4, 0);
    PUT(&stream, VIRGL_SET_SAMPLER_VIEWS, 0, 0, 3);
    run(ledger);
    CHECK(virgl_ledger_unsaved(ledger) != NULL && !virgl_ledger_lost(ledger));
    CHECK_EQ(device.pins[4], 1);
    ledger_end(ledger, &device);

    const uint32_t broken[][2] = {{VIRGL_HEADER(VIRGL_NOP, 0, 9)}, {VIRGL_HEADER(VIRGL_COMMANDS, 0, 0)},
                                  {VIRGL_HEADER(VIRGL_VIDEO_FIRST, 0, 0)}, {VIRGL_HEADER(VIRGL_CREATE_OBJECT, 99, 1), 1}};
    for (int i = 0; i < 4; ++i) {
        ledger = ledger_new(&device);
        virgl_ledger_submit(ledger, broken[i], i == 3 ? 2 : 1, 0);
        CHECK(virgl_ledger_lost(ledger));
        ledger_end(ledger, &device);
    }
}

// The state of a random stream, replayed into a new ledger: that one's replay is the same, words and
// all, and it holds the same resources.
static void test_random(void) {
    static Stream first;
    for (uint32_t seed = 1; seed <= 400; ++seed) {
        Device device, other;
        VirglLedger *ledger = ledger_new(&device);
        Random random = {.seed = seed * 2654435761u, .viewports = 16};
        for (int i = 0; i < 300; ++i) {
            random_command(&random, &stream);
            run(ledger);
        }
        CHECK(!virgl_ledger_lost(ledger));
        memcpy(&first, replay_of(ledger), sizeof(first));
        VirglLedger *again = ledger_new(&other);
        virgl_ledger_submit(again, first.words, first.count, 0);
        CHECK(!virgl_ledger_lost(again));
        const Stream *second = replay_of(again);
        int same = first.count == second->count && !memcmp(first.words, second->words, (size_t)first.count * 4);
        if (!same) {
            fprintf(stderr, "seed %u: %u and %u words\n", seed, first.count, second->count);
            for (uint32_t i = 0; i < first.count; ++i)
                if (first.words[i] != second->words[i]) fprintf(stderr, "  %u: %08x %08x\n", i, first.words[i], second->words[i]);
        }
        CHECK(same);
        CHECK(!memcmp(device.pins, other.pins, sizeof(device.pins)));
        ledger_end(ledger, &device);
        ledger_end(again, &other);
    }
}

int main(void) {
    test_objects();
    test_samplers();
    test_views();
    test_slots();
    test_viewports();
    test_framebuffer();
    test_shaders();
    test_subs();
    test_unsaved();
    test_random();
    return check_result();
}
