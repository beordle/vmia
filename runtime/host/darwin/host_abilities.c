// What a Darwin host lets the worker do (host_abilities.h).

#include "host_abilities.h"

#include <TargetConditionals.h>
#include <errno.h>
#if TARGET_OS_OSX
#include <libproc.h>
#include <mach/mach_time.h>
#endif
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <unistd.h>

static DarwinHostAbilities abilities;
static int stated;

static void (*end_hook)(void *context, int status);
static void *end_context;
static void (*cleanup_hook)(void);
static _Atomic int host_ended;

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

#if defined(__aarch64__)
static _Thread_local sigjmp_buf amx_probe_jmp;

static void amx_probe_sigill(int sig) {
    (void)sig;
    siglongjmp(amx_probe_jmp, 1);
}
#endif

bool darwin_host_probe_amx(void) {
    // 0 not probed, 1 yes, 2 no.
    static _Atomic int probed;
    int known = atomic_load(&probed);
    if (!known) {
#if defined(__aarch64__)
        struct sigaction act = {0}, old = {0};
        act.sa_handler = amx_probe_sigill;
        sigemptyset(&act.sa_mask);
        if (sigaction(SIGILL, &act, &old) == 0) {
            if (sigsetjmp(amx_probe_jmp, 1) == 0) {
                __asm__ volatile("nop\nnop\nnop\n.word 0x00201220\nnop\nnop\nnop\n.word 0x00201221" ::: "memory");
                known = 1;
            } else {
                known = 2;
            }
            sigaction(SIGILL, &old, NULL);
        } else {
            known = 2;
        }
#else
        known = 2;
#endif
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
    atomic_store(&host_ended, 0);
}

void darwin_host_set_cleanup(void (*cleanup)(void)) { cleanup_hook = cleanup; }

_Noreturn void darwin_host_end(int status) {
    if (cleanup_hook) {
        void (*fn)(void) = cleanup_hook;
        cleanup_hook = NULL;
        fn();
    }
    if (darwin_host_abilities()->owns_process || !end_hook) _exit(status);
    // Once per instance: notify the embedder and terminate this thread cleanly so the embedder
    // can join it and tear down the instance.
    if (!atomic_exchange(&host_ended, 1)) end_hook(end_context, status);
    pthread_exit(NULL);
}

void darwin_jit_write_protect(int executable) {
#if TARGET_OS_OSX
    pthread_jit_write_protect_np(executable);
#else
    (void)executable;
#endif
}

int darwin_host_child_cpu_times(pid_t child, int include_children, uint64_t *user_ns, uint64_t *system_ns) {
#if TARGET_OS_OSX
    struct rusage_info_v1 sample;
    if (proc_pid_rusage(child, RUSAGE_INFO_V1, (rusage_info_t *)&sample)) return errno;
    mach_timebase_info_data_t scale;
    if (mach_timebase_info(&scale) != KERN_SUCCESS || !scale.denom) return EIO;
    // libproc reports CPU time in Mach absolute-time units, including for zombies.
    __uint128_t user = sample.ri_user_time;
    __uint128_t system = sample.ri_system_time;
    if (include_children) {
        user += sample.ri_child_user_time;
        system += sample.ri_child_system_time;
    }
    *user_ns = (uint64_t)(user * scale.numer / scale.denom);
    *system_ns = (uint64_t)(system * scale.numer / scale.denom);
    return 0;
#else
    (void)child, (void)include_children, (void)user_ns, (void)system_ns;
    return ENOSYS;
#endif
}
