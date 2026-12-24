// The native bridge without Android (runtime/refactor/60-native-bridge.md, section 12, step 1): this
// x86-64 program plays the runtime. It loads libvmia_bridge.so as Android's libnativebridge does
// and calls it through NativeBridgeItf, with a JNIEnv and a JavaVM of its own; the AArch64 half
// (isa_bridge_arm.c) is a static program with a C library that is not this one's.
//
//   isa_bridge DIRECTORY             DIRECTORY holds what tools/build_guest_bridge.sh makes, with
//                                    arm64/vmia_bridge_arm the test's
//   isa_bridge DIRECTORY arm-exit    the AArch64 side ends the process, with status 3
//   isa_bridge DIRECTORY fails       the AArch64 side does not start
//
// Without --isa there is no device: the bridge says it is not compatible and the program exits 0.
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/time.h>
#include <unistd.h>

#include "isa_bridge.h"

typedef struct {
    const char *name;
    char result;
    const char *arguments;
    int by_hand;
} BridgeDoor;
#include "gen/jni_table.inc"

#define CHECK(condition)                                                                                      \
    do {                                                                                                      \
        if (!(condition)) {                                                                                   \
            fprintf(stderr, "isa_bridge: %s:%d: %s (errno %d)\n", __func__, __LINE__, #condition, errno);     \
            _exit(1);                                                                                         \
        }                                                                                                     \
    } while (0)

// ---- libnativebridge's interface, version 5 --------------------------------------------------------------------

typedef struct {
    const char *(*shorty)(Env env, void *method);
    uint32_t (*count)(Env env, Object class);
    uint32_t (*methods)(Env env, Object class, NativeMethod *methods, uint32_t count);
} Runtime;
typedef struct {
    const char *os_arch, *cpu_abi, *cpu_abi2, **abis;
    int32_t abi_count;
} Values;
typedef bool (*Handler)(int, siginfo_t *, void *);
typedef struct {
    uint32_t version;
    bool (*initialize)(const Runtime *, const char *, const char *);
    void *(*loadLibrary)(const char *, int);
    void *(*getTrampoline)(void *, const char *, const char *, uint32_t);
    bool (*isSupported)(const char *);
    const Values *(*getAppEnv)(const char *);
    bool (*isCompatibleWith)(uint32_t);
    Handler (*getSignalHandler)(int);
    int (*unloadLibrary)(void *);
    const char *(*getError)(void);
    bool (*isPathSupported)(const char *);
    bool (*initAnonymousNamespace)(const char *, const char *);
    void *(*createNamespace)(const char *, const char *, const char *, uint64_t, const char *, void *);
    bool (*linkNamespaces)(void *, void *, const char *);
    void *(*loadLibraryExt)(const char *, int, void *);
    void *(*getVendorNamespace)(void);
    void *(*getExportedNamespace)(const char *);
} NativeBridge;
static const NativeBridge *bridge;
static void *library;

static void *trampoline(const char *name, const char *shorty) {
    void *entry = bridge->getTrampoline(library, name, shorty, shorty ? (uint32_t)strlen(shorty) : 0);
    CHECK(entry);
    return entry;
}
#define NATIVE(name, shorty, result, ...) ((result(*)(Env, Object, ##__VA_ARGS__))trampoline(name, shorty))

// ---- The fake runtime ---------------------------------------------------------------------------------------------

static Object const self = (Object)0x5e1f;
static void *env_table[JNI_ENV_COUNT], *vm_table[JNI_VM_COUNT];
static Table env_functions = env_table, vm_functions = vm_table;
static Env const env = &env_functions;
static Vm const vm = &vm_functions;

static const char *const shorties[METHOD_COUNT] = {
    [METHOD_MIX] = MIX_SHORTY, [METHOD_DOWN] = "II",  [METHOD_FLOAT] = "FIF", [METHOD_DOUBLE] = "DDI",
    [METHOD_NARROW] = "BBZ",   [METHOD_VOID] = "V", [METHOD_OBJECT] = "LL"};
static const char *method_shorty(Env from, void *method) {
    CHECK(from == env && (uintptr_t)method > 0 && (uintptr_t)method < METHOD_COUNT);
    return shorties[(uintptr_t)method];
}

static int voids, depth, deepest;
static int64_t call_mix(Env from, Object object, void *method, const Value *values) {
    CHECK(from == env && object == self && method == (void *)METHOD_MIX);
    return mix_values(values);
}
static int64_t call_nonvirtual_mix(Env from, Object object, Object class, void *method, const Value *values) {
    CHECK(class == self);
    return call_mix(from, object, method, values);
}
static Object new_object(Env from, Object class, void *method, const Value *values) {
    return (Object)(intptr_t)call_mix(from, class, method, values);
}
// A Java method whose body calls the native method that called it.
static int32_t call_int(Env from, Object object, void *method, const Value *values) {
    CHECK(from == env && object == self && method == (void *)METHOD_DOWN);
    if (++depth > deepest) deepest = depth;
    int32_t result = NATIVE("nest", "II", int32_t, int32_t)(env, object, values[0].i);
    --depth;
    return result;
}
static float call_float(Env from, Object object, void *method, const Value *values) {
    CHECK(from == env && object == self && method == (void *)METHOD_FLOAT);
    return (float)values[0].i + values[1].f;
}
static double call_double(Env from, Object object, void *method, const Value *values) {
    CHECK(from == env && object == self && method == (void *)METHOD_DOUBLE);
    return values[0].d * values[1].i;
}
static int8_t call_byte(Env from, Object object, void *method, const Value *values) {
    CHECK(from == env && object == self && method == (void *)METHOD_NARROW && values[1].z == 1);
    return values[0].b;
}
static void call_void(Env from, Object object, void *method, const Value *values) {
    (void)values;
    CHECK(from == env && object == self && method == (void *)METHOD_VOID);
    ++voids;
}
static Object call_object(Env from, Object object, void *method, const Value *values) {
    CHECK(from == env && object == self && method == (void *)METHOD_OBJECT);
    return values[0].l;
}
static Object find_class(Env from, const char *name) {
    CHECK(from == env);
    return !strcmp(name, "test/Class") ? (Object)0xc1a5 : !strcmp(name, "java/lang/UnsatisfiedLinkError") ? (Object)0xe44 : NULL;
}
static int thrown;
static int32_t throw_new(Env from, Object class, const char *message) {
    CHECK(from == env && class == (Object)0xe44 && strstr(message, "main thread"));
    ++thrown;
    return 0;
}
enum { MANY = 600 };
static void *registered[4], *many[MANY];
static int32_t register_natives(Env from, Object class, const NativeMethod *methods, int32_t count) {
    CHECK(from == env && class == (Object)0xc1a5 && (count == 3 || count == MANY));
    for (int32_t i = 0; i < count; ++i) (count == 3 ? registered : many)[i] = methods[i].function;
    return 0;
}
static int32_t get_java_vm(Env from, Vm *out) {
    CHECK(from == env);
    *out = vm;
    return 0;
}
static int32_t vm_get_env(Vm from, Env *out, int32_t version) {
    CHECK(from == vm && version == 0x10006);
    *out = env;
    return 0;
}
static int32_t vm_attach(Vm from, Env *out, void *arguments) {
    CHECK(from == vm && !arguments);
    *out = env;
    return 0;
}

// Any other function of the tables: it records its number and the registers it was called with.
typedef struct {
    uint64_t general[6], vector[8], stack, number;
} Record;
static Record record;
__attribute__((used)) static void take_record(const Record *from) { record = *from; }
__asm__(".text\n.balign 16\n"
        "recorders:\n"
        ".set number, 0\n"
        ".rept 256\n"
        "    movl $number, %eax\n"
        "    jmp recorder\n"
        "    .balign 16\n"
        "    .set number, number + 1\n"
        ".endr\n"
        "recorder:\n"
        "    movq 8(%rsp), %r11\n"
        "    subq $136, %rsp\n"
        "    movq %rdi, 0(%rsp)\n"
        "    movq %rsi, 8(%rsp)\n"
        "    movq %rdx, 16(%rsp)\n"
        "    movq %rcx, 24(%rsp)\n"
        "    movq %r8, 32(%rsp)\n"
        "    movq %r9, 40(%rsp)\n"
        "    movsd %xmm0, 48(%rsp)\n"
        "    movsd %xmm1, 56(%rsp)\n"
        "    movsd %xmm2, 64(%rsp)\n"
        "    movsd %xmm3, 72(%rsp)\n"
        "    movsd %xmm4, 80(%rsp)\n"
        "    movsd %xmm5, 88(%rsp)\n"
        "    movsd %xmm6, 96(%rsp)\n"
        "    movsd %xmm7, 104(%rsp)\n"
        "    movq %r11, 112(%rsp)\n"
        "    movl %eax, %eax\n"
        "    movq %rax, 120(%rsp)\n"
        "    movq %rsp, %rdi\n"
        "    call take_record\n"
        "    movabsq $0x8899aabbccddeeff, %rax\n"
        "    movq %rax, %xmm0\n"
        "    addq $136, %rsp\n"
        "    ret\n");
extern const char recorders[];

static void make_tables(void) {
    for (int i = 0; i < JNI_ENV_COUNT; ++i) env_table[i] = jni_env_doors[i].name ? (void *)(uintptr_t)(recorders + 16 * i) : NULL;
#define SET(name, function) env_table[JNI_ENV_##name] = (void *)(function)
    SET(CallLongMethodA, call_mix);
    SET(CallStaticLongMethodA, call_mix);
    SET(CallNonvirtualLongMethodA, call_nonvirtual_mix);
    SET(NewObjectA, new_object);
    SET(CallIntMethodA, call_int);
    SET(CallFloatMethodA, call_float);
    SET(CallDoubleMethodA, call_double);
    SET(CallByteMethodA, call_byte);
    SET(CallVoidMethodA, call_void);
    SET(CallObjectMethodA, call_object);
    SET(FindClass, find_class);
    SET(ThrowNew, throw_new);
    SET(RegisterNatives, register_natives);
    SET(GetJavaVM, get_java_vm);
    vm_table[JNI_VM_GetEnv] = (void *)vm_get_env;
    vm_table[JNI_VM_AttachCurrentThread] = (void *)vm_attach;
}

// ---- The checks -----------------------------------------------------------------------------------------------------

static int descriptors(void) {
    DIR *directory = opendir("/proc/self/fd");
    CHECK(directory);
    int count = 0;
    while (readdir(directory)) ++count;
    closedir(directory);
    return count;
}

static void test_interface(const char *directory) {
    char path[512];
    snprintf(path, sizeof(path), "%s/arm64/vmia_bridge_arm", directory);
    CHECK(bridge->isSupported(path) && !bridge->isSupported("/proc/self/exe") && !bridge->isSupported("/no/such.so"));
    CHECK(bridge->isSupported("/data/app/x-1/base.apk!/lib/arm64-v8a/libx.so"));
    CHECK(!bridge->isSupported("/data/app/x-1/base.apk!/lib/x86_64/libx.so"));
    snprintf(path, sizeof(path), "%s:%s/libraries", directory, directory); // the x86-64 one, then an AArch64 one
    CHECK(bridge->isPathSupported(path) && !bridge->isPathSupported(directory) && !bridge->isPathSupported(""));
    CHECK(bridge->isPathSupported("/none:/data/app/x-1/base.apk!/lib/arm64-v8a"));
    const Values *values = bridge->getAppEnv("arm64");
    CHECK(values && !strcmp(values->os_arch, "aarch64") && !strcmp(values->cpu_abi, "arm64-v8a") && values->abi_count == 1);
    CHECK(!bridge->isCompatibleWith(6) && bridge->isCompatibleWith(5) && !bridge->getVendorNamespace());
    // The linker's functions, through the bridge.
    void *namespace = bridge->createNamespace("app", NULL, "/a:/b", 3, "/data", NULL);
    CHECK(namespace && bridge->linkNamespaces(namespace, NULL, "libc.so:libm.so") && !bridge->linkNamespaces(NULL, NULL, ""));
    CHECK(bridge->getExportedNamespace("default") == namespace && !bridge->getExportedNamespace("sphal"));
    CHECK(bridge->initAnonymousNamespace("libc.so", NULL));
    CHECK(!bridge->loadLibrary("libnone.so", RTLD_NOW) &&
          !strcmp(bridge->getError(), "no such library, says the AArch64 linker"));
    library = bridge->loadLibraryExt("libtest.so", RTLD_NOW, namespace);
    CHECK(library && library == bridge->loadLibrary("libtest.so", RTLD_LAZY) && !bridge->getError());
    CHECK(!bridge->getTrampoline(library, "none", "V", 1) &&
          !strcmp(bridge->getError(), "no such symbol, says the AArch64 linker"));
    CHECK(trampoline("mix", MIX_SHORTY) == trampoline("mix", MIX_SHORTY)); // one entry for one method
    CHECK(bridge->unloadLibrary(library) == 0);
}

static void test_load(void) {
    int32_t (*on_load)(Vm, void *) = (int32_t(*)(Vm, void *))trampoline("JNI_OnLoad", NULL);
    CHECK(on_load(vm, NULL) == 0x10006);
    // The methods it registered, by the entries the runtime was given.
    int32_t (*nest)(Env, Object, int32_t) = (int32_t(*)(Env, Object, int32_t))registered[0];
    CHECK(nest(env, self, 0) == 0);
    CHECK(((int32_t(*)(Env, Object))registered[1])(env, self) == 7 && registered[2]);
    for (int i = 0; i < MANY; ++i) CHECK(((int32_t(*)(Env, Object))many[i])(env, self) == 7);
}

static void test_natives(void) {
    int64_t got = NATIVE("mix", MIX_SHORTY, int64_t, MIX_PARAMETERS)(env, self, MIX_VALUES);
    CHECK(got == mix(MIX_VALUES));
    CHECK(NATIVE("z", "ZI", uint32_t, int32_t)(env, self, 0x100) == 1); // extended to 32 bits
    CHECK(NATIVE("b", "BI", uint32_t, int32_t)(env, self, 0x1ff) == 0xffffffff);
    CHECK(NATIVE("c", "CI", uint32_t, int32_t)(env, self, -2) == 0xfffe);
    CHECK(NATIVE("s", "SI", uint32_t, int32_t)(env, self, 0x18000) == 0xffff8000);
    CHECK(NATIVE("f", "FFD", float, float, double)(env, self, 1.5f, 2.5) == 3.75f);
    CHECK(NATIVE("d", "DFD", double, float, double)(env, self, 0.5f, 1e200) == 2e200);
    CHECK(NATIVE("calls", "I", int32_t)(env, self) == 11 && voids == 1);
    // x86-64 calls AArch64 calls x86-64 ..., 40 deep.
    CHECK(NATIVE("nest", "II", int32_t, int32_t)(env, self, 40) == 40 * 41 / 2 && deepest == 40 && depth == 0);
    CHECK(NATIVE("library", "I", int32_t)(env, self) == 0);
}

// Every function of JNIEnv the bridge passes on by its signature alone: the right one is called, with
// its arguments in x86-64's registers, narrow ones extended, and its result comes back.
static void test_slots(void) {
    void (*slot)(Env, Object, int32_t, int64_t) = NATIVE("slot", "VIJ", void, int32_t, int64_t);
    int tried = 0;
    for (int i = 0; i < JNI_ENV_COUNT; ++i) {
        const BridgeDoor *door = &jni_env_doors[i];
        if (!door->name || env_table[i] != (void *)(uintptr_t)(recorders + 16 * i) || strpbrk(door->arguments, ".V")) continue;
        SlotCall call;
        for (int r = 0; r < 8; ++r) {
            call.x[r] = 0xf1f2f3f4f5f6f780ull + (uint64_t)(r * 0x0101010101010101);
            call.v[r] = 0x4142434445464748ull + (uint64_t)r;
        }
        memset(&record, 0, sizeof(record));
        slot(env, self, i, (int64_t)(intptr_t)&call);
        CHECK(record.number == (uint64_t)i && record.general[0] == (uintptr_t)env);
        int general = 1, vector = 0;
        for (const char *letter = door->arguments + 1; *letter; ++letter) {
            uint64_t want = call.x[general];
            switch (*letter) {
            case 'f': CHECK((uint32_t)record.vector[vector] == (uint32_t)call.v[vector]); ++vector; continue;
            case 'd': CHECK(record.vector[vector] == call.v[vector]); ++vector; continue;
            case 'z': want = (uint8_t)want; break;
            case 'b': want = (uint32_t)(int8_t)want; break;
            case 'c': want = (uint16_t)want; break;
            case 's': want = (uint32_t)(int16_t)want; break;
            case 'i': want = (uint32_t)want; break;
            default: break;
            }
            CHECK(record.general[general] == want);
            ++general;
        }
        const uint64_t raw = 0x8899aabbccddeeff;
        switch (door->result) {
        case 'v': break;
        case 'f': CHECK(call.vector_result == (uint32_t)raw); break;
        case 'd': CHECK(call.vector_result == raw); break;
        case 'z': CHECK(call.result == 0xff); break;
        case 'b': CHECK(call.result == 0xffffffff); break;
        case 'c': CHECK(call.result == 0xeeff); break;
        case 's': CHECK(call.result == 0xffffeeff); break;
        case 'i': CHECK(call.result == 0xccddeeff); break;
        default: CHECK(call.result == raw); break;
        }
        ++tried;
    }
    printf("isa_bridge: %d functions of JNIEnv\n", tried);
}

static void test_system(void) {
    int32_t failed = NATIVE("system", "I", int32_t)(env, self);
    if (failed) fprintf(stderr, "isa_bridge: the AArch64 side's step %d failed\n", (int)failed);
    CHECK(!failed);
    // What it set is the process's.
    sigset_t set;
    CHECK(sigprocmask(SIG_BLOCK, NULL, &set) == 0 && sigismember(&set, SIGUSR2) == 1);
    CHECK(raise(SIGUSR1) == 0); // ignored
    char name[17] = "";
    CHECK(prctl(PR_GET_NAME, name) == 0 && !strcmp(name, "named-by-arm"));
}

static volatile int flag;
static volatile sig_atomic_t alarms;
static void on_alarm(int signal) {
    (void)signal;
    // A handler may call native methods too, below the one it interrupted.
    CHECK(NATIVE("nest", "II", int32_t, int32_t)(env, self, 3) == 6);
    if (++alarms == 5) flag = 1;
}
static void test_signal(void) {
    int32_t (*spin)(Env, Object, int64_t) = NATIVE("spin", "IJ", int32_t, int64_t);
    signal(SIGALRM, on_alarm);
    struct itimerval timer = {.it_interval = {.tv_usec = 10000}, .it_value = {.tv_usec = 10000}}, none = {0};
    CHECK(setitimer(ITIMER_REAL, &timer, NULL) == 0);
    CHECK(spin(env, self, (int64_t)(intptr_t)&flag) == 1);
    CHECK(setitimer(ITIMER_REAL, &none, NULL) == 0 && alarms >= 5);
}

// AArch64 code faults: the bridge's handler, which the runtime runs first, says where, and leaves the
// signal to the next one; that mends the fault, and the code goes on.
static int32_t *guarded;
static volatile sig_atomic_t segments;
static void on_segment(int number, siginfo_t *info, void *context) {
    Handler handler = bridge->getSignalHandler(number);
    CHECK(handler && !handler(number, info, context) && info->si_addr == guarded);
    ++segments;
    CHECK(mprotect(guarded, 4096, PROT_READ) == 0);
}
static void test_fault(void) {
    guarded = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(guarded != MAP_FAILED);
    *guarded = 4711;
    CHECK(mprotect(guarded, 4096, PROT_NONE) == 0);
    struct sigaction action = {.sa_sigaction = on_segment, .sa_flags = SA_SIGINFO};
    CHECK(sigaction(SIGSEGV, &action, NULL) == 0);
    CHECK(NATIVE("load", "IJ", int32_t, int64_t)(env, self, (int64_t)(intptr_t)guarded) == 4711 && segments == 1);
    CHECK(signal(SIGSEGV, SIG_DFL) != SIG_ERR && !bridge->getSignalHandler(SIGUSR1));
}

// A thread with no AArch64 side: a native method throws, a library is not loaded.
static void *other_thread(void *method) {
    CHECK(((int32_t(*)(Env, Object, int32_t))method)(env, self, 1) == 0 && thrown == 1);
    CHECK(!bridge->loadLibrary("libtest.so", RTLD_NOW) && strstr(bridge->getError(), "main thread only"));
    CHECK(!bridge->getTrampoline(library, "nest", "II", 2));
    return NULL;
}
static void test_thread(void) {
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, other_thread, trampoline("nest", "II")) == 0 && pthread_join(thread, NULL) == 0);
    CHECK(NATIVE("nest", "II", int32_t, int32_t)(env, self, 1) == 1);
}

