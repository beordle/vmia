// The system call table (core/syscall_table.h) and the process's locks (core/event/kernel_lock.h):
// every number the dispatcher's switches handle has an explicit lock class, the calls that sleep
// say so, and the dispatcher takes, and a sleep lets go of, exactly the locks of the class.

#include "check.h"
#include "linux_errno.h"
#include "guest.h"
#include "core/event/kernel_lock.h"
#include "core/mm/mm.h"
#include "syscall_table.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { NUMBERS = 512 };

// ---- The table against core/syscall.c's switches ---------------------------------------------------

static char *read_source(void) {
    // This file is tests/core/test_syscall_table.c; the dispatcher is runtime/core/syscall.c.
    const char *self = __FILE__, *suffix = "tests/core/test_syscall_table.c";
    size_t root = strlen(self) - strlen(suffix);
    if (strlen(self) < strlen(suffix) || strcmp(self + root, suffix)) return NULL;
    char path[4096];
    snprintf(path, sizeof(path), "%.*sruntime/core/syscall.c", (int)root, self);
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    long length = fseek(file, 0, SEEK_END) ? -1 : ftell(file);
    char *text = length < 0 || fseek(file, 0, SEEK_SET) ? NULL : malloc((size_t)length + 1);
    if (!text) {
        (void)fclose(file);
        return NULL;
    }
    size_t used = fread(text, 1, (size_t)length, file);
    (void)fclose(file);
    text[used] = 0;
    return text;
}

// Marks in `handled` every number `function`'s switch has a case label for.
static int case_labels(const char *source, const char *function, unsigned char handled[NUMBERS]) {
    char header[128];
    snprintf(header, sizeof(header), "static GuestSyscallResult %s(", function);
    const char *at = strstr(source, header);
    if (!at) return -1;
    const char *end = strstr(at, "\n}\n");
    int count = 0;
    while ((at = strstr(at, "case ")) && at < end) {
        at += 5;
        char *after;
        long number = strtol(at, &after, 10);
        if (after == at || *after != ':') continue;
        if (number < 0 || number >= NUMBERS) return -1;
        handled[number] = 1;
        ++count;
    }
    return count;
}

static void check_against_switch(const char *source, const char *function, GuestMachine machine) {
    unsigned char handled[NUMBERS] = {0};
    int count = case_labels(source, function, handled);
    CHECK(count > 100);
    for (unsigned number = 0; number < NUMBERS; ++number) {
        KernelSyscallInfo info = kernel_syscall_info(machine, number);
        int listed = (info.flags & KSYS_LISTED) != 0;
        if (handled[number] != listed) {
            fprintf(stderr, "%s: system call %u is %s\n", function, number,
                    listed ? "in the table but not in the switch" : "in the switch without a lock class");
            ++check_failures;
        }
        if (listed) CHECK(info.lock <= KSYS_LOCK_FILE);
    }
    CHECK(!(kernel_syscall_info(machine, NUMBERS).flags & KSYS_LISTED));
    CHECK(!(kernel_syscall_info(machine, UINT64_MAX).flags & KSYS_LISTED));
}

// The calls that sleep through KernelBlockHooks or a host wait, by x86-64 and aarch64 number
// (-1 where the architecture has no such call).
static const struct {
    const char *name;
    int x86_64, aarch64;
} blocking[] = {
    {"read", 0, 63}, {"write", 1, 64}, {"readv", 19, 65}, {"writev", 20, 66}, {"pread64", 17, 67},
    {"pwrite64", 18, 68}, {"poll", 7, -1}, {"ppoll", 271, 73}, {"select", 23, -1}, {"pselect6", 270, 72},
    {"epoll_wait", 232, -1}, {"epoll_pwait", 281, 22}, {"futex", 202, 98}, {"nanosleep", 35, 101},
    {"clock_nanosleep", 230, 115}, {"wait4", 61, 260}, {"accept", 43, 202}, {"accept4", 288, 242},
    {"connect", 42, 203}, {"recvfrom", 45, 207}, {"recvmsg", 47, 212}, {"sendto", 44, 206},
    {"sendmsg", 46, 211}, {"flock", 73, 32}, {"fcntl (F_SETLKW)", 72, 25}, {"rt_sigsuspend", 130, 133},
    {"pause", 34, -1}, {"rt_sigtimedwait", 128, 137}, {"getrandom", 318, 278}, {"preadv", 295, 69},
    {"pwritev", 296, 70}, {"preadv2", 327, 286}, {"pwritev2", 328, 287},
};

