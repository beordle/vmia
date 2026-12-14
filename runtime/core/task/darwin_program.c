#include "core/task/program.h"
#include "abi/darwin/codesign.h"
#include "abi/darwin/macho.h"

#include <string.h>

int kernel_program_prepare_darwin(KernelFiles *files, KernelProgram *program) {
    const KernelFileBytes *bytes = &program->exec.contents;
    if (!darwin_macho_candidate(bytes->data, bytes->size))
        return kernel_program_prepare(files, GUEST_AARCH64, program);

    int error = darwin_macho_plan(bytes->data, bytes->size, DARWIN_MH_EXECUTE, &program->image,
                                 &program->darwin_executable);
    if (!error && program->image.interpreter) {
        KernelFileBytes *loader = &program->interpreter_contents;
        error = kernel_files_load(files, program->image.interpreter, loader, &program->interpreter_file);
        if (!error) error = darwin_macho_plan(loader->data, loader->size, DARWIN_MH_DYLINKER, &program->interpreter, NULL);
    }
    if (!error) program->darwin_macho = 1;
    return error;
}

void kernel_program_verify_darwin_signer(KernelProgram *program) {
    const DarwinExecutable *exec = &program->darwin_executable;
    if (!program->darwin_macho || (!exec->team_id[0] && !(exec->has_cdhash && exec->identity[0]))) return;
    DarwinCodesignResult verified;
    const KernelFileBytes *bytes = &program->exec.contents;
    const DarwinCodesignPolicy policy = {.require_apple_anchor = 0};
    if (darwin_codesign_verify_arm64_at_policy(bytes->data, bytes->size,
                                               program->darwin_executable.slice_offset, &policy, &verified)) {
        // A signed executable can have an identifier without a team. Bind it
        // to the exact CodeDirectory selected by the loader, even in a fat file.
        program->darwin_identity_verified = exec->has_cdhash && exec->identity[0] &&
            !memcmp(exec->cdhash, verified.cdhash, sizeof(exec->cdhash)) &&
            !strcmp(exec->identity, verified.identifier);
        if (!verified.apple_platform || !exec->team_id[0]) return;
        memcpy(program->darwin_signer, verified.signer, sizeof(program->darwin_signer));
        program->darwin_signer_verified = 1;
    }
}

static int file_digest_matches(const KernelFileBytes *bytes, const uint8_t measured[SHA256_DIGEST_BYTES]) {
    if (!bytes->data) return 0;
    uint8_t digest[SHA256_DIGEST_BYTES];
    sha256(bytes->data, bytes->size, digest);
    return !memcmp(digest, measured, sizeof(digest));
}

int kernel_program_matches_darwin_code(const KernelProgram *program,
                                      const uint8_t executable[SHA256_DIGEST_BYTES],
                                      const uint8_t interpreter[SHA256_DIGEST_BYTES]) {
    if (!program->darwin_macho) return 0;
    for (size_t i = 0; i < program->exec.envc; ++i)
        if (!strncmp(program->exec.envp[i], "DYLD_", 5)) return 0;
    return file_digest_matches(&program->exec.contents, executable) &&
           file_digest_matches(&program->interpreter_contents, interpreter);
}

void kernel_program_verify_darwin_storage(KernelProgram *program, const DarwinBootCode *boot) {
    program->darwin_storage_folders = boot->verified &&
        !strcmp(program->exec.program, "/usr/libexec/dirhelper") &&
        kernel_program_matches_darwin_code(program, boot->dirhelper, boot->dyld);
}
