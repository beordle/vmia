// A leak check at a process's end, for a build with LeakSanitizer (runtime/tools/build_linux.sh,
// SANITIZE=leak; tests/leak/run.sh).
//
// A worker leaves with _exit: a guest's exit is the host process's, and its atexit handlers must
// not run. The sanitizer's own check at exit is one of them, so the worker asks for it here. In
// any other build the sanitizer's entry points are not linked: both calls cost a test and do
// nothing.

#ifndef HOST_LINUX_LEAK_CHECK_H
#define HOST_LINUX_LEAK_CHECK_H

// In the child of a fork, by the thread that is now its only one: its stack is the check's to
// scan. LeakSanitizer finds threads by their host ids, and in the child of a fork made by a
// thread other than the first it still knows this one by the parent's id: it does not find it
// ("Running thread N was not suspended") and would not scan its stack, so what only that stack
// points to (the thread's own record, a buffer it hands to a thread it starts) would look leaked,
// whichever thread ends the process. LLVM 18 and 20; tests/leak/fork_probe.c.
void host_leak_forked(void);

// Reports, on stderr or where LSAN_OPTIONS's log_path says, the heap blocks nothing points to any
// more. What the process still points to (its tables, a file system it keeps until it ends, the
// stacks of its threads) is not a leak. Returns whether it found any; 0 without a sanitizer.
int host_leak_check(void);

#endif
