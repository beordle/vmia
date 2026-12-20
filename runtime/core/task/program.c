#include "core/task/program.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

int kernel_program_prepare(KernelFiles *files, GuestMachine machine, KernelProgram *program) {
    KernelExec *exec = &program->exec;
    if (machine == GUEST_ANY) {
        if (exec->contents.size < 20 || exec->contents.data[0] != 0x7f || exec->contents.data[1] != 'E' ||
            exec->contents.data[2] != 'L' || exec->contents.data[3] != 'F')
            return -LINUX_ENOEXEC;
        uint16_t em = (uint16_t)exec->contents.data[18] | ((uint16_t)exec->contents.data[19] << 8);
        if (em != GUEST_X86_64 && em != GUEST_AARCH64) return -LINUX_ENOEXEC;
        machine = (GuestMachine)em;
    }
    program->machine = machine;
    if (elf_plan_executable(exec->contents.data, exec->contents.size, machine, &program->image)) return -LINUX_ENOEXEC;
    if (!program->image.interpreter) return 0;
    int error = kernel_files_load(files, program->image.interpreter, &program->interpreter_contents,
                                  &program->interpreter_file);
    if (error) return error;
    if (elf_plan_library(program->interpreter_contents.data, program->interpreter_contents.size, machine,
                         &program->interpreter))
        return -LINUX_ELIBBAD;
    return 0;
}

void kernel_program_release(KernelProgram *program) {
    kernel_exec_release(&program->exec);
    elf_plan_destroy(&program->image);
    elf_plan_destroy(&program->interpreter);
    kernel_file_bytes_release(&program->interpreter_contents);
    if (program->interpreter_file) guest_file_release(program->interpreter_file);
    *program = (KernelProgram){0};
}

void kernel_program_loaded(KernelProgram *program) {
    kernel_file_bytes_release(&program->exec.contents);
    kernel_file_bytes_release(&program->interpreter_contents);
    if (program->interpreter_file) guest_file_release(program->interpreter_file);
    program->interpreter_file = NULL;
}

void kernel_program_show(KernelBuiltinMounts *vfs, const KernelProgram *program) {
    const KernelExec *exec = &program->exec;
    kernel_builtin_set_process_info(vfs, exec->program, exec->argc, exec->argv);
    kernel_builtin_set_executable(vfs, exec->file);
}

static int measure_strings(size_t *remaining, size_t count, char *const strings[]) {
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        if (length > *remaining) return -1;
        *remaining -= length;
    }
    return 0;
}

// `storage` holds the stack's bytes from `from` on: offset o of the stack is at storage + o - from.
static void put_strings(GuestRegion stack, unsigned char *storage, size_t from, size_t *cursor,
                        uint64_t **words, size_t count, char *const strings[]) {
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        memcpy(storage + *cursor - from, strings[index], length);
        *(*words)++ = stack.start.value + *cursor;
        *cursor += length;
    }
    *(*words)++ = 0;
}

