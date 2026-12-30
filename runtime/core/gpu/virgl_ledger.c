// The state of a virgl context as the commands of its guest say it (virgl_ledger.h).

#include "virgl_ledger.h"

#include "core/linux_errno.h"
#include "virgl_wire.h"

#include <stdlib.h>
#include <string.h>

// An object: the words of its create, after the header. A destroyed one lives on, without its name,
// while a slot holds it.
typedef struct Entry {
    struct Entry *chain;           // in its bucket
    struct Entry *before, *after;  // the named ones of a sub-context, in the order they were made
    uint32_t handle;
    uint32_t refs;                 // its name's, and each slot's
    uint32_t resource;             // what it is a view of, pinned; 0: nothing
    uint32_t replay;               // the handle a replay gives it
    uint32_t count, room;          // of `words`; 0 when the budget had no room for them
    uint32_t text, missing;        // a shader's: where its text begins, and the words that did not come yet
    uint8_t type, stage, named;
    uint8_t half_z;                // a rasterizer's
    uint8_t queried;               // a query's: it was begun or ended
    uint8_t streamed;              // a streamout target's: a draw may have written it
    uint32_t *words;
} Entry;

typedef struct {
    uint32_t offset, length, resource;
} UniformSlot;

typedef struct {
    uint32_t stride, offset, resource;
} VertexSlot;

typedef struct {
    uint32_t *words;
    uint32_t set, room; // what the last command gave, and the longest: the renderer keeps its tail
} Constants;

// State that one command of a fixed length sets whole.
enum {
    WHOLE_NO_ATTACH, WHOLE_MIN_SAMPLES, WHOLE_STENCIL_REF, WHOLE_BLEND_COLOR, WHOLE_STIPPLE, WHOLE_CLIP,
    WHOLE_SAMPLE_MASK, WHOLE_TESS, WHOLES,
};
static const struct {
    uint8_t command, length;
} wholes[WHOLES] = {
    [WHOLE_NO_ATTACH] = {VIRGL_SET_FRAMEBUFFER_NO_ATTACH, 2}, [WHOLE_MIN_SAMPLES] = {VIRGL_SET_MIN_SAMPLES, 1},
    [WHOLE_STENCIL_REF] = {VIRGL_SET_STENCIL, 1},         [WHOLE_BLEND_COLOR] = {VIRGL_SET_BLEND_COLOR, 4},
    [WHOLE_STIPPLE] = {VIRGL_SET_POLYGON_STIPPLE, 32},        [WHOLE_CLIP] = {VIRGL_SET_CLIP, 32},
    [WHOLE_SAMPLE_MASK] = {VIRGL_SET_SAMPLE_MASK, 1},         [WHOLE_TESS] = {VIRGL_SET_TESS, 6},
};

typedef struct Sub {
    struct Sub *next; // in the order they were made
    uint32_t id;
    Entry **buckets;
    uint32_t bucket_count, object_count;
    Entry *first, *last;

    // Bound objects. An empty slot leaves the host's GL as the last object set it, which nobody sees:
    // a Gallium driver's draws have all of these bound.
    Entry *blend, *rasterizer, *dsa, *vertex_elements;
    Entry *shaders[VIRGL_STAGES];
    Entry *incoming[VIRGL_STAGES]; // a shader whose text is not all there
    Entry *samplers[VIRGL_STAGES][VIRGL_SAMPLERS_MAX];
    Entry *views[VIRGL_STAGES][VIRGL_VIEWS_MAX];

    uint8_t framebuffer_set, color_count;
    Entry *depth, *colors[VIRGL_COLOR_BUFFERS_MAX];
    uint32_t viewports[VIRGL_VIEWPORTS_MAX][6];
    uint32_t viewports_set, viewports_half_z; // by slot; half_z: the rasterizer's, when it was set
    uint32_t scissors[VIRGL_VIEWPORTS_MAX][2];
    uint32_t scissors_set;
    VertexSlot vertices[VIRGL_VERTEX_BUFFERS_MAX];
    uint32_t vertex_count;
    uint32_t index_resource, index_size, index_offset;
    UniformSlot uniforms[VIRGL_STAGES][VIRGL_UNIFORM_BUFFERS_MAX];
    Constants constants[VIRGL_STAGES];
    uint32_t whole[WHOLES][32];
    uint32_t wholes_set;
    uint32_t tweaks[VIRGL_TWEAKS];
    uint32_t tweaks_set;
    Entry *targets[VIRGL_STREAMOUT_MAX];
    uint32_t target_count;
    uint32_t condition; // the query that draws depend on
} Sub;

struct VirglLedger {
    VirglLedgerOps ops;
    Sub *subs, *current;
    int lost, makes_blob;
    const char *never; // why it can no longer be saved, for good
};

// ---- Memory within the budget ------------------------------------------------------------------

// Makes `*words`, of `*room`, hold `count`. Without room for them the ledger goes on without the
// words: the guest draws on, and only a snapshot is refused.
static int words_room(VirglLedger *ledger, uint32_t **words, uint32_t *room, uint32_t count) {
    if (count <= *room) return 0;
    VirglBudget *budget = ledger->ops.budget;
    size_t more = (size_t)(count - *room) * 4;
    uint32_t *grown = more <= budget->most - budget->used ? realloc(*words, (size_t)count * 4) : NULL;
    if (!grown) {
        ledger->never = "holds more GPU state than a snapshot takes";
        return -1;
    }
    budget->used += more;
    *words = grown, *room = count;
    return 0;
}

static void words_free(VirglLedger *ledger, uint32_t **words, uint32_t *room) {
    ledger->ops.budget->used -= (size_t)*room * 4;
    free(*words);
    *words = NULL, *room = 0;
}

// ---- Objects -----------------------------------------------------------------------------------

