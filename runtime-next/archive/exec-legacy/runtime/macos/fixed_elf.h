#ifndef ELF_RUNTIME_FIXED_ELF_H
#define ELF_RUNTIME_FIXED_ELF_H

#include <pthread.h>
#include "../core/guest.h"

const char *fixed_elf_install(GuestMemory *memory, const ElfImage *program, const unsigned char *program_bytes,
                              const ElfImage *interpreter, const unsigned char *interpreter_bytes,
                              const char *path, size_t argc, char **argv, size_t envc, char **envp,
                              GuestAddress *sp, GuestAddress *entry);
int fixed_elf_run(GuestMemory *memory, GuestAddress sp, GuestAddress entry,
                  pthread_mutex_t *lock, int diagnostic_fd, int trace);

#endif