static void check_blocking(void) {
    for (size_t i = 0; i < sizeof(blocking) / sizeof(blocking[0]); ++i) {
        const GuestMachine machines[] = {GUEST_X86_64, GUEST_AARCH64};
        const int numbers[] = {blocking[i].x86_64, blocking[i].aarch64};
        for (int m = 0; m < 2; ++m) {
            if (numbers[m] < 0) continue;
            KernelSyscallInfo info = kernel_syscall_info(machines[m], (uint64_t)numbers[m]);
            if ((info.flags & (KSYS_LISTED | KSYS_MAY_BLOCK)) != (KSYS_LISTED | KSYS_MAY_BLOCK)) {
                fprintf(stderr, "%s (%s %d) does not declare that it may block\n", blocking[i].name,
                        m ? "aarch64" : "x86-64", numbers[m]);
                ++check_failures;
            }
        }
    }
}

static void check_classes(void) {
    // The calls the Windows x64 worker's lists named before the table existed.
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 9).lock, KSYS_LOCK_MM_FILE);       // mmap
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 11).lock, KSYS_LOCK_MM_WRITE); // munmap
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 13).lock, KSYS_LOCK_SIGNAL);   // rt_sigaction
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 23).lock, KSYS_LOCK_FD);       // select
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 76).lock, KSYS_LOCK_FD);       // truncate
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 57).lock, KSYS_LOCK_ALL);      // fork
    // futex: what reads its word takes the address space (core/event/futex.c), the dispatcher nothing.
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 202).lock, KSYS_LOCK_NONE);
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH64, 98).lock, KSYS_LOCK_NONE);
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH64, 222).lock, KSYS_LOCK_MM_FILE);    // mmap
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH64, 134).lock, KSYS_LOCK_SIGNAL); // rt_sigaction
    // utime, utimes, futimesat and fchmodat2 resolve paths or look up descriptors and change files.
    const int fd_calls[] = {132, 235, 261, 452};
    for (size_t i = 0; i < sizeof(fd_calls) / sizeof(fd_calls[0]); ++i)
        CHECK_EQ(kernel_syscall_info(GUEST_X86_64, (uint64_t)fd_calls[i]).lock, KSYS_LOCK_FD);
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH64, 452).lock, KSYS_LOCK_FD);
    // open, close, stat, fcntl, getdents, getdents64, openat, newfstatat and statx run beside
    // each other; dup2 replaces a descriptor, ftruncate changes a file.
    const int path_calls[] = {2, 3, 4, 72, 78, 217, 257, 262, 332};
    for (size_t i = 0; i < sizeof(path_calls) / sizeof(path_calls[0]); ++i)
        CHECK_EQ(kernel_syscall_info(GUEST_X86_64, (uint64_t)path_calls[i]).lock, KSYS_LOCK_PATH);
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH64, 56).lock, KSYS_LOCK_PATH); // openat
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 33).lock, KSYS_LOCK_FD);    // dup2
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 77).lock, KSYS_LOCK_FD);    // ftruncate
    // exit, exit_group and munmap end a vfork child.
    CHECK(kernel_syscall_info(GUEST_X86_64, 60).flags & KSYS_ENDS_VFORK);
    CHECK(kernel_syscall_info(GUEST_X86_64, 231).flags & KSYS_ENDS_VFORK);
    CHECK(kernel_syscall_info(GUEST_X86_64, 11).flags & KSYS_ENDS_VFORK);
    CHECK(kernel_syscall_info(GUEST_AARCH64, 94).flags & KSYS_ENDS_VFORK);
}

// ---- The dispatcher takes the class's locks; sleeps let go of them -------------------------------

static unsigned held_in_call, held_in_sleep;

static int64_t record(KernelTask *task) {
    held_in_call = task->locks_held;
    kernel_block_begin_current();
    held_in_sleep = task->locks_held;
    kernel_block_end_current();
    return 0;
}

static int64_t record_map(KernelTask *task, const uint64_t args[6]) {
    (void)args;
    return record(task);
}

static int64_t record_range(KernelTask *task, uint64_t address, uint64_t size, uint64_t flags) {
    (void)address, (void)size, (void)flags;
    return record(task);
}

static KernelProcess process;
static GuestMemory memory = {.page_size = 4096};
static const HostMem mem = {.map = record_map, .protect = record_range, .sync = record_range};
static const Host host = {.mem = &mem};

