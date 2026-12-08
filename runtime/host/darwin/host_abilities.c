// What a Darwin host lets the worker do (host_abilities.h).

#include "host_abilities.h"

#include <TargetConditionals.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <unistd.h>

static DarwinHostAbilities abilities;
static int stated;

static void (*end_hook)(void *context, int status);
static void *end_context;
static void (*cleanup_hook)(void);

bool darwin_host_probe_code(void) {
    // 0 not probed, 1 yes, 2 no.
    static _Atomic int probed;
    int known = atomic_load(&probed);
    if (!known) {
        size_t page = (size_t)getpagesize();
        void *code = mmap(NULL, page, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
        known = code == MAP_FAILED ? 2 : 1;
        if (code != MAP_FAILED) munmap(code, page);
        atomic_store(&probed, known);
    }
    return known == 1;
}

void darwin_host_set_abilities(const DarwinHostAbilities *stated_abilities) {
    abilities = *stated_abilities;
    stated = 1;
}

const DarwinHostAbilities *darwin_host_abilities(void) {
    if (!stated) {
        abilities = (DarwinHostAbilities){.create_processes = true, .generate_code = darwin_host_probe_code(),
                                          .owns_process = true};
        stated = 1;
    }
    return &abilities;
}

void darwin_host_set_end(void (*end)(void *context, int status), void *context) {
    end_hook = end;
    end_context = context;
}

void darwin_host_set_cleanup(void (*cleanup)(void)) { cleanup_hook = cleanup; }

_Noreturn void darwin_host_end(int status) {
    if (cleanup_hook) {
        void (*fn)(void) = cleanup_hook;
        cleanup_hook = NULL;
        fn();
    }
    if (darwin_host_abilities()->owns_process || !end_hook) _exit(status);
    // Once: a second end (another thread's fatal stop as the first ends) only waits.
    static _Atomic int ended;
    if (!atomic_exchange(&ended, 1)) end_hook(end_context, status);
    for (;;) pause();
}

void darwin_jit_write_protect(int executable) {
#if TARGET_OS_OSX
    pthread_jit_write_protect_np(executable);
#else
    (void)executable;
#endif
}