static void entry_put(VirglLedger *ledger, Entry *entry) {
    if (!entry || --entry->refs) return;
    if (entry->resource) ledger->ops.unpin(ledger->ops.ctx, entry->resource);
    words_free(ledger, &entry->words, &entry->room);
    free(entry);
}

static void slot_set(VirglLedger *ledger, Entry **slot, Entry *entry) {
    if (entry) ++entry->refs;
    entry_put(ledger, *slot);
    *slot = entry;
}

static Entry **bucket_of(const Sub *sub, uint32_t handle) {
    return &sub->buckets[(handle * UINT32_C(0x9e3779b1)) >> 7 & (sub->bucket_count - 1)];
}

static Entry *object_any(const Sub *sub, uint32_t handle) {
    if (!sub->bucket_count) return NULL;
    Entry *entry = *bucket_of(sub, handle);
    while (entry && entry->handle != handle) entry = entry->chain;
    return entry;
}

static Entry *object_of(const Sub *sub, uint32_t handle, uint8_t type) {
    Entry *entry = object_any(sub, handle);
    return entry && entry->type == type ? entry : NULL;
}

static int object_add(Sub *sub, Entry *entry) {
    if (sub->object_count >= sub->bucket_count) {
        uint32_t count = sub->bucket_count ? sub->bucket_count * 2 : 64;
        Entry **buckets = calloc(count, sizeof(*buckets));
        if (!buckets) return -1;
        free(sub->buckets);
        sub->buckets = buckets, sub->bucket_count = count;
        for (Entry *each = sub->first; each; each = each->after) {
            Entry **bucket = bucket_of(sub, each->handle);
            each->chain = *bucket, *bucket = each;
        }
    }
    Entry **bucket = bucket_of(sub, entry->handle);
    entry->chain = *bucket, *bucket = entry;
    entry->before = sub->last, entry->after = NULL;
    *(sub->last ? &sub->last->after : &sub->first) = entry;
    sub->last = entry;
    ++sub->object_count;
    entry->named = 1;
    ++entry->refs;
    return 0;
}

// The samplers after a destroyed one move down over it, as the renderer's do.
static void samplers_forget(VirglLedger *ledger, Sub *sub, const Entry *entry) {
    for (int stage = 0; stage < VIRGL_STAGES; ++stage) {
        Entry **slots = sub->samplers[stage];
        int gone = 0;
        for (int i = 0; i < VIRGL_SAMPLERS_MAX; ++i) {
            if (slots[i] == entry) {
                slot_set(ledger, &slots[i], NULL);
                ++gone;
            } else if (gone) {
                slots[i - gone] = slots[i];
                slots[i] = NULL;
            }
        }
    }
}

static void targets_clear(VirglLedger *ledger, Sub *sub) {
    for (uint32_t i = 0; i < sub->target_count; ++i) slot_set(ledger, &sub->targets[i], NULL);
    sub->target_count = 0;
}

// Takes `entry`'s name. What is left of it is what a slot holds: a blend, a rasterizer, a shader, a
// surface or a view stays in force; the others leave their slots.
static void object_destroy(VirglLedger *ledger, Sub *sub, Entry *entry) {
    Entry **at = bucket_of(sub, entry->handle);
    while (*at != entry) at = &(*at)->chain;
    *at = entry->chain;
    *(entry->before ? &entry->before->after : &sub->first) = entry->after;
    *(entry->after ? &entry->after->before : &sub->last) = entry->before;
    --sub->object_count;
    entry->named = 0;
    switch (entry->type) {
    case VIRGL_DSA:
        if (sub->dsa == entry) slot_set(ledger, &sub->dsa, NULL);
        break;
    case VIRGL_VERTEX_ELEMENTS:
        if (sub->vertex_elements == entry) slot_set(ledger, &sub->vertex_elements, NULL);
        break;
    case VIRGL_SAMPLER_STATE: samplers_forget(ledger, sub, entry); break;
    case VIRGL_STREAMOUT_TARGET:
        for (uint32_t i = 0; i < sub->target_count; ++i)
            if (sub->targets[i] == entry) {
                targets_clear(ledger, sub);
                break;
            }
        break;
    }
    entry_put(ledger, entry);
}

// A new object of `count` words, which takes its handle from what had it: NULL makes the ledger lost.
static Entry *object_new(VirglLedger *ledger, uint8_t type, const uint32_t *words, uint32_t count, uint32_t resource) {
    Sub *sub = ledger->current;
    Entry *entry = calloc(1, sizeof(*entry));
    if (!entry) return NULL;
    if (resource && ledger->ops.pin(ledger->ops.ctx, resource)) {
        free(entry);
        return NULL;
    }
    entry->handle = words[0], entry->type = type, entry->resource = resource;
    if (!words_room(ledger, &entry->words, &entry->room, count)) {
        memcpy(entry->words, words, (size_t)count * 4);
        entry->count = count;
    }
    Entry *old = object_any(sub, entry->handle);
    if (old) object_destroy(ledger, sub, old);
    if (object_add(sub, entry)) {
        entry->refs = 1;
        entry_put(ledger, entry);
        return NULL;
    }
    return entry;
}

// ---- Commands ----------------------------------------------------------------------------------
// Each returns 0, or -1 for what the renderer takes as an error of the context's.

