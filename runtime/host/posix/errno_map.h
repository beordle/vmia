#ifndef ELF_RUNTIME_HOST_POSIX_ERRNO_MAP_H
#define ELF_RUNTIME_HOST_POSIX_ERRNO_MAP_H

// The host's errno as a Linux errno number (refactor/06-hosts.md 6.2): for host/ and the workers of
// POSIX hosts. core/ has only Linux's numbers (core/linux_errno.h).

#include "core/linux_errno.h"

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


#endif
