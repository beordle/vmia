#ifndef ELF_RUNTIME_ENGINE_SHADOW_TRANSLATION_H
#define ELF_RUNTIME_ENGINE_SHADOW_TRANSLATION_H

// Translations under way with the engine's lock let go, the part both shadow engines share
// (refactor/perf-shadow.md, step 15 and its AArch64 port). A thread that needs code that is not
// there takes the engine's lock to start: it lists its translation (shadow_translation_begin) with
// what it makes (its key) and the guest memory it reads; it lets go of the lock to decode and emit
// into memory of its own; and it takes the lock again to finish (shadow_translation_end). The
// translation is kept unless it is stale, that is, something dropped code in what it read
// meanwhile (shadow_translations_stale, which the engine calls wherever it drops code: a write to a
// watched page, a change of guest memory, a new program), or the engine finds it out of date
// itself (its code space taken back, code_space.h). Then it is made again.
//
// One key is translated by one thread at a time: another thread that needs it waits for a
// translation to finish (shadow_translation_wait_for) and looks again, for what was made. It spins
// first, with the lock let go, as a translation takes microseconds, and then sleeps on the engine's
// lock (ShadowLockOps.wait); a finished translation wakes the sleepers only when there are any, as
// a wake is a system call on most hosts.
//
// The key and the range are the engine's: x86 a block's guest RIP and the bytes it may span,
// AArch64 the address of a unit of code (FN_CODE_SIZE bytes) and that unit. The records are the
// translating threads' own (on their stacks). Every function is called with the engine's lock held.

#include <stdint.h>

// The engine's lock, as a waiting thread lets go of it and takes it back.
typedef struct {
    void (*lock)(void *engine);
    void (*unlock)(void *engine);
    // Sleeps with the lock let go until `wake`, or spuriously, and returns with it held.
    void (*wait)(void *engine);
    // Wakes every thread in `wait`.
    void (*wake)(void *engine);
} ShadowLockOps;

// How many times a thread that waits for another's translation spins (shadow_cpu_relax), with the
// lock let go, before it sleeps.
enum { SHADOW_TRANSLATION_SPINS = 256 };

// A translation under way, of `key`, which reads guest memory [start, end). `stale`: something
// dropped code there meanwhile, so that what it read may be old.
typedef struct ShadowTranslation {
    uint64_t key;
    uint64_t start, end;
    int stale;
    struct ShadowTranslation *next;
} ShadowTranslation;

typedef struct {
    uint64_t waits;   // times a thread waited for another's translation of the same key
    uint64_t retries; // translations made again (shadow_translation_end)
} ShadowTranslationStats;

typedef struct {
    const ShadowLockOps *lock;
    void *engine; // the first argument of every op
    ShadowTranslation *list;
    uint32_t waiters; // threads asleep in ShadowLockOps.wait
    uint64_t finished; // translations finished; read without the lock by a thread that spins
    ShadowTranslationStats stats;
} ShadowTranslations;

void shadow_translations_init(ShadowTranslations *t, const ShadowLockOps *lock, void *engine);

// Whether a thread translates `key` now. When one does, waits until a translation finishes (this
// one or another: the caller looks again either way) and returns 1, having let go of the lock
// meanwhile; returns 0 at once otherwise.
int shadow_translation_wait_for(ShadowTranslations *t, uint64_t key);

// Lists `self` as the translation of `key`, which reads [start, end); the caller lets go of the
// lock next.
void shadow_translation_begin(ShadowTranslations *t, ShadowTranslation *self, uint64_t key, uint64_t start,
                              uint64_t end);

// With the lock taken again: `self` is no longer under way, and threads that wait for it go on.
// `current` is whether the engine finds what it made still good otherwise (its code space). Returns
// 1, counting a retry, when the translation is to be made again (stale, or not `current`), 0 when
// the caller keeps it.
int shadow_translation_end(ShadowTranslations *t, ShadowTranslation *self, int current);

// Code of guest memory [start, end) is dropped: translations under way that read some of it are
// stale.
void shadow_translations_stale(ShadowTranslations *t, uint64_t start, uint64_t end);

// Whether a translation under way reads some of [start, end).
int shadow_translations_reading(const ShadowTranslations *t, uint64_t start, uint64_t end);

// In the child of a host fork, whose only thread is the one that forked: the other threads'
// translations, and their waits, are gone.
void shadow_translations_forked(ShadowTranslations *t);

// What a thread does in a spin loop: lets the core's other hardware thread, or the hypervisor, run.
static inline void shadow_cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

// Takes a lock its holders hold briefly (an engine's: a lookup, the start or the end of a
// translation): tries it up to SHADOW_LOCK_TRIES times, relaxing twice as long after each try
// (shadow_cpu_relax, up to 64 at a time), and only then blocks in `lock`. A thread that blocks
// sleeps in the host, and the holder that lets go wakes it: two system calls and a switch each
// way, where the holder was done in a few microseconds (refactor/perf-jsc.md).
enum { SHADOW_LOCK_TRIES = 12 };
static inline void shadow_lock_briefly(int (*trylock)(void *), void (*lock)(void *), void *arg) {
    for (unsigned i = 0; i < SHADOW_LOCK_TRIES; ++i) {
        if (trylock(arg)) return;
        for (unsigned n = 1u << (i < 6 ? i : 6); n; --n) shadow_cpu_relax();
    }
    lock(arg);
}

#endif
