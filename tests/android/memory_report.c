// /proc/meminfo, /proc/zoneinfo and /proc/vmstat as Android's lmkd reads them (system/core/lmkd,
// Android 10: meminfo_parse, zoneinfo_parse; later ones also read vmstat), and as Linux writes them
// (mm/vmstat.c, fs/proc/meminfo.c): every line of zoneinfo parses the way lmkd parses it, each zone
// has its watermarks (min <= low <= high), its sizes (managed <= present <= spanned), a protection
// list and nr_free_pages equal to its "pages free"; the zones' managed pages make MemTotal; the free
// pages of zoneinfo, vmstat, sysinfo(2) and MemFree agree (within 5% of the memory: they are read at
// different times); meminfo has every field lmkd reads and vmstat the counters Linux has. Prints
// PASSED.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#define CHECK(cond)                                                                                         \
    do {                                                                                                    \
        if (!(cond)) {                                                                                      \
            fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #cond, errno);                            \
            exit(1);                                                                                        \
        }                                                                                                   \
    } while (0)

static char *slurp(const char *p, size_t *size) {
    static char text[3][1 << 20];
    static int next;
    char *out = text[next++ % 3];
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    size_t length = 0;
    ssize_t n;
    while ((n = read(fd, out + length, sizeof(text[0]) - 1 - length)) > 0) length += (size_t)n;
    close(fd);
    if (n < 0) return NULL;
    out[length] = 0;
    if (size) *size = length;
    return out;
}

// The value of "NAME VALUE" (vmstat) or "NAME: VALUE kB" (meminfo) at the start of a line, or -1.
static long long field(const char *text, const char *name) {
    size_t length = strlen(name);
    for (const char *line = text; line && *line; line = strchr(line, '\n'), line = line ? line + 1 : NULL)
        if (!strncmp(line, name, length) && (line[length] == ' ' || line[length] == '\t'))
            return strtoll(line + length, NULL, 10);
    return -1;
}

