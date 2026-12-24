#ifndef ELF_RUNTIME_GUEST_BRIDGE_BRIDGE_H
#define ELF_RUNTIME_GUEST_BRIDGE_BRIDGE_H

// The x86-64 half of the native bridge, libvmia_bridge.so (refactor/60-native-bridge.md): Android's
// runtime loads it for apps whose JNI libraries are AArch64 only, and it runs those libraries on
// the process's own threads through /dev/vmia-isa.
//
//   bridge.c  NativeBridgeItf, the interface Android's libnativebridge calls
//   load.c    the AArch64 half's start: its first ELF object and its initial stack
//   arm.c     the device; a thread's AArch64 side; calls into AArch64 code, and the system calls
//             of that code the bridge answers
//   entry.c   addresses x86-64 code calls that lead to AArch64 functions
//   jni.c     both directions of JNI
//
// It is linked against the names of the C library alone (api/libc.txt), so no structure whose
// layout is a C library's own appears here, and system calls are made directly.

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bridge_wire.h"
#include "core/fs/isa_abi.h"
#include "guest/gles/sys_linux.h"

// ---- The C library's (api/libc.txt) --------------------------------------------------------------

extern char **environ;
int __cxa_atexit(void (*function)(void *), void *argument, void *library);
void *calloc(size_t count, size_t size);
_Noreturn void exit(int status);
void free(void *memory);
void *malloc(size_t size);
int memcmp(const void *a, const void *b, size_t size);
void *memcpy(void *restrict to, const void *restrict from, size_t size);
void *memset(void *to, int value, size_t size);
void *pthread_getspecific(unsigned key);
int pthread_key_create(unsigned *key, void (*destructor)(void *));
int pthread_setspecific(unsigned key, const void *value);
void (*signal(int number, void (*handler)(int)))(int);
int sigprocmask(int how, const void *set, void *old);
int strcmp(const char *a, const char *b);
size_t strlen(const char *text);
int vsnprintf(char *restrict to, size_t size, const char *restrict format, va_list arguments);
typedef struct {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} Dl_info;
int dladdr(const void *address, Dl_info *info);
void *dlopen(const char *name, int flags);
void *dlsym(void *restrict handle, const char *restrict name);

// ---- JNI's types, as much of them as is used ------------------------------------------------------

typedef const uint64_t *const *JniEnv;  // JNIEnv *: it points at the address of its function table
typedef const uint64_t *const *JniVm;   // JavaVM *

typedef struct {
    const char *name, *signature;
    void *function;
} JniNativeMethod;

// Android's callbacks for a bridge (libnativebridge's NativeBridgeRuntimeCallbacks).
typedef struct {
    const char *(*method_shorty)(JniEnv env, void *method);
    uint32_t (*native_method_count)(JniEnv env, void *class);
    uint32_t (*native_methods)(JniEnv env, void *class, JniNativeMethod *methods, uint32_t count);
} BridgeRuntime;

// ---- A thread's AArch64 side (arm.c) ---------------------------------------------------------------

// One for each thread that has AArch64 thread state (a stack and a TPIDR_EL0 its C library set up).
typedef struct {
    uint64_t sp;        // where the next call's stack begins: below what waits on it
    uint64_t tpidr_el0; // and the rest of what lasts between calls
    uint32_t fpcr, fpsr;
    struct vmia_isa_run *running; // the innermost call's state
    uint64_t alternate_stack[3]; // sigaltstack's stack_t as the AArch64 side set it
    uint64_t clear_tid;          // set_tid_address's
    JniEnv env;                  // the runtime's JNIEnv of the thread, NULL until it is known
    struct {
        const uint64_t *functions;
    } arm_env; // the JNIEnv AArch64 code sees: it points at the functions that are doors
} ArmThread;

typedef struct {
    int device;                    // /dev/vmia-isa, -1 before arm_start
    struct vmia_isa_info info;
    char directory[256];           // where the AArch64 half is: "arm64" beside the library itself
    struct bridge_host host;       // the AArch64 half's functions (host.version 0: not started)
    ArmThread main;                // the thread that called initialize
    struct vmia_isa_run parked;    // the AArch64 half's main, where it waits for the end
    bool ending;                   // the AArch64 side's exit handlers have run, or are running
    const BridgeRuntime *runtime;
    JniVm vm;                      // the runtime's JavaVM, NULL until it is known
    uint64_t env_functions[256], vm_functions[8]; // the tables of the doors' addresses
    struct {
        const uint64_t *functions;
    } arm_vm; // the JavaVM AArch64 code sees
} Bridge;
extern Bridge bridge;

