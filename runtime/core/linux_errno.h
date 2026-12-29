#ifndef ELF_RUNTIME_CORE_LINUX_ERRNO_H
#define ELF_RUNTIME_CORE_LINUX_ERRNO_H

// Linux errno numbers (identical on x86-64 and AArch64), as the guest sees them. Standard C only:
// what a host's own error codes mean in these terms is the host's (host/posix/errno_map.h,
// host/win32/errno_map.h).
#define LINUX_ERRNO_LIST(X) \
    X(EPERM,           1)   \
    X(ENOENT,          2)   \
    X(ESRCH,           3)   \
    X(EINTR,           4)   \
    X(EIO,             5)   \
    X(ENXIO,           6)   \
    X(E2BIG,           7)   \
    X(ENOEXEC,         8)   \
    X(EBADF,           9)   \
    X(ECHILD,          10)  \
    X(EAGAIN,          11)  \
    X(ENOMEM,          12)  \
    X(EACCES,          13)  \
    X(EFAULT,          14)  \
    X(ENOTBLK,         15)  \
    X(EBUSY,           16)  \
    X(EEXIST,          17)  \
    X(EXDEV,           18)  \
    X(ENODEV,          19)  \
    X(ENOTDIR,         20)  \
    X(EISDIR,          21)  \
    X(EINVAL,          22)  \
    X(ENFILE,          23)  \
    X(EMFILE,          24)  \
    X(ENOTTY,          25)  \
    X(ETXTBSY,         26)  \
    X(EFBIG,           27)  \
    X(ENOSPC,          28)  \
    X(ESPIPE,          29)  \
    X(EROFS,           30)  \
    X(EMLINK,          31)  \
    X(EPIPE,           32)  \
    X(EDOM,            33)  \
    X(ERANGE,          34)  \
    X(EDEADLK,         35)  \
    X(ENAMETOOLONG,    36)  \
    X(ENOLCK,          37)  \
    X(ENOSYS,          38)  \
    X(ENOTEMPTY,       39)  \
    X(ELOOP,           40)  \
    X(ENOMSG,          42)  \
    X(EIDRM,           43)  \
    X(ENODATA,         61)  \
    X(ETIME,           62)  \
    X(EREMOTE,         66)  \
    X(EBADFD,          77)  \
    X(ENOLINK,         67)  \
    X(ELIBBAD,         80)  \
    X(EPROTO,          71)  \
    X(EMULTIHOP,       72)  \
    X(EBADMSG,         74)  \
    X(EOVERFLOW,       75)  \
    X(EILSEQ,          84)  \
    X(EUSERS,          87)  \
    X(ENOTSOCK,        88)  \
    X(EDESTADDRREQ,    89)  \
    X(EMSGSIZE,        90)  \
    X(EPROTOTYPE,      91)  \
    X(ENOPROTOOPT,     92)  \
    X(EPROTONOSUPPORT, 93)  \
    X(ESOCKTNOSUPPORT, 94)  \
    X(EOPNOTSUPP,      95)  \
    X(EPFNOSUPPORT,    96)  \
    X(EAFNOSUPPORT,    97)  \
    X(EADDRINUSE,      98)  \
    X(EADDRNOTAVAIL,   99)  \
    X(ENETDOWN,        100) \
    X(ENETUNREACH,     101) \
    X(ENETRESET,       102) \
    X(ECONNABORTED,    103) \
    X(ECONNRESET,      104) \
    X(ENOBUFS,         105) \
    X(EISCONN,         106) \
    X(ENOTCONN,        107) \
    X(ESHUTDOWN,       108) \
    X(ETOOMANYREFS,    109) \
    X(ETIMEDOUT,       110) \
    X(ECONNREFUSED,    111) \
    X(EHOSTDOWN,       112) \
    X(EHOSTUNREACH,    113) \
    X(EALREADY,        114) \
    X(EINPROGRESS,     115) \
    X(ESTALE,          116) \
    X(EDQUOT,          122) \
    X(ECANCELED,       125) \
    X(EOWNERDEAD,      130) \
    X(ENOTRECOVERABLE, 131)

enum {
#define DEFINE_LINUX_ERRNO(name, num) LINUX_##name = (num),
    LINUX_ERRNO_LIST(DEFINE_LINUX_ERRNO)
#undef DEFINE_LINUX_ERRNO
    LINUX_EWOULDBLOCK = LINUX_EAGAIN,
    LINUX_ENOTSUP = LINUX_EOPNOTSUPP,
    // Linux's own, never seen by the guest: a system call a signal interrupted that starts again
    // after the handler, whatever its flags (kernel_syscall_exit; FUTEX_LOCK_PI).
    LINUX_ERESTARTNOINTR = 513,
};

#endif