int main(void) {
    char *meminfo = slurp("/proc/meminfo", NULL);
    CHECK(meminfo);
    // What lmkd's meminfo_field_names has that Linux writes (ION_heap and the rest are Android's own).
    static const char *const lmkd_meminfo[] = {
        "MemFree:", "Cached:", "SwapCached:", "Buffers:", "Shmem:", "Unevictable:", "SwapTotal:", "SwapFree:",
        "Active(anon):", "Inactive(anon):", "Active(file):", "Inactive(file):", "SReclaimable:",
        "SUnreclaim:", "KernelStack:", "PageTables:", "MemTotal:", "MemAvailable:", "AnonPages:", "Mapped:",
    };
    for (size_t i = 0; i < sizeof(lmkd_meminfo) / sizeof(lmkd_meminfo[0]); ++i) {
        if (field(meminfo, lmkd_meminfo[i]) < 0) fprintf(stderr, "meminfo has no %s\n", lmkd_meminfo[i]);
        CHECK(field(meminfo, lmkd_meminfo[i]) >= 0);
    }
    long long total_kb = field(meminfo, "MemTotal:"), free_kb = field(meminfo, "MemFree:");
    CHECK(total_kb > 0 && free_kb <= total_kb && field(meminfo, "MemAvailable:") <= total_kb);
    long long page_kb = sysconf(_SC_PAGESIZE) / 1024;
    long long slack = total_kb / 20 / page_kb; // in pages

    size_t size;
    char *zoneinfo = slurp("/proc/zoneinfo", &size);
    CHECK(zoneinfo && size > 0);
    // As lmkd's zoneinfo_parse_line: a line's first word, and then its value (protection: a list).
    long long free_sum = 0, pages_free_sum = 0, managed_sum = 0, reserve = 0;
    long long pages_free = -1, min = -1, low = -1, high = -1, spanned = -1, present = -1, managed = -1;
    int zones = 0, protection = 0, nr_free = 0;
    char *copy = strdup(zoneinfo), *save = NULL;
    CHECK(copy);
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char word[64];
        long long value;
        if (!strncmp(line, "Node ", 5)) {
            if (zones) { // a zone with no pages (Movable, Device) has no counters of its own
                CHECK(pages_free >= 0 && min >= 0 && min <= low && low <= high && protection && (nr_free || !managed));
                CHECK(managed >= 0 && managed <= present && present <= spanned);
            }
            int node;
            CHECK(sscanf(line, "Node %d, zone %63s", &node, word) == 2 && node >= 0);
            ++zones;
            pages_free = min = low = high = spanned = present = managed = -1;
            protection = nr_free = 0;
            continue;
        }
        char *at = line + strspn(line, " ");
        if (!strncmp(at, "pages free", 10)) {
            CHECK(sscanf(at, "pages free %lld", &pages_free) == 1);
            pages_free_sum += pages_free;
            continue;
        }
        if (!strncmp(at, "protection:", 11)) {
            const char *open = strchr(at, '('), *close = strchr(at, ')');
            CHECK(open && close && close > open);
            long long most = 0;
            for (const char *p = open + 1; p < close;) {
                char *end;
                long long v = strtoll(p, &end, 10);
                CHECK(end != p);
                if (v > most) most = v;
                p = end + strspn(end, ", ");
            }
            reserve += most;
            protection = 1;
            continue;
        }
        if (sscanf(at, "%63s %lld", word, &value) != 2) continue; // "per-node stats", "pagesets", "cpu: N"
        if (!strcmp(word, "nr_free_pages")) {
            CHECK(value == pages_free);
            free_sum += value;
            nr_free = 1;
        } else if (!strcmp(word, "min") && min < 0) min = value;
        else if (!strcmp(word, "low") && low < 0) low = value;
        else if (!strcmp(word, "high") && high < 0) high = value, reserve += value;
        else if (!strcmp(word, "spanned")) spanned = value;
        else if (!strcmp(word, "present")) present = value;
        else if (!strcmp(word, "managed")) managed = value, managed_sum += value;
    }
    free(copy);
    CHECK(zones > 0 && pages_free >= 0 && min >= 0 && min <= low && low <= high && protection && (nr_free || !managed));
    CHECK(managed >= 0 && managed <= present && present <= spanned);
    CHECK(free_sum == pages_free_sum);
    CHECK(llabs(managed_sum * page_kb - total_kb) <= total_kb / 100);
    CHECK(llabs(free_sum - free_kb / page_kb) <= slack);
    CHECK(reserve > 0 && reserve < total_kb / page_kb);

    char *vmstat = slurp("/proc/vmstat", NULL);
    CHECK(vmstat);
    static const char *const counters[] = {
        "nr_free_pages", "nr_inactive_anon", "nr_active_anon", "nr_inactive_file", "nr_active_file",
        "nr_unevictable", "nr_anon_pages", "nr_mapped", "nr_file_pages", "nr_dirty", "nr_writeback", "nr_shmem",
        "nr_kernel_stack", "nr_page_table_pages", "workingset_refault_file", "pgpgin", "pgpgout", "pswpin",
        "pswpout", "pgfault", "pgmajfault", "pgsteal_kswapd", "pgsteal_direct", "pgscan_kswapd",
        "pgscan_direct", "oom_kill",
    };
    for (size_t i = 0; i < sizeof(counters) / sizeof(counters[0]); ++i) {
        if (field(vmstat, counters[i]) < 0) fprintf(stderr, "vmstat has no %s\n", counters[i]);
        CHECK(field(vmstat, counters[i]) >= 0);
    }
    // Each line is a name and a number.
    for (const char *line = vmstat; *line;) {
        char word[64];
        long long value;
        CHECK(sscanf(line, "%63s %lld", word, &value) == 2 && value >= 0);
        const char *end = strchr(line, '\n');
        CHECK(end);
        line = end + 1;
    }
    CHECK(llabs(field(vmstat, "nr_free_pages") - free_kb / page_kb) <= slack);

    struct sysinfo info;
    CHECK(sysinfo(&info) == 0);
    CHECK(llabs((long long)(info.totalram * info.mem_unit / 1024) - total_kb) <= total_kb / 100);
    CHECK(llabs((long long)(info.freeram * info.mem_unit / 1024) - free_kb) <= slack * page_kb);
    printf("PASSED\n");
    return 0;
}
