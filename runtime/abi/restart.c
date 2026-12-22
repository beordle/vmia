// How x86-64's system calls restart after a signal, which is also how those of the 32-bit ABIs do
// that run as them (core/syscall_compat32.c).

#include "abi/guest_abi.h"

GuestRestart guest_restart_x86_64(uint64_t number) {
    switch (number) {
    case 15: case 128: // rt_sigreturn, rt_sigtimedwait
        return GUEST_RESTART_NEVER;
    // read, write, ioctl, pread64, pwrite64, readv, writev, sendto, recvfrom, sendmsg, recvmsg,
    // accept, connect, wait4, fcntl, flock, accept4, preadv, pwritev, recvmmsg, sendmmsg, futex, waitid, openat, open,
    // truncate, mq_timedsend, mq_timedreceive
    case 0: case 1: case 16: case 17: case 18: case 19: case 20: case 44: case 45: case 46: case 47:
    case 43: case 42: case 61: case 72: case 73: case 288: case 295: case 296: case 299: case 307: case 202: case 247:
    case 257: case 2: case 76: case 242: case 243:
        return GUEST_RESTART_SA_RESTART;
    default:
        return GUEST_RESTART_NO_HANDLER; // pause, poll, select, nanosleep, epoll_wait, sigsuspend, ...
    }
}
