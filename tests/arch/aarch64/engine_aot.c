// Translations made ahead of time as a read-only source of the instance's shared translations
// (runtime/engine/shadow/share_aot.h, aarch64_aot.h, aarch64.c "Shared translations";
// refactor/32-no-jit.md, M5), end to end on an aarch64 CPU (run.sh runs it under qemu-aarch64):
//
// - A process of a first instance runs a program (a loop that calls a function in another unit with
//   BL and one in a third through a register) from a file the host knows by its content, with the
//   JIT; the engine says which units ran (aarch64_shadow_profile), as a profile (written and read
//   back).
// - The image is built from that profile, without the third unit, for the engine's window, and
//   mapped as a host maps it: its index read-only, its code read-only and executable from the file,
//   after a header of the engine's own.
// - A process of a new instance with the image runs the program to the same result: it translates
//   only the unit the image does not have (published into the instance's banks as before), and
//   adopts the others from the image; a unit it reached only through the image's own link, of which
//   it keeps no record, is found by a host pc in it. The image's code is as the file has it after
//   the runs: nothing wrote it.
// - With the whole profile's image: nothing translated at all.
// - A changed file (another digest): nothing adopted, all translated, its own result.
// - An image for another window, or by another translator: nothing adopted.
// - A process that changes the code of the image's region leaves sharing, the image's units with
//   the rest, and runs its new code; a fork child of a process that shares adopts from the image.

#include "engine/shadow/aarch64.h"
#include "engine/shadow/aarch64_aot.h"
#include "core/linux_errno.h"
#include "core/instance/object.h"
#include "core/mm/guest_window.h"
#include "core/util/sha256.h"
#include "check.h"
#include "engine_debugger.h"

#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif

// ---- The guest's program: three units, every branch relative ------------------------------------

__asm__(
    "   .text\n"
    "   .balign 4096\n"
    "   .globl ea_code\n   .hidden ea_code\n"
    "ea_code:\n"
    // x0 = the sum of 20 calls of ea_f1 (BL) and ea_f2 (BLR)
    "   stp x29, x30, [sp, #-16]!\n"
    "   mov x0, #0\n"
    "   mov x19, #20\n"
    "1: bl ea_f1\n"
    "   adr x9, ea_f2\n"
    "   blr x9\n"
    "   subs x19, x19, #1\n"
    "   b.ne 1b\n"
    "   ldp x29, x30, [sp], #16\n"
    "   svc #0\n"
    "   .balign 1024\n"
    "ea_f1:\n"
    "   add x0, x0, #1\n"
    "   ret\n"
    "   .balign 1024\n"
    "ea_f2:\n"
    "   add x0, x0, #2\n"
    "   ret\n"
    "   .balign 1024\n"
    "   .globl ea_code_end\n   .hidden ea_code_end\n"
    "ea_code_end:\n");
extern const unsigned char ea_code[], ea_code_end[];

enum {
    PAGE = FN_PAGE_SIZE,
    CODE_BYTES = 16 << 10, STACK_BYTES = 64 << 10,
    F1 = 1024, F2 = 2048, // the functions' offsets
    ADD_1 = 0x91000400u, ADD_5 = 0x91001400u, // add x0, x0, #1, #5
    PROCESSES = 9,
};
static const uint64_t CODE = UINT64_C(0x40000000);
static const uint64_t STACK = UINT64_C(0x40100000);

static __attribute__((noreturn)) void unexpected(const char *what) {
    fprintf(stderr, "engine_aot: unexpected %s\n", what);
    _exit(2);
}

// ---- Instances: each its own shared banks and index ---------------------------------------------

enum { BANKS_BYTES = SHADOW_SHARED_BANK_BYTES };
static pthread_mutex_t area_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock_area(void) { pthread_mutex_lock(&area_lock); }
static int try_lock_area(void) { return !pthread_mutex_trylock(&area_lock); }
static void unlock_area(void) { pthread_mutex_unlock(&area_lock); }

typedef struct {
    ShadowSharedBanks banks;
} Instance;

