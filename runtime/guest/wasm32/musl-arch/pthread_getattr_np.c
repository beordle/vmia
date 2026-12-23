#define _GNU_SOURCE
#include "pthread_impl.h"

/* The main thread's stack. musl looks for its lower end with mremap, one page after another, starting at auxv; in a
 * wasm memory the stack is not there and nothing ever ends the search. wasm-ld names both ends in a static program.
 * A position-independent one gets its stack from the loader, always at the same place (embed/js/vmia.mjs, stackPages). */
extern char __stack_low[] __attribute__((__weak__)), __stack_high[] __attribute__((__weak__));
#define LOADER_STACK_LOW 65536
#define LOADER_STACK_SIZE 262144

int pthread_getattr_np(pthread_t t, pthread_attr_t *a)
{
	*a = (pthread_attr_t){0};
	a->_a_detach = t->detach_state >= DT_DETACHED;
	a->_a_guardsize = t->guard_size;
	/* musl's _a_stackaddr is the upper end. */
	if (t->stack) {
		a->_a_stackaddr = (uintptr_t)t->stack;
		a->_a_stacksize = t->stack_size;
	} else if (__stack_high) {
		a->_a_stackaddr = (uintptr_t)__stack_high;
		a->_a_stacksize = (size_t)(__stack_high - __stack_low);
	} else {
		a->_a_stackaddr = LOADER_STACK_LOW + LOADER_STACK_SIZE;
		a->_a_stacksize = LOADER_STACK_SIZE;
	}
	return 0;
}
