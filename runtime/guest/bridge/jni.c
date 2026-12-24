// JNI between the two instruction sets (bridge.h; refactor/60-native-bridge.md, section 7.3): the
// runtime calls native methods that are AArch64 functions, and they call the runtime through a
// JNIEnv and a JavaVM whose functions are doors. References and method and field IDs are opaque
// values, the same on both sides.

#include "bridge.h"

#include "gen/jni_index.h"
#include "gen/jni_table.inc"

_Static_assert(JNI_ENV_COUNT <= sizeof(bridge.env_functions) / sizeof(uint64_t), "Bridge.env_functions");
_Static_assert(JNI_VM_COUNT <= sizeof(bridge.vm_functions) / sizeof(uint64_t), "Bridge.vm_functions");

enum { JNI_ERR = -1, JNI_EVERSION = -3 };

// ---- Arguments ----------------------------------------------------------------------------------------------

ArmArguments arm_arguments(const struct vmia_isa_run *run) {
    return (ArmArguments){run->x, 8, run->v[0], 8, (const uint64_t *)(uintptr_t)run->sp};
}

ArmArguments arm_va_list(uint64_t address) {
    struct {
        uint64_t stack, general_top, vector_top;
        int32_t general_offset, vector_offset; // from the tops, negative while registers are left
    } list;
    memcpy(&list, (const void *)(uintptr_t)address, sizeof(list));
    ArmArguments arguments = {.stack = (const uint64_t *)(uintptr_t)list.stack};
    if (list.general_offset < 0) {
        arguments.general = (const uint64_t *)(uintptr_t)(list.general_top + (uint64_t)(int64_t)list.general_offset);
        arguments.general_left = -list.general_offset / 8;
    }
    if (list.vector_offset < 0) {
        arguments.vector = (const uint8_t *)(uintptr_t)(list.vector_top + (uint64_t)(int64_t)list.vector_offset);
        arguments.vector_left = -list.vector_offset / 16;
    }
    return arguments;
}

// AArch64 leaves the bits above a narrow value undefined, in arguments and results; x86-64's
// compilers take them as extended to 32 bits.
static uint64_t extend(char letter, uint64_t value) {
    switch (letter) {
    case 'z': return (uint8_t)value;
    case 'b': return (uint32_t)(int8_t)value;
    case 'c': return (uint16_t)value;
    case 's': return (uint32_t)(int16_t)value;
    case 'i': return (uint32_t)value;
    default: return value;
    }
}

uint64_t arm_argument(ArmArguments *arguments, char letter) {
    uint64_t value;
    if (letter == 'f' || letter == 'd') {
        if (arguments->vector_left) {
            --arguments->vector_left;
            memcpy(&value, arguments->vector, sizeof(value));
            arguments->vector += 16;
        } else {
            value = *arguments->stack++;
        }
        return letter == 'f' ? (uint32_t)value : value;
    }
    if (arguments->general_left) {
        --arguments->general_left;
        value = *arguments->general++;
    } else {
        value = *arguments->stack++;
    }
    return extend(letter, value);
}

// ---- Calling x86-64 functions --------------------------------------------------------------------------------

// general: rdi.., vector: xmm0.. (8 bytes each), then `count` words of stack; rax and xmm0 to *result.
void bridge_invoke(uint64_t function, const uint64_t general[6], const uint64_t vector[8], const uint64_t *stack,
                   uint64_t count, BridgeResult *result) __attribute__((visibility("hidden")));
__asm__(".text\n.balign 16\n"
        "bridge_invoke:\n"
        ".cfi_startproc\n"
        "    pushq %rbp\n"
        ".cfi_def_cfa_offset 16\n"
        ".cfi_offset %rbp, -16\n"
        "    movq %rsp, %rbp\n"
        ".cfi_def_cfa_register %rbp\n"
        "    pushq %rbx\n"
        ".cfi_offset %rbx, -24\n"
        "    pushq %r12\n"
        ".cfi_offset %r12, -32\n"
        "    movq %r9, %rbx\n"
        "    movq %rdi, %r11\n"
        "    movq %rsi, %r10\n"
        "    movsd 0(%rdx), %xmm0\n"
        "    movsd 8(%rdx), %xmm1\n"
        "    movsd 16(%rdx), %xmm2\n"
        "    movsd 24(%rdx), %xmm3\n"
        "    movsd 32(%rdx), %xmm4\n"
        "    movsd 40(%rdx), %xmm5\n"
        "    movsd 48(%rdx), %xmm6\n"
        "    movsd 56(%rdx), %xmm7\n"
        "    leaq 1(%r8), %rax\n"
        "    andq $-2, %rax\n"
        "    shlq $3, %rax\n"
        "    subq %rax, %rsp\n"
        "    xorl %eax, %eax\n"
        "1:  cmpq %r8, %rax\n"
        "    jae 2f\n"
        "    movq (%rcx,%rax,8), %rdi\n"
        "    movq %rdi, (%rsp,%rax,8)\n"
        "    incq %rax\n"
        "    jmp 1b\n"
        "2:  movq 0(%r10), %rdi\n"
        "    movq 8(%r10), %rsi\n"
        "    movq 16(%r10), %rdx\n"
        "    movq 24(%r10), %rcx\n"
        "    movq 32(%r10), %r8\n"
        "    movq 40(%r10), %r9\n"
        "    movl $8, %eax\n"
        "    call *%r11\n"
        "    movq %rax, 0(%rbx)\n"
        "    movsd %xmm0, 8(%rbx)\n"
        "    leaq -16(%rbp), %rsp\n"
        "    popq %r12\n"
        "    popq %rbx\n"
        "    popq %rbp\n"
        ".cfi_def_cfa %rsp, 8\n"
        "    ret\n"
        ".cfi_endproc\n");

