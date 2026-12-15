/* Monotonic counter guest for live snapshot/restore migration checks (hv <-> shadow).
 *
 * Its output is a contract its harnesses rely on, line by line: stdout holds only "tick N" lines
 * and, at the end, DONE. Anything else goes to stderr.
 *
 * x86-64: on stderr it says what it is shown of its CPU before its first tick and after its last,
 * one "cpu ..." line each: CPUID leaf 0's vendor, leaf 1's signature (family, model, stepping),
 * the feature bits of leaves 1, 7 and 0x80000001, and /proc/cpuinfo's vendor_id, which must name
 * the same vendor (and, where it lists them, the same family, model and stepping), else it exits
 * 24. A guest carried to another host must see the CPU it started on (refactor/11-snapshot.md,
 * "跨主机迁移"): when the two lines differ it says so on stderr and exits 23. */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <errno.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif

#if defined(__x86_64__)
// What the guest is shown of its CPU, as one line of text; 0, or -1 when /proc/cpuinfo disagrees
// with CPUID (said on stderr).
static int cpu_view(char *out, size_t size) {
    unsigned a, b, c, d, regs[3];
    __cpuid(0, a, b, c, d);
    char vendor[13];
    regs[0] = b, regs[1] = d, regs[2] = c;
    memcpy(vendor, regs, 12);
    vendor[12] = 0;
    unsigned max = a, signature = 0, l1c = 0, l1d = 0, l7b = 0, l7c = 0, l7d = 0, e1c = 0, e1d = 0;
    if (max >= 1) __cpuid(1, signature, b, l1c, l1d);
    if (max >= 7) __cpuid_count(7, 0, a, l7b, l7c, l7d);
    __cpuid(0x80000000u, a, b, c, d);
    if (a >= 0x80000001u) __cpuid(0x80000001u, a, b, e1c, e1d);
    unsigned family = signature >> 8 & 0xf, model = signature >> 4 & 0xf;
    if (family == 0xf) family += signature >> 20 & 0xff;
    if (family >= 6) model += (signature >> 16 & 0xf) << 4;
    // /proc/cpuinfo's first processor: its vendor_id, and cpu family, model and stepping if listed.
    char text[8192], proc_vendor[32] = "none";
    int fd = open("/proc/cpuinfo", O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, text, sizeof(text) - 1);
    if (fd >= 0) close(fd);
    long proc_family = -1, proc_model = -1, proc_stepping = -1;
    for (char *line = n > 0 ? (text[n] = 0, text) : NULL; line && *line && *line != '\n';) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        char *value = strchr(line, ':');
        if (value) {
            value += value[1] == ' ' ? 2 : 1;
            if (!strncmp(line, "vendor_id", 9)) snprintf(proc_vendor, sizeof(proc_vendor), "%s", value);
            else if (!strncmp(line, "cpu family", 10)) proc_family = strtol(value, NULL, 10);
            else if (!strncmp(line, "model\t", 6)) proc_model = strtol(value, NULL, 10);
            else if (!strncmp(line, "stepping", 8)) proc_stepping = strtol(value, NULL, 10);
        }
        line = end ? end + 1 : NULL;
    }
    snprintf(out, size, "cpu %s %08x (family %u model %u stepping %u) leaf1 %08x:%08x leaf7 %08x:%08x:%08x "
             "ext1 %08x:%08x proc %s", vendor, signature, family, model, signature & 0xf, l1c, l1d, l7b, l7c, l7d,
             e1c, e1d, proc_vendor);
    if (strcmp(proc_vendor, vendor) || (proc_family >= 0 && proc_family != family) ||
        (proc_model >= 0 && proc_model != model) || (proc_stepping >= 0 && proc_stepping != (signature & 0xf))) {
        fprintf(stderr, "/proc/cpuinfo is not the CPU CPUID shows (family %ld model %ld stepping %ld): %s\n",
                proc_family, proc_model, proc_stepping, out);
        return -1;
    }
    return 0;
}
#endif

