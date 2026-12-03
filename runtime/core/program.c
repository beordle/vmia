#include "program.h"
#include "errno_map.h"
#include "sys_file.h"

#include <stdlib.h>

int kernel_program_prepare(KernelFiles *files, GuestMachine machine, KernelProgram *program) {
    KernelExec *exec = &program->exec;
    if (elf_plan_executable(exec->data, exec->size, machine, &program->image)) return -LINUX_ENOEXEC;
    if (!program->image.interpreter) return 0;
    int error = kernel_files_load(files, program->image.interpreter, &program->interpreter_data,
                                  &program->interpreter_size, NULL);
    if (error) return error;
    if (elf_plan_library(program->interpreter_data, program->interpreter_size, machine, &program->interpreter))
        return -LINUX_ELIBBAD;
    return 0;
}

void kernel_program_release(KernelProgram *program) {
    kernel_exec_release(&program->exec);
    elf_plan_destroy(&program->image);
    elf_plan_destroy(&program->interpreter);
    free(program->interpreter_data);
    *program = (KernelProgram){0};
}

int kernel_program_code_images(const KernelProgram *program, uint64_t bias, uint64_t interpreter_bias,
                               size_t page_size, GuestCodeImage images[2]) {
    const KernelExec *exec = &program->exec;
    if (guest_code_image(exec->data, exec->size, &program->image, bias, page_size, &images[0])) return -LINUX_ENOMEM;
    if (!program->image.interpreter) return 1;
    if (guest_code_image(program->interpreter_data, program->interpreter_size, &program->interpreter,
                         interpreter_bias, page_size, &images[1])) {
        guest_code_image_release(&images[0]);
        return -LINUX_ENOMEM;
    }
    return 2;
}

void kernel_program_show(KernelVfs *vfs, const KernelProgram *program) {
    const KernelExec *exec = &program->exec;
    kernel_vfs_set_process_info(vfs, exec->program, exec->argc, exec->argv);
    kernel_vfs_set_executable(vfs, exec->file);
}