static int shader_create(VirglLedger *ledger, const VirglCommand *command) {
    const uint32_t *args = command->args;
    Sub *sub = ledger->current;
    if (command->length < VIRGL_SHADER_HEAD) return -1;
    uint32_t stage = args[VIRGL_SHADER_STAGE], length = args[VIRGL_SHADER_LENGTH], text = VIRGL_SHADER_HEAD;
    if (stage >= VIRGL_STAGES) return -1;
    if (stage != VIRGL_STAGE_COMPUTE && args[VIRGL_SHADER_OUTPUTS]) {
        if (args[VIRGL_SHADER_OUTPUTS] > VIRGL_STREAMOUT_OUTPUTS_MAX) return -1;
        text += 4 + 2 * args[VIRGL_SHADER_OUTPUTS];
        if (command->length < text) return -1;
    }
    uint32_t words = command->length - text;
    Entry *incoming = sub->incoming[stage];
    if (!(length & VIRGL_SHADER_CONTINUES)) {
        uint32_t whole = length / 4 + (length % 4 != 0);
        if (incoming || whole < words) return -1;
        Entry *entry = object_new(ledger, VIRGL_SHADER, args, command->length, 0);
        if (!entry) return -1;
        entry->stage = (uint8_t)stage, entry->text = text, entry->missing = whole - words;
        if (entry->missing) slot_set(ledger, &sub->incoming[stage], entry);
        return 0;
    }
    if (!incoming || incoming->handle != args[0] || words > incoming->missing) return -1;
    // The renderer counts what came; ours is what the first part's length still misses.
    uint32_t have = incoming->count - incoming->text;
    if (incoming->words && (length & ~VIRGL_SHADER_CONTINUES) != have * 4) return -1;
    if (incoming->words && !words_room(ledger, &incoming->words, &incoming->room, incoming->count + words)) {
        memcpy(incoming->words + incoming->count, args + text, (size_t)words * 4);
        incoming->count += words;
        incoming->words[VIRGL_SHADER_TOKENS] = args[VIRGL_SHADER_TOKENS]; // the last part's count
    }
    incoming->missing -= words;
    if (!incoming->missing) slot_set(ledger, &sub->incoming[stage], NULL);
    return 0;
}

static int object_create(VirglLedger *ledger, const VirglCommand *command) {
    const uint32_t *args = command->args;
    uint32_t length = command->length, expected = 0, resource = 0;
    if (!length || !args[0]) return -1;
    switch (command->object) {
    case VIRGL_SHADER: return shader_create(ledger, command);
    case VIRGL_BLEND: expected = VIRGL_COLOR_BUFFERS_MAX + 3; break;
    case VIRGL_RASTERIZER: expected = VIRGL_RASTERIZER_WORDS; break;
    case VIRGL_DSA: expected = 5; break;
    case VIRGL_SAMPLER_STATE: expected = 9; break;
    case VIRGL_SAMPLER_VIEW: expected = 6, resource = 1; break;
    case VIRGL_SURFACE: expected = 5, resource = 1; break;
    case VIRGL_MSAA_SURFACE: expected = 6, resource = 1; break;
    case VIRGL_QUERY: expected = 4, resource = 3; break;
    case VIRGL_STREAMOUT_TARGET: expected = 4, resource = 1; break;
    case VIRGL_VERTEX_ELEMENTS:
        if ((length - 1) % 4 || (length - 1) / 4 > VIRGL_VERTEX_BUFFERS_MAX) return -1;
        expected = length;
        break;
    default: return -1;
    }
    if (length != expected || (resource && !(resource = args[resource]))) return -1;
    Entry *entry = object_new(ledger, command->object, args, length, resource);
    if (!entry) return -1;
    if (command->object == VIRGL_RASTERIZER) entry->half_z = (args[1] & VIRGL_RASTERIZER_HALF_Z) != 0;
    return 0;
}

static int object_bind(VirglLedger *ledger, uint8_t type, uint32_t handle, Entry **slot) {
    Entry *entry = handle ? object_of(ledger->current, handle, type) : NULL;
    if (handle && !entry) return -1;
    slot_set(ledger, slot, entry);
    return 0;
}

static int bind(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    if (command->length != 1) return -1;
    uint32_t handle = command->args[0];
    switch (command->object) {
    case VIRGL_BLEND: return object_bind(ledger, VIRGL_BLEND, handle, &sub->blend);
    case VIRGL_RASTERIZER: return object_bind(ledger, VIRGL_RASTERIZER, handle, &sub->rasterizer);
    case VIRGL_DSA: return object_bind(ledger, VIRGL_DSA, handle, &sub->dsa);
    case VIRGL_VERTEX_ELEMENTS: return object_bind(ledger, VIRGL_VERTEX_ELEMENTS, handle, &sub->vertex_elements);
    default: return -1;
    }
}

static int bind_shader(VirglLedger *ledger, const VirglCommand *command) {
    if (command->length != 2) return -1;
    uint32_t handle = command->args[0], stage = command->args[1];
    if (stage >= VIRGL_STAGES) return 0;
    Entry *entry = handle ? object_of(ledger->current, handle, VIRGL_SHADER) : NULL;
    if (handle && (!entry || entry->stage != stage)) return 0; // the renderer keeps what it has
    slot_set(ledger, &ledger->current->shaders[stage], entry);
    return 0;
}

static int bind_samplers(VirglLedger *ledger, const VirglCommand *command) {
    if (command->length < 2) return -1;
    uint32_t stage = command->args[0], start = command->args[1], count = command->length - 2u;
    if (stage >= VIRGL_STAGES || count > VIRGL_SAMPLERS_MAX || start > VIRGL_SAMPLERS_MAX - count) return -1;
    for (uint32_t i = 0; i < count; ++i) // one it does not know leaves the slot empty
        slot_set(ledger, &ledger->current->samplers[stage][start + i],
                 object_of(ledger->current, command->args[2 + i], VIRGL_SAMPLER_STATE));
    return 0;
}

