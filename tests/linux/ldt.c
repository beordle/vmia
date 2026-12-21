// modify_ldt(2) and selectors of the local descriptor table (runtime/refactor/57-ia32.md, "LDT"),
// built for x86-64 and for i386: ART's x86 Thread::InitCpu reads the table, installs an entry and
// loads FS with it, then reads its thread through fs:. The table belongs to the address space: a
// thread sees another's entry, a fork child keeps it, exec drops it.
#define _GNU_SOURCE
#include <asm/ldt.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAILED", what);
    if (!ok) ++failures;
}

// The result is an int (Linux returns `(unsigned int)ret`: on x86-64 an error is not sign-extended
// into the register, and syscall() does not see it as one): -errno, or what the call returned.
static long ldt(int func, void *ptr, unsigned long count) {
    long r = syscall(SYS_modify_ldt, func, ptr, count);
    return r == -1 ? -errno : (int)r;
}

static uint64_t table[LDT_ENTRIES];
static uint32_t words[2][4] = {{0x11111111, 0x22222222}, {0x33333333, 0x44444444}};

static struct user_desc entry(unsigned number, void *base, int useable) {
    return (struct user_desc){.entry_number = number, .base_addr = (unsigned)(uintptr_t)base, .limit = 0xfff,
                              .seg_32bit = 1, .contents = MODIFY_LDT_CONTENTS_DATA, .useable = useable};
}

static uint16_t selector(unsigned number) { return (uint16_t)(number << 3 | 4 | 3); }

static uint32_t fs_word(unsigned offset) {
    uint32_t value;
    __asm__ volatile("movl %%fs:(%1), %0" : "=r"(value) : "r"(offset));
    return value;
}

static void load_fs(uint16_t value) { __asm__ volatile("movw %w0, %%fs" ::"r"(value)); }

static void *other_thread(void *arg) {
    (void)arg;
    // The table is the address space's: this thread loads the entry the first one wrote.
    uint16_t saved;
    __asm__ volatile("movw %%fs, %w0" : "=r"(saved));
#if defined(__x86_64__)
    uintptr_t base64;
    syscall(SYS_arch_prctl, 0x1003, &base64);
#endif
    load_fs(selector(3));
    uint32_t value = fs_word(4);
    load_fs(saved);
#if defined(__x86_64__)
    long done; // the raw call: the C library has no thread pointer until it is back
    __asm__ volatile("syscall" : "=a"(done) : "0"((long)SYS_arch_prctl), "D"(0x1002L), "S"(base64)
                     : "rcx", "r11", "memory");
    (void)done;
#endif
    return (void *)(uintptr_t)value;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc > 1) // after exec: the table went with the old program
        return ldt(0, table, sizeof(table)) == 0 ? 0 : 1;
    check(ldt(0, table, sizeof(table)) == 0, "read: no table yet, 0");
    unsigned char defaults[256];
    memset(defaults, 0xff, sizeof(defaults));
    check(ldt(2, defaults, sizeof(defaults)) == 128 && defaults[0] == 0 && defaults[127] == 0 && defaults[128] == 0xff,
          "read_default_ldt: 128 zero bytes");
    struct user_desc d = entry(3, words[0], 1);
    check(ldt(1, &d, sizeof(d) - 1) == -EINVAL, "write: a short descriptor is EINVAL");
    d.entry_number = LDT_ENTRIES;
    check(ldt(1, &d, sizeof(d)) == -EINVAL, "write: an entry past the table is EINVAL");
    d = entry(3, words[0], 1);
    d.contents = 3;
    check(ldt(1, &d, sizeof(d)) == -EINVAL, "write: old mode refuses contents 3");
    check(ldt(9, &d, sizeof(d)) == -ENOSYS, "an unknown func is ENOSYS");
    d = entry(3, words[0], 1);
    check(ldt(1, &d, sizeof(d)) == 0, "write (old mode)");
    memset(table, 0xff, sizeof(table));
    check(ldt(0, table, 64) == 64, "read: the bytes asked for");
    uint64_t expect = (uint64_t)0xfff | (uint64_t)((uintptr_t)words[0] & 0xffff) << 16 |
                      (uint64_t)(((uintptr_t)words[0] >> 16) & 0xff) << 32 | (uint64_t)0xf3 << 40 |
                      (uint64_t)0x4 << 52 | (uint64_t)(((uintptr_t)words[0] >> 24) & 0xff) << 56;
    check(table[3] == expect, "read: the descriptor as Linux's fill_ldt makes it, no AVL in the old mode");
    check(table[0] == 0 && table[4] == 0 && table[7] == 0, "read: the rest zero");
    d = entry(5, words[1], 1);
    check(ldt(0x11, &d, sizeof(d)) == 0 && ldt(0, table, 64) == 64 && (table[5] >> 52 & 1),
          "write (new mode): AVL kept");

    // While FS holds an LDT selector a 64-bit program's C library has no thread pointer: what is
    // read is checked once FS is restored.
    uint16_t saved, now;
    uint32_t first[2], second, rewritten;
    __asm__ volatile("movw %%fs, %w0" : "=r"(saved));