int main(int argc, char **argv) {
    // The controller requests a clean finish only after the last return.
    // A wall-clock timeout or a fixed tick count cannot prove that every
    // migration ran the same parent and child.
    if (argc == 2 && !strcmp(argv[1], "--finish")) {
        int fd = open("/finish", O_CREAT | O_EXCL | O_WRONLY, 0600);
        return fd < 0 || close(fd);
    }
    int soak = argc == 4 && !strcmp(argv[3], "--soak");
    pid_t child = 0;
    int inherited = -1, independent = -1, journal = -1;
    unsigned char *view = MAP_FAILED;
    if (argc >= 2 && !strcmp(argv[1], "--fork")) {
        // Same inode, two independent opens, and a dup inherited across fork. Only
        // the first description must follow the seek and F_SETFL in the child.
        inherited = open("/usr/bin/counter", O_RDONLY);
        if (argc >= 3 && !strcmp(argv[2], "--shared-image")) {
            view = mmap(NULL, 4096, PROT_READ, MAP_SHARED, inherited, 0);
            if (view == MAP_FAILED || view[0] != 127 ||
                !mprotect(view, 4096, PROT_WRITE) || errno != EACCES) return 15;
        }
        int alias = dup(inherited);
        unsigned char byte;
        if (alias < 0 || read(inherited, &byte, 1) != 1 || byte != 127) return 7;
        journal = open("/migration.log", O_CREAT | O_EXCL | O_RDWR, 0600);
        if (journal < 0 || write(journal, "S", 1) != 1) return 11;
        int ready[2];
        if (pipe(ready)) return 1;
        child = fork();
        if (child < 0) return 2;
        if (!child) {
            close(inherited);
            close(ready[0]);
            if (write(ready[1], "r", 1) != 1) _exit(3);
            close(ready[1]);
            // Keep the peer live through repeated moves regardless of the time
            // spent frozen. The parent's positioned write must not move our cursor.
            for (unsigned tries = 0; ; ++tries) {
                int n = (int)pread(journal, &byte, 1, 64);
                if (n == 1 && byte == 'R') break;
                if (n != 0 || tries >= (soak ? 90000u : 500u)) _exit(13);
                usleep(20000);
            }
            if (pread(alias, &byte, 1, 3) != 1 || byte != 'F' ||
                read(alias, &byte, 1) != 1 || byte != 'E' ||
                fcntl(alias, F_SETFL, O_NONBLOCK) < 0 || write(journal, "C", 1) != 1) _exit(4);
            _exit(0);
        }
        close(ready[1]);
        if (read(ready[0], &byte, 1) != 1 || read(ready[0], &byte, 1) != 0) return 5;
        close(ready[0]);
        close(alias);
        independent = open("/usr/bin/counter", O_RDONLY);
        if (independent < 0) return 8;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
#if defined(__x86_64__)
    char cpu_before[512], cpu_after[512];
    if (cpu_view(cpu_before, sizeof(cpu_before))) return 24;
    fprintf(stderr, "%s\n", cpu_before);
#endif
    if (soak) {
        int fd = open("/ticks", O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || !child) return 17;
        int i = 0;
        while (access("/finish", F_OK)) {
            if (errno != ENOENT || ++i > 18000) return 18;
            if (lseek(fd, 0, SEEK_CUR) != (i - 1) * (off_t)sizeof(int) ||
                write(fd, &i, sizeof(i)) != sizeof(i) || fsync(fd)) return 19;
            printf("tick %d\n", i);
            usleep(100000);
        }
        if (lseek(fd, 0, SEEK_SET)) return 20;
        int value;
        for (int n = 1; n <= i; ++n)
            if (read(fd, &value, sizeof(value)) != sizeof(value) || value != n) return 21;
        if (read(fd, &value, sizeof(value)) || close(fd)) return 22;
        if (pwrite(journal, "R", 1, 64) != 1) return 14;
    } else {
        for (int i = 1; i <= 12; ++i) {
            if (child && i == 10 && pwrite(journal, "R", 1, 64) != 1) return 14;
            printf("tick %d\n", i);
            usleep(250000);
        }
    }
#if defined(__x86_64__)
    // After the last tick: on the host it was carried to, if it was.
    if (cpu_view(cpu_after, sizeof(cpu_after))) return 24;
    fprintf(stderr, "%s\n", cpu_after);
    if (strcmp(cpu_before, cpu_after)) {
        fprintf(stderr, "the CPU changed under the guest:\n  before: %s\n  after:  %s\n", cpu_before, cpu_after);
        return 23;
    }
#endif
    int status;
    if (child && (waitpid(child, &status, 0) != child || status)) return 6;
    if (child) {
        char log[3];
        if (write(journal, "P", 1) != 1 || pread(journal, log, sizeof(log), 0) != 3 ||
            memcmp(log, "SCP", 3)) return 12;
        unsigned char b;
        int n = (int)read(inherited, &b, 1);
        if (n != 1 || b != 'L' || !(fcntl(inherited, F_GETFL) & O_NONBLOCK)) {
            fprintf(stderr, "inherited read=%d byte=%d flags=%d pos=%lld\n", n, b, fcntl(inherited, F_GETFL),
                    (long long)lseek(inherited, 0, SEEK_CUR));
            return 9;
        }
        if (read(independent, &b, 1) != 1 || b != 127 || (fcntl(independent, F_GETFL) & O_NONBLOCK)) return 10;
    }
    if (view != MAP_FAILED && (view[0] != 127 || !mprotect(view, 4096, PROT_WRITE) || errno != EACCES))
        return 16;
    printf("DONE\n");
    return 0;
}
