#ifndef ELF_RUNTIME_WINDOWS_BROKER_H
#define ELF_RUNTIME_WINDOWS_BROKER_H

// The Windows instance broker (refactor/13-broker.md, core/instance/broker.h): the launcher, which makes
// the instance and stays for as long as its first worker runs. Its members are the processes of
// a job object with kill-on-close, which the first worker is put in before it runs and every
// process a member starts is in too: the host attests membership, and the broker's end ends them
// all. Members reach it on a named pipe with a random name, which only they can open (its DACL
// grants the members' AppContainer and their user), and the host names the sender of each
// connection (GetNamedPipeClientProcessId). It duplicates a member's handle into another member
// (DuplicateHandle). The job's completion port tells it of every member that starts, which it
// opens and holds, and of every one that ends: it is the one that reports every death
// (kernel_instance_process_gone), whoever started the process and whether or not that one still
// runs.
//
// The broker runs outside the members' AppContainer, and makes the names of what the members
// share by name in the AppContainer's namespace (windows_objects_set_namespace).

#include "core/instance/instance.h"
#include "serial.h"

#include <stdbool.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// ---- In the launcher ----------------------------------------------------------------------------

// Makes the instance: its job, its process table and its pipe, for members that run in the
// AppContainer `sandbox` (NULL: unsandboxed, the engine-test build). 0, or a Windows error.
DWORD windows_broker_open(PSID sandbox);
DWORD windows_broker_open_with_serial(PSID sandbox, const WindowsSerialConfig *config);

// What the first worker's options carry: the table's section, inheritable, and the pipe's name.
HANDLE windows_broker_section(void);
void windows_broker_drop_lease(int64_t id);
// Ends every process of the instance with `status`, as `vmia stop` does.
void windows_broker_end(unsigned status);
const char *windows_broker_name(void);
DWORD windows_broker_start_audio(int stats);

// Makes `process`, the instance's first worker, started suspended, a member, and starts serving
// requests. 0, or a Windows error.
DWORD windows_broker_admit(HANDLE process);
DWORD windows_broker_mount(unsigned slot, HANDLE root, int read_only);

// The egress setting (core/net/egress.h; NULL: directly), which the broker makes proxied
// connections with (KERNEL_BROKER_DIAL): the proxy and its credentials are the broker's, never a
// member's to name. Without one (--restore of a snapshot without --egress), the broker does not
// dial and members make the handshake themselves. 0, or a Windows error.
DWORD windows_broker_set_egress(const char *setting);

// ---- In a worker --------------------------------------------------------------------------------

// This worker is a member of the instance whose broker's pipe is `name`, which it reaches on its
// first request. 0, or -ENOMEM.
int windows_broker_join(const char *name);

// The pipe's name, for a fork child (host/win32/fork.h).
const char *windows_broker_joined(void);

// Instance.import_handle, .hold_handle, .fetch_handle and .release_handle (core/instance/instance.h) for a
// worker.
int windows_broker_import(Instance *instance, int32_t from, int64_t handle, int64_t *out);
int windows_broker_hold(Instance *instance, int64_t handle, int64_t *id);
int windows_broker_fetch(Instance *instance, int64_t id, int release, int64_t *out);
int windows_broker_release(Instance *instance, int64_t id);
int windows_broker_pin_socket(Instance *instance, KernelObjectId description, uintptr_t socket);
int windows_broker_export_socket(Instance *instance, KernelObjectId description, uintptr_t socket);
int windows_broker_fetch_socket(Instance *instance, KernelObjectId description, uintptr_t *socket);
// KERNEL_BROKER_DIAL: the broker connects the description through the instance's proxy (Instance.dial).
struct KernelNetEndpoint;
int windows_broker_dial(Instance *instance, KernelObjectId description, uint32_t serial, unsigned command, unsigned family,
                        const struct KernelNetEndpoint *destination);
void windows_broker_reap_sockets(Instance *instance);
int windows_broker_serial_list(uint64_t *out);
int windows_broker_serial_open(unsigned port, HANDLE *out);
int windows_broker_audio_set_attached(bool attached);
int windows_broker_audio_select(bool input, const char *id);

#endif
