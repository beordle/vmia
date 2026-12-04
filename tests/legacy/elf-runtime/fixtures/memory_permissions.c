#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { guest_page = 4096, host_window = 16384 };

static _Atomic uintptr_t fault_address;
static atomic_int phase;

static void write_word(uintptr_t address, uint32_t value) {
    *(volatile uint32_t *)address = value;
}

// Each write in the tests goes through the same instruction address.
static void (*volatile store)(uintptr_t, uint32_t) = write_word;

static uint32_t read_word(uintptr_t address) {
    return *(const volatile uint32_t *)address;
}

static void protection_fault(int signal_number, siginfo_t *info, void *context) {
    (void)context;
    if (signal_number == SIGSEGV && info->si_code == SEGV_ACCERR &&
        (uintptr_t)info->si_addr == atomic_load_explicit(&fault_address, memory_order_relaxed)) {
        static const char message[] = "protection fault at requested address\n";
        _exit(write(STDOUT_FILENO, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 1);
    }
    static const char wrong[] = "unexpected Linux signal, fault code or address\n";
    if (write(STDERR_FILENO, wrong, sizeof(wrong) - 1) != sizeof(wrong) - 1) _exit(2);
    _exit(1);
}

static int expect_fault_at(uintptr_t address) {
    struct sigaction action = { .sa_sigaction = protection_fault, .sa_flags = SA_SIGINFO };
    atomic_store(&fault_address, address);
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL) == 0) return 0;
    perror("sigaction");
    return 1;
}

static void *map_memory(void *address, size_t size, int extra_flags) {
    return mmap(address, size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | extra_flags, -1, 0);
}

static int subpage_permissions(void) {
    void *region = map_memory(NULL, 3 * host_window, 0);
    if (region == MAP_FAILED) { perror("mmap"); return 1; }
    uintptr_t ordinary = ((uintptr_t)region + host_window - 1) & ~(uintptr_t)(host_window - 1);
    uintptr_t mixed_rw = ordinary + host_window;
    uintptr_t mixed_ro = mixed_rw + guest_page;
    store(mixed_ro, 11);
    if (mprotect((void *)mixed_ro, guest_page, PROT_READ)) { perror("mprotect"); return 1; }

    store(ordinary, 20);
    store(mixed_rw, 30);
    if (read_word(ordinary) != 20 || read_word(mixed_rw) != 30 || read_word(mixed_ro) != 11) {
        fputs("wrong value after writing an ordinary page and a writable subpage\n", stderr);
        return 1;
    }
    if (expect_fault_at(mixed_ro)) return 1;
    store(mixed_ro, 40);
    fputs("write to the read-only subpage unexpectedly succeeded\n", stderr);
    return 1;
}

struct thread_test {
    uintptr_t address;
    int remap;
};

static void wait_for_phase(int expected) {
    while (atomic_load(&phase) != expected) sched_yield();
}

static void *writer(void *argument) {
    const struct thread_test *test = argument;
    store(test->address, 51);
    atomic_store(&phase, 1);
    // Keep executing guest code while the other thread changes the mapping.
    // A syscall in this loop could let a backend reset stale translations.
    while (atomic_load(&phase) != 2) atomic_signal_fence(memory_order_seq_cst);
    if (test->remap && read_word(test->address) != 0) return argument;
    store(test->address, 52);
    return NULL;
}

static int change_from_other_thread(int remap, size_t page_size) {
    void *address = map_memory(NULL, page_size, 0);
    if (address == MAP_FAILED) { perror("mmap"); return 1; }
    struct thread_test test = { .address = (uintptr_t)address, .remap = remap };
    pthread_t thread;
    if (pthread_create(&thread, NULL, writer, &test)) return 1;
    wait_for_phase(1);
    if (read_word(test.address) != 51) return 1;

    if (remap) {
        if (munmap(address, page_size)) { perror("munmap"); return 1; }
        if (map_memory(address, page_size, MAP_FIXED_NOREPLACE) != address) {
            fputs("replacement mapping did not land at the previous address\n", stderr);
            return 1;
        }
    } else if (mprotect(address, page_size, PROT_READ)) {
        perror("mprotect");
        return 1;
    }
    if (!remap && expect_fault_at(test.address)) return 1;
    atomic_store(&phase, 2);

    void *result;
    if (pthread_join(thread, &result)) return 1;
    if (!remap) {
        fputs("thread wrote through revoked page permissions\n", stderr);
        return 1;
    }
    if (result || read_word(test.address) != 52) {
        fputs("thread did not observe the replacement mapping\n", stderr);
        return 1;
    }
    puts("thread observed replacement mapping");
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0 || !atomic_is_lock_free(&fault_address)) return 2;
    if (strcmp(argv[1], "subpage") == 0) {
        if (page_size != guest_page) {
            fputs("the subpage test requires 4 KiB guest pages\n", stderr);
            return 2;
        }
        return subpage_permissions();
    }
    if (strcmp(argv[1], "revoke") == 0) return change_from_other_thread(0, (size_t)page_size);
    if (strcmp(argv[1], "remap") == 0) return change_from_other_thread(1, (size_t)page_size);
    return 2;
}