// A new instance's banks (one: its header the engine's own, its code a memfd's), with the image
// `aot` at `aot_bank` (or none).
static void instance_start(Instance *instance, const ShadowAotImage *aot, uintptr_t aot_bank) {
    int fd = memfd_create("engine_aot", 0);
    if (fd < 0 || ftruncate(fd, BANKS_BYTES)) unexpected("memfd");
    void *area = mmap(NULL, sizeof(ShadowShareArea), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE,
                      -1, 0);
    unsigned char *at = mmap(NULL, BANKS_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (area == MAP_FAILED || at == MAP_FAILED ||
        mmap(at, SHADOW_SHARED_HEADER_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
             -1, 0) == MAP_FAILED ||
        mmap(at + SHADOW_SHARED_HEADER_BYTES, BANKS_BYTES - SHADOW_SHARED_HEADER_BYTES,
             PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_FIXED, fd, SHADOW_SHARED_HEADER_BYTES) == MAP_FAILED)
        unexpected("banks");
    close(fd);
    instance->banks = (ShadowSharedBanks){
        .base = (uintptr_t)at, .count = 1, .token = 5, .area = area, .area_bytes = sizeof(ShadowShareArea),
        .lock = lock_area, .try_lock = try_lock_area, .unlock = unlock_area, .aot = aot, .aot_bank = aot_bank,
    };
}

// ---- An image, as a host maps it ----------------------------------------------------------------

typedef struct {
    ShadowAotImage image;
    const unsigned char *file; // the whole file, read-only
    size_t size;
    uintptr_t bank;            // header, then the code mapped from the file
} Mapped;

static void map_image(Mapped *mapped, const unsigned char *bytes, size_t size) {
    int fd = memfd_create("engine_aot_image", 0);
    if (fd < 0 || write(fd, bytes, size) != (ssize_t)size) unexpected("image file");
    mapped->file = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    mapped->size = size;
    const char *why;
    if (mapped->file == MAP_FAILED || shadow_aot_open(&mapped->image, mapped->file, size, &why)) unexpected("image");
    size_t bank_bytes = shadow_aot_bank_bytes(&mapped->image);
    unsigned char *at = mmap(NULL, bank_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (at == MAP_FAILED ||
        mmap(at, SHADOW_SHARED_HEADER_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
             -1, 0) == MAP_FAILED ||
        mmap(at + SHADOW_SHARED_HEADER_BYTES, (size_t)mapped->image.header->code_bytes, PROT_READ | PROT_EXEC,
             MAP_PRIVATE | MAP_FIXED, fd, (off_t)mapped->image.header->code_offset) == MAP_FAILED)
        unexpected("image's bank");
    close(fd);
    mapped->bank = (uintptr_t)at;
}

// Whether the image's code where it runs is still the file's.
static int image_unwritten(const Mapped *mapped) {
    return !memcmp((const void *)(mapped->bank + SHADOW_SHARED_HEADER_BYTES), mapped->image.code,
                   (size_t)mapped->image.header->code_bytes);
}

// ---- Each process's guest memory, in a window of its own ----------------------------------------

static uintptr_t host_reserve(uint64_t size, uint64_t alignment) {
    size_t span = (size_t)(size + alignment);
    unsigned char *reserved = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reserved == MAP_FAILED) return 0;
    uintptr_t start = ((uintptr_t)reserved + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (start > (uintptr_t)reserved) munmap(reserved, start - (uintptr_t)reserved);
    unsigned char *end = (unsigned char *)start + size, *reserved_end = reserved + span;
    if (reserved_end > end) munmap(end, (size_t)(reserved_end - end));
    return start;
}
static int host_reserve_at(uintptr_t at, uint64_t size) {
    void *got = mmap((void *)at, (size_t)size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == (void *)at) return 0;
    if (got != MAP_FAILED) munmap(got, (size_t)size);
    return -1;
}
static void *host_zeroed(uint64_t size) {
    void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void host_make_page(uintptr_t at, size_t size, int64_t fill) {
    int64_t *fresh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fresh == MAP_FAILED) _exit(70);
    for (size_t i = 0; i < size / 8; ++i) fresh[i] = fill;
    if (mremap(fresh, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)at) == MAP_FAILED) _exit(70);
}
static void host_yield(void) { sched_yield(); }
static const GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed, .make_page = host_make_page,
    .yield = host_yield, .page_size = PAGE, .group_bytes = UINT64_C(1) << 30,
};

