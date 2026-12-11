#ifndef ELF_RUNTIME_CORE_HOST_SANDBOX_H
#define ELF_RUNTIME_CORE_HOST_SANDBOX_H

// Declarative, host-independent OS sandbox policy (refactor/45-sandbox.md).
//
// core/ and workers construct a HostSandboxPolicy from RunSpec (mounts, upper, state_dir, egress)
// and hand it to the host's irreversible `host_sandbox_enter()` primitive before any guest code
// runs. Every host enforces a deny-by-default boundary:
//   - Linux:   PR_SET_NO_NEW_PRIVS + BPF binary-search syscall allowlist (default KILL) +
//              Landlock LSM path allowlist (Linux 5.13+, non-privileged).
//   - macOS:   App Sandbox / Seatbelt `(version 1) (deny default)` with explicit path/IPC/HV rules.
//   - Windows: AppContainer + Job Object (default deny file/net/registry).
//   - Wasm:    inherent linear-memory and embedder capability sandbox.

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    // Host paths the worker may read (e.g. --root:ro, read-only -v mounts, rootfs.pack).
    const char *const *read_paths;
    size_t read_count;
    // Host paths the worker may read and write (e.g. --upper, writable -v mounts, $VMIA_HOME).
    const char *const *write_paths;
    size_t write_count;
    // Whether the worker may open direct outbound/listening host network sockets (--egress != deny).
    bool allow_network;
    // Whether the worker needs Hypervisor.framework access (macOS arm64 --engine hv).
    bool allow_hypervisor;
} HostSandboxPolicy;

// Applies `policy` irreversibly to the current process (and all future children/threads).
// Returns 0 on success (or when the kernel lacks optional LSM layers like pre-5.13 Landlock),
// or -1 with errno set on hard failure.
int host_sandbox_enter(const HostSandboxPolicy *policy);

#endif
