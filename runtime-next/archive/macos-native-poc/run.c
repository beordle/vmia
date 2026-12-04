#define _DARWIN_C_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include "guest_futex.h"
#include "guest_signals.h"

// Prototype for the pinned Alpine userland and explicitly built ELF fixtures.
enum { LOAD = 1, INTERP = 3, PHDR = 6, EXEC = 1, WRITE = 2 };
enum { slot_size = 4 * 1024 * 1024, svc = 0xd4000001, guest_trap = 0xd420e240 };
enum { read_tls = 0xd53bd040, write_tls = 0xd51bd040 };
enum { tls_read_trap = 0xd420e800, tls_write_trap = 0xd420ec00 };

struct elf_header {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
};

struct elf_segment {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
};

struct image {
    uint8_t *bytes, *base;
    size_t size, patched, tls_patched;
    const struct elf_header *header;
    const struct elf_segment *segments;
    uintptr_t phdr;
    uintptr_t code_start, code_end;
};

struct x18_site { uint32_t pc, original, branch; };
#include "x18_patches.h"

static size_t page_size;
static struct image program, interpreter;
static uintptr_t signal_restorer;
static int trace;
enum { host_stack_size = 1 << 20 };

struct guest_signal_frame {
    _STRUCT_MCONTEXT64 saved;
    uint64_t mask, x18;
    uint64_t *x18_cell;
};

struct guest_thread {
    _STRUCT_MCONTEXT64 saved;
    sigjmp_buf host_return;
    uint8_t *dispatch_stack, *signal_stack;
    uintptr_t tls;
    struct guest_signal_state signals;
    struct guest_signal_frame signal_frames[8];
    unsigned signal_depth;
    uint32_t *clear_tid, *set_tid;
    unsigned tid;
    int exit_code;
    atomic_bool start_allowed;
    volatile sig_atomic_t resume;
    volatile sig_atomic_t trapped_syscall;
};

static _Thread_local struct guest_thread *active;
static atomic_uint next_tid = 2;
static atomic_uint live_threads = 1;

struct guest_mapping { struct guest_mapping *next; void *data; size_t length; };
static pthread_mutex_t mapping_lock = PTHREAD_MUTEX_INITIALIZER;
static struct guest_mapping *guest_mappings;

static uint8_t *alloc_stack(void);
static void resume_guest(struct guest_thread *thread) __attribute__((noreturn));
static void dispatch_syscall(void) __attribute__((noreturn));