static unsigned dispatched_with(uint64_t number, const uint64_t args[6], KernelTask *task) {
    held_in_call = held_in_sleep = 0xff;
    GuestSyscall call = {.number = number};
    if (args) memcpy(call.args, args, sizeof(call.args));
    GuestSyscallResult result = linux_x86_64_syscall(task, &call);
    CHECK_EQ(result.value, 0);
    CHECK_EQ(held_in_sleep, 0);
    CHECK_EQ(task->locks_held, held_in_call);
    kernel_lock_release(task);
    CHECK_EQ(task->locks_held, 0);
    return held_in_call;
}

static unsigned dispatched(uint64_t number, KernelTask *task) { return dispatched_with(number, NULL, task); }

// The locks a call of a process without files holds as it returns: it fails (ENOSYS), and its
// class is all that is left to see.
static unsigned held_failing(uint64_t number, KernelTask *task) {
    GuestSyscall call = {.number = number};
    CHECK_EQ(linux_x86_64_syscall(task, &call).value, -LINUX_ENOSYS);
    unsigned held = task->locks_held;
    kernel_lock_release(task);
    return held;
}

static int mmap_collision(KernelTask *task, const uint64_t args[6]) {
    CHECK_EQ(task->locks_held, KERNEL_HELD_MM_READ);
    return args[0] == 0x10000;
}

static void check_noreplace_dispatch(KernelTask *task) {
    static const HostMem probe_mem = {.map = record_map, .noreplace_collision = mmap_collision};
    static const Host probe_host = {.mem = &probe_mem};
    task->process->host = &probe_host;
    GuestSyscall call = {
        .number = 9,
        .args = {0x10000, 4096, 3, LINUX_MAP_FIXED_NOREPLACE | LINUX_MAP_ANONYMOUS | MAP_PRIVATE},
    };
    held_in_call = 0;
    CHECK_EQ(linux_x86_64_syscall(task, &call).value, -LINUX_EEXIST);
    CHECK_EQ(held_in_call, 0);
    CHECK_EQ(task->locks_held, KERNEL_HELD_MM_READ);
    kernel_lock_release(task);

    call.args[0] = 0x20000;
    CHECK_EQ(linux_x86_64_syscall(task, &call).value, 0);
    CHECK_EQ(held_in_call, KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES_READ);
    CHECK_EQ(task->locks_held, held_in_call);
    kernel_lock_release(task);
    task->process->host = &host;
}

static void check_dispatch(void) {
    process = (KernelProcess){.machine = GUEST_X86_64, .host = &host, .memory = &memory};
    kernel_locks_init(&process.locks);
    KernelTask task = {.process = &process};
    kernel_task_link(&task); // in its process: what its calls have to do is known (core/task/observe.h)
    // sched_yield is core's alone (a host primitive, core/host_sync.h) and holds nothing.
    GuestSyscall yield = {.number = 24};
    CHECK_EQ(linux_x86_64_syscall(&task, &yield).value, 0);
    CHECK_EQ(task.locks_held, 0);
    CHECK_EQ(dispatched(26, &task), KERNEL_HELD_MM_READ);                       // msync
    // mprotect only writes mm. mmap also reads the descriptor table.
    CHECK_EQ(dispatched(10, &task), KERNEL_HELD_MM_WRITE);  // mprotect
    CHECK_EQ(held_failing(73, &task), KERNEL_HELD_MM_READ | KERNEL_HELD_FILES);                       // flock
    // An anonymous mmap: one of a file asks the descriptor table first (kernel_files_map_check).
    const uint64_t anonymous[6] = {0, 4096, 3, LINUX_MAP_ANONYMOUS | MAP_PRIVATE, (uint64_t)-1, 0};
    CHECK_EQ(dispatched_with(9, anonymous, &task), KERNEL_HELD_MM_WRITE | KERNEL_HELD_FILES_READ); // mmap
    check_noreplace_dispatch(&task);
    // A number the table does not list fails before anything is locked.
    GuestSyscall unknown = {.number = 500};
    CHECK_EQ(linux_x86_64_syscall(&task, &unknown).value, -LINUX_ENOSYS);
    CHECK_EQ(task.locks_held, 0);

    // Without a core mount table, stat takes the FD class (mm read and files write).
    CHECK_EQ(held_failing(4, &task), KERNEL_HELD_MM_READ | KERNEL_HELD_FILES); // stat
    // The calls that use an open file through a reference hold the tables only for reading.
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 0).lock, KSYS_LOCK_FILE);   // read
    CHECK_EQ(kernel_syscall_info(GUEST_X86_64, 47).lock, KSYS_LOCK_FILE);  // recvmsg
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH64, 64).lock, KSYS_LOCK_FILE); // write

    // A thread that another thread's execve ends does not run the call.
    task.exiting = 1;
    held_in_call = 0xff;
    GuestSyscall pipe = {.number = 22};
    GuestSyscallResult ended = linux_x86_64_syscall(&task, &pipe);
    CHECK_EQ(ended.exited, GUEST_EXIT_THREAD);
    CHECK_EQ(held_in_call, 0xff);
    kernel_lock_release(&task);
    task.exiting = 0;
}

