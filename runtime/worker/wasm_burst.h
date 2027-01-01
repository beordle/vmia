#ifndef ELF_RUNTIME_WORKER_WASM_BURST_H
#define ELF_RUNTIME_WORKER_WASM_BURST_H

// A burst of guest code, the same for every WebAssembly worker: the stretch in which a thread runs
// translated code, or a chain of the interpreter's blocks, without coming back to the slice loop
// (refactor/34-wasm.md, section 4.0.1).
//
// The mappings of a process do not change while one of its threads is in a burst. In vmia-mt.wasm the
// process's other threads run on other workers, and translated code keeps host addresses of guest
// memory across accesses (IrWasmContext's runs, spans and extents, a loop's own locals), the
// interpreter its TLB: after a munmap or a mremap they are of memory that is something else by then. So
// a burst holds the read side of the address space's lock (KSYS_LOCK_MM_READ), whose write side every
// mmap, munmap, mprotect, mremap, madvise, brk, shmat and shmdt holds while it changes the mappings
// and the process's generation; what was derived from the mappings is compared with the generation
// after the lock is taken. It is short (WASM_BURST_BLOCKS), so a writer waits no longer than a burst;
// a writer that waits keeps the next ones out.
//
// The lock is taken in the thread's own record (KernelTask.locks_held), as a system call's is. What
// runs in a burst and needs the address space as it is (wasm_memory_hold, a system call of
// wasm_burst_syscall_ok) finds it held and takes nothing: asking for the read side twice would wait for
// a writer that waits for this thread. A burst comes after wasm_guest_enter and ends before
// wasm_guest_leave: a fork waits for the threads in guest code while it holds no lock. After the lock
// come only leaves, none of whose holders waits for the address space: the window's own_lock, the
// chunk pool's, the lazy restore's, a futex bucket's, the jump tables' and the images'. What may wait
// for another worker (making a module, wasm_aot_live_reclaim) is done between bursts.
//
// In vmia.wasm no other thread runs meanwhile, and these take nothing.

#include "core/event/kernel_lock.h"
#include "core/guest.h"
#include "core/syscall_table.h"
#include "core/task/observe.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

enum {
    WASM_BURST_BLOCKS = 16384,     // the most blocks of a burst of translated code
    WASM_BURST_INTERPRETED = 2048, // and of the interpreter's
};

// Between the two the thread holds KSYS_LOCK_MM_READ and nothing else; before and after, nothing.
static inline void wasm_burst_begin(KernelTask *task) {
#ifdef __wasm_atomics__
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
#else
    (void)task;
#endif
}
static inline void wasm_burst_end(KernelTask *task) {
#ifdef __wasm_atomics__
    kernel_lock_release(task);
#else
    (void)task;
#endif
}

// At most `most` of `blocks`, where a writer may wait for the burst to end.
static inline int wasm_burst_fuel(int blocks, int most) {
#ifdef __wasm_atomics__
    return blocks < most ? blocks : most;
#else
    (void)most;
    return blocks;
#endif
}

// Whether system call `number`, one that never waits (wasm_aot_fast_syscall_ok_*), can be made within a
// burst: its class takes nothing or what the burst holds, so that the dispatcher takes no lock and lets
// go of none, and nothing is to happen around it (a tracer, a filter, a signal on the way out). Any
// other is made once the burst has ended.
static inline int wasm_burst_syscall_ok(const KernelTask *task, GuestMachine machine, uint64_t number) {
#ifdef __wasm_atomics__
    const KernelSyscallInfo info = kernel_syscall_info(machine, number);
    return (info.lock == KSYS_LOCK_NONE || info.lock == KSYS_LOCK_MM_READ) && !(info.flags & KSYS_ENDS_VFORK) &&
           !kernel_observe_work(task) && !atomic_load_explicit(&task->exit_work, memory_order_acquire) &&
           !atomic_load_explicit(&task->process->exit_work, memory_order_acquire);
#else
    (void)task, (void)machine, (void)number;
    return 1;
#endif
}
// The end of such a call, which returned `value`: nonzero when the thread has something to do before
// it goes on (kernel_syscall_exit). Within a burst there was nothing to do on its way out, and what
// has come up since waits for the next call or safe point; the burst's lock stays.
static inline int wasm_burst_syscall_end(KernelTask *task, uint64_t number, int64_t value) {
#ifdef __wasm_atomics__
    (void)task, (void)number, (void)value;
    return 0;
#else
    int more = kernel_syscall_exit(task, number, value);
    kernel_lock_release(task);
    return more;
#endif
}

#endif