// Android's log priorities.
enum { BRIDGE_INFO = 4, BRIDGE_WARN = 5, BRIDGE_ERROR = 6 };
// To Android's log, or to stderr where there is none.
__attribute__((format(printf, 2, 3))) void bridge_log(int priority, const char *format, ...);
_Noreturn __attribute__((format(printf, 1, 2))) void bridge_die(const char *format, ...);

// Whether this kernel has the device, and it runs AArch64 code. Nothing stays open: the zygote asks,
// which may hold no descriptor it does not know when it forks.
bool bridge_available(void);
// The calling thread's AArch64 side, or NULL.
ArmThread *arm_thread(void);
// Starts the AArch64 half on the calling thread, which becomes its main thread. false when it cannot.
bool arm_start(void);

// Runs `run` until its code does hvc #`until` (whose x0 is returned), answering the system calls
// and the doors it leaves for meanwhile.
uint64_t arm_run(ArmThread *thread, struct vmia_isa_run *run, uint32_t until);
// A call to come: every register but the arguments'. Arguments past the registers are pushed by the
// caller at run->sp, which it lowers (16-byte aligned).
void arm_prepare(const ArmThread *thread, struct vmia_isa_run *run, uint64_t function);
uint64_t arm_call(ArmThread *thread, struct vmia_isa_run *run);
// A function of up to 6 integer arguments.
uint64_t arm_call6(ArmThread *thread, uint64_t function, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                   uint64_t f);
// The handler Android's runtime runs before any other when a thread faults: it writes where the
// AArch64 code was, when that is what faulted, and leaves the signal to the next.
bool arm_report_fault(int signal, void *info, void *context);

// load.c. The state in which the AArch64 half's first program starts, on a stack of its own. false
// when it cannot; the log says why.
bool arm_load(struct vmia_isa_run *run);

// ---- Doors: AArch64 code's calls of x86-64 functions ------------------------------------------------

// One function: its name, and its signature in the letters of api/jni.txt.
typedef struct {
    const char *name;
    char result;
    const char *arguments;
    int by_hand;
} BridgeDoor;

// Where a call's arguments are, by the AArch64 procedure call standard: the registers left, then
// the stack. A va_list is the same thing with other addresses.
typedef struct {
    const uint64_t *general; // the next of the registers x0..x7
    int general_left;
    const uint8_t *vector; // the next of v0..v7, 16 bytes each
    int vector_left;
    const uint64_t *stack;
} ArmArguments;
ArmArguments arm_arguments(const struct vmia_isa_run *run);
ArmArguments arm_va_list(uint64_t address);
// The next argument of the class of `letter`, its raw bits: a value narrower than 32 bits is
// extended, as x86-64 callees expect.
uint64_t arm_argument(ArmArguments *arguments, char letter);

// Calls an x86-64 function of the signature with `count` raw argument values, and gives its result
// as AArch64 code expects it: general in x0, floating-point in v0.
typedef struct {
    uint64_t general, vector;
} BridgeResult;
BridgeResult bridge_call_x86(uint64_t function, const char *arguments, const uint64_t *values, unsigned count);
void bridge_give_result(struct vmia_isa_run *run, char letter, BridgeResult result);

// jni.c: hvc #number, left by `run`. false: no door has the number.
bool jni_door(ArmThread *thread, struct vmia_isa_run *run, uint32_t number);
void jni_init(void);
JniVm jni_arm_vm(void);

// ---- Entries: x86-64 addresses that lead to AArch64 functions (entry.c) ------------------------------

typedef enum {
    ENTRY_NATIVE_METHOD, // signature: the method's shorty; called with (JNIEnv *, jobject or jclass, ...)
    ENTRY_JNI_ONLOAD,    // JNI_OnLoad, JNI_OnUnload: jint (JavaVM *, void *)
} EntryKind;

typedef struct Entry {
    struct Entry *next;
    void *code; // what x86-64 code calls
    uint64_t function;
    EntryKind kind;
    char shorty[]; // the result's letter, then each argument's
} Entry;

// The registers and stack an entry was called with. The common code of the entries returns `result`
// and `vector_result` in rax and xmm0.
typedef struct {
    uint64_t vector[8];  // the low halves of xmm0..xmm7
    uint64_t general[6]; // rdi, rsi, rdx, rcx, r8, r9
    uint64_t result, vector_result;
} EntryFrame;

// The entry of a function and shorty: the same one each time, and for good, for nothing says when
// the last x86-64 caller has gone. NULL when there is no memory.
void *entry_get(EntryKind kind, uint64_t function, const char *shorty);

// jni.c: what an entry's call does.
void jni_enter(const Entry *entry, EntryFrame *frame, const uint64_t *stack);

#endif