static int set_views(VirglLedger *ledger, const VirglCommand *command) {
    if (command->length < 2) return -1;
    uint32_t stage = command->args[0], start = command->args[1], count = command->length - 2u;
    if (stage >= VIRGL_STAGES || count > VIRGL_VIEWS_MAX || start > VIRGL_VIEWS_MAX - count) return -1;
    Entry **slots = ledger->current->views[stage];
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t handle = command->args[2 + i];
        Entry *entry = handle ? object_of(ledger->current, handle, VIRGL_SAMPLER_VIEW) : NULL;
        if (handle && !entry) return -1;
        if (slots[start + i] == entry) continue; // set again, a view does nothing to its texture
        slot_set(ledger, &slots[start + i], entry);
        if (entry && entry->words) ledger->ops.viewed(ledger->ops.ctx, entry->resource, entry->words + 1);
    }
    for (uint32_t i = start + count; i < VIRGL_VIEWS_MAX; ++i)
        if (slots[i]) slot_set(ledger, &slots[i], NULL);
    return 0;
}

static int set_framebuffer(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    if (command->length < 2) return -1;
    uint32_t count = command->args[0], depth = command->args[1];
    if (count > VIRGL_COLOR_BUFFERS_MAX || command->length != 2 + count) return -1;
    Entry *surfaces[1 + VIRGL_COLOR_BUFFERS_MAX] = {0};
    int any = 0;
    for (uint32_t i = 0; i <= count; ++i) {
        uint32_t handle = i ? command->args[1 + i] : depth;
        if (!handle) continue;
        if (!(surfaces[i] = object_of(sub, handle, VIRGL_SURFACE))) return -1;
        if (i) any = 1;
    }
    if (count && !any) return -1;
    slot_set(ledger, &sub->depth, surfaces[0]);
    for (uint32_t i = 0; i < VIRGL_COLOR_BUFFERS_MAX; ++i) slot_set(ledger, &sub->colors[i], i < count ? surfaces[1 + i] : NULL);
    sub->color_count = (uint8_t)count;
    sub->framebuffer_set = 1;
    return 0;
}

static int set_viewports(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    if (!command->length || (command->length - 1) % 6) return -1;
    uint32_t start = command->args[0], count = (command->length - 1u) / 6;
    if (count > VIRGL_VIEWPORTS_MAX || start > VIRGL_VIEWPORTS_MAX - count) return -1;
    int half_z = sub->rasterizer && sub->rasterizer->half_z;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t bit = UINT32_C(1) << (start + i);
        memcpy(sub->viewports[start + i], command->args + 1 + 6 * i, sizeof(sub->viewports[0]));
        sub->viewports_set |= bit;
        sub->viewports_half_z = half_z ? sub->viewports_half_z | bit : sub->viewports_half_z & ~bit;
    }
    return 0;
}

static int set_scissors(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    if (!command->length || (command->length - 1) % 2) return -1;
    uint32_t start = command->args[0], count = (command->length - 1u) / 2;
    if (count > VIRGL_VIEWPORTS_MAX || start >= VIRGL_VIEWPORTS_MAX || start > VIRGL_VIEWPORTS_MAX - count) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        memcpy(sub->scissors[start + i], command->args + 1 + 2 * i, sizeof(sub->scissors[0]));
        sub->scissors_set |= UINT32_C(1) << (start + i);
    }
    return 0;
}

// Names `resource` in `*slot`, 0 for nothing.
static int resource_set(VirglLedger *ledger, uint32_t *slot, uint32_t resource) {
    if (*slot == resource) return 0;
    if (resource && ledger->ops.pin(ledger->ops.ctx, resource)) return -1;
    if (*slot) ledger->ops.unpin(ledger->ops.ctx, *slot);
    *slot = resource;
    return 0;
}

static int set_vertex_buffers(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    uint32_t count = command->length / 3u;
    if (command->length % 3 || count > VIRGL_VERTEX_BUFFERS_MAX) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        VertexSlot *slot = &sub->vertices[i];
        slot->stride = command->args[3 * i], slot->offset = command->args[3 * i + 1];
        if (resource_set(ledger, &slot->resource, command->args[3 * i + 2])) return -1;
    }
    for (uint32_t i = count; i < sub->vertex_count; ++i) resource_set(ledger, &sub->vertices[i].resource, 0);
    sub->vertex_count = count;
    return 0;
}

static int set_index_buffer(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    if (command->length != 1 && command->length != 3) return -1;
    sub->index_size = command->length == 3 ? command->args[1] : 0;
    sub->index_offset = command->length == 3 ? command->args[2] : 0;
    return resource_set(ledger, &sub->index_resource, command->args[0]);
}

static int set_uniform_buffer(VirglLedger *ledger, const VirglCommand *command) {
    const uint32_t *args = command->args;
    if (command->length != 5 || args[0] >= VIRGL_STAGES || args[1] >= VIRGL_UNIFORM_BUFFERS_MAX) return -1;
    UniformSlot *slot = &ledger->current->uniforms[args[0]][args[1]];
    slot->offset = args[4] ? args[2] : 0, slot->length = args[4] ? args[3] : 0;
    return resource_set(ledger, &slot->resource, args[4]);
}

static int set_constants(VirglLedger *ledger, const VirglCommand *command) {
    if (command->length < 2 || command->args[0] >= VIRGL_STAGES) return -1;
    Constants *constants = &ledger->current->constants[command->args[0]];
    uint32_t count = command->length - 2u;
    // More than ever came replace all of it; fewer leave the tail, which a shader may still read.
    if (words_room(ledger, &constants->words, &constants->room, count)) return 0;
    if (count) memcpy(constants->words, command->args + 2, (size_t)count * 4);
    constants->set = count;
    return 0;
}

static int set_targets(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    if (!command->length || command->length - 1 > VIRGL_STREAMOUT_MAX) return -1;
    uint32_t count = command->length - 1u;
    Entry *targets[VIRGL_STREAMOUT_MAX] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t handle = command->args[1 + i];
        if (handle && !(targets[i] = object_of(sub, handle, VIRGL_STREAMOUT_TARGET))) return -1;
    }
    for (uint32_t i = 0; i < VIRGL_STREAMOUT_MAX; ++i) slot_set(ledger, &sub->targets[i], targets[i]);
    sub->target_count = count;
    return 0;
}