BridgeResult bridge_call_x86(uint64_t function, const char *arguments, const uint64_t *values, unsigned count) {
    uint64_t general[6] = {0}, vector[8] = {0}, stack[16];
    unsigned generals = 0, vectors = 0, words = 0;
    for (unsigned i = 0; i < count; ++i) {
        bool floating = arguments[i] == 'f' || arguments[i] == 'd';
        if (floating && vectors < 8) vector[vectors++] = values[i];
        else if (!floating && generals < 6) general[generals++] = values[i];
        else if (words < sizeof(stack) / sizeof(stack[0])) stack[words++] = values[i];
        else bridge_die("a door with more arguments than the bridge passes");
    }
    BridgeResult result;
    bridge_invoke(function, general, vector, stack, words, &result);
    return result;
}

void bridge_give_result(struct vmia_isa_run *run, char letter, BridgeResult result) {
    if (letter == 'f' || letter == 'd') {
        memset(run->v[0], 0, sizeof(run->v[0]));
        memcpy(run->v[0], &result.vector, letter == 'f' ? 4 : 8);
    } else if (letter != 'v') {
        run->x[0] = extend(letter, result.general);
    }
}

// ---- AArch64 code calls the runtime ----------------------------------------------------------------------------

enum { JAVA_ARGUMENTS = 256 }; // a method has at most 255 (JVM specification, 4.3.3)

// A type's letter in a shorty or a signature, as api/jni.txt's.
static char door_letter(char java) {
    static const char letters[][2] = {{'Z', 'z'}, {'B', 'b'}, {'C', 'c'}, {'S', 's'}, {'I', 'i'},
                                      {'J', 'j'}, {'F', 'f'}, {'D', 'd'}, {'V', 'v'}};
    for (size_t i = 0; i < sizeof(letters) / sizeof(letters[0]); ++i)
        if (letters[i][0] == java) return letters[i][1];
    return 'p';
}

// The variable arguments of a call of `method`, as an array of jvalue. C passes them promoted.
static void take_java_arguments(ArmThread *thread, void *method, ArmArguments *from, uint64_t *values) {
    const char *shorty = bridge.runtime->method_shorty(thread->env, method);
    for (unsigned i = 0; shorty && shorty[0] && shorty[i + 1] && i < JAVA_ARGUMENTS; ++i) {
        char letter = door_letter(shorty[i + 1]);
        if (letter == 'f') {
            uint64_t bits = arm_argument(from, 'd');
            double wide;
            memcpy(&wide, &bits, sizeof(wide));
            float narrow = (float)wide;
            values[i] = 0;
            memcpy(&values[i], &narrow, sizeof(narrow));
        } else {
            values[i] = arm_argument(from, letter);
        }
    }
}

static uint64_t env_function(ArmThread *thread, unsigned number) { return (*thread->env)[number]; }

// A method's shorty from its signature: "(ILjava/lang/String;[J)V" is "VILL". false when it is none.
static bool shorty_of(const char *signature, char *shorty, size_t room) {
    const char *at = signature;
    if (*at == '!') ++at; // the old mark of a "fast" native method
    if (*at++ != '(') return false;
    size_t length = 1;
    for (;;) {
        bool result = *at == ')';
        if (result) ++at;
        char letter = *at;
        while (*at == '[') ++at, letter = 'L';
        if (!*at) return false;
        if (*at == 'L')
            while (*at != ';')
                if (!*++at) return false;
        ++at;
        if (result) {
            shorty[0] = letter;
            shorty[length] = 0;
            return !*at;
        }
        if (length + 1 >= room) return false;
        shorty[length++] = letter;
    }
}

