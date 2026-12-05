#include "darwin_guest.h"
#include "../core/dns.h"
#include "../core/egress.h"
#include "../core/mm.h"
#include "../perf/darwin/perf.h"
#ifdef ELF_RUNTIME_FIXED_ARM64
#include "fixed_elf.h"
#endif
#include "fixed_native.h"
#include "guest_code.h"
#include "guest_futex.h"
#include "guest_jit.h"
#include "jit_alias.h"
#include "rootfs.h"
#include "session.h"
#include "process.h"
#include "signal_frame.h"
#include "syscall_entry.h"
#include "../core/elf_rebase.h"
#include "../core/timezone.h"
#include "../core/vdso.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

enum {
    ELF_FD = WORKER_ELF_FD, ROOTFS_FD = WORKER_BROKER_FD,
    GUEST_STACK_SIZE = 1 << 20, HOST_STACK_SIZE = 1 << 16,
    READ_TLS = 0xd53bd040, WRITE_TLS = 0xd51bd040,
    TLS_READ_TRAP = 0xd420e800, TLS_WRITE_TRAP = 0xd420ec00,
};

#ifdef ELF_RUNTIME_ALPINE
struct x18_site { uint32_t pc, original, branch; };
typedef struct {
    const unsigned char *digest;
    const struct x18_site *sites;
    size_t site_count;
    const uint32_t *stubs;
    size_t stub_size;
} X18Profile;
#define X18_PROFILE(name) {name ## _sha256, name ## _sites, \
    sizeof(name ## _sites) / sizeof(name ## _sites[0]), name ## _stubs, sizeof(name ## _stubs)}
#include "alpine_profile.h"
static const X18Profile busybox_profile = X18_PROFILE(busybox), musl_profile = X18_PROFILE(musl);
static pthread_key_t x18_key;
#if defined(ELF_RUNTIME_NODE) || defined(ELF_RUNTIME_PYTHON) || defined(ELF_RUNTIME_CLI_TOOLS) || defined(ELF_RUNTIME_INSTALL_TOOLS)
#define ELF_RUNTIME_SHARED_LIBRARIES
typedef struct {
    size_t file_size;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    size_t offset, image_size;
    const struct x18_site *sites;
    size_t site_count;
    const uint32_t *stubs;
    size_t stub_size;
} LibraryProfile;
typedef struct {
    X18Profile program;
    size_t loader_offset, main_stubs, image_end;
    int guest_jit;
    const LibraryProfile *libraries;
    size_t library_count;
} ApplicationProfile;
#ifdef ELF_RUNTIME_NODE
#include "node_profile.h"
#endif
#ifdef ELF_RUNTIME_PYTHON
#include "python_profile.h"
#endif
#ifdef ELF_RUNTIME_CLI_TOOLS
#include "cli_profile.h"
#endif
#ifdef ELF_RUNTIME_INSTALL_TOOLS
#include "install_tools_profile.h"
#endif

typedef struct {
    ElfImage plan;
    uintptr_t code_start;
    size_t code_size;
    dev_t device;
    ino_t inode;
    uint64_t file_mapped, bss_mapped;
} LoadedLibrary;

static LoadedLibrary *loaded_libraries;
static const ApplicationProfile *active_application;
#endif
#endif

enum Phase { HOST, GUEST, RESUMING };
typedef struct {
    uint64_t tls, x18, clear_tid;
    void *dispatch_stack, *signal_stack;
    uintptr_t fault_address;
    int fault_signal;
    sigjmp_buf completed;
    _STRUCT_MCONTEXT64 saved;
    volatile sig_atomic_t phase;
    volatile sig_atomic_t status;
    unsigned tid;
} GuestThread;

static _Thread_local GuestThread guest;
static pthread_mutex_t process_lock;
static pthread_cond_t thread_exited = PTHREAD_COND_INITIALIZER;
static unsigned live_threads = 1, next_tid;

static struct {
    GuestMemory memory;
    GuestRegion code[2];
    unsigned char *arena;
    size_t arena_size;
    GuestAddress vdso;
    GuestAddress pending_sp;
    GuestAddress pending_entry;
    int exec_pending;
    int rootfs;
    int trace;
    int diagnostic_fd;
    int syscall_stats;
    uint64_t signal_syscalls;
    GuestRegion linked_image;
    uintptr_t rebased_image;
    SyscallEntries syscalls;
} execution;

extern void enter_guest(uintptr_t sp, uintptr_t pc) __attribute__((noreturn));

static int report(const char *what) {
    fprintf(stderr, "elfrun: %s\n", what);
    return 125;
}

static void free_elf(unsigned char *bytes, size_t size) {
    if (bytes) munmap(bytes, size);
}

static unsigned char *read_elf(int fd, size_t *size, int executable) {
    struct stat info;
    if (fstat(fd, &info)) return NULL;
    if (!S_ISREG(info.st_mode) || info.st_size <= 0 || (uint64_t)info.st_size > SIZE_MAX) {
        errno = ENOEXEC;
        return NULL;
    }
    if (executable && execution.rootfs >= 0 && !(info.st_mode & 0111)) {
        errno = EACCES;
        return NULL;
    }
    *size = (size_t)info.st_size;
    unsigned char *bytes = mmap(NULL, *size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (bytes == MAP_FAILED) return NULL;
    return bytes;
}

static int host_protection(unsigned permissions) {
    int flags = 0;
    if (permissions & GUEST_READ) flags |= PROT_READ;
    if (permissions & GUEST_WRITE) flags |= PROT_WRITE;
    if (permissions & GUEST_EXEC) flags |= PROT_EXEC;
    return flags;
}

static size_t syscall_space(size_t bytes) {
    size_t mask = execution.memory.page_size - 1;
    return bytes > SIZE_MAX - mask ? SIZE_MAX : (bytes + mask) & ~mask;
}

static const char *map_image(const unsigned char *bytes, ElfImage *image, GuestRegion *mapped,
                             GuestRegion *code, unsigned char *slot, size_t slot_size, int rewrite_traps,
                             const ElfRebasePlan *rebase) {
    size_t page_mask = execution.memory.page_size - 1;
    uint64_t lowest = UINT64_MAX;
    uint64_t highest = 0;
    for (size_t index = 0; index < image->region_count; ++index) {
        GuestRegion region = image->regions[index];
        uint64_t end = region.start.value + region.size;
        uint64_t start = region.start.value & ~page_mask;
        if (end > UINTPTR_MAX - page_mask)
            return "PT_LOAD outside usable guest address range";
        end = (end + page_mask) & ~page_mask;
        if (index && start < highest)
            return "PT_LOAD segments are out of order or share a Darwin page";
        mapped[index] = (GuestRegion){.start = {start}, .size = end - start, .permissions = region.permissions};
        if (start < lowest) lowest = start;
        if (end > highest) highest = end;
    }

    size_t span = (size_t)(highest - lowest);
    unsigned char *arena = slot;
    if (slot) {
        if (lowest || span > slot_size) return "ELF does not fit the native code slot";
    } else {
        size_t jit_space = execution.memory.page_size == JIT_HOST_PAGE_SIZE ? JIT_HOST_PAGE_SIZE : 0;
        size_t svc_space = syscall_space(syscall_entry_bytes(bytes, image));
        if (span > SIZE_MAX - jit_space || span + jit_space > SIZE_MAX - svc_space)
            return "ELF range leaves no space for its JIT arena";
        size_t code_offset = span + jit_space + svc_space;
        // A large BSS can put the shadow arena outside the 128 MiB BL range.
        // Keep a separate veneer before the image without changing its relative layout.
        size_t near_space = code_offset >= (1u << 27) ? execution.memory.page_size : 0;
        if (code_offset > SIZE_MAX - GUEST_CODE_STATIC_ARENA - execution.memory.page_size - near_space)
            return "ELF range leaves no space for generated code";
        size_t total = near_space + code_offset + GUEST_CODE_STATIC_ARENA + execution.memory.page_size;
        unsigned char *reservation = mmap(NULL, total, PROT_READ | PROT_WRITE | PROT_EXEC,
                                          MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
        if (reservation == MAP_FAILED) return "cannot reserve JIT arena";
        arena = reservation + near_space;
        execution.arena = reservation;
        execution.arena_size = total;
        execution.syscalls = (SyscallEntries){.base = arena + span + jit_space, .capacity = svc_space};
        if (jit_space) guest_jit_set_arena(arena + span, (uintptr_t)arena);
        if (guest_code_init(arena + code_offset, GUEST_CODE_STATIC_ARENA, execution.memory.page_size))
            return "cannot allocate generated code metadata";
        if (near_space) guest_code_set_near_veneers(reservation);
    }

    uint64_t previous_end = lowest;
    size_t next_patch = 0;
    for (size_t index = 0; index < image->region_count; ++index) {
        GuestRegion region = image->regions[index];
        const struct ElfFileSegment *file = &image->file_segments[index];
        GuestRegion pages = mapped[index];
        unsigned char *storage = arena + (pages.start.value - lowest);
        if (pages.start.value > previous_end &&
            mmap(arena + (previous_end - lowest), (size_t)(pages.start.value - previous_end),
                 PROT_NONE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
            return "cannot guard gap between PT_LOAD segments";
        previous_end = pages.start.value + pages.size;
        int executable = region.permissions & GUEST_EXEC;
        if (executable) {
            if (code->size || (region.start.value & 3))
                return "expected one aligned executable PT_LOAD";
            pthread_jit_write_protect_np(0);
        } else {
            // Replace only pages within the arena reserved by this worker.
            if (mmap(storage, (size_t)pages.size, PROT_READ | PROT_WRITE,
                     MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
                return "cannot map PT_LOAD";
        }
        unsigned char *data = storage + (region.start.value - pages.start.value);
        memcpy(data, bytes + file->offset, (size_t)file->size);
        if (rebase) {
            while (next_patch < rebase->count && rebase->patches[next_patch].address - region.start.value < file->size) {
                ElfRebasePatch patch = rebase->patches[next_patch++];
                uint64_t offset = patch.address - region.start.value;
                if (executable || file->size - offset < sizeof(uint64_t) || patch.target - lowest >= span)
                    return "native rebase patch escaped its validated segment";
                uint64_t target = (uintptr_t)arena + (patch.target - lowest);
                memcpy(data + offset, &target, sizeof(target));
            }
        }
        if (executable) {
            uint32_t previous = 0;
            size_t old_stubs = execution.syscalls.used;
            size_t rewrite_size = rewrite_traps ? file->size : 0;
            for (size_t offset = 0; offset + 4 <= rewrite_size; offset += 4) {
                uint32_t instruction;
                memcpy(&instruction, data + offset, sizeof(instruction));
                uint32_t replacement = instruction;
                if (instruction == LINUX_SVC)
                    replacement = syscall_entry_rewrite(&execution.syscalls, previous, (uintptr_t)(data + offset));
                else if (rebase && (instruction & 0xffe0001fu) == 0xd4000001u)
                    replacement = 0xd4200000u; // Keep non-Linux SVC immediates out of the host kernel.
                if ((instruction & ~31u) == READ_TLS) replacement = TLS_READ_TRAP | ((instruction & 31u) << 5);
                if ((instruction & ~31u) == WRITE_TLS) replacement = TLS_WRITE_TRAP | ((instruction & 31u) << 5);
                if (instruction != replacement) memcpy(data + offset, &replacement, sizeof(replacement));
                previous = instruction;
            }
            sys_icache_invalidate(data, (size_t)file->size);
            if (execution.syscalls.used != old_stubs)
                sys_icache_invalidate(execution.syscalls.base + old_stubs, execution.syscalls.used - old_stubs);
            pthread_jit_write_protect_np(1);
            *code = (GuestRegion){.start = {(uintptr_t)data}, .size = file->size, .permissions = region.permissions};
        } else if (mprotect(storage, (size_t)pages.size, host_protection(region.permissions))) {
            return "cannot protect PT_LOAD";
        }
        mapped[index].start.value = (uintptr_t)storage;
    }
    image->entry.value = (uintptr_t)(arena + (image->entry.value - lowest));
    image->phdr.value = (uintptr_t)(arena + (image->phdr.value - lowest));
    if (rebase) {
        if (next_patch != rebase->count) return "native rebase did not consume all pointer fixups";
        execution.linked_image = (GuestRegion){.start = {lowest}, .size = span};
        execution.rebased_image = (uintptr_t)arena;
        if (execution.trace)
            dprintf(execution.diagnostic_fd, "elfrun native rebase: linked=%#llx mapped=%p fixups=%zu\n",
                    lowest, arena, rebase->count);
    }
    return NULL;
}

#ifdef ELF_RUNTIME_ALPINE
static int bind_x18(void) {
    uintptr_t base;
    if (pthread_setspecific(x18_key, &guest.x18)) return -1;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(base));
    // Verify the Darwin layout used by the emitted stubs on every host thread.
    void *const *slots = (void *const *)(base & ~(uintptr_t)7);
    return slots[x18_key] == &guest.x18 ? 0 : -1;
}

static int matches_profile(const unsigned char *bytes, size_t size, const unsigned char *expected) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    return size <= UINT32_MAX && CC_SHA256(bytes, (CC_LONG)size, digest) &&
           !memcmp(digest, expected, sizeof(digest));
}

static int install_x18(unsigned char *base, GuestRegion code, const struct x18_site *sites,
                       size_t count, const uint32_t *stubs, size_t stub_size, size_t stub_offset) {
    if (!count) return 0;
    for (size_t index = 0; index < count; ++index) {
        const struct x18_site *site = &sites[index];
        unsigned char *address = base + site->pc;
        uint64_t offset = (uintptr_t)address - code.start.value;
        uint32_t original;
        if (offset > code.size || code.size - offset < sizeof(original)) return -1;
        memcpy(&original, address, sizeof(original));
        if (original != site->original) return -1;
        memcpy(address, &site->branch, sizeof(site->branch));
    }
    if (stub_size) {
        enum { READ_DARWIN_TSD = 0xd53bd060, LDR_KEY_MARKER = 0xf97ffc00, LDR_KEY_IMMEDIATE = 0x003ffc00 };
        uint32_t *words = (uint32_t *)(base + stub_offset);
        memcpy(words, stubs, stub_size);
        size_t patched = 0;
        for (size_t index = 2; index < stub_size / sizeof(*words); ++index) {
            unsigned reg = words[index] & 31;
            if (words[index] == (LDR_KEY_MARKER | (reg << 5) | reg) &&
                words[index - 2] == (READ_DARWIN_TSD | reg)) {
                words[index] = (words[index] & ~LDR_KEY_IMMEDIATE) | ((uint32_t)x18_key << 10);
                ++patched;
            }
        }
        if (patched < stub_size / 64) return -1;
        sys_icache_invalidate(words, stub_size);
    }
    sys_icache_invalidate((void *)(uintptr_t)code.start.value, code.size);
    return 0;
}
#endif

#ifdef ELF_RUNTIME_SHARED_LIBRARIES
static unsigned linux_map_protection(unsigned permissions) {
    return ((permissions & GUEST_READ) ? 1u : 0u) |
           ((permissions & GUEST_WRITE) ? 2u : 0u) |
           ((permissions & GUEST_EXEC) ? 4u : 0u);
}

static int64_t map_library(int fd, const struct stat *file, const uint64_t args[6]) {
    size_t size;
    unsigned char *bytes = read_elf(fd, &size, 0);
    if (!bytes) return -darwin_linux_errno(errno);
    int64_t result = INT64_MIN;
    for (size_t index = 0; index < active_application->library_count; ++index) {
        const LibraryProfile *profile = &active_application->libraries[index];
        LoadedLibrary *library = &loaded_libraries[index];
        if (profile->file_size != size || !matches_profile(bytes, size, profile->digest)) continue;
        result = -13;
        if (library->plan.region_count) break;

        ElfImage plan;
        const char *error = elf_plan_library(bytes, size, GUEST_AARCH64, &plan);
        if (error) break;
        // musl first reserves the whole image, using the first PT_LOAD's protection.
        // Install the final segments from the verified snapshot in the same slot.
        if (!plan.region_count || plan.region_count > 64 || args[1] != profile->image_size ||
            args[2] != linux_map_protection(plan.regions[0].permissions) ||
            plan.regions[0].start.value || plan.file_segments[0].offset ||
            plan.regions[0].size != plan.file_segments[0].size) {
            elf_plan_destroy(&plan);
            break;
        }
        size_t count = execution.memory.region_count;
        if (mm_reserve_regions(&execution.memory, plan.region_count)) {
            elf_plan_destroy(&plan);
            result = -LINUX_ENOMEM;
            break;
        }
        GuestRegion *regions = execution.memory.regions;
        unsigned char *base = execution.arena + profile->offset;
        GuestRegion code = {0};
        error = map_image(bytes, &plan, regions + count, &code, base, profile->image_size, 0, NULL);
        if (!error && profile->site_count) {
            pthread_jit_write_protect_np(0);
            int invalid = install_x18(base, code, profile->sites, profile->site_count,
                                      profile->stubs, profile->stub_size, profile->image_size);
            pthread_jit_write_protect_np(1);
            if (invalid) error = "native rewrite does not match the shared library";
        }
        if (error) {
            if (execution.trace) dprintf(execution.diagnostic_fd, "elfrun DSO: %s\n", error);
            elf_plan_destroy(&plan);
            result = -8;
            break;
        }
        library->plan = plan;
        library->device = file->st_dev;
        library->inode = file->st_ino;
        library->code_start = code.start.value;
        execution.memory.region_count += plan.region_count;
        // The signal handler can inspect code ranges without taking process_lock.
        __atomic_store_n(&library->code_size, code.size, __ATOMIC_RELEASE);
        result = (uintptr_t)base;
        break;
    }
    free_elf(bytes, size);
    return result;
}

static int64_t library_mmap(const uint64_t args[6]) {
    enum { MAP_FILE_PRIVATE = 0x02, MAP_FILE_FIXED = 0x12, MAP_BSS_FIXED = 0x32 };
    if (!active_application) return INT64_MIN;
    uint64_t flags = args[3];
    if (flags != MAP_FILE_PRIVATE && flags != MAP_FILE_FIXED && flags != MAP_BSS_FIXED) return INT64_MIN;
    struct stat info;
    int fd = -1;
    if (flags != MAP_BSS_FIXED) {
        fd = darwin_guest_file((int)(uint32_t)args[4]);
        if (fd < 0 || fstat(fd, &info) || !S_ISREG(info.st_mode)) return INT64_MIN;
    }
    if (flags == MAP_FILE_PRIVATE) {
        if (args[0] || args[5]) return INT64_MIN;
        for (size_t index = 0; index < active_application->library_count; ++index)
            if (info.st_size == (off_t)active_application->libraries[index].file_size)
                return map_library(fd, &info, args);
        return INT64_MIN;
    }

    uint64_t mask = execution.memory.page_size - 1;
    for (size_t index = 0; index < active_application->library_count; ++index) {
        LoadedLibrary *library = &loaded_libraries[index];
        const LibraryProfile *profile = &active_application->libraries[index];
        uint64_t base = (uintptr_t)execution.arena + profile->offset;
        if (args[0] < base || args[0] - base >= profile->image_size) continue;
        if (flags == MAP_FILE_FIXED && (library->device != info.st_dev || library->inode != info.st_ino))
            return -13;
        for (size_t segment = 1; segment < library->plan.region_count; ++segment) {
            GuestRegion region = library->plan.regions[segment];
            struct ElfFileSegment file = library->plan.file_segments[segment];
            if (args[2] != linux_map_protection(region.permissions)) continue;
            uint64_t end = (region.start.value + region.size + mask) & ~mask;
            uint64_t start = region.start.value & ~mask;
            uint64_t offset = file.offset & ~mask;
            uint64_t *done = &library->file_mapped;
            uint64_t bit = UINT64_C(1) << segment;
            if (flags == MAP_BSS_FIXED) {
                if (!(library->file_mapped & bit) || !(region.permissions & GUEST_WRITE)) continue;
                start = (region.start.value + file.size + mask) & ~mask;
                offset = 0;
                done = &library->bss_mapped;
            }
            // The fixed remaps acknowledge the segments already installed above.
            if (!(*done & bit) && start < end && args[0] == base + start &&
                args[1] == end - start && args[5] == offset) {
                *done |= bit;
                return args[0];
            }
        }
        return -13;
    }
    return INT64_MIN;
}
#endif

static int64_t clone_thread(const uint64_t args[6]);

static int writable_tid(uint64_t address) {
    return !(address & 3) &&
           guest_memory_prefix(&execution.memory, (GuestAddress){address}, sizeof(uint32_t),
                               GUEST_WRITE) == sizeof(uint32_t);
}

static void clear_thread_tid(void) {
    if (guest.clear_tid && writable_tid(guest.clear_tid)) {
        __atomic_store_n((uint32_t *)(uintptr_t)guest.clear_tid, 0, __ATOMIC_RELEASE);
        darwin_futex_wake(guest.clear_tid, 1, 0, UINT32_MAX);
    }
    guest.clear_tid = 0;
}

static void resume_guest(void) __attribute__((noreturn));
static void resume_guest(void) {
    guest.phase = RESUMING;
    raise(SIGUSR1);
    _exit(125);
}

static void default_guest_signal(int number) {
    // Linux default-ignore signals and a continue received by the running task.
    if (number == 17 || number == 18 || number == 23 || number == 28) return;
    static const int native[] = {0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT,
        SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV, SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0,
        SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG, SIGXCPU, SIGXFSZ,
        SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, 0, SIGSYS};
    if ((size_t)number < sizeof(native) / sizeof(native[0]) && native[number]) {
        int signal = native[number];
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigaction(signal, &action, NULL);
        raise(signal);
        if (number >= 19 && number <= 22) return;
    }
    _exit(128 + number);
}

static void deliver_guest_signal(void) {
    LinuxSigAction action;
    uint64_t mask;
    int number;
    while ((number = darwin_guest_next_signal(&action, &mask))) {
        if (!action.handler) {
            default_guest_signal(number);
            continue;
        }
        if (darwin_signal_enter(&execution.memory, &guest.saved, guest.x18, number, &action, mask,
                                 guest_vdso_arm64_sigreturn(execution.vdso))) _exit(139);
        return;
    }
}

static void dispatch_syscall(void) __attribute__((noreturn));
static void dispatch_syscall(void) {
    GuestSyscall call = {.number = guest.saved.__ss.__x[8]};
    for (size_t index = 0; index < 6; ++index)
        call.args[index] = guest.saved.__ss.__x[index];
    PerfSpan syscall_span = perf_begin(PERF_GUEST_SYSCALL);
    perf_process_lock(&process_lock);
    // Supported futex commands only read guest words. Sleeping waiters must
    // not keep every JIT source writable for the duration of the wait.
    int host_writes = call.number != 98;
    if (host_writes) guest_code_host_enter();
    if (execution.syscall_stats) ++execution.signal_syscalls;
    GuestSyscallResult result = {0};
    int64_t mapped_library = INT64_MIN;
#ifdef ELF_RUNTIME_SHARED_LIBRARIES
    if (call.number == 222) mapped_library = library_mmap(call.args);
#endif
    int fork_only = call.number == 220 && call.args[0] == 17;
    if ((fork_only || call.number == 221) &&
        (live_threads != 1 || guest_jit_active() || (fork_only && guest_code_active()))) {
        result = (GuestSyscallResult){.value = -16};
    } else if (call.number == 220 && !fork_only) {
        result = (GuestSyscallResult){.value = clone_thread(call.args)};
    } else if (call.number == 96 || call.number == 178) {
        if (call.number == 96) guest.clear_tid = call.args[0];
        result.value = guest.tid;
    } else if (call.number == 129) { // kill
        result.value = live_threads == 1 || !(int32_t)call.args[1] ?
            darwin_guest_queue_self_signal((int32_t)call.args[0], (int32_t)call.args[1]) : -38;
    } else if (call.number == 139) { // rt_sigreturn
        uint64_t mask;
        if (darwin_signal_return(&execution.memory, &guest.saved, &guest.x18, &mask)) _exit(139);
        darwin_guest_inherit_signal_mask(mask);
        result.value = (int64_t)guest.saved.__ss.__x[0];
    } else if (mapped_library != INT64_MIN) {
        result.value = mapped_library;
        if (mapped_library >= 0) darwin_guest_proc_memory_changed();
    } else {
        // The fork path has no sibling guest threads. No host lock is carried
        // to either branch of fork, including the child that resumes this frame.
        if (fork_only) perf_process_unlock(&process_lock);
        result = linux_aarch64_syscall(&execution.memory, &darwin_guest_host, &call);
        if (fork_only) {
            if (result.value == 0) perf_worker_fork((unsigned)getpid());
            perf_process_lock(&process_lock);
            if (result.value == 0) {
                guest.clear_tid = 0;
                guest.tid = next_tid = (unsigned)getpid();
                syscall_span = (PerfSpan){0};
                syscall_entry_set_pid(guest.tid);
            }
        }
    }
    if (call.number == 279 && result.value >= 0) guest_jit_enable_calls(execution.code[0]);
    if (!host_writes) guest_code_host_enter();
    if (execution.trace) {
        uintptr_t pc = __darwin_arm_thread_state64_get_pc(guest.saved.__ss);
        const char *origin = guest_vdso_trap(execution.vdso, GUEST_AARCH64, pc - 4) ? " [vDSO]" : "";
        dprintf(execution.diagnostic_fd, "elfrun syscall %llu(%#llx,%#llx,%#llx,%#llx,%#llx,%#llx) = %lld%s\n",
                call.number, call.args[0], call.args[1], call.args[2], call.args[3],
                call.args[4], call.args[5], result.value, origin);
    }
    if (execution.trace && result.exited && call.number == 94) guest_jit_report();
    if (execution.syscall_stats && result.exited && call.number == 94 && guest_code_active())
        guest_code_report(execution.diagnostic_fd);
    if (execution.syscall_stats && result.exited && call.number == 94)
        dprintf(execution.diagnostic_fd, "elfrun syscall stats signal=%llu\n", execution.signal_syscalls);
    if (result.exited && call.number == 93) clear_thread_tid();
    if (!result.exited && !execution.exec_pending) {
        guest.saved.__ss.__x[0] = (uint64_t)result.value;
        deliver_guest_signal();
    }
    guest_code_host_leave();
    perf_process_unlock(&process_lock);
    perf_end(PERF_GUEST_SYSCALL, syscall_span, call.number, call.number == 98 ? call.args[1] : 0);
    if (result.exited) {
        perf_worker_flush();
        if (call.number == 94) _exit((int)result.value);
        guest.status = (int)result.value;
        siglongjmp(guest.completed, 1);
    }
    if (execution.exec_pending) {
        execution.exec_pending = 0;
        if (execution.memory.host_view) siglongjmp(guest.completed, 2);
        guest.phase = GUEST;
        enter_guest((uintptr_t)execution.pending_sp.value, (uintptr_t)execution.pending_entry.value);
    }
    resume_guest();
}

static int linux_fault(int signal) {
    switch (signal) {
    case SIGILL: return 4;
    case SIGTRAP: return 5;
    case SIGBUS: return 7;
    case SIGSEGV: return 11;
    default: return 0;
    }
}

static int image_code_contains(uintptr_t pc) {
    for (size_t index = 0; index < sizeof(execution.code) / sizeof(execution.code[0]); ++index) {
        GuestRegion code = execution.code[index];
        if (pc >= code.start.value && code.size >= 4 && pc - code.start.value <= code.size - 4) return 1;
    }
#ifdef ELF_RUNTIME_SHARED_LIBRARIES
    for (size_t index = 0; active_application && index < active_application->library_count; ++index) {
        const LoadedLibrary *library = &loaded_libraries[index];
        size_t size = __atomic_load_n(&library->code_size, __ATOMIC_ACQUIRE);
        if (size >= 4 && pc >= library->code_start && pc - library->code_start <= size - 4) return 1;
    }
#endif
    return 0;
}

static uint64_t register_value(const _STRUCT_ARM_THREAD_STATE64 *state, unsigned number) {
    if (number < 29) return state->__x[number];
    if (number == 29) return __darwin_arm_thread_state64_get_fp(*state);
    if (number == 30) return __darwin_arm_thread_state64_get_lr(*state);
    return 0;
}

static void set_guest_register(_STRUCT_ARM_THREAD_STATE64 *state, unsigned reg, uint64_t value, int virtual_x18) {
    if (reg == 18 && virtual_x18) guest.x18 = value;
    else if (reg < 29) state->__x[reg] = value;
    else if (reg == 29) __darwin_arm_thread_state64_set_fp(*state, value);
    else if (reg == 30) __darwin_arm_thread_state64_set_lr_fptr(*state, (void (*)(void))value);
}

static int replay_jit_store(uintptr_t pc, uintptr_t fault) {
    if (pc % 4 || !image_code_contains(pc)) return 0;
    uint32_t insn = *(const uint32_t *)pc;
    unsigned size = 1u << (insn >> 30);
    int64_t offset;
    if ((insn & 0x3fc00000) == 0x39000000) { // STR[B/H] unsigned immediate
        offset = ((insn >> 10) & 4095) * size;
    } else if ((insn & 0x3fe00c00) == 0x38000000) { // STUR[B/H] signed immediate
        unsigned imm9 = (insn >> 12) & 511;
        offset = (int)imm9 - (imm9 & 256 ? 512 : 0);
    } else {
        return 0;
    }
    unsigned rn = (insn >> 5) & 31;
    const _STRUCT_ARM_THREAD_STATE64 *state = &guest.saved.__ss;
    uint64_t base = rn == 31 ? __darwin_arm_thread_state64_get_sp(*state) : register_value(state, rn);
    uintptr_t address = base + (uint64_t)offset;
    if (fault < address || fault - address >= size) return 0;
    return guest_jit_store(address, register_value(state, insn & 31), size, execution.trace);
}

static int gate_word(uintptr_t address) {
    uintptr_t base = (uintptr_t)execution.arena;
    return address >= base && address - base <= execution.arena_size - sizeof(uint32_t) && !(address & 3) &&
           guest_memory_prefix(&execution.memory, (GuestAddress){address}, sizeof(uint32_t),
                               GUEST_READ | GUEST_WRITE) == sizeof(uint32_t);
}

static void resume_code(uintptr_t pc) __attribute__((noreturn));
static void resume_code(uintptr_t pc) {
    __darwin_arm_thread_state64_set_pc_fptr(guest.saved.__ss, (void (*)(void))pc);
    perf_process_unlock(&process_lock);
    __asm__ volatile("isb" ::: "memory");
    resume_guest();
}

static uintptr_t rebase_guest_address(uintptr_t linked, size_t size, unsigned permissions) {
    uint64_t offset = linked - execution.linked_image.start.value;
    if (!execution.rebased_image || offset >= execution.linked_image.size ||
        size > execution.linked_image.size - offset) return 0;
    uintptr_t mapped = execution.rebased_image + offset;
    return guest_memory_prefix(&execution.memory, (GuestAddress){mapped}, size, permissions) == size ? mapped : 0;
}

static int replay_rebase_pair(uint32_t instruction, uintptr_t fault, unsigned esr) {
    unsigned kind = instruction >> 30, mode = (instruction >> 23) & 3;
    unsigned first = instruction & 31, second = (instruction >> 10) & 31, base = (instruction >> 5) & 31;
    int load = (instruction >> 22) & 1;
    if (first == 18 || second == 18 || base == 18 || kind == 3 || (kind == 1 && (!load || !mode)) ||
        (load && first == second) || ((mode & 1) && base != 31 && (base == first || base == second)) ||
        ((esr & 0x40) != (load ? 0u : 0x40u))) return 0;

    size_t width = kind == 2 ? 8 : 4;
    int immediate = (int)((instruction >> 15) & 127);
    if (immediate & 64) immediate -= 128;
    _STRUCT_ARM_THREAD_STATE64 *state = &guest.saved.__ss;
    uintptr_t original = base == 31 ? __darwin_arm_thread_state64_get_sp(*state) : register_value(state, base);
    uintptr_t updated = original + (uint64_t)(immediate * (int)width);
    uintptr_t address = mode == 1 ? original : updated;
    if (fault < address || fault - address >= 2 * width) return 0;
    uintptr_t mapped = rebase_guest_address(address, 2 * width, load ? GUEST_READ : GUEST_WRITE);
    if (!mapped) return 0;

    if (load) {
        uint64_t a = 0, b = 0;
        memcpy(&a, (const void *)mapped, width);
        memcpy(&b, (const void *)(mapped + width), width);
        set_guest_register(state, first, kind == 1 ? (uint64_t)(int64_t)(int32_t)a : a, 0);
        set_guest_register(state, second, kind == 1 ? (uint64_t)(int64_t)(int32_t)b : b, 0);
    } else {
        uint64_t a = register_value(state, first), b = register_value(state, second);
        memcpy((void *)mapped, &a, width);
        memcpy((void *)(mapped + width), &b, width);
    }
    if (mode & 1) {
        if (base == 31) __darwin_arm_thread_state64_set_sp(*state, updated);
        else set_guest_register(state, base, updated, 0);
    }
    if (execution.trace)
        dprintf(execution.diagnostic_fd, "elfrun native rebase pair: linked=%p mapped=%p width=%zu\n",
                (void *)address, (void *)mapped, 2 * width);
    return 1;
}

static int replay_rebase_access(uintptr_t pc, uintptr_t fault, unsigned esr) {
    if (!execution.rebased_image || !image_code_contains(pc)) return 0;
    uint32_t instruction = *(const uint32_t *)pc;
    if ((instruction & 0x3e000000u) == 0x28000000u) return replay_rebase_pair(instruction, fault, esr);
    unsigned operation = (instruction >> 22) & 3;
    unsigned base = (instruction >> 5) & 31, data = instruction & 31;
    size_t width = (size_t)1 << (instruction >> 30);
    if (operation > 1 || base == 18 || data == 18 || ((esr & 0x40) != (operation ? 0u : 0x40u)))
        return 0;
    _STRUCT_ARM_THREAD_STATE64 *state = &guest.saved.__ss;
    uint64_t displacement;
    int writeback = 0, post_index = 0;
    if ((instruction & 0x3f000000u) == 0x39000000u) {
        displacement = ((instruction >> 10) & 4095) * width;
    } else if ((instruction & 0x3f200000u) == 0x38000000u) {
        unsigned mode = (instruction >> 10) & 3;
        if (mode == 2 || (mode && base != 31 && base == data)) return 0;
        writeback = mode != 0;
        post_index = mode == 1;
        unsigned immediate = (instruction >> 12) & 511;
        displacement = (uint64_t)((int)immediate - (immediate & 256 ? 512 : 0));
    } else if ((instruction & 0x3fa00c00u) == 0x38200800u) {
        unsigned index = (instruction >> 16) & 31, extension = (instruction >> 13) & 7;
        if (index == 18 || !(extension & 2)) return 0;
        displacement = register_value(state, index);
        if (!(extension & 1))
            displacement = extension & 4 ? (uint64_t)(int64_t)(int32_t)displacement : (uint32_t)displacement;
        if (instruction & (1u << 12)) displacement <<= instruction >> 30;
    } else {
        return 0;
    }
    uintptr_t original = base == 31 ? __darwin_arm_thread_state64_get_sp(*state) : register_value(state, base);
    uintptr_t updated = original + displacement;
    uintptr_t address = post_index ? original : updated;
    if (fault < address || fault - address >= width) return 0;
    uintptr_t mapped = rebase_guest_address(address, width, operation ? GUEST_READ : GUEST_WRITE);
    if (!mapped) return 0;
    uint64_t value = 0;
    if (operation) {
        memcpy(&value, (const void *)mapped, width);
        set_guest_register(state, data, value, 0);
    } else {
        value = register_value(state, data);
        memcpy((void *)mapped, &value, width);
    }
    if (writeback) {
        if (base == 31) __darwin_arm_thread_state64_set_sp(*state, updated);
        else set_guest_register(state, base, updated, 0);
    }
    if (execution.trace)
        dprintf(execution.diagnostic_fd, "elfrun native rebase data: linked=%p mapped=%p width=%zu\n",
                (void *)address, (void *)mapped, width);
    return 1;
}

static uintptr_t generated_control(uint32_t trap, GuestCodeLocation location) {
    uint32_t insn = location.instruction;
    uintptr_t next = location.pc + 4, target = next;
    if (trap == GUEST_CODE_BRANCH_TRAP) {
        uint32_t branch = insn & 0xfffffc1f;
        if (branch == 0xd61f0000 || branch == 0xd63f0000 || branch == 0xd65f0000) {
            unsigned reg = (insn >> 5) & 31;
            target = reg == 18 ? guest.x18 : register_value(&guest.saved.__ss, reg);
            if (branch == 0xd63f0000)
                __darwin_arm_thread_state64_set_lr_fptr(guest.saved.__ss, (void (*)(void))next);
        } else {
            target = guest_code_branch(insn, location.pc);
            if ((insn & 0xfc000000) == 0x94000000)
                __darwin_arm_thread_state64_set_lr_fptr(guest.saved.__ss, (void (*)(void))next);
        }
    } else if (trap == GUEST_CODE_ADDRESS_TRAP) {
        uintptr_t address = guest_code_address(insn, location.pc);
        if ((insn & 0x1f000000) == 0x10000000) {
            guest.x18 = address;
        } else {
            unsigned kind = insn >> 30;
            size_t size = kind == 1 ? sizeof(uint64_t) : sizeof(uint32_t);
            if (guest_memory_prefix(&execution.memory, (GuestAddress){address}, size, GUEST_READ) != size)
                return 0;
            uint64_t value = 0;
            memcpy(&value, (const void *)address, size);
            guest.x18 = kind == 2 ? (uint64_t)(int64_t)(int32_t)value : value;
        }
    }
    uintptr_t shadow = guest_code_enter(&execution.memory, target, execution.trace);
    return shadow ? shadow : target;
}

static void dispatch_fault(void) __attribute__((noreturn));
static void dispatch_fault(void) {
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(guest.saved.__ss);
    uintptr_t address = guest.fault_address;
    unsigned esr = guest.saved.__es.__esr;
    unsigned exception = esr >> 26;
    perf_process_lock(&process_lock);
    GuestCodeLocation location;
    int generated = guest_code_location(pc, &location);
    if (guest.fault_signal == SIGTRAP && generated) {
        uintptr_t target = generated_control(*(const uint32_t *)pc, location);
        if (target) resume_code(target);
    }
    if (exception == 0x20 && pc == address) {
        uintptr_t rebased = !(pc & 3) ? rebase_guest_address(pc, 4, GUEST_EXEC) : 0;
        if (rebased && image_code_contains(rebased)) {
            if (execution.trace)
                dprintf(execution.diagnostic_fd, "elfrun native rebase branch: linked=%p mapped=%p\n",
                        (void *)pc, (void *)rebased);
            resume_code(rebased);
        }
        uintptr_t target = guest_code_enter(&execution.memory, pc, execution.trace);
        if (target) {
            uintptr_t caller = __darwin_arm_thread_state64_get_lr(guest.saved.__ss) - 4;
            if (!(caller & 3) && image_code_contains(caller)) {
                uint32_t instruction = __atomic_load_n((const uint32_t *)caller, __ATOMIC_RELAXED);
                unsigned reg = (instruction >> 5) & 31;
                if (reg < 30 && reg != 18 && register_value(&guest.saved.__ss, reg) == pc)
                    guest_code_link_call(caller, pc, execution.trace);
            }
            resume_code(target);
        }
    }
    if (exception == 0x24 && (esr & 0x40) && (esr & 0x3c) == 0x0c &&
        guest_code_write_fault(&execution.memory, address))
        resume_code(pc);
    if (exception == 0x24 && replay_rebase_access(pc, address, esr)) resume_code(pc + 4);
    if (exception == 0x24 && (esr & 0x40) && replay_jit_store(pc, address)) {
        __darwin_arm_thread_state64_set_pc_fptr(guest.saved.__ss, (void (*)(void))(pc + 4));
        perf_process_unlock(&process_lock);
        resume_guest();
    }
    GuestJitCall call;
    if (exception == 0x20 && pc == address && guest_jit_retain(pc, &call, execution.trace)) {
        uintptr_t entered = guest.saved.__ss.__x[0], gate = guest.saved.__ss.__x[1];
        if (!call.gated || (gate_word(entered) && gate_word(gate))) {
            perf_process_unlock(&process_lock);
            __asm__ volatile("isb" ::: "memory");
            int result = call.entry(entered, gate);
            guest_jit_release(&call);
            guest.saved.__ss.__x[0] = (uint32_t)result;
            __darwin_arm_thread_state64_set_pc_fptr(guest.saved.__ss,
                (void (*)(void))__darwin_arm_thread_state64_get_lr(guest.saved.__ss));
            resume_guest();
        }
        guest_jit_release(&call);
    }
    GuestAddress instruction_address = {pc};
    int execute_permission_fault = exception == 0x20 && ((esr & 0x3c) == 0x0c ||
        (guest_memory_prefix(&execution.memory, instruction_address, 1, 0) == 1 &&
         guest_memory_prefix(&execution.memory, instruction_address, 1, GUEST_EXEC) == 0));
    GuestAddress data_address = {address};
    unsigned access = esr & 0x40 ? GUEST_WRITE : GUEST_READ;
    int data_permission_fault = exception == 0x24 && (esr & 0x3c) == 0x0c &&
        ((execution.rebased_image && address - execution.rebased_image < execution.linked_image.size) ||
         (guest_memory_prefix(&execution.memory, data_address, 1, 0) == 1 &&
          guest_memory_prefix(&execution.memory, data_address, 1, access) == 0));
    int fault = guest_jit_overlaps(address, 1) || execute_permission_fault || data_permission_fault ?
                11 : linux_fault(guest.fault_signal);
    perf_process_unlock(&process_lock);
    if (execution.trace)
        dprintf(execution.diagnostic_fd, "elfrun fault signal=%d pc=%p address=%p esr=%#x guest_pc=%p insn=%08x; program %llx, interpreter %llx\n",
                guest.fault_signal, (void *)pc, (void *)address, esr,
                (void *)(generated ? location.pc : pc),
                generated ? location.instruction : (image_code_contains(pc) ? *(const uint32_t *)pc : 0),
                execution.code[0].start.value, execution.code[1].start.value);
    _exit(128 + fault);
}

static void capture_signal(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    _STRUCT_ARM_THREAD_STATE64 *state = &uc->uc_mcontext->__ss;
    if (signal == SIGUSR1 && guest.phase == RESUMING) {
        *state = guest.saved.__ss;
        uc->uc_mcontext->__ns = guest.saved.__ns;
        guest.phase = GUEST;
        return;
    }
    if (guest.phase != GUEST) _exit(125);
    uintptr_t pc = __darwin_arm_thread_state64_get_pc(*state);
    if (signal == SIGSEGV || signal == SIGBUS) {
        unsigned esr = uc->uc_mcontext->__es.__esr;
        if ((esr >> 26) == 0x24 && (esr & 0x40)) {
            uintptr_t sp = __darwin_arm_thread_state64_get_sp(*state);
            unsigned reg;
            if (guest_code_retry_veneer_spill(pc, (uintptr_t)info->si_addr, &sp, &reg)) {
                uintptr_t target = register_value(state, reg);
                __darwin_arm_thread_state64_set_sp(*state, sp);
                __darwin_arm_thread_state64_set_pc_fptr(*state, (void (*)(void))target);
                return;
            }
        }
    }
    uint32_t instruction = 0;
    GuestCodeLocation location;
    int generated = 0;
    if (signal == SIGTRAP) {
        generated = guest_code_location(pc, &location);
        if (generated || image_code_contains(pc) || syscall_entry_is_trap(&execution.syscalls, pc) ||
            guest_vdso_trap(execution.vdso, GUEST_AARCH64, pc))
            instruction = *(const uint32_t *)pc;
        if (generated && (location.instruction & 0xffe0001f) == 0xd4200000)
            instruction = 0; // Keep a guest BRK distinct from a generated runtime trap.
    } else if (signal == SIGILL && guest_code_available() && image_code_contains(pc)) {
        uint32_t original = *(const uint32_t *)pc;
        uint32_t replacement = guest_code_cache_instruction(original);
        if (replacement != original) {
            // Cache maintenance on the logical data address is advisory.
            // The shadow is synchronized when its generation is published.
            if (replacement == 0xd503201f) {
                __darwin_arm_thread_state64_set_pc_fptr(*state, (void (*)(void))(pc + 4));
                return;
            }
            instruction = replacement;
        }
    }
#ifdef ELF_RUNTIME_SHARED_LIBRARIES
    if (instruction == 0xd420f000 && active_application) {
        uintptr_t target = guest.x18;
        __darwin_arm_thread_state64_set_pc_fptr(*state, (void (*)(void))target);
        return;
    }
#endif
    uint32_t tls_op = instruction & ~(31u << 5);
    if (tls_op == TLS_READ_TRAP || tls_op == TLS_WRITE_TRAP || tls_op == GUEST_CODE_CTR_TRAP) {
        unsigned reg = (instruction >> 5) & 31u;
        int virtual_x18 = generated || execution.code[1].size;
        if (tls_op == TLS_WRITE_TRAP)
            guest.tls = reg == 18 && virtual_x18 ? guest.x18 : register_value(state, reg);
        else
            set_guest_register(state, reg, tls_op == GUEST_CODE_CTR_TRAP ? 0x8004c004u : guest.tls, virtual_x18);
        __darwin_arm_thread_state64_set_pc_fptr(*state, (void (*)(void))(pc + 4));
        return;
    }
    if (signal == SIGSEGV || signal == SIGBUS ||
        (generated && (instruction == GUEST_CODE_NEXT_TRAP || instruction == GUEST_CODE_BRANCH_TRAP ||
                       instruction == GUEST_CODE_ADDRESS_TRAP))) {
        guest.saved = *uc->uc_mcontext;
        guest.fault_address = (uintptr_t)info->si_addr;
        guest.fault_signal = signal;
        __darwin_arm_thread_state64_set_sp(*state, (uintptr_t)guest.dispatch_stack + HOST_STACK_SIZE);
        __darwin_arm_thread_state64_set_pc_fptr(*state, dispatch_fault);
        guest.phase = HOST;
        return;
    }
    if (instruction == SYSCALL_TRAP) {
        guest.saved = *uc->uc_mcontext;
        uintptr_t next = (generated ? location.pc : pc) + 4;
        __darwin_arm_thread_state64_set_pc_fptr(guest.saved.__ss, (void (*)(void))next);
        __darwin_arm_thread_state64_set_sp(*state, (uintptr_t)guest.dispatch_stack + HOST_STACK_SIZE);
        __darwin_arm_thread_state64_set_pc_fptr(*state, dispatch_syscall);
        guest.phase = HOST;
        return;
    }
    int fault = linux_fault(signal);
    if (execution.trace)
        dprintf(execution.diagnostic_fd, "elfrun signal %d at PC %p, address %p; program %llx, interpreter %llx\n",
                signal, (void *)pc, info->si_addr,
                execution.code[0].start.value, execution.code[1].start.value);
    _exit(fault ? 128 + fault : 125);
}

static int allocate_thread_stacks(void **dispatch_out, void **alternate_out) {
    void *dispatch = mmap(NULL, HOST_STACK_SIZE, PROT_READ | PROT_WRITE,
                          MAP_ANON | MAP_PRIVATE, -1, 0);
    void *alternate = mmap(NULL, HOST_STACK_SIZE, PROT_READ | PROT_WRITE,
                           MAP_ANON | MAP_PRIVATE, -1, 0);
    if (dispatch == MAP_FAILED || alternate == MAP_FAILED) {
        if (dispatch != MAP_FAILED) munmap(dispatch, HOST_STACK_SIZE);
        if (alternate != MAP_FAILED) munmap(alternate, HOST_STACK_SIZE);
        return -1;
    }
    *dispatch_out = dispatch;
    *alternate_out = alternate;
    return 0;
}

static int attach_thread_stacks(void *dispatch, void *alternate) {
    guest.dispatch_stack = dispatch;
    guest.signal_stack = alternate;
    stack_t stack = {.ss_sp = alternate, .ss_size = HOST_STACK_SIZE};
    if (sigaltstack(&stack, NULL)) {
        munmap(dispatch, HOST_STACK_SIZE);
        munmap(alternate, HOST_STACK_SIZE);
        return -1;
    }
    return 0;
}

static int install_thread_stack(void) {
    void *dispatch, *alternate;
    if (allocate_thread_stacks(&dispatch, &alternate)) return -1;
    return attach_thread_stacks(dispatch, alternate);
}

static int install_signals(void) {
    struct sigaction action = {.sa_sigaction = capture_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    const int signals[] = {SIGTRAP, SIGUSR1, SIGILL, SIGSEGV, SIGBUS};
    for (size_t index = 0; index < sizeof(signals) / sizeof(signals[0]); ++index)
        if (sigaction(signals[index], &action, NULL)) return -1;
    return 0;
}

static int use_fixed_native(void) {
#ifdef ELF_RUNTIME_FIXED_ARM64
    return getenv(WORKER_FIXED_NATIVE_ENV) != NULL;
#else
    return 1;
#endif
}

static int run_guest(GuestAddress sp, GuestAddress entry) {
    int outcome = sigsetjmp(guest.completed, 1);
    if (!outcome) {
        guest.phase = GUEST;
        enter_guest((uintptr_t)sp.value, (uintptr_t)entry.value);
    }
    if (outcome == 2) {
        if (use_fixed_native())
            return fixed_native_run(&execution.memory, execution.pending_sp, execution.pending_entry,
                                    &process_lock, execution.diagnostic_fd, execution.trace);
#ifdef ELF_RUNTIME_FIXED_ARM64
        return fixed_elf_run(&execution.memory, execution.pending_sp, execution.pending_entry,
                             &process_lock, execution.diagnostic_fd, execution.trace);
#endif
    }
    perf_process_lock(&process_lock);
    while (live_threads > 1) perf_process_cond_wait(&thread_exited, &process_lock);
    perf_process_unlock(&process_lock);
    return guest.status;
}

typedef struct {
    _STRUCT_MCONTEXT64 saved;
    uint64_t tls, x18, signal_mask, set_tid, clear_tid;
    void *dispatch_stack, *signal_stack;
    unsigned tid;
} ThreadStart;

static void *enter_thread(void *argument) {
    ThreadStart *start = argument;
    guest.saved = start->saved;
    guest.tls = start->tls;
    guest.x18 = start->x18;
    guest.tid = start->tid;
    perf_worker_thread(guest.tid);
    guest.clear_tid = start->clear_tid;
    uint64_t set_tid = start->set_tid;
    darwin_guest_inherit_signal_mask(start->signal_mask);
    if (attach_thread_stacks(start->dispatch_stack, start->signal_stack)) _exit(125);
    free(start);
#ifdef ELF_RUNTIME_ALPINE
    if (bind_x18()) _exit(report("Darwin thread storage layout does not match the x18 stubs"));
#endif
    // The creator holds this lock until it publishes CLONE_PARENT_SETTID.
    perf_process_lock(&process_lock);
    if (set_tid && writable_tid(set_tid))
        __atomic_store_n((uint32_t *)(uintptr_t)set_tid, guest.tid, __ATOMIC_RELEASE);
    perf_process_unlock(&process_lock);
    pthread_jit_write_protect_np(1);
    if (!sigsetjmp(guest.completed, 1)) resume_guest();
    stack_t disabled = {.ss_flags = SS_DISABLE};
    sigaltstack(&disabled, NULL);
    munmap(guest.signal_stack, HOST_STACK_SIZE);
    munmap(guest.dispatch_stack, HOST_STACK_SIZE);
    perf_process_lock(&process_lock);
    --live_threads;
    pthread_cond_signal(&thread_exited);
    perf_process_unlock(&process_lock);
    perf_worker_flush();
    return NULL;
}

static int64_t clone_thread(const uint64_t args[6]) {
    enum {
        SHARED_THREAD = 0x10f00, SYSVSEM = 0x40000, SETTLS = 0x80000, PARENT_SETTID = 0x100000,
        CHILD_CLEARTID = 0x200000, DETACHED = 0x400000, CHILD_SETTID = 0x1000000,
    };
    uint64_t flags = args[0];
    if ((flags & SHARED_THREAD) != SHARED_THREAD ||
        (flags & ~(SHARED_THREAD | SYSVSEM | SETTLS | PARENT_SETTID | CHILD_CLEARTID | DETACHED | CHILD_SETTID)))
        return -38;
    uintptr_t sp = args[1];
    if (sp < JIT_GUEST_PAGE_SIZE || sp % 16 ||
        guest_memory_prefix(&execution.memory, (GuestAddress){sp - JIT_GUEST_PAGE_SIZE},
                            JIT_GUEST_PAGE_SIZE, GUEST_WRITE) != JIT_GUEST_PAGE_SIZE) return -14;
    if (((flags & PARENT_SETTID) && !writable_tid(args[2])) ||
        ((flags & (CHILD_SETTID | CHILD_CLEARTID)) && !writable_tid(args[4]))) return -14;
    if (next_tid >= INT32_MAX) return -11;
    ThreadStart *start = malloc(sizeof(*start));
    if (!start) return -12;
    unsigned tid = ++next_tid;
    *start = (ThreadStart){
        .saved = guest.saved, .tls = flags & SETTLS ? args[3] : guest.tls, .x18 = guest.x18,
        .signal_mask = darwin_guest_signal_mask(), .set_tid = flags & CHILD_SETTID ? args[4] : 0,
        .clear_tid = flags & CHILD_CLEARTID ? args[4] : 0, .tid = tid,
    };
    if (allocate_thread_stacks(&start->dispatch_stack, &start->signal_stack)) {
        free(start);
        return -12;
    }
    start->saved.__ss.__x[0] = 0;
    __darwin_arm_thread_state64_set_sp(start->saved.__ss, sp);
    ++live_threads;
    pthread_t child;
    int error = pthread_create(&child, NULL, enter_thread, start);
    if (error) {
        --live_threads;
        munmap(start->dispatch_stack, HOST_STACK_SIZE);
        munmap(start->signal_stack, HOST_STACK_SIZE);
        free(start);
        return -darwin_linux_errno(error);
    }
    pthread_detach(child);
    if (flags & PARENT_SETTID)
        __atomic_store_n((uint32_t *)(uintptr_t)args[2], tid, __ATOMIC_RELEASE);
    return tid;
}

typedef struct {
    unsigned char *data;
    size_t size;
    ElfImage plan;
} InputImage;

typedef struct {
    InputImage program;
    InputImage interpreter;
    ElfRebasePlan rebase;
    int rebased;
    int use_shadow;
#ifdef ELF_RUNTIME_ALPINE
    const X18Profile *rewrite;
#endif
#ifdef ELF_RUNTIME_SHARED_LIBRARIES
    const ApplicationProfile *application;
#endif
} InputProgram;

static const char *read_image(int fd, InputImage *image, int *failure) {
    image->data = read_elf(fd, &image->size, 1);
    int error = errno;
    close(fd);
    if (!image->data) {
        *failure = error;
        return error == EACCES ? "ELF descriptor is not executable" : "cannot read ELF descriptor";
    }
    return elf_plan_executable(image->data, image->size, GUEST_AARCH64, &image->plan);
}

static void destroy_input(InputProgram *input) {
    free_elf(input->program.data, input->program.size);
    free_elf(input->interpreter.data, input->interpreter.size);
    elf_plan_destroy(&input->program.plan);
    elf_plan_destroy(&input->interpreter.plan);
    elf_rebase_destroy(&input->rebase);
}

static const char *prepare_program(int fd, InputProgram *input, int *failure) {
    *failure = ENOEXEC;
    const char *error = read_image(fd, &input->program, failure);
    if (!error && input->program.plan.fixed && getenv(WORKER_NATIVE_REBASE_ENV) &&
        !getenv(WORKER_AOT_EXPORT_ENV) && !getenv("ELFRUN_FIXED_AOT")) {
        const char *reason = elf_rebase_plan(input->program.data, input->program.size, &input->program.plan,
                                             &input->rebase);
        input->rebased = !reason;
        if (reason && execution.trace)
            dprintf(execution.diagnostic_fd, "elfrun native rebase deferred: %s\n", reason);
    }
    if (error || !input->program.plan.interpreter) return error;
    if (execution.rootfs < 0) { *failure = ENOENT; return "dynamic ELF requires --rootfs"; }
    if (input->program.plan.fixed) {
        int interpreter = rootfs_request_open(execution.rootfs, input->program.plan.interpreter);
        if (interpreter < 0) { *failure = errno; return "cannot open PT_INTERP in rootfs"; }
        error = read_image(interpreter, &input->interpreter, failure);
        if (error) return error;
        if (input->interpreter.plan.fixed || input->interpreter.plan.interpreter)
            return "translated ELF requires an ET_DYN interpreter without PT_INTERP";
        return NULL;
    }
#ifdef ELF_RUNTIME_ALPINE
    if (matches_profile(input->program.data, input->program.size, busybox_profile.digest))
        input->rewrite = &busybox_profile;
#ifdef ELF_RUNTIME_SHARED_LIBRARIES
    const ApplicationProfile *applications[] = {
#ifdef ELF_RUNTIME_NODE
        &node_profile,
#endif
#ifdef ELF_RUNTIME_PYTHON
        &python_profile,
#endif
#ifdef ELF_RUNTIME_CLI_TOOLS
        &rg_profile, &tmux_profile, &vim_profile,
#endif
#ifdef ELF_RUNTIME_INSTALL_TOOLS
        &bash_profile, &curl_profile,
#ifdef ELF_RUNTIME_INSTALL_ZSTD
        &zstd_profile,
#endif
#endif
    };
    for (size_t index = 0; !input->rewrite && index < sizeof(applications) / sizeof(applications[0]); ++index) {
        const ApplicationProfile *profile = applications[index];
        if (matches_profile(input->program.data, input->program.size, profile->program.digest)) {
            input->rewrite = &profile->program;
            input->application = profile;
        }
    }
#endif
#ifdef ELF_RUNTIME_MUSL_FIXTURES
    for (size_t index = 0; !input->rewrite && index < sizeof(musl_fixtures) / sizeof(musl_fixtures[0]); ++index)
        if (matches_profile(input->program.data, input->program.size, musl_fixtures[index].digest))
            input->rewrite = &musl_fixtures[index];
#endif
    if (input->rewrite && !fixed_native_active()) {
        int interpreter = rootfs_request_open(execution.rootfs, input->program.plan.interpreter);
        if (interpreter < 0) { *failure = errno; return "cannot open PT_INTERP in rootfs"; }
        error = read_image(interpreter, &input->interpreter, failure);
        if (error) return error;
        if (!input->interpreter.plan.interpreter &&
            matches_profile(input->interpreter.data, input->interpreter.size, musl_profile.digest))
            return NULL;
        // Interpreter did not match offline profile: fall through to zero-profile Route B shadow!
        free_elf(input->interpreter.data, input->interpreter.size);
        elf_plan_destroy(&input->interpreter.plan);
        input->interpreter = (InputImage){0};
        input->rewrite = NULL;
    }
#endif
    // Zero-profile Route B dynamic shadow path: runs ANY dynamic ARM64 ELF + PT_INTERP without offline Python profiles!
    int interpreter = rootfs_request_open(execution.rootfs, input->program.plan.interpreter);
    if (interpreter < 0) { *failure = errno; return "cannot open PT_INTERP in rootfs"; }
    error = read_image(interpreter, &input->interpreter, failure);
    if (error) return error;
    if (input->interpreter.plan.fixed || input->interpreter.plan.interpreter)
        return "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    input->use_shadow = 1;
    return NULL;
}

static const char *install_program(InputProgram *input, const char *execfn, size_t argc, char **argv,
                                  size_t envc, char **envp, GuestAddress *sp, GuestAddress *entry) {
    size_t count = input->program.plan.region_count + input->interpreter.plan.region_count;
    GuestRegion *mapped = calloc(count + 1, sizeof(*mapped));
    if (!mapped) return "cannot allocate guest mappings";
    GuestAddress interpreter_base = {0};
    const char *error;
#ifdef ELF_RUNTIME_ALPINE
    if (input->interpreter.data) {
        if (execution.memory.page_size != 16384) return "Alpine profile expects a 16 KiB host page";
        size_t loader_offset = alpine_image_slot, main_stubs = x18_stub_offset;
        size_t image_space = loader_offset + alpine_image_slot;
        size_t shadow_space = 0;
#ifdef ELF_RUNTIME_SHARED_LIBRARIES
        if (input->application) {
            const ApplicationProfile *profile = input->application;
            loader_offset = profile->loader_offset;
            main_stubs = profile->main_stubs;
            image_space = profile->image_end;
            if (profile->guest_jit) shadow_space = GUEST_CODE_NODE_ARENA;
            loaded_libraries = calloc(profile->library_count, sizeof(*loaded_libraries));
            if (!loaded_libraries) return "cannot allocate guest library mappings";
            active_application = profile;
        }
#endif
        size_t main_svc = syscall_entry_bytes(input->program.data, &input->program.plan);
        size_t loader_svc = syscall_entry_bytes(input->interpreter.data, &input->interpreter.plan);
        if (main_svc > SIZE_MAX - loader_svc) return "Alpine syscall stubs exceed the address range";
        size_t svc_space = syscall_space(main_svc + loader_svc);
        if (svc_space > SIZE_MAX - image_space - shadow_space - execution.memory.page_size)
            return "Alpine syscall stubs exceed the address range";
        execution.arena_size = image_space + svc_space + shadow_space + execution.memory.page_size;
        execution.arena = mmap(NULL, execution.arena_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                               MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
        if (execution.arena == MAP_FAILED) return "cannot reserve Alpine JIT arena";
        execution.syscalls = (SyscallEntries){.base = execution.arena + image_space,
                                              .capacity = svc_space};
        if (shadow_space && guest_code_init(execution.arena + image_space + svc_space, shadow_space,
                                            execution.memory.page_size))
            return "cannot allocate generated code metadata";
        unsigned char *musl_base = execution.arena + loader_offset;
        error = map_image(input->program.data, &input->program.plan, mapped, &execution.code[0],
                          execution.arena, main_stubs, 1, NULL);
        if (!error)
            error = map_image(input->interpreter.data, &input->interpreter.plan,
                              mapped + input->program.plan.region_count, &execution.code[1],
                              musl_base, x18_stub_offset, 1, NULL);
        if (error) return error;
        pthread_jit_write_protect_np(0);
        const X18Profile *profile = input->rewrite;
        int invalid = install_x18(execution.arena, execution.code[0], profile->sites, profile->site_count,
                                  profile->stubs, profile->stub_size, main_stubs);
        if (!invalid)
            invalid = install_x18(musl_base, execution.code[1], musl_profile.sites, musl_profile.site_count,
                                  musl_profile.stubs, musl_profile.stub_size, x18_stub_offset);
        pthread_jit_write_protect_np(1);
        if (invalid) return "native rewrite does not match original instructions";
        interpreter_base.value = (uintptr_t)musl_base;
        *entry = input->interpreter.plan.entry;
    } else
#endif
    {
        const ElfRebasePlan *rebase = input->rebased ? &input->rebase : NULL;
        error = map_image(input->program.data, &input->program.plan, mapped, &execution.code[0], NULL, 0, 1, rebase);
        if (error) return error;
        *entry = input->program.plan.entry;
    }
    size_t page = execution.memory.page_size;
    unsigned char *vdso = execution.arena + execution.arena_size - page;
    pthread_jit_write_protect_np(0);
    int invalid_vdso = guest_vdso_build(vdso, page, GUEST_AARCH64, SYSCALL_TRAP);
    if (!invalid_vdso) {
        uint64_t freq = 0, cnt = 0;
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        struct timespec mono_ts = {0}, rt_ts = {0};
        clock_gettime(CLOCK_UPTIME_RAW, &mono_ts);
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(cnt));
        clock_gettime(CLOCK_REALTIME, &rt_ts);
        uint64_t mono_ns = (uint64_t)mono_ts.tv_sec * UINT64_C(1000000000) + (uint64_t)mono_ts.tv_nsec;
        uint64_t rt_ns = (uint64_t)rt_ts.tv_sec * UINT64_C(1000000000) + (uint64_t)rt_ts.tv_nsec;
        guest_vdso_set_clock(vdso, freq, cnt, mono_ns, rt_ns);
    }
    sys_icache_invalidate(vdso, page);
    pthread_jit_write_protect_np(1);
    if (invalid_vdso) return "cannot build the Linux vDSO";
    execution.vdso = (GuestAddress){(uintptr_t)vdso};
    mapped[count] = (GuestRegion){.start = execution.vdso, .size = page, .permissions = GUEST_READ | GUEST_EXEC};
    execution.memory.regions = mapped;
    execution.memory.region_count = count + 1;
    execution.memory.region_capacity = count + 1;
    GuestRegion last = mapped[input->program.plan.region_count - 1];
    darwin_guest_image((uintptr_t)execution.arena, execution.arena_size, last.start.value + last.size);

    size_t guard = execution.memory.page_size;
    unsigned char *stack = mmap(NULL, guard + GUEST_STACK_SIZE, PROT_NONE,
                                MAP_ANON | MAP_PRIVATE, -1, 0);
    if (stack == MAP_FAILED || mprotect(stack + guard, GUEST_STACK_SIZE, PROT_READ | PROT_WRITE))
        return "cannot allocate guest stack";
    stack += guard;
    execution.memory.stack = (GuestRegion){.start = {(uintptr_t)stack}, .size = GUEST_STACK_SIZE,
                                           .permissions = GUEST_READ | GUEST_WRITE};
    unsigned char random[16];
    arc4random_buf(random, sizeof(random));
    if (guest_initial_stack(&input->program.plan, execution.memory.stack, stack,
                            execution.memory.page_size, interpreter_base, execution.vdso, 0, random,
                            execfn, argc, argv, envc, envp, sp))
        return "guest arguments exceed stack capacity";
    return NULL;
}

static void remove_program(void) {
    uint64_t base = (uintptr_t)execution.arena;
    uint64_t end = base + execution.arena_size;
    for (size_t index = 0; index < execution.memory.region_count; ++index) {
        GuestRegion region = execution.memory.regions[index];
        if (region.start.value < base || region.start.value >= end)
            munmap((void *)(uintptr_t)region.start.value, (size_t)region.size);
    }
    munmap(execution.arena, execution.arena_size);
    size_t guard = execution.memory.page_size;
    munmap((void *)(uintptr_t)(execution.memory.stack.start.value - guard),
           (size_t)execution.memory.stack.size + guard);
    mm_clear_regions(&execution.memory);
    execution.memory.stack = (GuestRegion){0};
    execution.vdso = (GuestAddress){0};
    execution.linked_image = (GuestRegion){0};
    execution.rebased_image = 0;
    memset(execution.code, 0, sizeof(execution.code));
    execution.syscalls = (SyscallEntries){0};
#ifdef ELF_RUNTIME_SHARED_LIBRARIES
    for (size_t index = 0; active_application && index < active_application->library_count; ++index)
        elf_plan_destroy(&loaded_libraries[index].plan);
    free(loaded_libraries);
    loaded_libraries = NULL;
    active_application = NULL;
#endif
    guest_jit_reset();
    guest_code_reset();
    guest.tls = guest.x18 = guest.clear_tid = 0;
}

static int replace_program(int fd, const char *path, size_t argc, char **argv, size_t envc, char **envp) {
    InputProgram input = {0};
    int failure;
    const char *error = prepare_program(fd, &input, &failure);
    if (error) {
        destroy_input(&input);
        if (execution.trace) dprintf(execution.diagnostic_fd, "elfrun exec %s: %s\n", path, error);
        return -darwin_linux_errno(failure);
    }

    if (fixed_native_active()) {
        fixed_native_reset(&execution.memory);
        darwin_guest_on_exec();
        GuestAddress new_sp = {0}, new_entry = {0};
        error = fixed_native_install(&execution.memory, &input.program.plan, input.program.data,
                                     &input.interpreter.plan, input.interpreter.data, path, argc, argv, envc, envp,
                                     &new_sp, &new_entry);
        destroy_input(&input);
        if (error) _exit(report(error));
        fixed_native_set_pending_exec(new_sp, new_entry);
        return 0;
    }

    remove_program();
    darwin_guest_on_exec();
    if (input.use_shadow || (input.program.plan.fixed && !input.rebased)) {
        if (input.use_shadow || use_fixed_native()) {
            error = fixed_native_install(&execution.memory, &input.program.plan, input.program.data,
                                         &input.interpreter.plan, input.interpreter.data, path, argc, argv, envc, envp,
                                         &execution.pending_sp, &execution.pending_entry);
            destroy_input(&input);
            if (error) _exit(report(error));
            darwin_guest_set_proc_identity(argc, argv);
            _exit(fixed_native_run(&execution.memory, execution.pending_sp, execution.pending_entry,
                                   &process_lock, execution.diagnostic_fd, execution.trace));
        }
#ifdef ELF_RUNTIME_FIXED_ARM64
        else
            error = fixed_elf_install(&execution.memory, &input.program.plan, input.program.data,
                                      &input.interpreter.plan, input.interpreter.data, path, argc, argv, envc, envp,
                                      &execution.pending_sp, &execution.pending_entry);
#endif
    } else
        error = install_program(&input, path, argc, argv, envc, envp,
                                &execution.pending_sp, &execution.pending_entry);
    destroy_input(&input);
    if (error) _exit(report(error));
    execution.exec_pending = 1;
    return 0;
}

#ifdef ELF_RUNTIME_JIT_PROBE
int jit_alias_probe(const char *mode);
#endif

int main(int argc, char **argv) {
#ifdef ELF_RUNTIME_JIT_PROBE
    if (argc == 3 && !strcmp(argv[1], "--jit-probe") && fcntl(ELF_FD, F_GETFD) == -1 && errno == EBADF)
        return jit_alias_probe(argv[2]);
#endif
    if (argc < 2) return report("worker requires a guest program");
    if (darwin_guest_process_lock_init(&process_lock)) return report("cannot initialize guest process lock");
    execution.memory.page_size = (size_t)getpagesize();
    int broker = fcntl(ROOTFS_FD, F_GETFD) < 0 ? -1 : ROOTFS_FD;
    const char *mount_text = getenv(WORKER_ELF_MOUNT_ENV);
    execution.rootfs = mount_text ? broker : -1;
    const char *trace_env = getenv("ELFRUN_TRACE");
    execution.trace = trace_env != NULL && !strcmp(trace_env, "1");
    execution.syscall_stats = getenv("ELFRUN_SYSCALL_STATS") != NULL;
    execution.diagnostic_fd = STDERR_FILENO;
    if (execution.trace || execution.syscall_stats) {
        // Guest dup2 and close may replace standard error after a fork.
        int fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, WORKER_AOT_FD + 1);
        if (fd >= 0) execution.diagnostic_fd = fd;
    }
    guest.tid = next_tid = (unsigned)getpid();
    perf_worker_start(getenv(VMIA_PERF_CHANNEL_ENV) ? WORKER_PERF_FD : -1, guest.tid);
    syscall_entry_set_pid(next_tid);
#ifdef ELF_RUNTIME_ALPINE
    if (pthread_key_create(&x18_key, NULL) || x18_key >= 4095 || bind_x18())
        return report("Darwin thread storage layout does not match the x18 stubs");
#endif
    int in_instance = execution.rootfs >= 0 && fcntl(WORKER_LIFETIME_FD, F_GETFD) >= 0;
    if (vmia_dns_use_port(getenv(VMIA_DNS_PORT_ENV))) return report("invalid strict DNS endpoint");
    if (vmia_egress_configure(getenv(VMIA_PROXY_WORKER_ENV))) return report("invalid instance proxy");
    if (darwin_guest_init(&execution.memory, execution.rootfs, broker, in_instance, replace_program, &process_lock))
        return report("cannot initialize guest descriptors");
    if (execution.rootfs >= 0 && mount_text) {
        char *end;
        long mount = strtol(mount_text, &end, 10);
        if (*end || end == mount_text || mount < 0 || mount >= ROOTFS_MOUNT_COUNT ||
            darwin_guest_set_executable(ELF_FD, (int)mount))
            return report("cannot retain the guest executable descriptor");
    }
    const char *checkpoint = getenv(WORKER_CHECKPOINT_MODE_ENV);
    int session_save = checkpoint && !strcmp(checkpoint, "session-save");
    int session_restore = checkpoint && !strcmp(checkpoint, "session-restore");
    if (session_save || session_restore) {
        DarwinCheckpointIdentity identity;
        int status = darwin_checkpoint_identity(ELF_FD, &identity);
        if (!status && session_save) status = darwin_checkpoint_reserve();
        if (!status) status = darwin_session_attach(WORKER_SESSION_FD, WORKER_CHECKPOINT_FD, session_save,
                                                    &identity, fixed_native_hwcap());
        if (!status && in_instance) darwin_session_desktop_broker(broker);
        if (!status && session_restore) status = darwin_checkpoint_reserve_saved(darwin_session_arena());
        if (!status && session_restore) status = darwin_session_restore_group(broker);
        if (status) {
            dprintf(execution.diagnostic_fd, "elfrun: initialize session checkpoint: %s\n", strerror(status));
            darwin_session_fail(status);
            return 125;
        }
        GuestFdTable *files = darwin_guest_session_files();
        for (int fd = 0; fd < 3; ++fd)
            if (guest_fd_file(files, fd)) guest_file_set_id(guest_fd_file(files, fd), (unsigned)fd + 1);
        files->new_description_id = darwin_session_file_id;
        checkpoint = NULL;
    }
    if (checkpoint) {
        if (execution.rootfs >= 0) return report("checkpoint requires a standalone worker");
        int checkpoint_error = fixed_native_checkpoint_prepare(WORKER_CHECKPOINT_FD, ELF_FD, !strcmp(checkpoint, "save"));
        if (checkpoint_error) {
            dprintf(execution.diagnostic_fd, "elfrun: initialize checkpoint: %s\n", strerror(checkpoint_error));
            return 125;
        }
        if (!strcmp(checkpoint, "restore")) {
            close(ELF_FD);
            return fixed_native_restore(&execution.memory, &process_lock, execution.diagnostic_fd, execution.trace);
        }
        if (strcmp(checkpoint, "save")) return report("invalid checkpoint mode");
    }
    InputProgram input = {0};
    int failure;
    const char *error = prepare_program(ELF_FD, &input, &failure);
    if (!error && darwin_session) {
        if (input.program.plan.fixed && input.program.plan.interpreter) error = "session checkpoint requires PIE for dynamically linked ELF";
        else input.use_shadow = 1;
    }
    if (!error && checkpoint) {
        if (input.program.plan.fixed || input.program.plan.interpreter)
            error = "checkpoint requires a standalone static PIE";
        else input.use_shadow = 1;
    }
    GuestAddress sp, entry;
    const char *host_term = getenv("TERM");
    char term_env[128] = "TERM=xterm-256color";
    if (host_term && *host_term && strlen(host_term) < sizeof(term_env) - 6)
        snprintf(term_env, sizeof(term_env), "TERM=%s", host_term);
    char *environment[64] = {
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME=/root",
        "PWD=/",
        term_env,
        NULL,
    };
    size_t envc = execution.rootfs < 0 ? 0 : 4;
    char timezone[VMIA_TIMEZONE_SIZE + sizeof("TZ=")];
    if (envc) {
        int configured_timezone = guest_timezone_environment(timezone);
        if (configured_timezone < 0) {
            destroy_input(&input);
            return report("VMIA_TZ is too long");
        }
        if (configured_timezone) environment[envc++] = timezone;
    }
    char guest_env[WORKER_GUEST_ENV_BYTES];
    const char *provided_env = darwin_session ? getenv(WORKER_GUEST_ENV) : NULL;
    if (provided_env && *provided_env) {
        if (strlcpy(guest_env, provided_env, sizeof(guest_env)) >= sizeof(guest_env))
            return report("guest environment exceeds worker limit");
        char *cursor = guest_env;
        while (cursor && *cursor) {
            char *entry = strsep(&cursor, "\n");
            const char *equals = strchr(entry, '=');
            if (!equals || equals == entry || envc == sizeof(environment) / sizeof(environment[0]) - 1)
                return report("invalid guest environment");
            size_t name = (size_t)(equals - entry) + 1, slot = 0;
            while (slot < envc && strncmp(environment[slot], entry, name)) ++slot;
            environment[slot] = entry;
            if (slot == envc) ++envc;
        }
    }
    environment[envc] = NULL;
    if (!error && (input.use_shadow || (input.program.plan.fixed && !input.rebased))) {
        if (input.use_shadow || use_fixed_native()) {
            error = fixed_native_install(&execution.memory, &input.program.plan, input.program.data,
                                         &input.interpreter.plan, input.interpreter.data, argv[1], (size_t)argc - 1,
                                         argv + 1, envc, environment, &sp, &entry);
            destroy_input(&input);
            if (error) {
                darwin_session_fail(EINVAL);
                return report(error);
            }
            darwin_guest_set_proc_identity((size_t)argc - 1, argv + 1);
            if (session_restore)
                return fixed_native_restore_session(&execution.memory, &process_lock, execution.diagnostic_fd, execution.trace);
            return fixed_native_run(&execution.memory, sp, entry, &process_lock, execution.diagnostic_fd, execution.trace);
        }
#ifdef ELF_RUNTIME_FIXED_ARM64
        error = fixed_elf_install(&execution.memory, &input.program.plan, input.program.data,
                                 &input.interpreter.plan, input.interpreter.data, argv[1], (size_t)argc - 1,
                                 argv + 1, envc, environment, &sp, &entry);
        destroy_input(&input);
        if (error) return report(error);
        darwin_guest_set_proc_identity((size_t)argc - 1, argv + 1);
        return fixed_elf_run(&execution.memory, sp, entry, &process_lock, execution.diagnostic_fd, execution.trace);
#endif
    }
    if (!error && getenv(WORKER_AOT_EXPORT_ENV)) error = "AOT pack requires a fixed ARM64 ELF and a Unicorn-enabled worker";
    if (!error)
        error = install_program(&input, argv[1], (size_t)argc - 1, argv + 1, envc, environment, &sp, &entry);
    destroy_input(&input);
    if (error) return report(error);
    darwin_guest_set_proc_identity((size_t)argc - 1, argv + 1);
    if (install_thread_stack() || install_signals()) return report("cannot install guest signal stack");
    return run_guest(sp, entry);
}
