// The AArch64 half of the native bridge's test (isa_bridge.c): "libraries" full of native methods,
// linked with the bridge's own AArch64 program (runtime/guest/bridge/arm_host.c) and musl into one
// static position-independent program, which stands in for a dynamic linker and its C library.
// So what the bridge starts here is a second C library in a live process; what is particular to
// Android's is run on Android only (tests/android/run_bridge.sh).
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>

#include "isa_bridge.h"

#define JNI(env, name, result, ...) ((result(*)(Env, ##__VA_ARGS__))(*(env))[JNI_ENV_##name])

static __thread int tls_word = 41;
static int constructed;

__attribute__((constructor)) static void construct(void) {
    if (getenv("ISA_BRIDGE_ARM_FAILS")) _exit(9);
    ++constructed;
}

static void at_exit(void) {
    printf("arm: exit handler, tls %d", tls_word); // no newline: the C library's exit flushes it
}

// ---- Native methods --------------------------------------------------------------------------------------

static int64_t native_mix(Env env, Object self, MIX_PARAMETERS) {
    return self == (Object)0x5e1f && env ? mix(MIX_NAMES) : 0;
}
// Narrow results, with bits above them that the caller must not see.
static uint8_t native_z(Env env, Object self, int32_t i) { return (void)env, (void)self, (uint8_t)(i != 0); }
static int8_t native_b(Env env, Object self, int32_t i) { return (void)env, (void)self, (int8_t)i; }
static uint16_t native_c(Env env, Object self, int32_t i) { return (void)env, (void)self, (uint16_t)i; }
static int16_t native_s(Env env, Object self, int32_t i) { return (void)env, (void)self, (int16_t)i; }
static float native_f(Env env, Object self, float a, double b) { return (void)env, (void)self, a * (float)b; }
static double native_d(Env env, Object self, float a, double b) { return (void)env, (void)self, b / (double)a; }

// Calls Down back through the runtime until n is 0: x86-64, AArch64, x86-64, AArch64, ...
static int32_t native_nest(Env env, Object self, int32_t n) {
    char text[32]; // on this stack, over the calls below
    snprintf(text, sizeof(text), "level %d", (int)n);
    int32_t below = n ? JNI(env, CallIntMethod, int32_t, Object, void *, ...)(env, self, (void *)METHOD_DOWN, n - 1) : 0;
    char again[32];
    snprintf(again, sizeof(again), "level %d", (int)n);
    return strcmp(text, again) ? -1 : below + n;
}

static int64_t call_v(Env env, Object object, void *method, ...) {
    va_list list;
    va_start(list, method);
    int64_t value = JNI(env, CallLongMethodV, int64_t, Object, void *, va_list)(env, object, method, list);
    va_end(list);
    return value;
}
// A va_list whose registers are partly used already.
static int64_t call_v_late(Env env, int skip, double also, ...) {
    va_list list;
    va_start(list, also);
    Object object = va_arg(list, Object);
    void *method = va_arg(list, void *);
    if (va_arg(list, double) != also) return -1;
    int64_t value = JNI(env, CallStaticLongMethodV, int64_t, Object, void *, va_list)(env, object, method, list);
    va_end(list);
    return value + skip;
}

// Every way to call a method with arguments. Returns how many gave what the runtime computes.
static int32_t native_calls(Env env, Object self) {
    int64_t want = mix(MIX_VALUES);
    void *m = (void *)METHOD_MIX;
    int32_t good = 0;
    good += JNI(env, CallLongMethod, int64_t, Object, void *, ...)(env, self, m, MIX_VALUES) == want;
    good += JNI(env, CallStaticLongMethod, int64_t, Object, void *, ...)(env, self, m, MIX_VALUES) == want;
    good += JNI(env, CallNonvirtualLongMethod, int64_t, Object, Object, void *, ...)(env, self, self, m, MIX_VALUES) == want;
    good += (int64_t)(intptr_t)JNI(env, NewObject, Object, Object, void *, ...)(env, self, m, MIX_VALUES) == want;
    good += call_v(env, self, m, MIX_VALUES) == want;
    good += call_v_late(env, 3, 9.5, self, m, 9.5, MIX_VALUES) == want + 3;
    const Value values[] = {{.i = 12}, {.f = 0.75f}};
    good += JNI(env, CallFloatMethodA, float, Object, void *, const Value *)(env, self, (void *)METHOD_FLOAT, values) == 12.75f;
    good += JNI(env, CallFloatMethod, float, Object, void *, ...)(env, self, (void *)METHOD_FLOAT, 12, 0.75f) == 12.75f;
    good += JNI(env, CallDoubleMethod, double, Object, void *, ...)(env, self, (void *)METHOD_DOUBLE, 1e10, 3) == 3e10;
    good += JNI(env, CallByteMethod, int8_t, Object, void *, ...)(env, self, (void *)METHOD_NARROW, (int8_t)-7, 1) == -7;
    JNI(env, CallVoidMethod, void, Object, void *, ...)(env, self, (void *)METHOD_VOID);
    good += JNI(env, CallObjectMethod, Object, Object, void *, ...)(env, self, (void *)METHOD_OBJECT, self) == self;
    return good;
}