static uint64_t register_natives(ArmThread *thread, void *class, const JniNativeMethod *methods, int32_t count) {
    if (count < 0) return (uint32_t)JNI_ERR;
    JniNativeMethod *entries = calloc((size_t)count + 1, sizeof(*entries));
    if (!entries) return (uint32_t)JNI_ERR;
    uint64_t result = (uint32_t)JNI_ERR;
    int32_t done = 0;
    for (; done < count; ++done) {
        char shorty[JAVA_ARGUMENTS + 2];
        entries[done] = methods[done];
        // A null function, or a signature that is none, is the runtime's to refuse.
        if (!methods[done].function || !methods[done].signature || !shorty_of(methods[done].signature, shorty, sizeof(shorty)))
            continue;
        entries[done].function = entry_get(ENTRY_NATIVE_METHOD, (uintptr_t)methods[done].function, shorty);
        if (!entries[done].function) break;
    }
    if (done == count) {
        const uint64_t values[] = {(uintptr_t)thread->env, (uintptr_t)class, (uintptr_t)entries, (uint32_t)count};
        result = bridge_call_x86(env_function(thread, JNI_ENV_RegisterNatives), "pppi", values, 4).general;
    }
    free(entries);
    return result;
}

static uint64_t vm_call(unsigned number, const char *arguments, uint64_t a, uint64_t b, uint64_t c) {
    const uint64_t values[] = {(uintptr_t)bridge.vm, a, b, c};
    return bridge_call_x86((*bridge.vm)[number], arguments, values, (unsigned)strlen(arguments)).general;
}

// The three of JavaVM that give the thread's JNIEnv give the one AArch64 code can use.
static uint64_t give_env(ArmThread *thread, unsigned number, uint64_t out, uint64_t argument) {
    JniEnv env = NULL;
    // Another interface than JNI (JVMTI, 0x30000000): its functions have no doors.
    if (number == JNI_VM_GetEnv && argument & 0x70000000) return (uint32_t)JNI_EVERSION;
    uint64_t result = number == JNI_VM_GetEnv ? vm_call(number, "ppi", (uintptr_t)&env, (uint32_t)argument, 0)
                                              : vm_call(number, "ppp", (uintptr_t)&env, argument, 0);
    if ((uint32_t)result == 0 && env) thread->env = env;
    uint64_t given = (uint32_t)result == 0 && env ? (uintptr_t)&thread->arm_env : 0;
    if (out) memcpy((void *)(uintptr_t)out, &given, sizeof(given));
    return result;
}

static uint64_t by_hand(ArmThread *thread, bool vm, unsigned number, const uint64_t *values) {
    if (vm) return give_env(thread, number, values[1], values[2]);
    if (number == JNI_ENV_RegisterNatives)
        return register_natives(thread, (void *)(uintptr_t)values[1], (const JniNativeMethod *)(uintptr_t)values[2], (int32_t)values[3]);
    // GetJavaVM
    uint64_t given = (uintptr_t)jni_arm_vm();
    if (!bridge.vm) {
        const uint64_t real[] = {(uintptr_t)thread->env, (uintptr_t)&bridge.vm};
        BridgeResult result = bridge_call_x86(env_function(thread, JNI_ENV_GetJavaVM), "pp", real, 2);
        if ((uint32_t)result.general) return result.general;
    }
    memcpy((void *)(uintptr_t)values[1], &given, sizeof(given));
    return 0;
}

bool jni_door(ArmThread *thread, struct vmia_isa_run *run, uint32_t number) {
    bool vm = number >= BRIDGE_HVC_VM;
    unsigned index = number - (vm ? BRIDGE_HVC_VM : BRIDGE_HVC_ENV);
    if (number < BRIDGE_HVC_ENV || index >= (vm ? JNI_VM_COUNT : JNI_ENV_COUNT)) return false;
    const BridgeDoor *door = vm ? &jni_vm_doors[index] : &jni_env_doors[index];
    if (!door->name || (vm ? !bridge.vm : !thread->env)) return false;

    ArmArguments from = arm_arguments(run);
    uint64_t values[8], java[JAVA_ARGUMENTS];
    unsigned count = 0;
    for (; door->arguments[count] && door->arguments[count] != '.' && door->arguments[count] != 'V'; ++count)
        values[count] = arm_argument(&from, door->arguments[count]);
    if (door->by_hand) {
        bridge_give_result(run, door->result, (BridgeResult){.general = by_hand(thread, vm, index, values)});
        return true;
    }
    // The object is the runtime's, not the one AArch64 code has.
    values[0] = vm ? (uintptr_t)bridge.vm : (uintptr_t)thread->env;
    const char *arguments = door->arguments;
    if (arguments[count]) {
        // Call...Method and its V form become the A form, one or two places further in the table.
        ArmArguments list = arguments[count] == 'V' ? arm_va_list(arm_argument(&from, 'p')) : from;
        index += arguments[count] == 'V' ? 1 : 2;
        take_java_arguments(thread, (void *)(uintptr_t)values[count - 1], &list, java);
        values[count++] = (uintptr_t)java;
        arguments = jni_env_doors[index].arguments;
    }
    uint64_t function = vm ? (*bridge.vm)[index] : env_function(thread, index);
    bridge_give_result(run, door->result, bridge_call_x86(function, arguments, values, count));
    return true;
}

