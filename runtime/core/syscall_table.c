#include "syscall_table.h"
#include "core/syscall_compat.h"

// Every system call core/syscall.c dispatches, once, by name:
//   BOTH(name, x86-64 number, aarch64 number, lock class, flags)
//   X86(name, x86-64 number, lock class, flags)    dispatched only for x86-64 guests
//   A64(name, aarch64 number, lock class, flags)   dispatched only for aarch64 guests
// The lock class is what the call touches (core/event/kernel_lock.h): PATH for a call that
// resolves a path or looks at an open file and adds a descriptor at most (open, stat, getdents),
// which runs beside the others of its class; FILE for one that uses an open file through a
// reference (read, write, lseek and their vector and positioned forms; the socket calls that move
// data or look at the socket), which runs beside the PATH and FILE calls; FD for anything else that looks up or changes the
// descriptor table, resolves a path (mount table, cwd) or reads the umask; MMR
// for guest memory alone; MMW for a change to the address space; ALL for a call that copies or
// replaces the process. BLOCK marks the calls that may sleep, VFORK the ones that may end a
// vfork child (KSYS_ENDS_VFORK). Two names for one number make the build fail (an initializer
// overrides another).
// futex is NONE: what reads its word takes what that needs. core/event/futex.c's table and the PI
// commands core/ keeps take the address space for reading (kernel_futex_op_tid,
// kernel_futex_pi_call); where the host's kernel keeps the futexes (the Linux worker), that kernel
// reads the word and faults safely, and the call holds no lock of the process, as a futex on Linux
// takes no mmap_lock. Otherwise every waker and waiter of the process would wait behind a call
// that changes the address space, and take the lock again after its sleep only to let go of it.
#define SYSCALLS(BOTH, X86, A64)                                                   \
    /* Files and descriptors */                                                    \
    BOTH(read, 0, 63, FILE, BLOCK | DRAIN_R)                                         \
    BOTH(write, 1, 64, FILE, BLOCK | DRAIN_W)                                        \
    X86(open, 2, PATH, BLOCK)                                                            \
    BOTH(close, 3, 57, PATH, BLOCK)                                                    \
    X86(stat, 4, PATH, BLOCK)                                                            \
    BOTH(fstat, 5, 80, PATH, BLOCK)                                                      \
    X86(lstat, 6, PATH, BLOCK)                                                           \
    X86(poll, 7, FD, BLOCK)                                                        \
    BOTH(lseek, 8, 62, FILE, 0)                                                      \
    BOTH(ioctl, 16, 29, FD, 0)                                                     \
    BOTH(pread64, 17, 67, FILE, BLOCK)                                               \
    BOTH(pwrite64, 18, 68, FILE, BLOCK)                                              \
    BOTH(readv, 19, 65, FILE, BLOCK | DRAIN_R)                                       \
    BOTH(writev, 20, 66, FILE, BLOCK | DRAIN_W)                                      \
    X86(access, 21, PATH, BLOCK)                                                         \
    X86(pipe, 22, FD, 0)                                                           \
    X86(select, 23, FD, BLOCK)                                                     \
    BOTH(dup, 32, 23, FD, 0)                                                       \
    X86(dup2, 33, FD, 0)                                                           \
    BOTH(fcntl, 72, 25, PATH, BLOCK)                                               \
    BOTH(flock, 73, 32, FD, BLOCK)                                                 \
    BOTH(fsync, 74, 82, FD, BLOCK)                                                     \
    BOTH(fdatasync, 75, 83, FD, BLOCK)                                                 \
    BOTH(truncate, 76, 45, FD, BLOCK)                                                  \
    BOTH(ftruncate, 77, 46, FD, BLOCK)                                                 \
    X86(getdents, 78, PATH, BLOCK)                                                   \
    BOTH(getcwd, 79, 17, PATH, 0)                                                    \
    BOTH(chdir, 80, 49, FD, BLOCK)                                                     \
    BOTH(fchdir, 81, 50, FD, BLOCK)                                                    \
    X86(rename, 82, FD, BLOCK)                                                         \
    X86(mkdir, 83, FD, BLOCK)                                                          \
    X86(rmdir, 84, FD, BLOCK)                                                          \
    X86(creat, 85, FD, BLOCK)                                                          \
    X86(link, 86, FD, BLOCK)                                                           \
    X86(unlink, 87, FD, BLOCK)                                                         \
    X86(symlink, 88, FD, BLOCK)                                                        \
    X86(readlink, 89, PATH, BLOCK)                                                       \
    X86(chmod, 90, FD, BLOCK)                                                          \
    BOTH(fchmod, 91, 52, FD, BLOCK)                                                    \
    X86(chown, 92, FD, BLOCK)                                                      \
    BOTH(fchown, 93, 55, FD, BLOCK)                                                \
    X86(lchown, 94, FD, BLOCK)                                                     \
    BOTH(umask, 95, 166, FD, 0)                                                    \
    X86(utime, 132, FD, BLOCK)                                                     \
    X86(mknod, 133, FD, BLOCK)                                                         \
    BOTH(statfs, 137, 43, PATH, BLOCK)                                                   \
    BOTH(fstatfs, 138, 44, PATH, BLOCK)                                                  \
    BOTH(chroot, 161, 51, MMR, 0)                                                  \
    BOTH(umount2, 166, 39, FD, BLOCK)                                              \
    BOTH(mount, 165, 40, FD, BLOCK)                                                \
    BOTH(setxattr, 188, 5, FD, BLOCK)                                                \
    BOTH(lsetxattr, 189, 6, FD, BLOCK)                                               \
    BOTH(fsetxattr, 190, 7, FD, BLOCK)                                               \
    BOTH(getxattr, 191, 8, FD, BLOCK)                                                \
    BOTH(lgetxattr, 192, 9, FD, BLOCK)                                               \
    BOTH(fgetxattr, 193, 10, FD, BLOCK)                                              \
    BOTH(listxattr, 194, 11, FD, BLOCK)                                              \
    BOTH(llistxattr, 195, 12, FD, BLOCK)                                             \
    BOTH(flistxattr, 196, 13, FD, BLOCK)                                             \
    BOTH(removexattr, 197, 14, FD, BLOCK)                                            \
    BOTH(lremovexattr, 198, 15, FD, BLOCK)                                           \
    BOTH(fremovexattr, 199, 16, FD, BLOCK)                                           \
    X86(epoll_create, 213, FD, 0)                                                  \
    BOTH(getdents64, 217, 61, PATH, BLOCK)                                               \
    X86(epoll_wait, 232, FD, BLOCK)                                                \
    BOTH(epoll_ctl, 233, 21, FD, 0)                                                \
    X86(utimes, 235, FD, BLOCK)                                                    \
    X86(inotify_init, 253, FD, 0)                                                  \
    BOTH(inotify_add_watch, 254, 27, FD, 0)                                        \
    BOTH(inotify_rm_watch, 255, 28, FD, 0)                                         \
    BOTH(openat, 257, 56, PATH, BLOCK)                                                   \
    BOTH(mkdirat, 258, 34, FD, BLOCK)                                                  \
    BOTH(mknodat, 259, 33, FD, BLOCK)                                                  \
    BOTH(fchownat, 260, 54, FD, BLOCK)                                             \
    X86(futimesat, 261, FD, BLOCK)                                                 \
    BOTH(newfstatat, 262, 79, PATH, BLOCK)                                               \
    BOTH(unlinkat, 263, 35, FD, BLOCK)                                                 \
    BOTH(renameat, 264, 38, FD, BLOCK)                                                 \
    BOTH(linkat, 265, 37, FD, BLOCK)                                                   \
    BOTH(symlinkat, 266, 36, FD, BLOCK)                                                \
    BOTH(readlinkat, 267, 78, PATH, BLOCK)                                               \
    BOTH(fchmodat, 268, 53, FD, BLOCK)                                                 \
    BOTH(faccessat, 269, 48, PATH, BLOCK)                                                \
    BOTH(pselect6, 270, 72, FD, BLOCK)                                             \
    BOTH(ppoll, 271, 73, FD, BLOCK)                                                \
    BOTH(utimensat, 280, 88, FD, BLOCK)                                                \
    BOTH(epoll_pwait, 281, 22, FD, BLOCK)                                          \
    X86(signalfd, 282, FD, 0)                                                      \
    BOTH(timerfd_create, 283, 85, FD, 0)                                           \
    X86(eventfd, 284, FD, 0)                                                       \
    BOTH(fallocate, 285, 47, FD, BLOCK)                                                \
    BOTH(timerfd_settime, 286, 86, FD, 0)                                          \
    BOTH(timerfd_gettime, 287, 87, FD, 0)                                          \
    BOTH(signalfd4, 289, 74, FD, 0)                                                \
    BOTH(eventfd2, 290, 19, FD, 0)                                                 \
    BOTH(epoll_create1, 291, 20, FD, 0)                                            \
    BOTH(dup3, 292, 24, FD, 0)                                                     \
    BOTH(close_range, 436, 436, FD, BLOCK)                                         \
    BOTH(pipe2, 293, 59, FD, 0)                                                    \
    BOTH(inotify_init1, 294, 26, FD, 0)                                            \
    BOTH(preadv, 295, 69, FILE, BLOCK)                                               \
    BOTH(pwritev, 296, 70, FILE, BLOCK)                                              \
    BOTH(renameat2, 316, 276, FD, BLOCK)                                               \
    BOTH(memfd_create, 319, 279, FD, 0)                                            \
    BOTH(preadv2, 327, 286, FILE, BLOCK)                                             \
    BOTH(pwritev2, 328, 287, FILE, BLOCK)                                            \
    BOTH(statx, 332, 291, PATH, BLOCK)                                                 \
    BOTH(faccessat2, 439, 439, PATH, BLOCK)                                            \
    BOTH(epoll_pwait2, 441, 441, FD, BLOCK)                                            \
    BOTH(fchmodat2, 452, 452, FD, BLOCK)                                           \
    /* Sockets */                                                                  \
    BOTH(socket, 41, 198, FD, 0)                                                   \
    BOTH(connect, 42, 203, FD, BLOCK | DRAIN_W)                                    \
    BOTH(accept, 43, 202, FD, BLOCK | DRAIN_R)                                     \
    BOTH(sendto, 44, 206, FILE, BLOCK | DRAIN_W)                                     \
    BOTH(recvfrom, 45, 207, FILE, BLOCK | DRAIN_R)                                   \
    BOTH(sendmsg, 46, 211, FILE, BLOCK | DRAIN_W)                                    \
    BOTH(recvmsg, 47, 212, FILE, BLOCK | DRAIN_R)                                    \
    BOTH(recvmmsg, 299, 243, FILE, BLOCK | DRAIN_R)                                  \
    BOTH(sendmmsg, 307, 269, FILE, BLOCK | DRAIN_W)                                  \
    BOTH(shutdown, 48, 210, FILE, 0)                                                 \
    BOTH(bind, 49, 200, FD, 0)                                                     \
    BOTH(listen, 50, 201, FD, 0)                                                   \
    BOTH(getsockname, 51, 204, FILE, 0)                                              \
    BOTH(getpeername, 52, 205, FILE, 0)                                              \
    BOTH(socketpair, 53, 199, FD, 0)                                               \
    BOTH(setsockopt, 54, 208, FILE, 0)                                               \
    BOTH(getsockopt, 55, 209, FILE, 0)                                               \
    BOTH(accept4, 288, 242, FD, BLOCK | DRAIN_R)                                   \
    /* Memory */                                                                   \
    BOTH(mmap, 9, 222, MMF, 0) /* a file mapping reads the descriptor table */     \
    BOTH(mprotect, 10, 226, MMW, 0)                                                \
    BOTH(munmap, 11, 215, MMW, VFORK)                                              \
    BOTH(brk, 12, 214, MMW, 0)                                                     \
    BOTH(mremap, 25, 216, MMW, 0)                                                  \
    BOTH(msync, 26, 227, MMR, 0)                                                   \
    BOTH(mincore, 27, 232, MMR, 0)                                                 \
    BOTH(madvise, 28, 233, MMW, 0)                                                 \
    BOTH(mlock, 149, 228, MMW, 0)                                                  \
    BOTH(munlock, 150, 229, MMW, 0)                                                \
    BOTH(mlockall, 151, 230, MMW, 0)                                               \
    BOTH(munlockall, 152, 231, MMW, 0)                                             \
    BOTH(mlock2, 325, 284, MMW, 0)                                                 \
    BOTH(getrandom, 318, 278, MMR, BLOCK)                                          \
    /* Processes and threads */                                                    \
    BOTH(clone, 56, 220, ALL, 0)                                                   \
    BOTH(clone3, 435, 435, ALL, 0)                                                 \
    BOTH(pidfd_open, 434, 434, PATH, 0)                                            \
    BOTH(pidfd_send_signal, 424, 424, PATH, 0)                                     \
    BOTH(unshare, 272, 97, ALL, 0)                                                 \
    X86(fork, 57, ALL, 0)                                                          \
    X86(vfork, 58, ALL, 0)                                                         \
    BOTH(execve, 59, 221, ALL, 0)                                                  \
    BOTH(exit, 60, 93, NONE, VFORK)                                                \
    BOTH(exit_group, 231, 94, NONE, VFORK)                                         \
    BOTH(wait4, 61, 260, MMR, BLOCK)                                               \
    BOTH(perf_event_open, 298, 241, ALL, 0)                                        \
    BOTH(ptrace, 101, 117, SIGNAL, BLOCK)                                          \
    BOTH(process_vm_readv, 310, 270, MMR, BLOCK)                                   \
    BOTH(process_vm_writev, 311, 271, MMR, BLOCK)                                  \
    BOTH(waitid, 247, 95, PATH, BLOCK)                                             \
    BOTH(uname, 63, 160, MMR, 0)                                                   \
    BOTH(personality, 135, 92, NONE, 0)                                            \
    X86(getrlimit, 97, MMR, 0)                                                     \
    X86(setrlimit, 160, MMR, 0)                                                    \
    A64(getrlimit, 163, MMR, 0)                                                    \
    A64(setrlimit, 164, MMR, 0)                                                    \
    BOTH(prlimit64, 302, 261, MMR, 0)                                              \
    BOTH(getrusage, 98, 165, MMR, 0)                                               \
    BOTH(times, 100, 153, MMR, 0)                                                  \
    X86(prctl, 157, SIGNAL, 0)                                                        \
    A64(prctl, 167, SIGNAL, 0)                                                        \
    BOTH(seccomp, 317, 277, SIGNAL, 0)                                              \
    BOTH(sysinfo, 99, 179, MMR, 0)                                                 \
    BOTH(splice, 275, 76, FILE, BLOCK)                                             \
    BOTH(sendfile, 40, 71, FILE, BLOCK)                                            \
    BOTH(copy_file_range, 326, 285, FILE, BLOCK)                                   \
    X86(fadvise64, 221, FILE, 0)                                                   \
    A64(fadvise64, 223, FILE, 0)                                                   \
    BOTH(tee, 276, 77, FILE, BLOCK)                                                \
    X86(arch_prctl, 158, MMR, 0)                                                   \
    X86(modify_ldt, 154, MMR, 0)                                                   \
    BOTH(set_tid_address, 218, 96, MMR, 0)                                         \
    BOTH(set_robust_list, 273, 99, MMR, 0)                                         \
    BOTH(get_robust_list, 274, 100, MMR, 0)                                        \
    BOTH(capget, 125, 90, MMR, 0)                                                  \
    BOTH(capset, 126, 91, MMR, 0)                                                  \
    BOTH(getpid, 39, 172, NONE, 0)                                                 \
    BOTH(getppid, 110, 173, NONE, 0)                                               \
    BOTH(gettid, 186, 178, NONE, 0)                                                \
    BOTH(setpgid, 109, 154, MMR, 0)                                                \
    X86(getpgrp, 111, MMR, 0)                                                      \
    BOTH(setsid, 112, 157, MMR, 0)                                                 \
    BOTH(getpgid, 121, 155, MMR, 0)                                                \
    BOTH(getsid, 124, 156, MMR, 0)                                                 \
    BOTH(getuid, 102, 174, NONE, 0)                                                \
    BOTH(getgid, 104, 176, NONE, 0)                                                \
    BOTH(setuid, 105, 146, NONE, 0)                                                \
    BOTH(setgid, 106, 144, NONE, 0)                                                \
    BOTH(geteuid, 107, 175, NONE, 0)                                               \
    BOTH(getegid, 108, 177, NONE, 0)                                               \
    BOTH(setreuid, 113, 145, NONE, 0)                                              \
    BOTH(setregid, 114, 143, NONE, 0)                                              \
    BOTH(setfsuid, 122, 151, NONE, 0)                                              \
    BOTH(setfsgid, 123, 152, NONE, 0)                                              \
    BOTH(getgroups, 115, 158, MMR, 0)                                              \
    BOTH(setgroups, 116, 159, MMR, 0)                                              \
    BOTH(setresuid, 117, 147, NONE, 0)                                             \
    BOTH(getresuid, 118, 148, MMR, 0)                                              \
    BOTH(setresgid, 119, 149, NONE, 0)                                             \
    BOTH(getresgid, 120, 150, MMR, 0)                                              \
    BOTH(sched_setparam, 142, 118, MMR, 0)                                         \
    BOTH(sched_setscheduler, 144, 119, MMR, 0)                                     \
    BOTH(sched_getscheduler, 145, 120, NONE, 0)                                    \
    BOTH(sched_setattr, 314, 274, MMR, 0)                                          \
    BOTH(sched_getattr, 315, 275, MMR, 0)                                          \
    BOTH(ioprio_set, 251, 30, NONE, 0)                                             \
    BOTH(ioprio_get, 252, 31, NONE, 0)                                             \
    BOTH(sched_getparam, 143, 121, MMR, 0)                                         \
    BOTH(sched_setaffinity, 203, 122, MMR, 0)                                      \
    BOTH(sched_getaffinity, 204, 123, MMR, 0)                                      \
    BOTH(sched_yield, 24, 124, NONE, 0)                                            \
    BOTH(getcpu, 309, 168, MMR, 0)                                                 \
    BOTH(readahead, 187, 213, FILE, 0)                                             \
    BOTH(sched_get_priority_max, 146, 125, NONE, 0)                                \
    BOTH(sched_get_priority_min, 147, 126, NONE, 0)                                \
    BOTH(setpriority, 141, 140, NONE, 0)                                           \
    BOTH(getpriority, 140, 141, NONE, 0)                                           \
    BOTH(syslog, 103, 116, MMR, BLOCK)                                             \
    BOTH(reboot, 169, 142, MMR, 0)                                                 \
    BOTH(msgget, 68, 186, MMR, 0)                                                  \
    BOTH(msgctl, 71, 187, MMR, 0)                                                  \
    BOTH(msgrcv, 70, 188, MMR, BLOCK)                                              \
    BOTH(msgsnd, 69, 189, MMR, BLOCK)                                              \
    BOTH(semget, 64, 190, MMR, 0)                                                  \
    BOTH(semctl, 66, 191, MMR, 0)                                                  \
    BOTH(semtimedop, 220, 192, MMR, BLOCK)                                         \
    BOTH(semop, 65, 193, MMR, BLOCK)                                               \
    BOTH(shmget, 29, 194, MMR, 0)                                                  \
    BOTH(shmctl, 31, 195, MMR, 0)                                                  \
    BOTH(shmat, 30, 196, MMW, 0)                                                   \
    BOTH(shmdt, 67, 197, MMW, 0)                                                   \
    BOTH(mq_open, 240, 180, FD, 0)                                                 \
    BOTH(mq_unlink, 241, 181, MMR, 0)                                              \
    BOTH(mq_timedsend, 242, 182, FILE, BLOCK)                                      \
    BOTH(mq_timedreceive, 243, 183, FILE, BLOCK)                                   \
    BOTH(mq_notify, 244, 184, FD, 0)                                               \
    BOTH(mq_getsetattr, 245, 185, FILE, 0)                                         \
    /* Time */                                                                     \
    BOTH(nanosleep, 35, 101, MMR, BLOCK)                                           \
    BOTH(getitimer, 36, 102, MMR, 0)                                               \
    BOTH(setitimer, 38, 103, MMR, 0)                                               \
    X86(alarm, 37, MMR, 0)                                                         \
    BOTH(timer_create, 222, 107, SIGNAL, 0)                                        \
    BOTH(timer_settime, 223, 110, SIGNAL, 0)                                       \
    BOTH(timer_gettime, 224, 108, SIGNAL, 0)                                       \
    BOTH(timer_getoverrun, 225, 109, SIGNAL, 0)                                    \
    BOTH(timer_delete, 226, 111, SIGNAL, 0)                                        \
    BOTH(gettimeofday, 96, 169, MMR, 0)                                            \
    X86(time, 201, MMR, 0)                                                         \
    BOTH(clock_gettime, 228, 113, MMR, 0)                                          \
    BOTH(clock_getres, 229, 114, MMR, 0)                                           \
    BOTH(clock_nanosleep, 230, 115, MMR, BLOCK)                                    \
    BOTH(clock_settime, 227, 112, MMR, 0)                                          \
    BOTH(settimeofday, 164, 170, MMR, 0)                                           \
    BOTH(futex, 202, 98, NONE, BLOCK) /* see above */                              \
    /* Signals */                                                                  \
    BOTH(rt_sigaction, 13, 134, SIGNAL, 0)                                         \
    BOTH(rt_sigprocmask, 14, 135, MMR, 0)                                          \
    BOTH(rt_sigreturn, 15, 139, MMR, 0)                                            \
    X86(pause, 34, MMR, BLOCK)                                                     \
    BOTH(kill, 62, 129, MMR, 0)                                                    \
    BOTH(rt_sigpending, 127, 136, MMR, 0)                                          \
    BOTH(rt_sigtimedwait, 128, 137, MMR, BLOCK)                                    \
    BOTH(rt_sigqueueinfo, 129, 138, MMR, 0)                                        \
    BOTH(rt_sigsuspend, 130, 133, MMR, BLOCK)                                      \
    BOTH(sigaltstack, 131, 132, MMR, 0)                                            \
    BOTH(tkill, 200, 130, MMR, 0)                                                  \
    BOTH(tgkill, 234, 131, MMR, 0)                                                 \
    BOTH(rt_tgsigqueueinfo, 297, 240, MMR, 0)                                      \
    /* Answered ENOSYS on purpose: the C libraries fall back to older calls */      \
    BOTH(membarrier, 324, 283, NONE, 0)                                            \
    BOTH(rseq, 334, 293, NONE, 0)                                                  \
    BOTH(io_uring_setup, 425, 425, NONE, 0)                                        \
    BOTH(openat2, 437, 437, PATH, BLOCK)

