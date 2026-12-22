#ifndef _VMIA_MUSL_ATOMIC_ARCH_H
#define _VMIA_MUSL_ATOMIC_ARCH_H

#ifdef __wasm_atomics__
#define a_barrier a_barrier
static inline void a_barrier(void) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

#define a_cas a_cas
static inline int a_cas(volatile int *p, int t, int s) {
    __atomic_compare_exchange_n(p, &t, s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return t;
}
#else
#define a_barrier a_barrier
static inline void a_barrier(void) {
    __asm__ __volatile__("" ::: "memory");
}

#define a_cas a_cas
static inline int a_cas(volatile int *p, int t, int s) {
    int old = *p;
    if (old == t) *p = s;
    return old;
}
#endif

#define a_crash a_crash
static inline void a_crash(void) {
    __builtin_trap();
}

#endif
