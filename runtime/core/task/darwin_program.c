#include "core/task/program.h"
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

void kernel_program_verify_darwin_storage(KernelProgram *program, const DarwinBootCode *boot) {
    program->darwin_storage_folders = 0;
    if (!program->darwin_macho || !boot->verified || !program->interpreter_contents.data ||
        strcmp(program->exec.program, "/usr/libexec/dirhelper")) return;
    for (size_t i = 0; i < program->exec.envc; ++i)
        if (!strncmp(program->exec.envp[i], "DYLD_", 5)) return;

    uint8_t digest[SHA256_DIGEST_BYTES];
    sha256(program->exec.contents.data, program->exec.contents.size, digest);
    if (memcmp(digest, boot->dirhelper, sizeof(digest))) return;
    sha256(program->interpreter_contents.data, program->interpreter_contents.size, digest);
    program->darwin_storage_folders = !memcmp(digest, boot->dyld, sizeof(digest));
}
