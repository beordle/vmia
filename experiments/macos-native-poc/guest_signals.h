#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

struct guest_signal_state {
    struct guest_signal_state *next;
    pthread_t host;
    unsigned tid;
    uint64_t blocked, pending;
    atomic_bool deliverable;
};

// AArch64 Linux rt_sigaction layout. Names avoid libc's sigaction macros.
struct guest_signal_action { uintptr_t handler, flags, restorer; uint64_t mask; };

void guest_signal_add(struct guest_signal_state *state, unsigned tid, pthread_t host, uint64_t blocked);
void guest_signal_remove(struct guest_signal_state *state);
long guest_signal_send(int tgid, int tid, int signal);
long guest_signal_mask(struct guest_signal_state *state, unsigned how, const uint64_t *next,
                       uint64_t *old, size_t size);
long guest_signal_action(unsigned signal, const struct guest_signal_action *next,
                         struct guest_signal_action *old, size_t size);
long guest_signal_pending(struct guest_signal_state *state, uint64_t *pending, size_t size);
long guest_signal_wait(struct guest_signal_state *state, const uint64_t *mask, void *info,
                       const struct timespec *timeout, size_t size);
int guest_signal_take(struct guest_signal_state *state, struct guest_signal_action *action,
                      uint64_t *oldmask);
