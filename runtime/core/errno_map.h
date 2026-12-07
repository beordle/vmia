#ifndef ELF_RUNTIME_CORE_ERRNO_MAP_H
#define ELF_RUNTIME_CORE_ERRNO_MAP_H

// Canonical Linux errno numbers (identical on x86-64 and AArch64).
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

#ifdef _WIN32

#ifndef _WINSOCKAPI_
#include <winsock2.h>
#endif
#include <winerror.h>

static inline int linux_errno_from_wsa(int err) {
    switch (err) {
    case 0:                   return 0;
    case WSAEINTR:            return LINUX_EINTR;
    case WSAEBADF:            return LINUX_EBADF;
    case WSAEACCES:           return LINUX_EACCES;
    case WSAEFAULT:           return LINUX_EFAULT;
    case WSAEINVAL:           return LINUX_EINVAL;
    case WSAEMFILE:           return LINUX_EMFILE;
    case WSAEWOULDBLOCK:      return LINUX_EAGAIN;
    case WSAEINPROGRESS:      return LINUX_EINPROGRESS;
    case WSAEALREADY:         return LINUX_EALREADY;
    case WSAENOTSOCK:         return LINUX_ENOTSOCK;
    case WSAEDESTADDRREQ:     return LINUX_EDESTADDRREQ;
    case WSAEMSGSIZE:         return LINUX_EMSGSIZE;
    case WSAEPROTOTYPE:       return LINUX_EPROTOTYPE;
    case WSAENOPROTOOPT:      return LINUX_ENOPROTOOPT;
    case WSAEPROTONOSUPPORT:  return LINUX_EPROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT:  return LINUX_ESOCKTNOSUPPORT;
    case WSAEOPNOTSUPP:       return LINUX_EOPNOTSUPP;
    case WSAEPFNOSUPPORT:     return LINUX_EPFNOSUPPORT;
    case WSAEAFNOSUPPORT:     return LINUX_EAFNOSUPPORT;
    case WSAEADDRINUSE:       return LINUX_EADDRINUSE;
    case WSAEADDRNOTAVAIL:    return LINUX_EADDRNOTAVAIL;
    case WSAENETDOWN:         return LINUX_ENETDOWN;
    case WSAENETUNREACH:      return LINUX_ENETUNREACH;
    case WSAENETRESET:        return LINUX_ENETRESET;
    case WSAECONNABORTED:     return LINUX_ECONNABORTED;
    case WSAECONNRESET:       return LINUX_ECONNRESET;
    case WSAENOBUFS:          return LINUX_ENOBUFS;
    case WSAEISCONN:          return LINUX_EISCONN;
    case WSAENOTCONN:         return LINUX_ENOTCONN;
    case WSAESHUTDOWN:        return LINUX_EPIPE;
    case WSAETOOMANYREFS:     return LINUX_ETOOMANYREFS;
    case WSAETIMEDOUT:        return LINUX_ETIMEDOUT;
    case WSAECONNREFUSED:     return LINUX_ECONNREFUSED;
    case WSAELOOP:            return LINUX_ELOOP;
    case WSAENAMETOOLONG:     return LINUX_ENAMETOOLONG;
    case WSAEHOSTDOWN:        return LINUX_EHOSTDOWN;
    case WSAEHOSTUNREACH:     return LINUX_EHOSTUNREACH;
    case WSAENOTEMPTY:        return LINUX_ENOTEMPTY;
    case WSAEDQUOT:           return LINUX_EDQUOT;
    case WSAESTALE:           return LINUX_ESTALE;
    case WSA_NOT_ENOUGH_MEMORY: return LINUX_ENOMEM;
    case WSA_OPERATION_ABORTED: return LINUX_ECANCELED;
    default:                  return LINUX_EIO;
    }
}