static int set_query(VirglLedger *ledger, const VirglCommand *command, uint32_t length) {
    if (command->length != length) return -1;
    Entry *entry = object_of(ledger->current, command->args[0], VIRGL_QUERY);
    if (!entry) return -1;
    entry->queried = 1;
    return 0;
}

// ---- Sub-contexts ------------------------------------------------------------------------------

static Sub *sub_of(const VirglLedger *ledger, uint32_t id) {
    Sub *sub = ledger->subs;
    while (sub && sub->id != id) sub = sub->next;
    return sub;
}

static int sub_create(VirglLedger *ledger, uint32_t id) {
    if (sub_of(ledger, id)) return 0;
    Sub *sub = calloc(1, sizeof(*sub)), **at = &ledger->subs;
    if (!sub) return -1;
    sub->id = id;
    while (*at) at = &(*at)->next;
    *at = ledger->current = sub;
    return 0;
}

static void sub_free(VirglLedger *ledger, Sub *sub) {
    slot_set(ledger, &sub->blend, NULL);
    slot_set(ledger, &sub->rasterizer, NULL);
    slot_set(ledger, &sub->dsa, NULL);
    slot_set(ledger, &sub->vertex_elements, NULL);
    slot_set(ledger, &sub->depth, NULL);
    for (int i = 0; i < VIRGL_COLOR_BUFFERS_MAX; ++i) slot_set(ledger, &sub->colors[i], NULL);
    for (int i = 0; i < VIRGL_VERTEX_BUFFERS_MAX; ++i) resource_set(ledger, &sub->vertices[i].resource, 0);
    resource_set(ledger, &sub->index_resource, 0);
    for (int stage = 0; stage < VIRGL_STAGES; ++stage) {
        slot_set(ledger, &sub->shaders[stage], NULL);
        slot_set(ledger, &sub->incoming[stage], NULL);
        for (int i = 0; i < VIRGL_SAMPLERS_MAX; ++i) slot_set(ledger, &sub->samplers[stage][i], NULL);
        for (int i = 0; i < VIRGL_VIEWS_MAX; ++i) slot_set(ledger, &sub->views[stage][i], NULL);
        for (int i = 0; i < VIRGL_UNIFORM_BUFFERS_MAX; ++i) resource_set(ledger, &sub->uniforms[stage][i].resource, 0);
        words_free(ledger, &sub->constants[stage].words, &sub->constants[stage].room);
    }
    targets_clear(ledger, sub);
    while (sub->first) object_destroy(ledger, sub, sub->first);
    free(sub->buckets);
    free(sub);
}

static int set_sub(VirglLedger *ledger, const VirglCommand *command) {
    if (command->length != 1) return -1;
    uint32_t id = command->args[0];
    if (command->command == VIRGL_CREATE_SUB_CONTEXT) return sub_create(ledger, id);
    Sub *sub = sub_of(ledger, id);
    if (command->command == VIRGL_SET_SUB_CONTEXT) {
        if (sub) ledger->current = sub;
        return 0;
    }
    if (!sub || !id) return 0; // the first one is never destroyed
    Sub **at = &ledger->subs;
    while (*at != sub) at = &(*at)->next;
    *at = sub->next;
    if (ledger->current == sub) ledger->current = ledger->subs;
    sub_free(ledger, sub);
    return 0;
}

VirglLedger *virgl_ledger_new(const VirglLedgerOps *ops) {
    VirglLedger *ledger = calloc(1, sizeof(*ledger));
    if (!ledger) return NULL;
    ledger->ops = *ops;
    if (sub_create(ledger, 0)) {
        free(ledger);
        return NULL;
    }
    return ledger;
}

void virgl_ledger_free(VirglLedger *ledger) {
    if (!ledger) return;
    while (ledger->subs) {
        Sub *sub = ledger->subs;
        ledger->subs = sub->next;
        sub_free(ledger, sub);
    }
    free(ledger);
}

static int set_whole(VirglLedger *ledger, const VirglCommand *command, int which) {
    if (command->length != wholes[which].length) return -1;
    memcpy(ledger->current->whole[which], command->args, (size_t)command->length * 4);
    ledger->current->wholes_set |= UINT32_C(1) << which;
    return 0;
}

// State that no replay carries yet, of a host that has more than OpenGL ES 3.0: buffers and images
// that shaders write.
static int set_storage(VirglLedger *ledger, const VirglCommand *command, uint32_t head, uint32_t each) {
    if (command->length < head || (command->length - head) % each) return -1;
    for (uint32_t at = head + each - 1; at < command->length; at += each)
        if (command->args[at]) ledger->never = "has shaders that write buffers or images";
    return 0;
}