// guest_initial_stack into `storage`, which holds the stack's bytes from offset *from on (above);
// with `storage` NULL it writes nothing and sets *from to the offset the table starts at, the
// lowest it writes.
// With `storage`, *layout says where it put the strings and what auxiliary vector it wrote.
static int initial_stack(const ElfImage *image, GuestRegion stack, unsigned char *storage, size_t *from,
                         size_t page_size, GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                         const unsigned char random[16],
                         const char *execfn, size_t argc, char *const argv[],
                         size_t envc, char *const envp[], GuestAddress *sp, GuestProgramLayout *layout) {
    // argc, argv, envp, and Linux auxv. Strings live above the aligned table.
    enum { AUX_WORDS = 28, AT_PLATFORM = 15, AT_HWCAP = 16, AT_CLKTCK = 17, AT_HWCAP2 = 26, AT_SYSINFO_EHDR = 33, AT_MINSIGSTKSZ = 51 };
    const char *platform = cpu && cpu->platform ? cpu->platform : NULL;
    size_t fixed_words = 3 + AUX_WORDS + 2 + (vdso.value ? 2 : 0) + (cpu ? 4 : 0) + (platform ? 2 : 0) +
                         (cpu && cpu->minsigstksz ? 2 : 0);
    size_t max_words = stack.size / sizeof(uint64_t);
    if (!argc || stack.size < 16 || argc > max_words || envc > max_words - argc ||
        max_words - argc - envc < fixed_words)
        return -1;
    size_t words_size = (argc + envc + fixed_words) * sizeof(uint64_t);
    size_t random_start = (size_t)stack.size - 16;
    size_t execfn_size = strlen(execfn) + 1;
    size_t platform_size = platform ? strlen(platform) + 1 : 0;
    if (execfn_size + platform_size > random_start) return -1;
    size_t execfn_start = random_start - execfn_size;
    size_t platform_start = execfn_start - platform_size;
    size_t args_start = platform_start;
    if (measure_strings(&args_start, argc, argv) || measure_strings(&args_start, envc, envp) ||
        words_size > args_start)
        return -1;
    size_t table_start = (args_start - words_size) & ~(size_t)15;
    if (!storage) {
        *from = table_start;
        return 0;
    }
    const size_t base = *from;
    uint64_t *words = (uint64_t *)(storage + table_start - base);
    *words++ = argc;
    size_t cursor = args_start;
    *layout = (GuestProgramLayout){.arg_start = stack.start.value + cursor};
    put_strings(stack, storage, base, &cursor, &words, argc, argv);
    layout->arg_end = layout->env_start = stack.start.value + cursor;
    put_strings(stack, storage, base, &cursor, &words, envc, envp);
    layout->env_end = stack.start.value + cursor;
    memcpy(storage + execfn_start - base, execfn, execfn_size);
    if (platform) memcpy(storage + platform_start - base, platform, platform_size);
    memcpy(storage + random_start - base, random, 16);
    const KernelCredentials *cred = kernel_cred_current();
    const uint64_t auxv[] = {
        3, image->phdr.value, 4, image->phentsize, 5, image->phnum, 6, page_size,
        7, interpreter_base.value, 9, image->entry.value,
        11, kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, cred->uid),
        12, kernel_cred_guest_id(kernel_current, KERNEL_UID_MAP, cred->euid),
        13, kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, cred->gid),
        14, kernel_cred_guest_id(kernel_current, KERNEL_GID_MAP, cred->egid),
        AT_CLKTCK, KERNEL_USER_HZ, 23, kernel_current ? kernel_current->secure_exec : 0,
        25, stack.start.value + random_start, 31, stack.start.value + execfn_start,
    };
    _Static_assert(sizeof(auxv) / sizeof(auxv[0]) == AUX_WORDS, "initial auxv size");
    uint64_t *vector = words;
    memcpy(words, auxv, sizeof(auxv));
    words += AUX_WORDS;
    if (cpu) {
        *words++ = AT_HWCAP;
        *words++ = cpu->hwcap;
        *words++ = AT_HWCAP2;
        *words++ = cpu->hwcap2;
        if (cpu->minsigstksz) {
            *words++ = AT_MINSIGSTKSZ;
            *words++ = cpu->minsigstksz;
        }
    }
    if (platform) {
        *words++ = AT_PLATFORM;
        *words++ = stack.start.value + platform_start;
    }
    if (vdso.value) {
        *words++ = AT_SYSINFO_EHDR;
        *words++ = vdso.value;
    }
    *words++ = 0;
    *words = 0;
    layout->auxv_words = (uint32_t)(words + 1 - vector);
    _Static_assert(AUX_WORDS + 10 <= GUEST_SAVED_AUXV_WORDS, "the saved auxiliary vector holds it all");
    memcpy(layout->auxv, vector, layout->auxv_words * sizeof(*vector));
    sp->value = stack.start.value + table_start;
    return 0;
}

int guest_initial_stack(const ElfImage *image, GuestMemory *memory, unsigned char *storage,
                        GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                        const unsigned char random[16],
                        const char *execfn, size_t argc, char *const argv[],
                        size_t envc, char *const envp[], GuestAddress *sp) {
    size_t from = 0;
    GuestProgramLayout layout;
    int error = initial_stack(image, memory->stack, storage, &from, memory->page_size, interpreter_base, vdso, cpu,
                              random, execfn, argc, argv, envc, envp, sp, &layout);
    if (!error) {
        memory->start_stack = *sp;
        memory->start_stack_size = memory->stack.size;
        memory->program = layout;
    }
    return error;
}

int guest_initial_stack_in(GuestMemory *memory, const ElfImage *image,
                           GuestAddress interpreter_base, GuestAddress vdso, const GuestCpuAux *cpu,
                           const unsigned char random[16],
                           const char *execfn, size_t argc, char *const argv[],
                           size_t envc, char *const envp[], GuestAddress *sp) {
    GuestRegion stack = memory->stack;
    size_t from, page_size = memory->page_size;
    GuestProgramLayout layout;
    if (initial_stack(image, stack, NULL, &from, page_size, interpreter_base, vdso, cpu, random, execfn, argc,
                      argv, envc, envp, sp, &layout))
        return -1;
    // Made on the host, then copied: the stack need not lie on the host in one piece.
    size_t size = (size_t)stack.size - from;
    unsigned char *top = malloc(size);
    if (!top) return -1;
    int error = initial_stack(image, stack, top, &from, page_size, interpreter_base, vdso, cpu, random, execfn,
                              argc, argv, envc, envp, sp, &layout);
    if (!error) {
        guest_memory_write(memory, stack.start.value + from, top, size);
        memory->start_stack = *sp;
        memory->start_stack_size = stack.size;
        memory->program = layout;
    }
    free(top);
    return error;
}
