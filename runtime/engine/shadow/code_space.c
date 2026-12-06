// Code spaces of the engine's banks (code_space.h).

#include "code_space.h"

#include <stdlib.h>

void shadow_code_spaces_init(ShadowCodeSpaces *s, const ShadowCodeSpaceConfig *config, void *engine) {
    free(s->banks);
    *s = (ShadowCodeSpaces){.config = *config, .engine = engine};
    if (!s->config.align) s->config.align = 1;
}

long shadow_code_bank_add(ShadowCodeSpaces *s, uintptr_t base, size_t size, size_t header, void *owner) {
    size_t index = 0;
    while (index < s->bank_count && s->banks[index].base) ++index;
    if (index == s->bank_count) {
        if (s->bank_count == s->bank_capacity) {
            size_t capacity = s->bank_capacity ? 2 * s->bank_capacity : 16;
            ShadowCodeBank *banks = realloc(s->banks, capacity * sizeof(*banks));
            if (!banks) return -1;
            s->banks = banks;
            s->bank_capacity = capacity;
        }
        ++s->bank_count;
    }
    s->banks[index] = (ShadowCodeBank){
        .base = base, .size = size, .used = header, .serial = ++s->serial, .owner = owner,
    };
    return (long)index;
}

void shadow_code_bank_retire(ShadowCodeSpaces *s, size_t index) { s->banks[index].serial = ++s->serial; }

void shadow_code_bank_empty(ShadowCodeSpaces *s, size_t index, size_t header) {
    ShadowCodeBank *bank = &s->banks[index];
    bank->used = header;
    bank->cells = 0;
    bank->serial = ++s->serial;
}

void shadow_code_bank_remove(ShadowCodeSpaces *s, size_t index) {
    s->banks[index] = (ShadowCodeBank){.serial = ++s->serial};
    while (s->bank_count && !s->banks[s->bank_count - 1].base) --s->bank_count;
}

void shadow_code_spaces_reset(ShadowCodeSpaces *s) {
    s->bank_count = 0;
    s->spare_count = 0;
    ++s->serial; // no serial a space holds is given again
}

int shadow_code_bank_fits(const ShadowCodeSpaces *s, size_t index, size_t code, size_t cells) {
    const ShadowCodeBank *bank = &s->banks[index];
    size_t limit = s->config.code_limit ? s->config.code_limit : bank->size;
    return bank->used + code + s->config.gap + bank->cells + cells <= bank->size && bank->used + code <= limit;
}

int shadow_code_space_good(const ShadowCodeSpaces *s, const ShadowCodeSpace *space) {
    return space->serial && space->bank < s->bank_count && s->banks[space->bank].serial == space->serial;
}

int shadow_code_space_fits(const ShadowCodeSpaces *s, const ShadowCodeSpace *space, size_t code, size_t cells) {
    return shadow_code_space_good(s, space) && space->code_end - space->code >= code &&
           space->cells - space->cells_end >= cells;
}

// The spare code space of bank `index` with that room, -1 when it has none.
static long spare_of(const ShadowCodeSpaces *s, size_t index, size_t code, size_t cells) {
    for (size_t i = 0; i < s->spare_count; ++i)
        if (s->spare[i].bank == index && shadow_code_space_fits(s, &s->spare[i], code, cells)) return (long)i;
    return -1;
}

// Keeps a code space that cannot rejoin its bank's free room for the bank's next one, in place of
// one that is no longer good, or of the one with the least room when there are SHADOW_SPARE_SPACES.
static void keep_spare(ShadowCodeSpaces *s, const ShadowCodeSpace *space) {
    size_t at = s->spare_count;
    for (size_t i = 0; i < s->spare_count && at == s->spare_count; ++i)
        if (!shadow_code_space_good(s, &s->spare[i])) at = i;
    if (at == SHADOW_SPARE_SPACES) {
        at = 0;
        for (size_t i = 1; i < SHADOW_SPARE_SPACES; ++i)
            if (s->spare[i].code_end - s->spare[i].code < s->spare[at].code_end - s->spare[at].code) at = i;
        if (s->spare[at].code_end - s->spare[at].code >= space->code_end - space->code) return;
    }
    if (at == s->spare_count) ++s->spare_count;
    s->spare[at] = *space;
}

void shadow_code_space_give_back(ShadowCodeSpaces *s, ShadowCodeSpace *space, size_t code, size_t cells) {
    if (shadow_code_space_good(s, space)) {
        ShadowCodeBank *bank = &s->banks[space->bank];
        if (bank->used == space->code_end - bank->base) {
            bank->used = space->code - bank->base;
            space->code_end = space->code;
        }
        if (bank->cells == bank->base + bank->size - space->cells_end) {
            bank->cells = bank->base + bank->size - space->cells;
            space->cells_end = space->cells;
        }
        if (shadow_code_space_fits(s, space, code, cells)) keep_spare(s, space);
    }
    *space = (ShadowCodeSpace){0};
}

int shadow_code_space_take(ShadowCodeSpaces *s, ShadowCodeSpace *space, size_t index, size_t code, size_t cells) {
    long spare = spare_of(s, index, code, cells);
    if (spare >= 0) {
        *space = s->spare[spare];
        s->spare[spare] = s->spare[--s->spare_count];
        return 0;
    }
    const ShadowCodeSpaceConfig *config = &s->config;
    size_t space_cells = config->space_cells > cells ? config->space_cells : cells;
    if (!shadow_code_bank_fits(s, index, code, space_cells)) return 1;
    ShadowCodeBank *bank = &s->banks[index];
    size_t limit = config->code_limit ? config->code_limit : bank->size;
    size_t cut = bank->size - config->gap - space_cells - bank->used - bank->cells;
    if (cut > limit - bank->used) cut = limit - bank->used;
    if (cut > config->space_code && config->space_code >= code) cut = config->space_code;
    // The space starts aligned: the bytes before it go with it, unused.
    size_t start = (bank->used + config->align - 1) & ~(config->align - 1);
    if (cut < start - bank->used + code) return 1;
    cut -= start - bank->used;
    cut &= ~(config->align - 1);
    if (config->commit && config->commit(s->engine, index, start + cut, bank->cells + space_cells)) return -1;
    *space = (ShadowCodeSpace){
        .code = bank->base + start, .code_end = bank->base + start + cut,
        .cells = bank->base + bank->size - bank->cells,
        .cells_end = bank->base + bank->size - bank->cells - space_cells,
        .serial = bank->serial, .bank = index,
    };
    bank->used = start + cut;
    bank->cells += space_cells;
    return 0;
}