// A command and what it does to the state. Each number below VIRGL_COMMANDS is here: one that does
// nothing to it says so.
static int follow(VirglLedger *ledger, const VirglCommand *command) {
    Sub *sub = ledger->current;
    switch (command->command) {
    case VIRGL_CREATE_OBJECT: return object_create(ledger, command);
    case VIRGL_DESTROY_OBJECT: {
        if (command->length != 1) return -1;
        Entry *entry = object_any(sub, command->args[0]);
        if (entry) object_destroy(ledger, sub, entry);
        return 0;
    }
    case VIRGL_BIND_OBJECT: return bind(ledger, command);
    case VIRGL_BIND_SHADER: return bind_shader(ledger, command);
    case VIRGL_BIND_SAMPLER_STATES: return bind_samplers(ledger, command);
    case VIRGL_SET_SAMPLER_VIEWS: return set_views(ledger, command);
    case VIRGL_SET_FRAMEBUFFER: return set_framebuffer(ledger, command);
    case VIRGL_SET_VIEWPORTS: return set_viewports(ledger, command);
    case VIRGL_SET_SCISSORS: return set_scissors(ledger, command);
    case VIRGL_SET_VERTEX_BUFFERS: return set_vertex_buffers(ledger, command);
    case VIRGL_SET_INDEX_BUFFER: return set_index_buffer(ledger, command);
    case VIRGL_SET_UNIFORM_BUFFER: return set_uniform_buffer(ledger, command);
    case VIRGL_SET_CONSTANTS: return set_constants(ledger, command);
    case VIRGL_SET_FRAMEBUFFER_NO_ATTACH: return set_whole(ledger, command, WHOLE_NO_ATTACH);
    case VIRGL_SET_MIN_SAMPLES: return set_whole(ledger, command, WHOLE_MIN_SAMPLES);
    case VIRGL_SET_STENCIL: return set_whole(ledger, command, WHOLE_STENCIL_REF);
    case VIRGL_SET_BLEND_COLOR: return set_whole(ledger, command, WHOLE_BLEND_COLOR);
    case VIRGL_SET_POLYGON_STIPPLE: return set_whole(ledger, command, WHOLE_STIPPLE);
    case VIRGL_SET_CLIP: return set_whole(ledger, command, WHOLE_CLIP);
    case VIRGL_SET_SAMPLE_MASK: return set_whole(ledger, command, WHOLE_SAMPLE_MASK);
    case VIRGL_SET_TESS: return set_whole(ledger, command, WHOLE_TESS);
    case VIRGL_SET_TWEAK:
        if (command->length < 2) return -1;
        if (command->args[0] < VIRGL_TWEAKS) {
            sub->tweaks[command->args[0]] = command->args[1];
            sub->tweaks_set |= UINT32_C(1) << command->args[0];
        }
        return 0;
    case VIRGL_SET_STREAMOUT_TARGETS: return set_targets(ledger, command);
    case VIRGL_SET_SUB_CONTEXT: case VIRGL_CREATE_SUB_CONTEXT: case VIRGL_DESTROY_SUB_CONTEXT:
        return set_sub(ledger, command);

    case VIRGL_BEGIN_QUERY: case VIRGL_END_QUERY: return set_query(ledger, command, 1);
    case VIRGL_GET_QUERY_RESULT: return set_query(ledger, command, 2);
    case VIRGL_GET_QUERY_RESULT_BUFFER: return set_query(ledger, command, 6);
    case VIRGL_SET_RENDER_CONDITION:
        if (command->length != 3) return -1;
        if (!command->args[0] || object_of(sub, command->args[0], VIRGL_QUERY)) sub->condition = command->args[0];
        return 0;
    case VIRGL_SET_SHADER_BUFFERS: return set_storage(ledger, command, 2, 3);
    case VIRGL_SET_SHADER_IMAGES: return set_storage(ledger, command, 2, 5);
    case VIRGL_SET_ATOMIC_BUFFERS: return set_storage(ledger, command, 1, 3);
    case VIRGL_RESOURCE_CREATE: // parked in the renderer's context until a blob of its number is made
        if (!ledger->makes_blob) ledger->never = "makes GPU buffers among its drawing commands";
        return 0;

    case VIRGL_DRAW: // what it writes is in resources, but for how far a streamout target is written
        for (uint32_t i = 0; i < sub->target_count; ++i)
            if (sub->targets[i]) sub->targets[i]->streamed = 1;
        return 0;
    case VIRGL_NOP: case VIRGL_CLEAR: case VIRGL_CLEAR_TEXTURE: case VIRGL_CLEAR_SURFACE: case VIRGL_BLIT:
    case VIRGL_COPY_REGION: case VIRGL_INLINE_WRITE: case VIRGL_TRANSFER: case VIRGL_END_TRANSFERS:
    case VIRGL_COPY_TRANSFER: case VIRGL_LAUNCH_GRID: // what they write is in resources
    case VIRGL_MEMORY_BARRIER: case VIRGL_TEXTURE_BARRIER: // nothing lasts of these
    case VIRGL_GET_MEMORY_INFO: case VIRGL_GET_RESOURCE_LAYOUT: case VIRGL_STRING_MARKER: case VIRGL_LINK_SHADER:
    case VIRGL_SET_DEBUG_FLAGS:
    case VIRGL_RESOURCE_SET_TYPE: // each resource here has its type from its maker
        return 0;
    default: return -1; // video, which the host's renderer is built without
    }
}

void virgl_ledger_submit(VirglLedger *ledger, const uint32_t *words, uint32_t count, int makes_blob) {
    ledger->makes_blob = makes_blob;
    VirglCommand command;
    uint32_t at = 0;
    int more = 1;
    while (!ledger->lost && (more = virgl_next(words, count, &at, &command)) > 0)
        if (follow(ledger, &command)) ledger->lost = 1;
    if (more < 0) ledger->lost = 1;
}

int virgl_ledger_lost(const VirglLedger *ledger) { return ledger->lost; }

const char *virgl_ledger_unsaved(const VirglLedger *ledger) {
    if (ledger->never) return ledger->never;
    for (const Sub *sub = ledger->subs; sub; sub = sub->next) {
        for (int stage = 0; stage < VIRGL_STAGES; ++stage)
            if (sub->incoming[stage]) return "is in the middle of sending a shader";
        if (sub->condition) return "draws depending on a query";
        for (const Entry *entry = sub->first; entry; entry = entry->after) {
            if (entry->queried) return "uses queries";
            if (entry->streamed) return "captures vertices (transform feedback)";
        }
    }
    return NULL;
}

