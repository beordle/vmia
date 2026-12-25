#include "core/task/program.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/fd/sys_file.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"
#include "core/task/vdso.h"

#include <stdlib.h>
#include <string.h>

int kernel_program_prepare(KernelFiles *files, GuestMachine machine, KernelProgram *program) {
    KernelExec *exec = &program->exec;
    if (machine == GUEST_ANY &&
        (elf_machine(exec->contents.data, exec->contents.size, &machine) || guest_machine_is_32bit(machine)))
        return -LINUX_ENOEXEC;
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

GuestMachine kernel_program_machine(const KernelProcess *process, const KernelExec *exec) {
    GuestMachine file;
    if (!elf_machine(exec->contents.data, exec->contents.size, &file) && kernel_compat_bit(file) &&
        (process->compat & kernel_compat_bit(file)))
        return file;
    return process->dual_isa ? GUEST_ANY : process->machine;
}

void kernel_program_release(KernelProgram *program) {
    kernel_exec_release(&program->exec);
    elf_plan_destroy(&program->image);
    elf_plan_destroy(&program->interpreter);
    kernel_file_bytes_release(&program->interpreter_contents);
    if (program->interpreter_file) guest_file_release(program->interpreter_file);
    free(program->personality);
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

// The table's words as the program's ABI has them: 8 bytes on a 64-bit one, 4 on IA-32's.
typedef struct {
    unsigned char *at;
    size_t width;
} StackWords;

static void put_word(StackWords *words, uint64_t value) {
    if (words->width == 8) {
        memcpy(words->at, &value, 8);
    } else {
        uint32_t narrow = (uint32_t)value;
        memcpy(words->at, &narrow, 4);
    }
    words->at += words->width;
}

// An auxiliary vector entry, on the stack and in the layout the process keeps of it (/proc/PID/auxv).
static void put_aux(StackWords *words, GuestProgramLayout *layout, uint64_t key, uint64_t value) {
    put_word(words, key);
    put_word(words, value);
    if (layout->auxv_words + 2 <= GUEST_SAVED_AUXV_WORDS) {
        layout->auxv[layout->auxv_words++] = key;
        layout->auxv[layout->auxv_words++] = value;
    }
}

// `storage` holds the stack's bytes from `from` on: offset o of the stack is at storage + o - from.
static void put_strings(GuestRegion stack, unsigned char *storage, size_t from, size_t *cursor,
                        StackWords *words, size_t count, char *const strings[]) {
    for (size_t index = 0; index < count; ++index) {
        size_t length = strlen(strings[index]) + 1;
        memcpy(storage + *cursor - from, strings[index], length);
        put_word(words, stack.start.value + *cursor);
        *cursor += length;
    }
    put_word(words, 0);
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
    enum { AUX_WORDS = 28, AT_SYSINFO = 32, AT_PLATFORM = 15, AT_HWCAP = 16, AT_CLKTCK = 17, AT_HWCAP2 = 26,
           AT_SYSINFO_EHDR = 33, AT_MINSIGSTKSZ = 51 };
    // IA-32's vDSO is entered through __kernel_vsyscall too, which AT_SYSINFO names (abi/ia32).
    int ia32 = image->machine == GUEST_I386;
    uint64_t sysinfo = ia32 && vdso.value ? guest_vdso_ia32_entry(vdso).value : 0;
    int narrow = guest_machine_is_32bit(image->machine);
    size_t width = narrow ? 4 : 8;
    const GuestCpuAux narrow_cpu = cpu ? (GuestCpuAux){.hwcap = cpu->compat32.hwcap, .hwcap2 = cpu->compat32.hwcap2,
                                                      .platform = cpu->compat32.platform,
                                                      .minsigstksz = image->machine == GUEST_AARCH32 ? 0 : cpu->minsigstksz}
                                       : (GuestCpuAux){0};
    if (cpu && narrow) cpu = &narrow_cpu;
    const char *platform = cpu && cpu->platform ? cpu->platform : NULL;
    size_t fixed_words = 3 + AUX_WORDS + 2 + (vdso.value ? 2 : 0) + (sysinfo ? 2 : 0) + (cpu ? 4 : 0) +
                         (platform ? 2 : 0) + (cpu && cpu->minsigstksz ? 2 : 0);
    size_t max_words = stack.size / width;
    if (!argc || stack.size < 16 || argc > max_words || envc > max_words - argc ||
        max_words - argc - envc < fixed_words)
        return -1;
    size_t words_size = (argc + envc + fixed_words) * width;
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
    StackWords words = {storage + table_start - base, width};
    put_word(&words, argc);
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
    for (size_t i = 0; i < AUX_WORDS; i += 2) put_aux(&words, layout, auxv[i], auxv[i + 1]);
    if (sysinfo) put_aux(&words, layout, AT_SYSINFO, sysinfo);
    if (cpu) {
        put_aux(&words, layout, AT_HWCAP, cpu->hwcap);
        put_aux(&words, layout, AT_HWCAP2, cpu->hwcap2);
        if (cpu->minsigstksz) {
            put_aux(&words, layout, AT_MINSIGSTKSZ, cpu->minsigstksz);
        }
    }
    if (platform) {
        put_aux(&words, layout, AT_PLATFORM, stack.start.value + platform_start);
    }
    if (vdso.value) {
        put_aux(&words, layout, AT_SYSINFO_EHDR, vdso.value);
    }
    put_aux(&words, layout, 0, 0);
    _Static_assert(AUX_WORDS + 12 <= GUEST_SAVED_AUXV_WORDS, "the saved auxiliary vector holds it all");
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
