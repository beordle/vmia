#ifndef ELF_RUNTIME_HOST_POSIX_FETCH_H
#define ELF_RUNTIME_HOST_POSIX_FETCH_H

// What host/posix/fetch.c (TCP connections and files of roots, core/fetch/fetch_host.h) asks of
// the system it runs on: host/linux/fetch_trust.c or host/darwin/fetch_trust.c, which also
// implement fetch_trust_verify and fetch_system_proxy.

// The files of trusted roots the system keeps, the first that exists read, NULL-terminated;
// then, when none does, a directory of them (or NULL).
extern const char *const posix_fetch_root_files[];
extern const char *const posix_fetch_root_directory;

// Nonzero: the system has a verifier of its own (fetch_trust_verify), used when it keeps no
// files of roots.
extern const int posix_fetch_host_verifies;

#endif
