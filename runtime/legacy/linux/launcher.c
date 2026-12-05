#define _GNU_SOURCE

#include "runtime.h"
#include "../bundle/payload.h"
#include "../core/dns.h"
#include "../core/egress.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const char executable[] = "/proc/self/exe";

static int fail(const char *operation) {
    int error = errno;
    fprintf(stderr, "vmia: %s: %s\n", operation, strerror(error));
    return 125;
}

static int launch(char **args, LinuxLaunch mode) {
    int fd = open(executable, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return fail("open the VMIA executable");
    struct stat file;
    if (fstat(fd, &file) || file.st_size <= 0 || (uint64_t)file.st_size > SIZE_MAX) return fail("size the executable");
    mode.bundle = (LinuxBundleIdentity){.device = file.st_dev, .inode = file.st_ino, .size = file.st_size,
        .mtime_sec = file.st_mtim.tv_sec, .mtime_nsec = file.st_mtim.tv_nsec,
        .ctime_sec = file.st_ctim.tv_sec, .ctime_nsec = file.st_ctim.tv_nsec};
    size_t size = (size_t)file.st_size;
    const unsigned char *bytes = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (bytes == MAP_FAILED) return fail("map the VMIA executable");
    VmPayload payload;
    int found = vmia_payload_find(bytes, size, &payload);
    if (found <= 0 || payload.kind != VM_PAYLOAD_TAR ||
        payload.machine != ((unsigned)bytes[18] | (unsigned)bytes[19] << 8)) {
        fputs(found == 0 ? "vmia: no rootfs payload; run vmia compile first\n" :
                           "vmia: invalid Linux rootfs payload\n", stderr);
        return 125;
    }
    char resolver[4096] = {0};
    int strict_dns = getenv(VMIA_PROXY_ENV) || getenv(VMIA_DNS_PROXY_ENV);
    FILE *config = strict_dns ? NULL : fopen("/etc/resolv.conf", "rb");
    if (config) {
        size_t count = fread(resolver, 1, sizeof(resolver) - 1, config);
        fclose(config);
        if (count == sizeof(resolver) - 1) {
            char *end = strrchr(resolver, '\n');
            if (end) end[1] = 0;
        }
    }
    VmTar tar;
    if (vmia_tar_open(payload.bytes, payload.size, resolver, &tar)) {
        fputs("vmia: malformed rootfs archive\n", stderr);
        return 125;
    }
    VmiaDns *dns;
    int error = vmia_network_start(&dns);
    int result;
    if (error) {
        errno = error;
        result = fail("start instance networking (check proxy URL and DoH build support)");
    } else {
        result = vmia_linux_run(&tar, args, &mode);
        vmia_dns_stop(dns);
    }
    vmia_tar_close(&tar);
    munmap((void *)bytes, size);
    return result;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "compile")) return vmia_compile(argc - 2, argv + 2, executable);
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        puts("Usage: vmia [shell [--] [COMMAND [ARG...]]]\n"
             "       vmia compile [--template VMIA_ELF_OR_EXE] --rootfs PAYLOAD -o NEW_FILE\n"
             "       vmia checkpoint OUTPUT -- COMMAND [ARG...]\n"
             "       vmia checkpoint --session OUTPUT -- COMMAND [ARG...]\n"
             "         Send SIGUSR2 to the checkpoint supervisor to save the running session.\n"
             "       vmia restore [--session] [--eager] CHECKPOINT\n"
             "       vmia restore --session --pager=portable CHECKPOINT\n"
             "       vmia restore --session --pager=userfaultfd s3://BUCKET/KEY  (VMIA_S3_ENDPOINT)");
        return 0;
    }
    char *shell[] = {"/bin/sh", isatty(STDIN_FILENO) ? "-i" : NULL, NULL};
    if (argc == 1) return launch(shell, (LinuxLaunch){0});
    if (!strcmp(argv[1], "checkpoint")) {
        if (argc >= 6 && !strcmp(argv[2], "--session") && !strcmp(argv[4], "--"))
            return launch(argv + 5, (LinuxLaunch){.checkpoint_output = argv[3], .session = true});
        if (argc >= 5 && !strcmp(argv[3], "--"))
            return launch(argv + 4, (LinuxLaunch){.checkpoint_output = argv[2]});
        fputs("Usage: vmia checkpoint [--session] OUTPUT -- COMMAND [ARG...]\n", stderr);
        return 2;
    }
    if (!strcmp(argv[1], "restore")) {
        LinuxLaunch mode = {0};
        int index = 2;
        for (; index < argc - 1; ++index) {
            if (!strcmp(argv[index], "--session") && !mode.session) mode.session = true;
            else if (!strcmp(argv[index], "--eager") && !mode.eager_restore) mode.eager_restore = true;
            else if (!strcmp(argv[index], "--pager=userfaultfd") && mode.pager == LINUX_PAGER_DEFAULT)
                mode.pager = LINUX_PAGER_USERFAULTFD;
            else if (!strcmp(argv[index], "--pager=portable") && mode.pager == LINUX_PAGER_DEFAULT)
                mode.pager = LINUX_PAGER_PORTABLE;
            else break;
        }
        if (index == argc - 1) {
            mode.restore_input = argv[index];
            bool remote = !strncmp(mode.restore_input, "s3://", 5);
            if (remote && (!mode.session || mode.eager_restore)) {
                fputs("vmia: S3 restore requires --session and uses on-demand paging\n", stderr);
                return 2;
            }
            if (remote && mode.pager != LINUX_PAGER_USERFAULTFD) {
                fputs("vmia: select an S3 pager explicitly with --pager=userfaultfd\n", stderr);
                return 2;
            }
            if (!remote && mode.pager == LINUX_PAGER_USERFAULTFD) {
                fputs("vmia: --pager=userfaultfd requires an s3:// checkpoint\n", stderr);
                return 2;
            }
            if (mode.pager == LINUX_PAGER_PORTABLE && (!mode.session || mode.eager_restore)) {
                fputs("vmia: --pager=portable requires local --session restore without --eager\n", stderr);
                return 2;
            }
            return launch(NULL, mode);
        }
        fputs("Usage: vmia restore [--session] [--eager] CHECKPOINT\n", stderr);
        fputs("       vmia restore --session --pager=portable CHECKPOINT\n", stderr);
        fputs("       vmia restore --session --pager=userfaultfd s3://BUCKET/KEY\n", stderr);
        return 2;
    }
    if (strcmp(argv[1], "shell")) {
        fputs("vmia: expected shell, compile, checkpoint, restore or --help\n", stderr);
        return 2;
    }
    int first = argc > 2 && !strcmp(argv[2], "--") ? 3 : 2;
    return launch(first == argc ? shell : argv + first, (LinuxLaunch){0});
}
