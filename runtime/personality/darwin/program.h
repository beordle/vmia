#ifndef VMIA_DARWIN_PROGRAM_H
#define VMIA_DARWIN_PROGRAM_H

// A Mach-O program: what core's KernelProgram carries of one beside its planned images
// (KernelProgram.personality), and who signed it.

#include "abi/darwin/macho.h"
#include "core/task/program.h"
#include "core/util/sha256.h"

// Digests enrolled by the rootfs verifier for the storage service and its interpreter.
typedef struct {
    uint8_t dirhelper[SHA256_DIGEST_BYTES], dyld[SHA256_DIGEST_BYTES];
    unsigned verified;
} DarwinBootCode;

typedef struct {
    DarwinExecutable executable;
    int storage_folders;
    int platform_exec;
    uint8_t signer[SHA256_DIGEST_BYTES];
    int signer_verified;
    int identity_verified; // Main executable only. Independent of platform and library validation.
} KernelDarwinProgram;

// NULL: `program` is a Linux program.
static inline KernelDarwinProgram *kernel_darwin_program(const KernelProgram *program) {
    return program->personality;
}

struct Instance;
// kernel_program_prepare, or for a Mach-O file, which is always arm64, its own plan.
int kernel_program_prepare_darwin(KernelFiles *files, GuestMachine machine, KernelProgram *program);
// Whether the instance runs programs of `program`'s personality (kernel_ptable_admit): 0, or
// -LINUX_ENOEXEC with `why` said for the user. For every program a worker has prepared, before it
// is installed.
struct KernelProcessTable;
int kernel_program_admit(struct KernelProcessTable *table, const KernelProgram *program, const char **why);
void kernel_darwin_commpage_fill(uint8_t *page, size_t size, uint64_t page_size);
void kernel_program_verify_darwin_signer(KernelProgram *program);
void kernel_program_verify_darwin_signer_cached(KernelProgram *program, struct Instance *instance);
int kernel_program_matches_darwin_code(const KernelProgram *program,
                                      const uint8_t executable[SHA256_DIGEST_BYTES],
                                      const uint8_t interpreter[SHA256_DIGEST_BYTES]);
void kernel_program_verify_darwin_storage(KernelProgram *program, const DarwinBootCode *boot);

#endif