static inline int linux_errno_from_win32(unsigned long err) {
    switch (err) {
    case ERROR_SUCCESS:            return 0;
    case ERROR_INVALID_FUNCTION:   return LINUX_ENOSYS;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_DRIVE:      return LINUX_ENOENT;
    case ERROR_TOO_MANY_OPEN_FILES: return LINUX_EMFILE;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:     return LINUX_EACCES;
    case ERROR_INVALID_HANDLE:     return LINUX_EBADF;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:        return LINUX_ENOMEM;
    case ERROR_BAD_FORMAT:         return LINUX_ENOEXEC;
    case ERROR_INVALID_ACCESS:
    case ERROR_INVALID_DATA:
    case ERROR_INVALID_PARAMETER:
    case ERROR_NEGATIVE_SEEK:      return LINUX_EINVAL;
    case ERROR_NOT_SAME_DEVICE:    return LINUX_EXDEV;
    case ERROR_WRITE_PROTECT:      return LINUX_EROFS;
    case ERROR_HANDLE_EOF:         return 0;
    case ERROR_HANDLE_DISK_FULL:
    case ERROR_DISK_FULL:          return LINUX_ENOSPC;
    case ERROR_NOT_SUPPORTED:      return LINUX_EOPNOTSUPP;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:     return LINUX_EEXIST;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:            return LINUX_EPIPE;
    case ERROR_BUFFER_OVERFLOW:
    case ERROR_FILENAME_EXCED_RANGE: return LINUX_ENAMETOOLONG;
    case ERROR_DIR_NOT_EMPTY:      return LINUX_ENOTEMPTY;
    case ERROR_DIRECTORY:          return LINUX_ENOTDIR;
    case ERROR_BUSY:
    case ERROR_USER_MAPPED_FILE:   return LINUX_EBUSY; // shortening a file a section maps
    case ERROR_OPERATION_ABORTED:  return LINUX_ECANCELED;
    case ERROR_TIMEOUT:
    case WAIT_TIMEOUT:             return LINUX_ETIMEDOUT;
    case ERROR_CANT_RESOLVE_FILENAME: return LINUX_ELOOP;
    default:                       return LINUX_EIO;
    }
}

#else

#include <errno.h>

