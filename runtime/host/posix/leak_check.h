// A leak check at a process's end, for a build with LeakSanitizer (or AddressSanitizer).
//
// A worker leaves with _exit: a guest's exit is the host process's, and its atexit handlers must
// not run. The sanitizer's own check at exit is one of them, so the worker asks for it here. In
// any other build the sanitizer's entry point is not linked and the weak reference is null: the
// call costs a test and does nothing.

#ifndef HOST_POSIX_LEAK_CHECK_H
#define HOST_POSIX_LEAK_CHECK_H

// LeakSanitizer's interface (sanitizer/lsan_interface.h), declared here so that a build without a
// sanitizer needs none of its headers.
extern int __lsan_do_recoverable_leak_check(void) __attribute__((weak));

// Reports, on stderr or where LSAN_OPTIONS's log_path says, the heap blocks nothing points to any
// more. What the process still points to (its tables, a file system it keeps until it ends) is
// not a leak. Returns whether it found any; 0 without a sanitizer.
static inline int host_leak_check(void) {
    return __lsan_do_recoverable_leak_check ? __lsan_do_recoverable_leak_check() : 0;
}

#endif