enum { NONE = KSYS_LOCK_NONE, MMR = KSYS_LOCK_MM_READ, MMW = KSYS_LOCK_MM_WRITE, MMF = KSYS_LOCK_MM_FILE,
       FD = KSYS_LOCK_FD, PATH = KSYS_LOCK_PATH,
       FILE = KSYS_LOCK_FILE, SIGNAL = KSYS_LOCK_SIGNAL, ALL = KSYS_LOCK_ALL, BLOCK = KSYS_MAY_BLOCK, VFORK = KSYS_ENDS_VFORK,
       DRAIN_R = KSYS_DRAIN_READ, DRAIN_W = KSYS_DRAIN_WRITE };

enum { SYSCALL_NUMBERS = 512 };

#define ENTRY(number, cls, flags) [number] = {(uint8_t)(cls), (uint8_t)(KSYS_LISTED | (flags))},
#define BOTH_X86(name, x86, a64, cls, flags) ENTRY(x86, cls, flags)
#define BOTH_A64(name, x86, a64, cls, flags) ENTRY(a64, cls, flags)
#define ONE(name, number, cls, flags) ENTRY(number, cls, flags)
#define SKIP(name, number, cls, flags)

static const KernelSyscallInfo x86_64_syscalls[SYSCALL_NUMBERS] = {SYSCALLS(BOTH_X86, ONE, SKIP)};
static const KernelSyscallInfo aarch64_syscalls[SYSCALL_NUMBERS] = {SYSCALLS(BOTH_A64, SKIP, ONE)};

KernelSyscallInfo kernel_syscall_info(GuestMachine machine, uint64_t number) {
    // A 32-bit ABI's calls are the native calls Linux's compat layer makes of them (core/syscall_compat.h).
    if (kernel_compat_machine(machine))
        number = kernel_compat_native_number(machine, number), machine = kernel_compat_native_machine(machine);
    if (number >= SYSCALL_NUMBERS) return (KernelSyscallInfo){0};
    return machine == GUEST_X86_64 ? x86_64_syscalls[number] : aarch64_syscalls[number];
}