static inline int linux_errno_from_posix(int error) {
    switch (error) {
    case 0:            return 0;
    case EPERM:        return LINUX_EPERM;
    case ENOENT:       return LINUX_ENOENT;
    case ESRCH:        return LINUX_ESRCH;
    case EINTR:        return LINUX_EINTR;
    case EIO:          return LINUX_EIO;
    case ENXIO:        return LINUX_ENXIO;
    case E2BIG:        return LINUX_E2BIG;
    case ENOEXEC:      return LINUX_ENOEXEC;
    case EBADF:        return LINUX_EBADF;
    case ECHILD:       return LINUX_ECHILD;
    case EAGAIN:       return LINUX_EAGAIN;
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK:  return LINUX_EAGAIN;
#endif
    case ENOMEM:       return LINUX_ENOMEM;
    case EACCES:       return LINUX_EACCES;
    case EFAULT:       return LINUX_EFAULT;
    case ENOTBLK:      return LINUX_ENOTBLK;
    case EBUSY:        return LINUX_EBUSY;
    case EEXIST:       return LINUX_EEXIST;
    case EXDEV:        return LINUX_EXDEV;
    case ENODEV:       return LINUX_ENODEV;
    case ENOTDIR:      return LINUX_ENOTDIR;
    case EISDIR:       return LINUX_EISDIR;
    case EINVAL:       return LINUX_EINVAL;
    case ENFILE:       return LINUX_ENFILE;
    case EMFILE:       return LINUX_EMFILE;
    case ENOTTY:       return LINUX_ENOTTY;
    case ETXTBSY:      return LINUX_ETXTBSY;
    case EFBIG:        return LINUX_EFBIG;
    case ENOSPC:       return LINUX_ENOSPC;
    case ESPIPE:       return LINUX_ESPIPE;
    case EROFS:        return LINUX_EROFS;
    case EMLINK:       return LINUX_EMLINK;
    case EPIPE:        return LINUX_EPIPE;
    case EDOM:         return LINUX_EDOM;
    case ERANGE:       return LINUX_ERANGE;
    case EDEADLK:      return LINUX_EDEADLK;
    case ENAMETOOLONG: return LINUX_ENAMETOOLONG;
    case ENOLCK:       return LINUX_ENOLCK;
    case ENOSYS:       return LINUX_ENOSYS;
    case ENOTEMPTY:    return LINUX_ENOTEMPTY;
    case ELOOP:        return LINUX_ELOOP;
    case ENOMSG:       return LINUX_ENOMSG;
    case EIDRM:        return LINUX_EIDRM;
#ifdef ENODATA
    case ENODATA:      return LINUX_ENODATA;
#endif
#if defined(ENOATTR) && (!defined(ENODATA) || ENOATTR != ENODATA)
    case ENOATTR:      return LINUX_ENODATA;
#endif
#ifdef ETIME
    case ETIME:        return LINUX_ETIME;
#endif
#ifdef EREMOTE
    case EREMOTE:      return LINUX_EREMOTE;
#endif
#ifdef ENOLINK
    case ENOLINK:      return LINUX_ENOLINK;
#endif
#ifdef EPROTO
    case EPROTO:       return LINUX_EPROTO;
#endif
#ifdef EMULTIHOP
    case EMULTIHOP:    return LINUX_EMULTIHOP;
#endif
#ifdef EBADMSG
    case EBADMSG:      return LINUX_EBADMSG;
#endif
    case EOVERFLOW:    return LINUX_EOVERFLOW;
    case EILSEQ:       return LINUX_EILSEQ;
    case EUSERS:       return LINUX_EUSERS;
    case ENOTSOCK:     return LINUX_ENOTSOCK;
    case EDESTADDRREQ: return LINUX_EDESTADDRREQ;
    case EMSGSIZE:     return LINUX_EMSGSIZE;
    case EPROTOTYPE:   return LINUX_EPROTOTYPE;
    case ENOPROTOOPT:  return LINUX_ENOPROTOOPT;
    case EPROTONOSUPPORT: return LINUX_EPROTONOSUPPORT;
    case ESOCKTNOSUPPORT: return LINUX_ESOCKTNOSUPPORT;
    case EOPNOTSUPP:   return LINUX_EOPNOTSUPP;
#if defined(ENOTSUP) && ENOTSUP != EOPNOTSUPP
    case ENOTSUP:      return LINUX_EOPNOTSUPP;
#endif
    case EPFNOSUPPORT: return LINUX_EPFNOSUPPORT;
    case EAFNOSUPPORT: return LINUX_EAFNOSUPPORT;
    case EADDRINUSE:   return LINUX_EADDRINUSE;
    case EADDRNOTAVAIL: return LINUX_EADDRNOTAVAIL;
    case ENETDOWN:     return LINUX_ENETDOWN;
    case ENETUNREACH:  return LINUX_ENETUNREACH;
    case ENETRESET:    return LINUX_ENETRESET;
    case ECONNABORTED: return LINUX_ECONNABORTED;
    case ECONNRESET:   return LINUX_ECONNRESET;
    case ENOBUFS:      return LINUX_ENOBUFS;
    case EISCONN:      return LINUX_EISCONN;
    case ENOTCONN:     return LINUX_ENOTCONN;
    case ESHUTDOWN:    return LINUX_ESHUTDOWN;
    case ETOOMANYREFS: return LINUX_ETOOMANYREFS;
    case ETIMEDOUT:    return LINUX_ETIMEDOUT;
    case ECONNREFUSED: return LINUX_ECONNREFUSED;
    case EHOSTDOWN:    return LINUX_EHOSTDOWN;
    case EHOSTUNREACH: return LINUX_EHOSTUNREACH;
    case EALREADY:     return LINUX_EALREADY;
    case EINPROGRESS:  return LINUX_EINPROGRESS;
    case ESTALE:       return LINUX_ESTALE;
    case EDQUOT:       return LINUX_EDQUOT;
    case ECANCELED:    return LINUX_ECANCELED;
#ifdef EOWNERDEAD
    case EOWNERDEAD:   return LINUX_EOWNERDEAD;
#endif
#ifdef ENOTRECOVERABLE
    case ENOTRECOVERABLE: return LINUX_ENOTRECOVERABLE;
#endif
    default:           return LINUX_EIO;
    }
}

#endif // _WIN32

#endif