typedef struct {
    GuestWindowTables tables;
    GuestRegion regions[2];
    GuestMemory memory;
    AArch64ShadowHost host;
    AArch64ShadowSpace *engine;
} Process;
static Process processes[PROCESSES];
static size_t process_count;

static int map_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest, (void)context;
    return mmap(host, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
                   MAP_FAILED ? -1 : 0;
}

static unsigned char *host_of(Process *p, uint64_t guest) { return guest_memory_data(&p->memory, guest); }

// ---- The engines' host ---------------------------------------------------------------------------

static pthread_mutex_t engine_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t translated = PTHREAD_COND_INITIALIZER;
static const uintptr_t no_bias = 0;
static Process *running; // whose guest memory protect() means

static void *allocate_code(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void release_code(void *address, size_t size) { munmap(address, size); }
static void write_code(void *destination, const void *source, size_t size) {
    memcpy(destination, source, size);
    __builtin___clear_cache((char *)destination, (char *)destination + size);
}
static void patch_code(uint32_t *site, uint32_t instruction) {
    __atomic_store_n(site, instruction, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)site, (char *)(site + 1));
}
static int protect(uint64_t address, size_t size, int writable) {
    return mprotect(host_of(running, address), size, PROT_READ | (writable ? PROT_WRITE : 0));
}
static void lock(void) { pthread_mutex_lock(&engine_lock); }
static void unlock(void) { pthread_mutex_unlock(&engine_lock); }
static int trylock(void) { return !pthread_mutex_trylock(&engine_lock); }
static void wait_translated(void) { pthread_cond_wait(&translated, &engine_lock); }
static void wake_translated(void) { pthread_cond_broadcast(&translated); }
static KernelTask *task_of(AArch64ThreadState *state) {
    (void)state;
    return NULL;
}
static __attribute__((noreturn)) void fatal(uint64_t pc, uint64_t address, int signal, const char *reason) {
    fprintf(stderr, "engine_aot: guest died at %#llx (%#llx), signal %d: %s\n", (unsigned long long)pc,
            (unsigned long long)address, signal, reason);
    _exit(1);
}

void kernel_lock_acquire(struct KernelTask *task, KernelLockClass cls) { (void)task, (void)cls, unexpected("lock"); }
void kernel_lock_release(struct KernelTask *task) { (void)task, unexpected("unlock"); }
void kernel_signal_deliver(KernelTask *task) { (void)task, unexpected("signal"); }
void kernel_signal_fault(KernelTask *task, int signal, int32_t code_, uint64_t address) {
    (void)task, (void)signal, (void)code_, (void)address, unexpected("fault signal");
}
void kernel_signal_park(KernelTask *task, GuestContext *regs) { (void)task, (void)regs, unexpected("park"); }
size_t exec_copy_out(const GuestMemory *m, const GuestRegion *r, GuestAddress dst, const void *src, size_t size) {
    (void)m, (void)r, (void)dst, (void)src, (void)size;
    unexpected("copy out");
}
int64_t kernel_clock_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
int kernel_object_key(KernelObjects *view, KernelObjectId id, KernelObjectKey *out) {
    (void)view, (void)id, (void)out;
    return -LINUX_ENOENT;
}

static void on_host_fault(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    fprintf(stderr, "engine_aot: fault %d at %#lx, pc %#lx\n", signal, (unsigned long)(uintptr_t)info->si_addr,
            (unsigned long)uc->uc_mcontext.pc);
    _exit(3);
}

// ---- Running guest code -----------------------------------------------------------------------

typedef struct {
    AArch64ThreadState state;
    _Alignas(16) unsigned char dispatch_stack[1 << 16];
    sigjmp_buf back;
} GuestThread;
static GuestThread thread;

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc) {
    (void)next_pc;
    lock();
    aarch64_shadow_leave_locked(state);
    unlock();
    siglongjmp(thread.back, 1);
}