// ---- The runtime calls AArch64 code ------------------------------------------------------------------------------

// The function cannot run on this thread: the caller gets an exception, and 0.
static void refuse(JniEnv env, const char *what) {
    bridge_log(BRIDGE_ERROR, "%s on a thread with no AArch64 side: only the main thread has one yet", what);
    const uint64_t find[] = {(uintptr_t)env, (uintptr_t) "java/lang/UnsatisfiedLinkError"};
    uint64_t class = bridge_call_x86((*env)[JNI_ENV_FindClass], "pp", find, 2).general;
    if (!class) return; // an exception is pending already
    const uint64_t throw[] = {(uintptr_t)env, class,
                              (uintptr_t) "vmia-bridge: AArch64 libraries run on the main thread only"};
    bridge_call_x86((*env)[JNI_ENV_ThrowNew], "ppp", throw, 3);
}

static uint64_t next_x86_argument(const EntryFrame *frame, const uint64_t **stack, unsigned *generals, unsigned *vectors,
                                  char letter) {
    if (letter == 'f' || letter == 'd') return *vectors < 8 ? frame->vector[(*vectors)++] : *(*stack)++;
    return *generals < 6 ? frame->general[(*generals)++] : *(*stack)++;
}

__attribute__((used)) void jni_enter(const Entry *entry, EntryFrame *frame, const uint64_t *stack) {
    ArmThread *thread = arm_thread();
    frame->result = frame->vector_result = 0;
    if (entry->kind == ENTRY_JNI_ONLOAD) {
        bridge.vm = (JniVm)(uintptr_t)frame->general[0];
        if (!thread) {
            bridge_log(BRIDGE_ERROR, "JNI_OnLoad on a thread with no AArch64 side");
            frame->result = (uint32_t)JNI_ERR;
            return;
        }
        frame->result = (uint32_t)arm_call6(thread, entry->function, (uintptr_t)jni_arm_vm(), frame->general[1], 0, 0, 0, 0);
        return;
    }
    JniEnv env = (JniEnv)(uintptr_t)frame->general[0];
    if (!thread) {
        refuse(env, "a native method");
        return;
    }
    // Arguments past the eighth of a class go to the stack, below what waits on it.
    unsigned count = (unsigned)strlen(entry->shorty) + 1, general = 0, vector = 0, words = 0;
    struct vmia_isa_run run;
    arm_prepare(thread, &run, entry->function);
    run.sp -= (count * sizeof(uint64_t) + 15) & ~(uint64_t)15;
    uint64_t *out = (uint64_t *)(uintptr_t)run.sp;
    unsigned generals = 0, vectors = 0;
    for (unsigned i = 0; i < count; ++i) {
        char letter = i < 2 ? 'p' : door_letter(entry->shorty[i - 1]); // JNIEnv *, the object or class, then the method's
        uint64_t value = next_x86_argument(frame, &stack, &generals, &vectors, letter);
        if (i == 0) value = (uintptr_t)&thread->arm_env;
        if (letter == 'f' || letter == 'd') {
            if (letter == 'f') value = (uint32_t)value;
            if (vector < 8) memcpy(run.v[vector++], &value, sizeof(value));
            else out[words++] = value;
        } else if (general < 8) {
            run.x[general++] = value;
        } else {
            out[words++] = value;
        }
    }
    thread->env = env; // a thread's is one for as long as it is attached
    arm_call(thread, &run);
    char letter = door_letter(entry->shorty[0]);
    if (letter == 'f' || letter == 'd') memcpy(&frame->vector_result, run.v[0], letter == 'f' ? 4 : 8);
    else if (letter != 'v') frame->result = extend(letter, run.x[0]);
}

// ---- The tables ----------------------------------------------------------------------------------------------------

void jni_init(void) {
    for (unsigned i = 0; i < JNI_ENV_COUNT; ++i)
        if (jni_env_doors[i].name) bridge.env_functions[i] = bridge.host.env_stubs + 8 * i;
    for (unsigned i = 0; i < JNI_VM_COUNT; ++i)
        if (jni_vm_doors[i].name) bridge.vm_functions[i] = bridge.host.vm_stubs + 8 * i;
    bridge.main.arm_env.functions = bridge.env_functions;
    bridge.arm_vm.functions = bridge.vm_functions;
}

JniVm jni_arm_vm(void) { return (JniVm)(uintptr_t)&bridge.arm_vm; }
