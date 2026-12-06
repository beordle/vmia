// Translations under way with the engine's lock let go (translation.h).

#include "translation.h"

#include <stddef.h>

void shadow_translations_init(ShadowTranslations *t, const ShadowLockOps *lock, void *engine) {
    *t = (ShadowTranslations){.lock = lock, .engine = engine};
}

// Returns once a translation has finished since the call, or spuriously; lets go of the lock
// meanwhile. A translation takes microseconds: the thread spins that long before it sleeps.
static void wait_for_one(ShadowTranslations *t) {
    uint64_t seen = t->finished;
    ++t->stats.waits;
    t->lock->unlock(t->engine);
    for (int i = 0; i < SHADOW_TRANSLATION_SPINS && __atomic_load_n(&t->finished, __ATOMIC_RELAXED) == seen; ++i)
        shadow_cpu_relax();
    t->lock->lock(t->engine);
    if (t->finished != seen) return;
    ++t->waiters;
    t->lock->wait(t->engine);
    --t->waiters;
}

int shadow_translation_wait_for(ShadowTranslations *t, uint64_t key) {
    for (const ShadowTranslation *under_way = t->list; under_way; under_way = under_way->next) {
        if (under_way->key != key) continue;
        wait_for_one(t);
        return 1;
    }
    return 0;
}

void shadow_translation_begin(ShadowTranslations *t, ShadowTranslation *self, uint64_t key, uint64_t start,
                              uint64_t end) {
    *self = (ShadowTranslation){.key = key, .start = start, .end = end, .next = t->list};
    t->list = self;
}

int shadow_translation_end(ShadowTranslations *t, ShadowTranslation *self, int current) {
    ShadowTranslation **link = &t->list;
    while (*link != self) link = &(*link)->next;
    *link = self->next;
    __atomic_store_n(&t->finished, t->finished + 1, __ATOMIC_RELAXED);
    if (t->waiters) t->lock->wake(t->engine);
    int again = self->stale || !current;
    t->stats.retries += (uint64_t)again;
    return again;
}

void shadow_translations_stale(ShadowTranslations *t, uint64_t start, uint64_t end) {
    for (ShadowTranslation *under_way = t->list; under_way; under_way = under_way->next)
        if (under_way->start < end && under_way->end > start) under_way->stale = 1;
}

int shadow_translations_reading(const ShadowTranslations *t, uint64_t start, uint64_t end) {
    for (const ShadowTranslation *under_way = t->list; under_way; under_way = under_way->next)
        if (under_way->start < end && under_way->end > start) return 1;
    return 0;
}

void shadow_translations_forked(ShadowTranslations *t) {
    t->list = NULL;
    t->waiters = 0;
}