// Runs the program in process `p` until its SVC: its x0.
static uint64_t run(Process *p) {
    AArch64ThreadState *state = &thread.state;
    memset(state, 0, sizeof(*state));
    state->dispatch_sp = thread.dispatch_stack + sizeof(thread.dispatch_stack);
    running = p;
    lock();
    aarch64_shadow_thread_attach(p->engine, state);
    unlock();
    aarch64_set_guest_sp(state, STACK + STACK_BYTES);
    if (!sigsetjmp(thread.back, 1)) {
        lock();
        uintptr_t shadow = aarch64_shadow_enter_locked(p->engine, state, CODE);
        unlock();
        if (!shadow) unexpected("entry");
        aarch64_shadow_enter_asm(state, shadow);
    }
    lock();
    aarch64_shadow_thread_exit(state);
    unlock();
    return state->saved_x[0];
}

// The program's file, with `f1` its first function's ADD, and what it is.
static void program_file(unsigned char file[CODE_BYTES], uint32_t f1, ShadowContentIdentity *content) {
    memset(file, 0, CODE_BYTES);
    memcpy(file, ea_code, (size_t)(ea_code_end - ea_code));
    memcpy(file + F1, &f1, sizeof(f1));
    content->size = CODE_BYTES;
    sha256(file, CODE_BYTES, content->sha256);
}