static void at_exit(void) { write(1, "isa_bridge: exit handler\n", 25); }

int main(int argc, char **argv) {
    CHECK(argc >= 2);
    char path[512];
    snprintf(path, sizeof(path), "%s/libvmia_bridge.so", argv[1]);
    void *loaded = dlopen(path, RTLD_LAZY);
    if (!loaded) fprintf(stderr, "isa_bridge: %s\n", dlerror());
    CHECK(loaded && (bridge = dlsym(loaded, "NativeBridgeItf")) && bridge->version == 5);
    int before = descriptors();
    if (!bridge->isCompatibleWith(3)) {
        printf("isa_bridge: the bridge says it cannot run here\n");
        return 0;
    }
    CHECK(descriptors() == before); // a zygote may not hold a descriptor of the bridge's
    make_tables();
    static const Runtime runtime = {.shorty = method_shorty};
    CHECK(setenv("ISA_BRIDGE_VARIABLE", "seen", 1) == 0 && setenv("LD_LIBRARY_PATH", "/not/for/arm", 1) == 0);
    const char *mode = argc > 2 ? argv[2] : "";
    if (!strcmp(mode, "fails")) {
        CHECK(setenv("ISA_BRIDGE_ARM_FAILS", "1", 1) == 0 && !bridge->initialize(&runtime, "/data", "arm64"));
        CHECK(!bridge->loadLibrary("libtest.so", RTLD_NOW));
        printf("isa_bridge: the bridge did not start\n");
        return 0;
    }
    CHECK(!bridge->initialize(&runtime, "/data", "mips") && bridge->initialize(&runtime, "/data", "arm64"));
    CHECK(atexit(at_exit) == 0);
    test_interface(argv[1]);
    test_load();
    test_natives();
    test_slots();
    test_system();
    test_signal();
    test_fault();
    test_thread();
    if (!strcmp(mode, "arm-exit")) NATIVE("exit", "VI", void, int32_t)(env, self, 3);
    printf("isa_bridge: ok\n");
    return 0;
}