// ---- Replay ------------------------------------------------------------------------------------

static void put(VirglWords *out, uint32_t word) {
    if (out->count == out->room) {
        uint32_t room = out->room ? out->room * 2 : 256;
        uint32_t *grown = room > out->room ? realloc(out->words, (size_t)room * 4) : NULL;
        if (!grown) {
            out->error = 1;
            return;
        }
        out->words = grown, out->room = room;
    }
    out->words[out->count++] = word;
}

static void put_many(VirglWords *out, const uint32_t *words, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) put(out, words[i]);
}

static void put1(VirglWords *out, int command, int object, uint32_t word) {
    put(out, VIRGL_HEADER(command, object, 1));
    put(out, word);
}

static uint32_t handle_of(const Entry *entry) { return entry ? entry->replay : 0; }

static void put_create(VirglWords *out, const Entry *entry) {
    uint32_t first = entry->count < VIRGL_COMMAND_WORDS_MAX ? entry->count : VIRGL_COMMAND_WORDS_MAX;
    put(out, VIRGL_HEADER(VIRGL_CREATE_OBJECT, entry->type, first));
    put(out, entry->replay);
    put_many(out, entry->words + 1, first - 1);
    // Only a shader is longer than a command.
    for (uint32_t at = first; at < entry->count;) {
        uint32_t part = entry->count - at, most = VIRGL_COMMAND_WORDS_MAX - VIRGL_SHADER_HEAD;
        if (part > most) part = most;
        put(out, VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_SHADER, VIRGL_SHADER_HEAD + part));
        put(out, entry->replay);
        put(out, entry->stage);
        put(out, VIRGL_SHADER_CONTINUES | (at - entry->text) * 4);
        put(out, entry->words[VIRGL_SHADER_TOKENS]);
        put(out, 0);
        put_many(out, entry->words + at, part);
        at += part;
    }
}

// Handles for what has no name, free ones from the top.
typedef struct {
    const Sub *sub;
    uint32_t next;
    VirglWords ends; // what destroys them again, once the slots hold them
} FreeHandles;

static uint32_t free_handle(FreeHandles *handles) {
    while (object_any(handles->sub, handles->next)) --handles->next;
    return handles->next--;
}

// Makes an object that a slot holds and that has no name any more, once.
static void put_unnamed(VirglWords *out, FreeHandles *handles, Entry *entry) {
    if (!entry || entry->named || entry->replay) return;
    entry->replay = free_handle(handles);
    put_create(out, entry);
    put1(&handles->ends, VIRGL_DESTROY_OBJECT, entry->type, entry->replay);
}

// Calls `each` with every slot whose object may have lost its name.
static void each_unnamed(VirglWords *out, FreeHandles *handles, Sub *sub,
                         void (*each)(VirglWords *, FreeHandles *, Entry *)) {
    each(out, handles, sub->blend);
    each(out, handles, sub->rasterizer);
    each(out, handles, sub->depth);
    for (int i = 0; i < VIRGL_COLOR_BUFFERS_MAX; ++i) each(out, handles, sub->colors[i]);
    for (int stage = 0; stage < VIRGL_STAGES; ++stage) {
        each(out, handles, sub->shaders[stage]);
        for (int i = 0; i < VIRGL_VIEWS_MAX; ++i) each(out, handles, sub->views[stage][i]);
    }
}

static void forget_replay(VirglWords *out, FreeHandles *handles, Entry *entry) {
    (void)out, (void)handles;
    if (entry) entry->replay = 0;
}

static void put_viewports(VirglWords *out, const Sub *sub, uint32_t which) {
    for (uint32_t i = 0; i < VIRGL_VIEWPORTS_MAX; ++i) {
        if (!(which >> i & 1)) continue;
        put(out, VIRGL_HEADER(VIRGL_SET_VIEWPORTS, 0, 7));
        put(out, i);
        put_many(out, sub->viewports[i], 6);
    }
}

// The renderer works out a viewport's depth range from the rasterizer that is bound when it is set:
// a new context's has no half_z.
static void put_rasterizer(VirglWords *out, FreeHandles *handles, const Sub *sub) {
    uint32_t half = sub->viewports_set & sub->viewports_half_z;
    int bound = sub->rasterizer != NULL;
    put_viewports(out, sub, sub->viewports_set & ~half);
    if (half && !(sub->rasterizer && sub->rasterizer->half_z)) {
        const uint32_t one = 0x3f800000; // 1.0: the width of a line and a point
        uint32_t words[VIRGL_RASTERIZER_WORDS] = {free_handle(handles), VIRGL_RASTERIZER_HALF_Z, one, 0, 0, one};
        put(out, VIRGL_HEADER(VIRGL_CREATE_OBJECT, VIRGL_RASTERIZER, VIRGL_RASTERIZER_WORDS));
        put_many(out, words, VIRGL_RASTERIZER_WORDS);
        put1(out, VIRGL_BIND_OBJECT, VIRGL_RASTERIZER, words[0]);
        put_viewports(out, sub, half);
        put1(&handles->ends, VIRGL_DESTROY_OBJECT, VIRGL_RASTERIZER, words[0]);
        half = 0, bound = 1;
    }
    if (bound) put1(out, VIRGL_BIND_OBJECT, VIRGL_RASTERIZER, handle_of(sub->rasterizer));
    put_viewports(out, sub, half);
}

