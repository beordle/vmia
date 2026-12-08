#ifndef ELF_RUNTIME_HOST_WIN32_ERRNO_MAP_H
#define ELF_RUNTIME_HOST_WIN32_ERRNO_MAP_H

// Winsock's and Win32's error codes as Linux errno numbers (refactor/06-hosts.md 6.2): for host/win32
// and the Windows workers. core/ has only Linux's numbers (core/linux_errno.h).

#include "core/linux_errno.h"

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


#endif
