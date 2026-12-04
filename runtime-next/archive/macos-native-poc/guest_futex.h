#include <stdint.h>
#include <stdatomic.h>
#include <time.h>

long guest_futex(uint32_t *address, unsigned op, uint32_t value,
                 const struct timespec *timeout, uint32_t mask, const atomic_bool *pending);
void guest_futex_interrupt(const atomic_bool *pending);
