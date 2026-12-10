// Zero-libc static guest CLI (/usr/bin/vmia) talking to /dev/vmia (core/fs/vmia_ctl.h).
// Dual-arch (x86_64 and aarch64), ~10 KiB static ELF, works in any Linux guest (musl/glibc).

#include "guest/gles/sys_linux.h"

#include <stddef.h>
#include <stdint.h>

static void sys_exit_group(int code) {
#if defined(__x86_64__)
    __asm__ volatile("syscall" :: "a"(231), "D"(code) : "rcx", "r11", "memory");
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = 94;
    register long x0 __asm__("x0") = code;
    __asm__ volatile("svc #0" :: "r"(x8), "r"(x0) : "memory");
#endif
    for (;;) {}
}

static long sys_read(int fd, void *buf, size_t len) {
#if defined(__x86_64__)
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(0), "D"(fd), "S"(buf), "d"(len) : "rcx", "r11", "memory");
    return r;
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = 63;
    register long x0 __asm__("x0") = fd;
    register long x1 __asm__("x1") = (long)buf;
    register long x2 __asm__("x2") = (long)len;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
#endif
}

static long sys_write(int fd, const void *buf, size_t len) {
#if defined(__x86_64__)
    long r;
    __asm__ volatile("syscall" : "=a"(r) : "a"(1), "D"(fd), "S"(buf), "d"(len) : "rcx", "r11", "memory");
    return r;
#elif defined(__aarch64__)
    register long x8 __asm__("x8") = 64;
    register long x0 __asm__("x0") = fd;
    register long x1 __asm__("x1") = (long)buf;
    register long x2 __asm__("x2") = (long)len;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
#endif
}

static size_t c_strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

static int vmia_main(int argc, char **argv) {
    int fd = sys_open_rw("/dev/vmia");
    if (fd < 0) {
        static const char msg[] = "vmia: cannot open /dev/vmia\n";
        sys_write(2, msg, sizeof(msg) - 1);
        return 1;
    }

    char cmd[512];
    size_t pos = 0;
    if (argc < 2) {
        static const char def[] = "help\n";
        for (size_t i = 0; i < sizeof(def) - 1; ++i) cmd[pos++] = def[i];
    } else {
        for (int i = 1; i < argc && pos + 2 < sizeof(cmd); ++i) {
            if (i > 1) cmd[pos++] = ' ';
            size_t len = c_strlen(argv[i]);
            for (size_t j = 0; j < len && pos + 2 < sizeof(cmd); ++j) cmd[pos++] = argv[i][j];
        }
        cmd[pos++] = '\n';
    }

    if (sys_write(fd, cmd, pos) < 0) {
        sys_close(fd);
        return 1;
    }

    char resp[4096];
    long n = sys_read(fd, resp, sizeof(resp));
    sys_close(fd);
    if (n <= 0) return 1;

    int is_ok = (n >= 2 && resp[0] == 'O' && resp[1] == 'K');
    sys_write(is_ok ? 1 : 2, resp, (size_t)n);
    return is_ok ? 0 : 1;
}

__attribute__((used)) void _start_c(long *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    sys_exit_group(vmia_main(argc, argv));
}

#if defined(__x86_64__)
__asm__(
    ".global _start\n"
    "_start:\n"
    "  mov %rsp, %rdi\n"
    "  and $-16, %rsp\n"
    "  call _start_c\n"
);
#elif defined(__aarch64__)
__asm__(
    ".global _start\n"
    "_start:\n"
    "  mov x0, sp\n"
    "  bl _start_c\n"
);
#endif