static void install_x18_storage(uint8_t *arena) {
    if (page_size != 16384) {
        fputs("this x18 prototype expects 16 KiB host pages\n", stderr);
        exit(1);
    }
    if (mmap(arena + x18_cell_offset, page_size, PROT_READ | PROT_WRITE,
             MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED) {
        perror("map virtual x18 storage");
        exit(1);
    }
}

static void install_x18(const struct image *image, const struct x18_site *sites, size_t count,
                        const uint32_t *stubs, size_t stub_size) {
    uint8_t *trampolines = image->base + x18_stub_offset;
    for (size_t i = 0; i < count; i++) {
        const struct x18_site *site = &sites[i];
        uint32_t *instruction = (uint32_t *)(image->base + site->pc);
        if (*instruction != site->original) {
            fprintf(stderr, "unexpected instruction at ELF offset %#x\n", site->pc);
            exit(1);
        }
        *instruction = site->branch;
        sys_icache_invalidate(instruction, sizeof(*instruction));
    }
    memcpy(trampolines, stubs, stub_size);
    sys_icache_invalidate(trampolines, stub_size);
}

static void fail(const char *what) {
    perror(what);
    exit(1);
}

static size_t floor_page(size_t n) { return n & ~(page_size - 1); }
static size_t ceil_page(size_t n) { return floor_page(n + page_size - 1); }

static void *map_guest_data(size_t requested, int protection) {
    if (!requested || requested > SIZE_MAX - page_size) return MAP_FAILED;
    size_t length = ceil_page(requested);
    if (length >= guest_stack_region - page_size)
        return mmap(NULL, length, protection, MAP_PRIVATE | MAP_ANON, -1, 0);

    struct guest_mapping *mapping = malloc(sizeof(*mapping));
    if (!mapping) return MAP_FAILED;
    size_t span = guest_stack_region + page_size + length;
    uint8_t *raw = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (raw == MAP_FAILED) { free(mapping); return MAP_FAILED; }
    uintptr_t start = ((uintptr_t)raw + guest_stack_region - 1) & ~(uintptr_t)(guest_stack_region - 1);
    uint8_t *cell = (uint8_t *)start;
    uint8_t *data = cell + page_size;
    size_t prefix = (size_t)(cell - raw);
    if (prefix) munmap(raw, prefix);
    munmap(data + length, span - prefix - page_size - length);
    if (mprotect(data, length, protection)) {
        munmap(cell, page_size + length);
        free(mapping);
        return MAP_FAILED;
    }
    *mapping = (struct guest_mapping){ .data = data, .length = length };
    pthread_mutex_lock(&mapping_lock);
    mapping->next = guest_mappings;
    guest_mappings = mapping;
    pthread_mutex_unlock(&mapping_lock);
    return data;
}

static int unmap_guest_data(void *address, size_t size) {
    if (!size || size > SIZE_MAX - page_size) return -22;
    pthread_mutex_lock(&mapping_lock);
    for (struct guest_mapping **link = &guest_mappings; *link; link = &(*link)->next) {
        struct guest_mapping *map = *link;
        if (address == map->data && ceil_page(size) == map->length) {
            int status = munmap((uint8_t *)address - page_size, map->length + page_size);
            if (!status) { *link = map->next; free(map); }
            pthread_mutex_unlock(&mapping_lock);
            return status == 0 ? 0 : -22;
        }
    }
    pthread_mutex_unlock(&mapping_lock);
    return munmap(address, size) == 0 ? 0 : -22;
}

static uint64_t *stack_x18(uintptr_t sp) {
    uint64_t *result = NULL;
    pthread_mutex_lock(&mapping_lock);
    for (struct guest_mapping *map = guest_mappings; map; map = map->next) {
        uintptr_t start = (uintptr_t)map->data;
        if (sp > start && sp - start <= map->length) {
            result = (uint64_t *)(start - page_size);
            break;
        }
    }
    pthread_mutex_unlock(&mapping_lock);
    return result;
}

static struct image read_image(int fd, uint8_t *base) {
    struct stat stat;
    if (fstat(fd, &stat) == -1 || stat.st_size < (off_t)sizeof(struct elf_header))
        fail("fstat ELF");
    struct image image = { .base = base, .size = (size_t)stat.st_size };
    image.bytes = mmap(NULL, image.size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (image.bytes == MAP_FAILED) fail("mmap ELF file");
    image.header = (const struct elf_header *)image.bytes;
    const struct elf_header *header = image.header;
    if (memcmp(header->ident, "\177ELF\2\1", 6) || header->type != 3 ||
        header->machine != 183 || header->phentsize != sizeof(struct elf_segment) ||
        header->phoff > image.size || header->phnum > (image.size - header->phoff) / sizeof(struct elf_segment)) {
        fprintf(stderr, "expected a position-independent AArch64 ELF\n");
        exit(1);
    }
    image.segments = (const struct elf_segment *)(image.bytes + header->phoff);
    return image;
}

static void install_image(struct image *image) {
    for (unsigned i = 0; i < image->header->phnum; i++) {
        const struct elf_segment *seg = &image->segments[i];
        if (seg->type == PHDR) image->phdr = (uintptr_t)image->base + seg->vaddr;
        if (seg->type != LOAD) continue;
        if (seg->vaddr >= slot_size || seg->memsz > slot_size - seg->vaddr ||
            seg->offset > image->size || seg->filesz > image->size - seg->offset ||
            seg->filesz > seg->memsz || ((seg->vaddr ^ seg->offset) & (page_size - 1))) {
            fprintf(stderr, "unsupported ELF segment layout\n");
            exit(1);
        }
        size_t start = floor_page(seg->vaddr);
        size_t end = ceil_page(seg->vaddr + seg->memsz);
        if (!(seg->flags & EXEC)) {
            if (mmap(image->base + start, end - start, PROT_READ | PROT_WRITE,
                     MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
                fail("install guest data mapping");
        }
        memcpy(image->base + seg->vaddr, image->bytes + seg->offset, seg->filesz);
        if (seg->flags & EXEC) {
            image->code_start = (uintptr_t)image->base + seg->vaddr;
            image->code_end = image->code_start + seg->filesz;
            for (size_t off = 0; off + 4 <= seg->filesz; off += 4) {
                uint32_t *instruction = (uint32_t *)(image->base + seg->vaddr + off);
                if (*instruction == svc) {
                    *instruction = guest_trap;
                    image->patched++;
                }
                uint32_t op = *instruction & ~31u;
                if (op == read_tls || op == write_tls) {
                    uint32_t trap = op == read_tls ? tls_read_trap : tls_write_trap;
                    *instruction = trap | ((*instruction & 31u) << 5);
                    image->tls_patched++;
                }
            }
            sys_icache_invalidate(image->base + start, end - start);
        } else if (!(seg->flags & WRITE) && mprotect(image->base + start, end - start, PROT_READ)) {
            fail("protect guest read-only segment");
        }
    }
}

static void attach_thread(struct guest_thread *thread) {
    active = thread;
    thread->dispatch_stack = alloc_stack();
    thread->signal_stack = alloc_stack();
    stack_t alternate = { .ss_sp = thread->signal_stack, .ss_size = host_stack_size };
    if (sigaltstack(&alternate, NULL)) fail("sigaltstack guest thread");
}

static void *start_guest_thread(void *argument) {
    struct guest_thread *thread = argument;
    attach_thread(thread);
    while (!atomic_load_explicit(&thread->start_allowed, memory_order_acquire)) sched_yield();
    if (!sigsetjmp(thread->host_return, 1)) {
        if (thread->set_tid) __atomic_store_n(thread->set_tid, thread->tid, __ATOMIC_RELEASE);
        resume_guest(thread);
    }
    guest_signal_remove(&thread->signals);
    uint32_t *clear = thread->clear_tid;
    if (clear) {
        __atomic_store_n(clear, 0, __ATOMIC_RELEASE);
        guest_futex(clear, 1, 1, NULL, 0, NULL);
    }
    stack_t disabled = { .ss_flags = SS_DISABLE };
    sigaltstack(&disabled, NULL);
    munmap(thread->dispatch_stack, host_stack_size);
    munmap(thread->signal_stack, host_stack_size);
    active = NULL;
    free(thread);
    atomic_fetch_sub(&live_threads, 1);
    return NULL;
}

static long clone_guest(const uint64_t *reg) {
    const uint64_t shared_thread = 0x100 | 0x200 | 0x400 | 0x800 | 0x10000;
    const uint64_t set_tls = 0x80000, parent_tid = 0x100000, clear_tid = 0x200000, child_tid = 0x1000000;
    // Linux accepts the legacy CLONE_DETACHED flag as a no-op.
    const uint64_t supported = shared_thread | 0x40000 | 0x400000 | set_tls | parent_tid | clear_tid | child_tid;
    uint64_t flags = reg[0];
    if ((flags & shared_thread) != shared_thread || flags & ~supported || !reg[1] || (reg[1] & 15))
        return -22;
    uint64_t *parent_x18 = stack_x18(__darwin_arm_thread_state64_get_sp(active->saved.__ss));
    uint64_t *child_x18 = stack_x18((uintptr_t)reg[1]);
    if (!child_x18 || parent_x18 == child_x18) return -22;

    struct guest_thread *thread = calloc(1, sizeof(*thread));
    if (!thread) return -12;
    atomic_init(&thread->start_allowed, 0);
    thread->tid = atomic_fetch_add(&next_tid, 1);
    thread->tls = flags & set_tls ? (uintptr_t)reg[3] : active->tls;
    uint64_t inherited_mask = 0;
    guest_signal_mask(&active->signals, 0, NULL, &inherited_mask, sizeof(inherited_mask));
    thread->set_tid = flags & child_tid ? (uint32_t *)reg[4] : NULL;
    thread->clear_tid = flags & clear_tid ? (uint32_t *)reg[4] : NULL;
    thread->saved = active->saved;
    thread->saved.__ss.__x[0] = 0;
    __darwin_arm_thread_state64_set_sp(thread->saved.__ss, (void *)reg[1]);
    *child_x18 = parent_x18 ? *parent_x18 : 0;

    pthread_t host_thread;
    atomic_fetch_add(&live_threads, 1);
    int result = pthread_create(&host_thread, NULL, start_guest_thread, thread);
    if (result) { atomic_fetch_sub(&live_threads, 1); free(thread); return -11; }
    pthread_detach(host_thread);
    unsigned tid = thread->tid;
    guest_signal_add(&thread->signals, tid, host_thread, inherited_mask);
    if (flags & parent_tid) __atomic_store_n((uint32_t *)reg[2], tid, __ATOMIC_RELEASE);
    atomic_store_explicit(&thread->start_allowed, 1, memory_order_release);
    return tid;
}

static long guest_syscall(uint64_t *reg) {
    long result;
    switch (reg[8]) {
    case 29: return -25;  // ioctl: the probe treats stdout as a pipe.
    case 63: return reg[0] == 0 ? read(0, (void *)reg[1], reg[2]) : -9;
    case 64:
        result = reg[0] == 1 || reg[0] == 2 ? write((int)reg[0], (void *)reg[1], reg[2]) : -1;
        return result < 0 ? -5 : result;
    case 66:
        result = reg[0] == 1 || reg[0] == 2 ? writev((int)reg[0], (struct iovec *)reg[1], (int)reg[2]) : -1;
        return result < 0 ? -5 : result;
    case 93: active->exit_code = (int)reg[0]; siglongjmp(active->host_return, 1);
    case 94: _exit((int)reg[0]);
    case 96: active->clear_tid = (uint32_t *)reg[0]; return active->tid;
    case 98: return guest_futex((uint32_t *)reg[0], (unsigned)reg[1], (uint32_t)reg[2],
                               (const struct timespec *)reg[3], (uint32_t)reg[5], &active->signals.deliverable);
    case 99: return -38;  // Robust mutex cleanup is outside this slice.
    case 101:
        if (nanosleep((const struct timespec *)reg[0], (struct timespec *)reg[1]) == 0) return 0;
        return errno == EINTR ? -4 : errno == EFAULT ? -14 : -22;
    case 124: return sched_yield();
    case 130: return guest_signal_send(1, (int)reg[0], (int)reg[1]);
    case 131: return guest_signal_send((int)reg[0], (int)reg[1], (int)reg[2]);
    case 134: return guest_signal_action((unsigned)reg[0], (const struct guest_signal_action *)reg[1],
                                        (struct guest_signal_action *)reg[2], reg[3]);
    case 135: return guest_signal_mask(&active->signals, (unsigned)reg[0], (const uint64_t *)reg[1],
                                      (uint64_t *)reg[2], reg[3]);
    case 136: return guest_signal_pending(&active->signals, (uint64_t *)reg[0], reg[1]);
    case 137: return guest_signal_wait(&active->signals, (const uint64_t *)reg[0], (void *)reg[1],
                                      (const struct timespec *)reg[2], reg[3]);
    case 139: {
        if (!active->signal_depth) return -22;
        const struct guest_signal_frame *frame = &active->signal_frames[--active->signal_depth];
        active->saved = frame->saved;
        if (frame->x18_cell) *frame->x18_cell = frame->x18;
        guest_signal_mask(&active->signals, 2, &frame->mask, NULL, sizeof(frame->mask));
        resume_guest(active);
    }
    case 174: case 175: case 176: case 177: return 1000;
    case 172: return 1;
    case 178: return active->tid;
    case 160: {
        const char *fields[] = { "Linux", "native-probe", "6.6.0", "#1", "aarch64", "local" };
        char *out = (char *)reg[0];
        memset(out, 0, 65 * 6);
        for (unsigned i = 0; i < 6; i++) memcpy(out + i * 65, fields[i], strlen(fields[i]));
        return 0;
    }
    case 214: return 0;  // Force musl to use mmap for allocation growth.
    case 215: return unmap_guest_data((void *)reg[0], reg[1]);
    case 220: return clone_guest(reg);
    case 222: {
        if (reg[0] || (reg[2] & PROT_EXEC) || (reg[3] & ~0x20000ull) != 0x22) return -38;
        void *address = map_guest_data(reg[1], (int)reg[2]);
        return address == MAP_FAILED ? -12 : (long)address;
    }
    case 226:
        if (reg[2] & PROT_EXEC) return -13;
        return mprotect((void *)reg[0], reg[1], (int)reg[2]) == 0 ? 0 : -22;
    default:
        return -38;
    }
}

static void redirect_dispatch(_STRUCT_ARM_THREAD_STATE64 *state, struct guest_thread *thread) {
    __darwin_arm_thread_state64_set_sp(*state, thread->dispatch_stack + host_stack_size);
    __darwin_arm_thread_state64_set_pc_fptr(*state, dispatch_syscall);
}

static void on_signal(int signal, siginfo_t *info, void *raw_context) {
    ucontext_t *context = raw_context;
    _STRUCT_ARM_THREAD_STATE64 *state = &context->uc_mcontext->__ss;
    struct guest_thread *thread = active;
    if (signal == SIGUSR1 && thread && thread->resume) {
        thread->resume = 0;
        *state = thread->saved.__ss;
        context->uc_mcontext->__ns = thread->saved.__ns;
        if (atomic_load_explicit(&thread->signals.deliverable, memory_order_acquire)) {
            thread->trapped_syscall = 0;
            redirect_dispatch(state, thread);
        }
        return;
    }
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(*state);
    if (signal == SIGUSR2) {
        int in_program = pc >= program.code_start && pc < program.code_end;
        int in_interpreter = pc >= interpreter.code_start && pc < interpreter.code_end;
        // A native x18 stub has live scratch state. Defer delivery at its PCs.
        if (thread && (in_program || in_interpreter) && atomic_load_explicit(&thread->signals.deliverable, memory_order_acquire)) {
            thread->saved = *context->uc_mcontext;
            thread->trapped_syscall = 0;
            redirect_dispatch(state, thread);
        }
        return;
    }
    uint32_t instruction = 0;
    if (signal == SIGTRAP && pc >= (uintptr_t)program.base && pc < (uintptr_t)interpreter.base + slot_size)
        instruction = *(const uint32_t *)pc;
    if (instruction == guest_trap && thread) {
        thread->saved = *context->uc_mcontext;
        thread->trapped_syscall = 1;
        __darwin_arm_thread_state64_set_pc_fptr(thread->saved.__ss, (void (*)(void))(pc + 4));
        redirect_dispatch(state, thread);
        return;
    }
    uint32_t tls_trap = instruction & ~(31u << 5);
    if (thread && (tls_trap == tls_read_trap || tls_trap == tls_write_trap)) {
        unsigned reg = (instruction >> 5) & 31u;
        uint64_t *regs = (uint64_t *)state;
        if (tls_trap == tls_write_trap) thread->tls = reg == 31 ? 0 : regs[reg];
        if (tls_trap == tls_read_trap && reg != 31) regs[reg] = thread->tls;
        __darwin_arm_thread_state64_set_pc_fptr(*state, (void (*)(void))(pc + 4));
        return;
    }
    dprintf(2, "unexpected signal %d pc=%p sp=%p fault=%p code=%d program=%p ld=%p\n",
            signal, (void *)pc, (void *)__darwin_arm_thread_state64_get_sp(*state),
            info->si_addr, info->si_code, program.base, interpreter.base);
    _exit(128 + signal);
}

// The SIGTRAP handler only captures state. Blocking and synchronization happen
// on a normal stack after it has returned to user mode. SIGUSR1 restores the
// full saved guest context, including vector registers and processor flags.
static void resume_guest(struct guest_thread *thread) {
    struct guest_signal_action action;
    uint64_t oldmask;
    int signal = guest_signal_take(&thread->signals, &action, &oldmask);
    if (signal) {
        if (!action.handler) _exit(128 + signal);
        if (thread->signal_depth == sizeof(thread->signal_frames) / sizeof(thread->signal_frames[0])) _exit(125);
        struct guest_signal_frame *frame = &thread->signal_frames[thread->signal_depth++];
        frame->saved = thread->saved;
        frame->mask = oldmask;
        frame->x18_cell = stack_x18(__darwin_arm_thread_state64_get_sp(thread->saved.__ss));
        frame->x18 = frame->x18_cell ? *frame->x18_cell : 0;
        thread->saved.__ss.__x[0] = (uint64_t)signal;
        __darwin_arm_thread_state64_set_lr_fptr(thread->saved.__ss, (void (*)(void))signal_restorer);
        __darwin_arm_thread_state64_set_pc_fptr(thread->saved.__ss, (void (*)(void))action.handler);
    }
    thread->resume = 1;
    if (pthread_kill(pthread_self(), SIGUSR1)) _exit(125);
    _exit(126); // A successful resume replaces this execution context.
}

static void dispatch_syscall(void) {
    struct guest_thread *thread = active;
    if (thread->trapped_syscall) {
        uint64_t *reg = (uint64_t *)thread->saved.__ss.__x;
        if (trace) dprintf(2, "linux tid %u syscall %llu (%llx,%llx,%llx,%llx)\n",
                          thread->tid, reg[8], reg[0], reg[1], reg[2], reg[3]);
        reg[0] = (uint64_t)guest_syscall(reg);
    }
    resume_guest(thread);
}

static uint8_t *alloc_stack(void) {
    uint8_t *base = mmap(NULL, host_stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) fail("allocate stack");
    return base;
}

extern void enter_elf(void *stack, void *entry) __attribute__((noreturn));
extern const uint8_t host_open_probe[], host_open_probe_end[];
extern uint64_t bench_cpu(uint64_t n);
extern uint64_t bench_memory(const uint64_t *chain, uint64_t n);

static uint64_t now_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now)) fail("clock_gettime thread CPU time");
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int benchmark(void) {
    if (pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0))
        fputs("could not set benchmark thread QoS\n", stderr);
    void *arena = mmap(NULL, slot_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (arena == MAP_FAILED) fail("allocate benchmark MAP_JIT");
    struct image elf = read_image(3, arena);
    pthread_jit_write_protect_np(0);
    install_image(&elf);
    pthread_jit_write_protect_np(1);
    typedef uint64_t (*cpu_loop)(uint64_t);
    typedef uint64_t (*memory_loop)(const uint64_t *, uint64_t);
    uint8_t *entry = elf.base + elf.header->entry;
    cpu_loop cpu[] = { bench_cpu, (cpu_loop)entry };
    memory_loop memory[] = { bench_memory, (memory_loop)(entry + 4) };
    size_t mask = (1u << 20) - 1;
    uint64_t *chain = malloc((mask + 1) * sizeof(*chain));
    if (!chain) fail("allocate benchmark memory");
    for (size_t i = 0; i <= mask; i++) chain[i] = (i * 5 + 1) & mask;
    (void)bench_memory(chain, mask + 1);
    for (int repeat = 0; repeat < 9; repeat++) {
        uint64_t cpu_time[2], memory_time[2], cpu_result[2], memory_result[2];
        for (int turn = 0; turn < 2; turn++) {
            int which = (turn + repeat) % 2;
            uint64_t start = now_ns();
            cpu_result[which] = cpu[which](40000000);
            cpu_time[which] = now_ns() - start;
            start = now_ns();
            memory_result[which] = memory[which](chain, 5000000);
            memory_time[which] = now_ns() - start;
        }
        if (cpu_result[0] != cpu_result[1] || memory_result[0] != memory_result[1]) {
            fputs("native and ELF results differ\n", stderr);
            return 1;
        }
        printf("cpu %-10llu %-10llu memory %-10llu %-10llu\n",
               cpu_time[0], cpu_time[1], memory_time[0], memory_time[1]);
    }
    free(chain);
    return 0;
}

static int check_sandbox(const char *path) {
    void *code = mmap(NULL, page_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (code == MAP_FAILED) fail("allocate MAP_JIT for test");
    size_t size = (uintptr_t)host_open_probe_end - (uintptr_t)host_open_probe;
    pthread_jit_write_protect_np(0);
    memcpy(code, host_open_probe, size);
    sys_icache_invalidate(code, size);
    pthread_jit_write_protect_np(1);
    long result = ((long (*)(const char *))code)(path);
    if (result >= 0) {
        close((int)result);
        puts("raw Darwin open: allowed");
        return 0;
    }
    printf("raw Darwin open: %s (errno %ld)\n", strerror((int)-result), -result);
    return result == -EPERM || result == -EACCES ? 77 : 1;
}

static uintptr_t interrupt_loop;
static volatile sig_atomic_t interrupts_inside_guest;

static void on_alarm(int signal, siginfo_t *info, void *raw_context) {
    (void)signal;
    (void)info;
    ucontext_t *context = raw_context;
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(context->uc_mcontext->__ss);
    if (pc == interrupt_loop + 4 || pc == interrupt_loop + 8) interrupts_inside_guest++;
}

static int check_interrupt(int dense_bench) {
    uint8_t *arena = mmap(NULL, 2 * slot_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (arena == MAP_FAILED) fail("allocate interrupt test MAP_JIT");
    struct image fixture = read_image(3, arena);
    int patched = !getenv("KEEP_PHYSICAL_X18");
    pthread_jit_write_protect_np(0);
    install_image(&fixture);
    if (patched) {
        install_x18_storage(arena);
        install_x18(&fixture, interrupt_sites, sizeof(interrupt_sites) / sizeof(interrupt_sites[0]),
                    interrupt_stubs, sizeof(interrupt_stubs));
    }
    pthread_jit_write_protect_np(1);
    interrupt_loop = (uintptr_t)fixture.base + fixture.header->entry;
    if (dense_bench) {
        typedef uint64_t (*loop)(uint64_t);
        // The two functions follow keep_x18 in this known fixture.
        loop paths[] = { (loop)(interrupt_loop + 44), (loop)(interrupt_loop + 20) };
        uint64_t n = 10000000;
        for (int pair = 0; pair < 11; pair++) {
            uint64_t schedules[2];
            for (int turn = 0; turn < 2; turn++) {
                int variant = (turn + pair) % 2;
                uint64_t start = now_ns();
                uint64_t result = paths[variant](n);
                schedules[variant] = now_ns() - start;
                if (result != n) return 1;
            }
            printf("%llu %llu\n", schedules[0], schedules[1]);
        }
        return 0;
    }
    struct sigaction action = { .sa_sigaction = on_alarm, .sa_flags = SA_SIGINFO };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGALRM, &action, NULL)) fail("sigaction SIGALRM");
    ualarm(1000, 1000);
    uint64_t returned = ((uint64_t (*)(uint64_t))interrupt_loop)(100000000);
    ualarm(0, 0);
    printf("%s x18: %llu after %d signals delivered inside the loop\n",
           patched ? "virtual" : "physical", returned, interrupts_inside_guest);
    return interrupts_inside_guest && returned == (patched ? 12345 : 0) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: runner BUSYBOX_APPLET [ARGS...] 3<busybox 4<ld-musl\n");
        return 2;
    }
    page_size = (size_t)getpagesize();
    if (argc == 2 && !strcmp(argv[1], "--check-interrupt")) return check_interrupt(0);
    if (argc == 2 && !strcmp(argv[1], "--bench-x18")) return check_interrupt(1);
    if (argc == 2 && !strcmp(argv[1], "--bench")) return benchmark();
    if (argc == 3 && !strcmp(argv[1], "--check-sandbox")) return check_sandbox(argv[2]);
    const struct x18_site *main_sites = busybox_sites;
    const uint32_t *main_stubs = busybox_stubs;
    size_t main_count = sizeof(busybox_sites) / sizeof(busybox_sites[0]);
    size_t main_stub_size = sizeof(busybox_stubs);
    const char *guest_name = "busybox";
    const char *guest_path = "/bin/busybox";
    if (argc >= 3 && !strcmp(argv[1], "--thread-fixture")) {
        struct fixture_patches {
            const char *name;
            const struct x18_site *sites;
            const uint32_t *stubs;
            size_t count, size;
        };
#define FIXTURE(name) { #name, name##_sites, name##_stubs, sizeof(name##_sites) / sizeof(name##_sites[0]), sizeof(name##_stubs) }
        const struct fixture_patches fixtures[] = {
            FIXTURE(pthread_tls), FIXTURE(clone_tid), FIXTURE(futex_private), FIXTURE(signal_thread),
        };
#undef FIXTURE
        const struct fixture_patches *selected = NULL;
        for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
            if (!strcmp(argv[2], fixtures[i].name)) selected = &fixtures[i];
        }
        if (!selected) { fputs("unknown thread fixture\n", stderr); return 2; }
        main_sites = selected->sites;
        main_stubs = selected->stubs;
        main_count = selected->count;
        main_stub_size = selected->size;
        guest_name = guest_path = selected->name;
        argv += 2;
        argc -= 2;
    }
    trace = getenv("TRACE_GUEST") != NULL;
    uint8_t *arena = mmap(NULL, 2 * slot_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (arena == MAP_FAILED) fail("allocate MAP_JIT");
    program = read_image(3, arena);
    interpreter = read_image(4, arena + slot_size);
    close(3);
    close(4);
    pthread_jit_write_protect_np(0);
    install_image(&program);
    install_image(&interpreter);
    uint32_t *restorer = (uint32_t *)(arena + slot_size - page_size);
    restorer[0] = 0xd2801168; // mov x8, #139 (Linux AArch64 rt_sigreturn)
    restorer[1] = guest_trap;
    sys_icache_invalidate(restorer, 8);
    signal_restorer = (uintptr_t)restorer;
    if (!getenv("KEEP_PHYSICAL_X18")) {
        size_t interpreter_sites = sizeof(musl_sites) / sizeof(musl_sites[0]);
        install_x18(&program, main_sites, main_count, main_stubs, main_stub_size);
        install_x18(&interpreter, musl_sites, interpreter_sites, musl_stubs, sizeof(musl_stubs));
        fprintf(stderr, "virtualized x18 at %zu + %zu instruction sites\n", main_count, interpreter_sites);
    }
    pthread_jit_write_protect_np(1);
    fprintf(stderr, "AArch64 ELF and musl: patched %zu syscalls and %zu TLS instructions, host page size %zu\n",
            program.patched + interpreter.patched, program.tls_patched + interpreter.tls_patched, page_size);

    uint8_t *stack = map_guest_data(host_stack_size, PROT_READ | PROT_WRITE);
    if (stack == MAP_FAILED) fail("allocate guest main stack");
    uint8_t *stack_top = stack + host_stack_size;
    uintptr_t *sp = (uintptr_t *)(stack_top - (size_t)(argc + 54) * sizeof(uintptr_t));
    sp = (uintptr_t *)((uintptr_t)sp & ~(uintptr_t)15);
    uintptr_t *next = sp;
    *next++ = (uintptr_t)argc;
    *next++ = (uintptr_t)guest_name;
    for (int i = 1; i < argc; i++) *next++ = (uintptr_t)argv[i];
    *next++ = 0;
    *next++ = (uintptr_t)"PATH=/bin:/usr/bin";
    *next++ = 0;
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    const uintptr_t aux[] = {
        3, program.phdr, 4, sizeof(struct elf_segment), 5, program.header->phnum, 6, page_size,
        7, (uintptr_t)interpreter.base, 8, 0, 9, (uintptr_t)program.base + program.header->entry,
        11, 1000, 12, 1000, 13, 1000, 14, 1000, 16, 3, 17, 100, 23, 0,
        25, (uintptr_t)random, 31, (uintptr_t)guest_path, 0, 0,
    };
    memcpy(next, aux, sizeof(aux));

    static struct guest_thread main_thread = { .tid = 1 };
    attach_thread(&main_thread);
    struct sigaction action = { .sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK };
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGUSR2);
    if (sigaction(SIGTRAP, &action, NULL) || sigaction(SIGUSR1, &action, NULL) || sigaction(SIGSEGV, &action, NULL) ||
        sigaction(SIGBUS, &action, NULL) || sigaction(SIGILL, &action, NULL) || sigaction(SIGUSR2, &action, NULL)) fail("sigaction");
    guest_signal_add(&main_thread.signals, main_thread.tid, pthread_self(), 0);
    if (!sigsetjmp(main_thread.host_return, 1)) enter_elf(sp, interpreter.base + interpreter.header->entry);
    guest_signal_remove(&main_thread.signals);
    if (main_thread.clear_tid) {
        __atomic_store_n(main_thread.clear_tid, 0, __ATOMIC_RELEASE);
        guest_futex(main_thread.clear_tid, 1, 1, NULL, 0, NULL);
    }
    while (atomic_load(&live_threads) > 1) sched_yield();
    return main_thread.exit_code;
}
