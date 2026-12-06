#include "core/task/program.h"
#include "abi/darwin/macho.h"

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
