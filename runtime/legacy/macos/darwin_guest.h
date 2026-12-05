#ifndef ELF_RUNTIME_DARWIN_GUEST_H
#define ELF_RUNTIME_DARWIN_GUEST_H

#include <pthread.h>
#include "../core/guest.h"
#include "../core/signal.h"
#include "checkpoint.h"

extern const GuestHost darwin_guest_host;
const GuestFileDescription *darwin_guest_session_description(uint64_t id);
GuestFdTable *darwin_guest_session_files(void);
int darwin_guest_session_file_path(const GuestFdResource *, char *, size_t);
int darwin_guest_session_import_socket(int native, int slot, unsigned flags, unsigned status);
const struct KernelBlockHooks *darwin_guest_session_hooks(void);
int darwin_guest_checkpoint_state(DarwinCheckpointState *state);
int darwin_guest_restore_checkpoint_state(const DarwinCheckpointState *state);
typedef struct { uint64_t handler, flags, restorer, mask; } LinuxSigAction;
typedef int (*DarwinGuestExec)(int fd, const char *path, size_t argc, char **argv, size_t envc, char **envp);
int darwin_guest_process_lock_init(pthread_mutex_t *lock);
int darwin_guest_init(GuestMemory *memory, int rootfs, int broker, int in_instance, DarwinGuestExec exec,
                      pthread_mutex_t *process_lock);
GuestFdResource darwin_native_file(int fd);
GuestFdResource darwin_stream_file(int fd);
int darwin_import_character_file(int fd, GuestFdResource *resource);
int darwin_guest_set_executable(int fd, int mount);
void darwin_guest_set_proc_identity(size_t argc, char *const argv[]);
// Called with the process lock held. The publication round trip temporarily releases it.
void darwin_guest_proc_memory_changed(void);
void darwin_guest_image(uint64_t base, size_t size, uint64_t brk);
void darwin_guest_on_exec(void);
int darwin_linux_to_darwin_sig(int lsig);
int darwin_darwin_to_linux_sig(int dsig);
void darwin_guest_record_host_signal(int lsig, int32_t sender_pid);
void darwin_guest_drain_host_signals(void);
uint64_t darwin_guest_signal_mask(void);
void darwin_guest_inherit_signal_mask(uint64_t mask);
uint64_t darwin_guest_pending_signals(void);
LinuxSigAction darwin_guest_get_sigaction(int number);
void darwin_guest_reset_sigaction(int number);
KernelSignalState *darwin_guest_signal_state(void);
int darwin_guest_queue_self_signal(int pid, int number);
int darwin_guest_next_signal(LinuxSigAction *action, uint64_t *previous_mask);
int darwin_guest_next_signal_info(LinuxSigAction *action, uint64_t *previous_mask,
                                  LinuxSignalfdSiginfo *info_out);
int darwin_guest_file(int fd);
int darwin_path_only(GuestFdResource resource);
int darwin_linux_errno(int error);

#endif