// Takes the whole process from another thread: possible only while the first one sleeps.
static void *take_everything(void *argument) {
    KernelTask other = {.process = argument};
    kernel_lock_acquire(&other, KSYS_LOCK_ALL);
    kernel_lock_release(&other);
    return NULL;
}

// Takes PATH from another thread while the caller holds it too.
static void *take_path(void *argument) {
    KernelTask other = {.process = argument};
    kernel_lock_acquire(&other, KSYS_LOCK_PATH);
    CHECK(kernel_lock_files_shared(&other));
    kernel_lock_release(&other);
    return NULL;
}

static void check_sleep(void) {
    kernel_locks_init(&process.locks);
    KernelTask task = {.process = &process};
    kernel_lock_acquire(&task, KSYS_LOCK_FD);
    // Delivering a signal adds the SIGNAL class's locks: the dispositions' lock and mm read.
    kernel_lock_acquire(&task, KSYS_LOCK_SIGNAL);
    CHECK_EQ(task.locks_held, KERNEL_HELD_MM_READ | KERNEL_HELD_FILES | KERNEL_HELD_SIGNALS);
    kernel_block_begin(&task);
    kernel_block_begin(&task); // nested: only the outer pair counts
    CHECK_EQ(task.locks_held, 0);
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, take_everything, &process), 0);
    pthread_join(thread, NULL);
    kernel_block_end(&task);
    CHECK_EQ(task.locks_held, 0);
    kernel_block_end(&task);
    CHECK_EQ(task.locks_held, KERNEL_HELD_MM_READ | KERNEL_HELD_FILES | KERNEL_HELD_SIGNALS);
    CHECK(!kernel_lock_files_shared(&task));
    kernel_lock_release(&task);

    // From a read lock of mm, SIGNAL adds the dispositions' lock only.
    kernel_lock_acquire(&task, KSYS_LOCK_MM_READ);
    kernel_lock_acquire(&task, KSYS_LOCK_SIGNAL);
    CHECK_EQ(task.locks_held, KERNEL_HELD_MM_READ | KERNEL_HELD_SIGNALS);
    kernel_lock_release(&task);
    // A write lock of mm covers the read side.
    kernel_lock_acquire(&task, KSYS_LOCK_MM_WRITE);
    kernel_lock_acquire(&task, KSYS_LOCK_SIGNAL);
    CHECK_EQ(task.locks_held, KERNEL_HELD_MM_WRITE | KERNEL_HELD_SIGNALS);
    kernel_lock_release(&task);

    // PATH holds the tables for reading: two threads hold it at once, and a signal delivered
    // meanwhile adds the dispositions' lock.
    kernel_lock_acquire(&task, KSYS_LOCK_PATH);
    CHECK_EQ(task.locks_held, KERNEL_HELD_MM_READ | KERNEL_HELD_FILES_READ);
    CHECK(kernel_lock_files_shared(&task));
    pthread_t reader;
    CHECK_EQ(pthread_create(&reader, NULL, take_path, &process), 0);
    pthread_join(reader, NULL);
    kernel_lock_acquire(&task, KSYS_LOCK_SIGNAL);
    CHECK_EQ(task.locks_held, KERNEL_HELD_MM_READ | KERNEL_HELD_FILES_READ | KERNEL_HELD_SIGNALS);
    kernel_lock_release(&task);
    CHECK(!kernel_lock_files_shared(&task));

    // Outside a system call the hooks do nothing.
    kernel_block_begin(NULL);
    kernel_block_end(NULL);
}

int main(void) {
    char *source = read_source();
    CHECK(source != NULL);
    if (source) {
        check_against_switch(source, "dispatch_x86_64", GUEST_X86_64);
        check_against_switch(source, "dispatch_aarch64", GUEST_AARCH64);
        free(source);
    }
    check_blocking();
    check_classes();
    check_dispatch();
    check_sleep();
    return check_result();
}