static void put_stage(VirglWords *out, const Sub *sub, uint32_t stage) {
    if (sub->shaders[stage]) {
        put(out, VIRGL_HEADER(VIRGL_BIND_SHADER, 0, 2));
        put(out, handle_of(sub->shaders[stage]));
        put(out, stage);
    }
    uint32_t count = VIRGL_SAMPLERS_MAX;
    while (count && !sub->samplers[stage][count - 1]) --count;
    if (count) {
        put(out, VIRGL_HEADER(VIRGL_BIND_SAMPLER_STATES, 0, 2 + count));
        put(out, stage);
        put(out, 0);
        for (uint32_t i = 0; i < count; ++i) put(out, handle_of(sub->samplers[stage][i]));
    }
    count = VIRGL_VIEWS_MAX;
    while (count && !sub->views[stage][count - 1]) --count;
    if (count) {
        put(out, VIRGL_HEADER(VIRGL_SET_SAMPLER_VIEWS, 0, 2 + count));
        put(out, stage);
        put(out, 0);
        for (uint32_t i = 0; i < count; ++i) put(out, handle_of(sub->views[stage][i]));
    }
    const Constants *constants = &sub->constants[stage];
    for (int whole = 1; whole >= 0; --whole) { // the longest first, for its tail
        uint32_t words = whole ? constants->room : constants->set;
        if (!constants->room || (!whole && words == constants->room)) continue;
        put(out, VIRGL_HEADER(VIRGL_SET_CONSTANTS, 0, 2 + words));
        put(out, stage);
        put(out, 0);
        put_many(out, constants->words, words);
    }
    for (uint32_t i = 0; i < VIRGL_UNIFORM_BUFFERS_MAX; ++i) {
        const UniformSlot *slot = &sub->uniforms[stage][i];
        if (!slot->resource) continue;
        const uint32_t words[] = {VIRGL_HEADER(VIRGL_SET_UNIFORM_BUFFER, 0, 5), stage, i, slot->offset, slot->length,
                                  slot->resource};
        put_many(out, words, 6);
    }
}

static void put_sub(VirglWords *out, Sub *sub) {
    FreeHandles handles = {.sub = sub, .next = UINT32_MAX};
    put1(out, sub->id ? VIRGL_CREATE_SUB_CONTEXT : VIRGL_SET_SUB_CONTEXT, 0, sub->id);
    for (uint32_t i = 0; i < VIRGL_TWEAKS; ++i) {
        if (!(sub->tweaks_set >> i & 1)) continue;
        put(out, VIRGL_HEADER(VIRGL_SET_TWEAK, 0, 2));
        put(out, i);
        put(out, sub->tweaks[i]);
    }
    each_unnamed(out, &handles, sub, put_unnamed);
    for (Entry *entry = sub->first; entry; entry = entry->after) {
        entry->replay = entry->handle;
        put_create(out, entry);
    }
    if (sub->framebuffer_set) {
        put(out, VIRGL_HEADER(VIRGL_SET_FRAMEBUFFER, 0, 2u + sub->color_count));
        put(out, sub->color_count);
        put(out, handle_of(sub->depth));
        for (int i = 0; i < sub->color_count; ++i) put(out, handle_of(sub->colors[i]));
    }
    for (uint32_t i = 0; i < WHOLES; ++i) {
        if (!(sub->wholes_set >> i & 1)) continue;
        put(out, VIRGL_HEADER(wholes[i].command, 0, wholes[i].length));
        put_many(out, sub->whole[i], wholes[i].length);
    }
    put_rasterizer(out, &handles, sub);
    if (sub->blend) put1(out, VIRGL_BIND_OBJECT, VIRGL_BLEND, handle_of(sub->blend));
    if (sub->dsa) put1(out, VIRGL_BIND_OBJECT, VIRGL_DSA, handle_of(sub->dsa));
    if (sub->vertex_elements) put1(out, VIRGL_BIND_OBJECT, VIRGL_VERTEX_ELEMENTS, handle_of(sub->vertex_elements));
    for (uint32_t stage = 0; stage < VIRGL_STAGES; ++stage) put_stage(out, sub, stage);
    if (sub->vertex_count) {
        put(out, VIRGL_HEADER(VIRGL_SET_VERTEX_BUFFERS, 0, 3 * sub->vertex_count));
        for (uint32_t i = 0; i < sub->vertex_count; ++i) {
            put(out, sub->vertices[i].stride);
            put(out, sub->vertices[i].offset);
            put(out, sub->vertices[i].resource);
        }
    }
    if (sub->index_resource || sub->index_size || sub->index_offset) {
        const uint32_t words[] = {VIRGL_HEADER(VIRGL_SET_INDEX_BUFFER, 0, 3), sub->index_resource, sub->index_size,
                                  sub->index_offset};
        put_many(out, words, 4);
    }
    for (uint32_t i = 0; i < VIRGL_VIEWPORTS_MAX; ++i) {
        if (!(sub->scissors_set >> i & 1)) continue;
        put(out, VIRGL_HEADER(VIRGL_SET_SCISSORS, 0, 3));
        put(out, i);
        put_many(out, sub->scissors[i], 2);
    }
    if (sub->target_count) {
        put(out, VIRGL_HEADER(VIRGL_SET_STREAMOUT_TARGETS, 0, 1 + sub->target_count));
        put(out, 0);
        for (uint32_t i = 0; i < sub->target_count; ++i) put(out, handle_of(sub->targets[i]));
    }
    put_many(out, handles.ends.words, handles.ends.count);
    out->error |= handles.ends.error;
    free(handles.ends.words);
    each_unnamed(out, &handles, sub, forget_replay);
    for (Entry *entry = sub->first; entry; entry = entry->after) entry->replay = 0;
}

int virgl_ledger_replay(VirglLedger *ledger, VirglWords *out) {
    *out = (VirglWords){0};
    if (ledger->lost || virgl_ledger_unsaved(ledger)) return -LINUX_ENOTSUP;
    for (Sub *sub = ledger->subs; sub; sub = sub->next) put_sub(out, sub);
    put1(out, VIRGL_SET_SUB_CONTEXT, 0, ledger->current->id);
    return out->error ? -LINUX_ENOMEM : 0;
}