// One function of the table, with these registers; what it returned in x0 and d0.
__asm__(".text\n.balign 4\n.globl call_slot\n.type call_slot,%function\n"
        "call_slot:\n" // (function, SlotCall *)
        "    stp x29, x30, [sp, #-32]!\n"
        "    mov x29, sp\n"
        "    str x1, [sp, #16]\n"
        "    mov x16, x0\n"
        "    mov x17, x1\n"
        "    ldp d0, d1, [x17, #64]\n"
        "    ldp d2, d3, [x17, #80]\n"
        "    ldp d4, d5, [x17, #96]\n"
        "    ldp d6, d7, [x17, #112]\n"
        "    ldp x0, x1, [x17]\n"
        "    ldp x2, x3, [x17, #16]\n"
        "    ldp x4, x5, [x17, #32]\n"
        "    ldp x6, x7, [x17, #48]\n"
        "    blr x16\n"
        "    ldr x17, [sp, #16]\n"
        "    str x0, [x17, #128]\n"
        "    str d0, [x17, #136]\n"
        "    ldp x29, x30, [sp], #32\n"
        "    ret\n");
void call_slot(void *function, SlotCall *call);
static void native_slot(Env env, Object self, int32_t slot, int64_t call) {
    (void)self;
    SlotCall *c = (SlotCall *)(intptr_t)call;
    c->x[0] = (uint64_t)(uintptr_t)env;
    call_slot((*env)[slot], c);
}

static int compare_doubles(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// The C library this half has started: its heap, stdio, floating point, errno and thread state.
static int32_t native_library(Env env, Object self) {
    (void)env, (void)self;
    enum { COUNT = 2000 };
    double *numbers = malloc(COUNT * sizeof(*numbers));
    if (!numbers) return 1;
    for (int i = 0; i < COUNT; ++i) numbers[i] = (double)((i * 7919) % COUNT) / 8;
    qsort(numbers, COUNT, sizeof(*numbers), compare_doubles);
    for (int i = 0; i < COUNT; ++i)
        if (numbers[i] != (double)i / 8) return 2;
    free(numbers);
    char text[64];
    snprintf(text, sizeof(text), "%.3f %s %d", strtod("2.71828", NULL), "arm", constructed);
    if (strcmp(text, "2.718 arm 1")) return 3;
    errno = 0;
    if (close(-1) != -1 || errno != EBADF) return 4;
    if (++tls_word != 42) return 5;
    if (!getenv("ISA_BRIDGE_VARIABLE") || strcmp(getenv("ISA_BRIDGE_VARIABLE"), "seen") || getenv("LD_LIBRARY_PATH")) return 6;
    if (!(getauxval(AT_HWCAP) & HWCAP_ASIMD) || getauxval(AT_PAGESZ) != 4096 || strcmp((char *)getauxval(AT_PLATFORM), "aarch64"))
        return 7;
    void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED || munmap(page, 4096)) return 8;
    if (atexit(at_exit)) return 9;
    printf("arm: a second C library, on the main thread: %d\n", getpid() == gettid());
    fflush(stdout);
    return 0;
}

// The system calls the bridge answers (guest/bridge/arm.c).
static void never(int signal) { (void)signal; }
static void *thread(void *argument) { return argument; }
static int32_t native_system(Env env, Object self) {
    (void)env, (void)self;
    sigset_t set, old;
    sigemptyset(&set);
    sigaddset(&set, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &set, &old) || sigismember(&old, SIGUSR2)) return 1; // the x86-64 side looks
    if (signal(SIGUSR1, SIG_IGN) != SIG_DFL || signal(SIGUSR1, SIG_IGN) != SIG_IGN) return 2;
    // What later steps bring fails, and says so.
    if (signal(SIGHUP, never) != SIG_ERR || errno != ENOSYS) return 3;
    pthread_t id;
    if (pthread_create(&id, NULL, thread, NULL) != EAGAIN) return 4;
    if (fork() != -1 || errno != EAGAIN) return 5;
    stack_t stack = {.ss_sp = malloc(SIGSTKSZ), .ss_size = SIGSTKSZ}, was, is;
    if (sigaltstack(&stack, &was) || !(was.ss_flags & SS_DISABLE) || sigaltstack(NULL, &is) || is.ss_sp != stack.ss_sp) return 6;
    if (prctl(PR_SET_TAGGED_ADDR_CTRL, 1, 0, 0, 0) != -1 || errno != EINVAL) return 7;
    if (prctl(PR_SET_NAME, "named-by-arm", 0, 0, 0)) return 8;
    char *const arguments[] = {"none", NULL};
    if (execve("/no/such/program", arguments, arguments) != -1 || errno != ENOENT) return 9;
    return 0;
}