// A new process of `instance`: its window, its memory (the program of `f1`, mapped from its file,
// and a stack), its engine; `content` (unless NULL) what the host says its program's file is.
static Process *start(Instance *instance, uint32_t f1, int mapped) {
    if (process_count == PROCESSES) unexpected("process");
    Process *p = &processes[process_count++];
    if (guest_window_linear(&p->tables, &window_host, GUEST_WINDOW_ALIGN)) unexpected("window");
    p->memory = (GuestMemory){.page_size = PAGE, .window = &p->tables.view};
    p->regions[0] = (GuestRegion){.start = {CODE}, .size = CODE_BYTES, .permissions = GUEST_READ | GUEST_EXEC};
    p->regions[1] = (GuestRegion){.start = {STACK}, .size = STACK_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    for (int r = 0; r < 2; ++r)
        if (guest_window_each_piece(p->memory.window, p->regions[r].start.value, p->regions[r].size, map_piece, NULL))
            unexpected("guest memory");
    p->memory.regions = p->regions;
    p->memory.region_count = 2;
    ShadowContentIdentity content;
    program_file(host_of(p, CODE), f1, &content);
    p->host = (AArch64ShadowHost){
        .memory = &p->memory, .fixed_bias = &no_bias, .watch = 1,
        .allocate_code = allocate_code, .release_code = release_code, .write_code = write_code,
        .patch_code = patch_code, .protect = protect,
        .lock = lock, .unlock = unlock, .trylock = trylock, .wait = wait_translated, .wake = wake_translated,
        .monotonic_ns = kernel_clock_monotonic_ns, // the test's clock is the host's (CLOCK_MONOTONIC)
        .task = task_of, .fatal = fatal, .window = p->memory.window, .shared = &instance->banks,
    };
    lock();
    p->engine = aarch64_shadow_init(&p->host);
    if (!p->engine) unexpected("engine");
    if (mapped) aarch64_shadow_mapped_content(p->engine, CODE, CODE_BYTES, 0, &content);
    unlock();
    return p;
}

static const AArch64ShadowStats *stats_of(Process *p) { return aarch64_shadow_stats(p->engine); }

static void print_stats(const char *name, Process *p) {
    char line[1024];
    lock();
    aarch64_shadow_format_stats(p->engine, line, sizeof(line));
    unlock();
    printf("%s: %s\n", name, line);
}

// The guest changes its code as a program does: mprotect to writable, a store, mprotect back.
static void rewrite_f1(Process *p, uint32_t f1) {
    lock();
    p->regions[0].permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    aarch64_shadow_invalidate(p->engine, CODE, CODE_BYTES);
    memcpy(host_of(p, CODE + F1), &f1, sizeof(f1));
    p->regions[0].permissions = GUEST_READ | GUEST_EXEC;
    aarch64_shadow_invalidate(p->engine, CODE, CODE_BYTES);
    unlock();
}

// Builds the image of `units` (count of them) for `target`, from the program of `f1`, and maps it.
static void build_image(Mapped *mapped, const AArch64AotTarget *target, const ShadowAotProfileUnit *units, size_t count,
                        uint32_t f1, size_t *linked) {
    static unsigned char file[CODE_BYTES];
    ShadowContentIdentity content;
    program_file(file, f1, &content);
    AotRegion region = {.key = shadow_share_content_key(&content, CODE, CODE_BYTES, 0), .bytes = file};
    unsigned char *image;
    size_t size;
    AotStats stats;
    const char *why;
    if (aarch64_aot_build(target, &region, 1, units, count, &image, &size, &stats, &why)) unexpected(why);
    if (linked) *linked = stats.linked;
    map_image(mapped, image, size);
    free(image);
}

int main(void) {
    static unsigned char alternate[1 << 16];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_sigaction = on_host_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&stack, NULL) || sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL))
        unexpected("signal setup");

    // The profile of a run with the JIT.
    Instance plain;
    instance_start(&plain, NULL, 0);
    Process *recorder = start(&plain, ADD_1, 1);
    CHECK_EQ(run(recorder), 60);
    CHECK_EQ(stats_of(recorder)->translated_pages, 3);
    ShadowAotProfileUnit ran[8];
    lock();
    size_t ran_count = aarch64_shadow_profile(recorder->engine, ran, 8);
    unlock();
    CHECK_EQ(ran_count, 3);
    char text[2048];
    size_t length = shadow_aot_profile_format(ran, ran_count, text, sizeof(text));
    ShadowAotProfileUnit *profile;
    size_t profile_count, line;
    if (length >= sizeof(text) || shadow_aot_profile_parse(text, length, &profile, &profile_count, &line))
        unexpected("profile");
    CHECK_EQ(profile_count, 3);
    printf("profile of the JIT run:\n%s", text);
    // The unit of ea_f2 left out.
    ShadowAotProfileUnit partial[3];
    size_t partial_count = 0;
    for (size_t i = 0; i < profile_count; ++i)
        if (profile[i].offset != F2) partial[partial_count++] = profile[i];
    CHECK_EQ(partial_count, 2);

    const GuestWindow *window = recorder->memory.window;
    AArch64AotTarget target = {.window = aarch64_shadow_window_mode(window), .window_shift = window->shift};

    // An image without ea_f2's unit: the rest adopted from it, ea_f2 translated and published.
    Mapped image;
    size_t linked;
    build_image(&image, &target, partial, partial_count, ADD_1, &linked);
    CHECK(linked >= 1); // the BL to ea_f1
    Instance with_image;
    instance_start(&with_image, &image.image, image.bank);
    Process *first = start(&with_image, ADD_1, 1);
    CHECK_EQ(run(first), 60);
    CHECK_EQ(run(first), 60);
    CHECK_EQ(stats_of(first)->translated_pages, 1);
    CHECK(stats_of(first)->share.aot_adopted >= 1);
    CHECK_EQ(stats_of(first)->share.shared_published, 1);
    const ShadowShareArea *area = with_image.banks.area;
    CHECK(shadow_share_find(area, 1, CODE + F2, 1, NULL) != NULL); // what the JIT made: ea_f2's unit
    CHECK(shadow_share_find(area, 1, CODE, 1, NULL) == NULL);
    CHECK(shadow_share_find(area, 1, CODE + F1, 1, NULL) == NULL);
    // A host pc in ea_f1's unit, reached through the image's own link: found through the image.
    ShadowShareFingerprint ahead;
    aarch64_share_fingerprint(&target, 1, &ahead);
    const ShadowShareEntry *f1_entry =
        shadow_aot_find(&image.image, 1, CODE + F1, shadow_aot_fingerprint(&image.image, &ahead));
    CHECK(f1_entry != NULL);
    if (f1_entry) {
        uint64_t pc = 0;
        lock();
        int found = aarch64_shadow_find_exact(first->engine, image.bank + f1_entry->code, &pc, NULL);
        unlock();
        CHECK(found);
        CHECK_EQ(pc, CODE + F1);
    }
    CHECK(image_unwritten(&image));
    // A second process of the instance adopts ea_f2 from the instance's banks, the rest from the
    // image: it translates nothing.
    Process *second = start(&with_image, ADD_1, 1);
    CHECK_EQ(run(second), 60);
    CHECK_EQ(stats_of(second)->translated_pages, 0);
    CHECK(stats_of(second)->share.aot_adopted >= 1);
    CHECK_EQ(stats_of(second)->share.shared_adopted, 1);
    // A fork child of it, which records nothing itself.
    Process *child = start(&with_image, ADD_1, 0);
    lock();
    aarch64_shadow_fork_space(child->engine, second->engine);
    unlock();
    CHECK_EQ(run(child), 60);
    CHECK_EQ(stats_of(child)->translated_pages, 0);
    CHECK(stats_of(child)->share.aot_adopted >= 1);

    // The first process changes ea_f1: it leaves sharing, the image's units with the rest, and runs
    // its new code; the others go on with the image.
    rewrite_f1(first, ADD_5);
    CHECK_EQ(stats_of(first)->share.shared_exits, 1);
    CHECK_EQ(run(first), 140);
    CHECK_EQ(run(second), 60);
    CHECK_EQ(stats_of(second)->translated_pages, 0);
    CHECK(image_unwritten(&image));

    // The whole profile's image: nothing translated at all.
    Mapped whole;
    build_image(&whole, &target, profile, profile_count, ADD_1, NULL);
    Instance with_whole;
    instance_start(&with_whole, &whole.image, whole.bank);
    Process *covered = start(&with_whole, ADD_1, 1);
    CHECK_EQ(run(covered), 60);
    CHECK_EQ(stats_of(covered)->translated_pages, 0);
    CHECK(stats_of(covered)->share.aot_adopted >= 1);
    CHECK_EQ(stats_of(covered)->share.shared_published, 0);
    // A changed file: another digest, nothing of the image; all translated, its own result.
    Process *changed = start(&with_whole, ADD_5, 1);
    CHECK_EQ(run(changed), 140);
    CHECK_EQ(stats_of(changed)->share.aot_adopted, 0);
    CHECK_EQ(stats_of(changed)->translated_pages, 3);
    CHECK(image_unwritten(&whole));

    // An image for another window: nothing adopted.
    AArch64AotTarget other_window = {.window = target.window == AARCH64_WINDOW_LINEAR ? AARCH64_WINDOW_LINEAR_4G
                                                                                       : AARCH64_WINDOW_LINEAR};
    Mapped elsewhere;
    build_image(&elsewhere, &other_window, profile, profile_count, ADD_1, NULL);
    Instance with_elsewhere;
    instance_start(&with_elsewhere, &elsewhere.image, elsewhere.bank);
    Process *unmatched = start(&with_elsewhere, ADD_1, 1);
    CHECK_EQ(run(unmatched), 60);
    CHECK_EQ(stats_of(unmatched)->share.aot_adopted, 0);
    CHECK_EQ(stats_of(unmatched)->translated_pages, 3);

    // An image by another translator: not taken at all.
    unsigned char *copy = malloc(whole.size);
    if (!copy) unexpected("memory");
    memcpy(copy, whole.file, whole.size);
    ((ShadowAotHeader *)copy)->translator[5] ^= 0x10;
    Mapped foreign;
    map_image(&foreign, copy, whole.size);
    free(copy);
    Instance with_foreign;
    instance_start(&with_foreign, &foreign.image, foreign.bank);
    Process *stranger = start(&with_foreign, ADD_1, 1);
    CHECK_EQ(run(stranger), 60);
    CHECK_EQ(stats_of(stranger)->share.aot_adopted, 0);
    CHECK_EQ(stats_of(stranger)->translated_pages, 3);

    print_stats("recorder", recorder);
    print_stats("first", first);
    print_stats("second", second);
    print_stats("child", child);
    print_stats("covered", covered);
    print_stats("changed", changed);
    free(profile);
    if (check_failures) return check_result();
    printf("engine_aot: adopted from the image, the rest translated; a changed file, another window and another "
           "translator find nothing; leaving drops the image's units\n");
    return 0;
}
