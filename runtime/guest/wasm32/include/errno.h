#ifndef _VMIA_ERRNO_H
#define _VMIA_ERRNO_H

#ifdef __cplusplus
extern "C" {
#endif

int *__vmia_errno_location(void);
#define errno (*__vmia_errno_location())

// Matches wasm32-wasi-musl errno numbers so vmia-cc, vmia-c++, LLVM libc++, and Boost share one ABI.
// libc.c translates Linux kernel -errno values into these numbers in sys_ret().
#define E2BIG        1
#define EACCES       2
#define EAGAIN       6
#define EBADF        8
#define ECHILD      12
#define ECONNRESET  15
#define EEXIST      20
#define EFAULT      21
#define EINTR       27
#define EINVAL      28
#define EIO         29
#define EISDIR      31
#define ELOOP       32
#define EMFILE      33
#define ENAMETOOLONG 37
#define ENOENT      44
#define ENOMEM      48
#define ENOSPC      51
#define ENOSYS      52
#define ENOTDIR     54
#define ENOTEMPTY   55
#define EOVERFLOW   61
#define EPERM       63
#define EPIPE       64
#define EPROTO      65
#define ERANGE      68
#define EROFS       69
#define ESRCH       71
#define EXDEV       75

#ifdef __cplusplus
}
#endif

#endif