static int32_t native_spin(Env env, Object self, int64_t flag) {
    (void)env, (void)self;
    int32_t turns = 0;
    while (!*(const volatile int *)(intptr_t)flag) turns = 1;
    return turns;
}
static int32_t native_load(Env env, Object self, int64_t address) {
    (void)env, (void)self;
    return *(const volatile int32_t *)(intptr_t)address;
}
static int32_t native_seven(Env env, Object self) { return (void)env, (void)self, 7; }
static void native_exit(Env env, Object self, int32_t status) { (void)env, (void)self, exit(status); }

// ---- The library's own calls when it is loaded -----------------------------------------------------------------

enum { MANY = 600 }; // more entries than two of the bridge's pools hold
static int32_t on_load(Vm vm, void *reserved) {
    if (reserved) return -1;
    Env env = NULL, other = NULL;
    int32_t (*get_env)(Vm, Env *, int32_t) = (int32_t(*)(Vm, Env *, int32_t))(*vm)[JNI_VM_GetEnv];
    if (get_env(vm, &env, 0x10006) || !env) return -1;
    if (get_env(vm, &other, 0x30010000 /* JVMTI */) != -3) return -1;
    if (((int32_t(*)(Vm, Env *, void *))(*vm)[JNI_VM_AttachCurrentThread])(vm, &other, NULL) || other != env) return -1;
    Vm same = NULL;
    if (JNI(env, GetJavaVM, int32_t, Vm *)(env, &same) || same != vm) return -1;
    Object class = JNI(env, FindClass, Object, const char *)(env, "test/Class");
    static const NativeMethod methods[] = {
        {"registered", "(I[J[[Ljava/lang/String;Ltest/Class;)I", (void *)native_nest},
        {"fast", "!()I", (void *)native_seven},
        {"wrong", "none", (void *)native_seven}, // the runtime's to refuse, and to see as it is
    };
    if (JNI(env, RegisterNatives, int32_t, Object, const NativeMethod *, int32_t)(env, class, methods, 3)) return -1;
    // One function under MANY signatures: an entry for each.
    static char signatures[MANY][16];
    static NativeMethod many[MANY];
    for (int i = 0; i < MANY; ++i) {
        char *out = signatures[i];
        *out++ = '(';
        for (int bit = 0; bit < 10; ++bit) *out++ = i >> bit & 1 ? 'I' : 'J';
        strcpy(out, ")I");
        many[i] = (NativeMethod){"many", signatures[i], (void *)native_seven};
    }
    if (JNI(env, RegisterNatives, int32_t, Object, const NativeMethod *, int32_t)(env, class, many, MANY)) return -1;
    return 0x10006;
}

// ---- The dynamic linker's part ------------------------------------------------------------------------------------

static const struct {
    const char *name;
    void *function;
} symbols[] = {
    {"JNI_OnLoad", (void *)on_load},     {"mix", (void *)native_mix},       {"z", (void *)native_z},
    {"b", (void *)native_b},             {"c", (void *)native_c},           {"s", (void *)native_s},
    {"f", (void *)native_f},             {"d", (void *)native_d},           {"nest", (void *)native_nest},
    {"calls", (void *)native_calls},     {"slot", (void *)native_slot},     {"library", (void *)native_library},
    {"system", (void *)native_system},   {"spin", (void *)native_spin},     {"load", (void *)native_load},
    {"exit", (void *)native_exit},
};
static int handle, namespace;
static const char *error;

void *dlopen(const char *name, int flags) {
    (void)flags;
    if (name && !strcmp(name, "libtest.so")) return &handle;
    error = "no such library, says the AArch64 linker";
    return NULL;
}
void *dlsym(void *of, const char *name) {
    for (size_t i = 0; of == &handle && i < sizeof(symbols) / sizeof(symbols[0]); ++i)
        if (!strcmp(symbols[i].name, name)) return symbols[i].function;
    error = "no such symbol, says the AArch64 linker";
    return NULL;
}
int dlclose(void *of) { return of == &handle ? 0 : -1; }
char *dlerror(void) {
    const char *now = error;
    error = NULL;
    return (char *)(uintptr_t)now;
}
void *android_dlopen_ext(const char *name, int flags, const void *info) {
    if (!info) return dlopen(name, flags);
    uint64_t words[6];
    memcpy(words, info, sizeof(words));
    return words[0] == 0x200 && words[5] == (uintptr_t)&namespace ? dlopen(name, flags) : NULL;
}
void *android_create_namespace(const char *name, const char *ld_path, const char *path, uint64_t type, const char *permitted,
                               void *parent) {
    return !strcmp(name, "app") && !ld_path && !strcmp(path, "/a:/b") && type == 3 && !strcmp(permitted, "/data") && !parent
               ? &namespace : NULL;
}
_Bool android_link_namespaces(void *from, void *to, const char *libraries) {
    return from == &namespace && !to && !strcmp(libraries, "libc.so:libm.so");
}
_Bool android_init_anonymous_namespace(const char *libraries, const char *path) { return !strcmp(libraries, "libc.so") && !path; }
void *android_get_exported_namespace(const char *name) { return strcmp(name, "default") ? NULL : &namespace; }