#if defined(__x86_64__)
    // In 64-bit mode FS's base is arch_prctl's until FS is loaded with a selector.
    uintptr_t base64;
    syscall(SYS_arch_prctl, 0x1003, &base64);
#endif
    d = entry(7, words[1], 1);
    long written = ldt(0x11, &d, sizeof(d));
    load_fs(selector(3));
    first[0] = fs_word(0);
    first[1] = fs_word(4);
    __asm__ volatile("movw %%fs, %w0" : "=r"(now));
    load_fs(selector(7));
    second = fs_word(0);
    // Rewriting the entry FS selects changes FS's base when FS is loaded again (Linux's
    // refresh_ldt_segments reloads DS and ES alone). The raw call: no C library here.
    d = entry(7, words[0], 1);
#if defined(__x86_64__)
    long rewrite;
    __asm__ volatile("syscall" : "=a"(rewrite) : "0"((long)SYS_modify_ldt), "D"(0x11L), "S"(&d), "d"(sizeof(d))
                     : "rcx", "r11", "memory");
#else
    long rewrite;
    __asm__ volatile("int $0x80" : "=a"(rewrite) : "0"((long)SYS_modify_ldt), "b"(0x11L), "c"(&d), "d"(sizeof(d))
                     : "memory");
#endif
    load_fs(selector(7));
    rewritten = fs_word(0);
    load_fs(saved);
#if defined(__x86_64__)
    long restored; // the C library's thread pointer again, by the raw call
    __asm__ volatile("syscall" : "=a"(restored) : "0"((long)SYS_arch_prctl), "D"(0x1002L), "S"(base64)
                     : "rcx", "r11", "memory");
    (void)restored;
#endif
    check(written == 0, "write (new mode) another entry");
    check(first[0] == 0x11111111 && first[1] == 0x22222222, "fs: an LDT selector's base");
    check(now == selector(3), "mov from fs: the selector");
    check(second == 0x33333333, "fs: the other entry's base");
    check((int)rewrite == 0 && rewritten == 0x11111111, "an entry rewritten: fs loaded again has the new base");

    pthread_t thread;
    void *seen = NULL;
    check(pthread_create(&thread, NULL, other_thread, NULL) == 0 && pthread_join(thread, &seen) == 0 &&
              (uint32_t)(uintptr_t)seen == 0x22222222,
          "another thread loads the entry");

    pid_t child = fork();
    if (!child) _exit(ldt(0, table, 64) == 64 && table[3] == expect ? 0 : 1);
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "a fork child keeps the table");
    child = fork();
    if (!child) {
        execl("/proc/self/exe", argv[0], "exec", (char *)NULL);
        _exit(127);
    }
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "exec drops the table");

    d = (struct user_desc){.entry_number = 3, .read_exec_only = 1, .seg_not_present = 1};
    check(ldt(0x11, &d, sizeof(d)) == 0 && ldt(0, table, 64) == 64 && table[3] == 0, "an empty descriptor clears the entry");
    printf(failures ? "FAILED %d\n" : "PASSED\n", failures);
    return failures != 0;
}
