#include "darwin_trace.h"
#include "instance_control.h"
#include "../../abi/darwin/iokit.h"

#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <libproc.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

static uintptr_t host_cache_base = 0;
static size_t host_cache_len = 0;

static void ensure_host_cache(void) {
    if (host_cache_base) return;
    size_t len = 0;
    const void *base = _dyld_get_shared_cache_range(&len);
    if (base && len) {
        host_cache_base = (uintptr_t)base;
        host_cache_len = len;
    }
}

static const char *path_basename(const char *path) {
    if (!path) return "?";
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

int darwin_trace_symbolize_offset(uint64_t offset, char *out, size_t out_cap) {
    if (!out || !out_cap) return 0;
    ensure_host_cache();
    if (!host_cache_base || offset >= host_cache_len) return 0;
    void *ptr = (void *)(host_cache_base + (uintptr_t)offset);
    Dl_info info;
    if (!dladdr(ptr, &info) || !info.dli_fname) return 0;
    const char *img = path_basename(info.dli_fname);
    if (info.dli_sname && info.dli_saddr) {
        uintptr_t delta = (uintptr_t)ptr - (uintptr_t)info.dli_saddr;
        snprintf(out, out_cap, "%s :: %s + %#lx", img, info.dli_sname, (unsigned long)delta);
    } else if (info.dli_fbase) {
        uintptr_t delta = (uintptr_t)ptr - (uintptr_t)info.dli_fbase;
        snprintf(out, out_cap, "%s + %#lx", img, (unsigned long)delta);
    } else {
        snprintf(out, out_cap, "%s", img);
    }
    return 1;
}

int darwin_trace_symbolize_addr(uint64_t cache_base, uint64_t addr, char *out, size_t out_cap) {
    if (!cache_base || addr < cache_base) return 0;
    return darwin_trace_symbolize_offset(addr - cache_base, out, out_cap);
}

// ============================================================================
// Worker discovery & SIGINFO trigger
// ============================================================================

static int signal_all_workers(void) {
    int max_pids = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (max_pids <= 0) return 0;
    pid_t *pids = calloc((size_t)max_pids, sizeof(pid_t));
    if (!pids) return 0;
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, max_pids * (int)sizeof(pid_t));
    int count = bytes > 0 ? bytes / (int)sizeof(pid_t) : 0;
    char self_path[PROC_PIDPATHINFO_MAXSIZE] = "";
    proc_pidpath(getpid(), self_path, sizeof(self_path));
    int signaled = 0;
    pid_t me = getpid();
    for (int i = 0; i < count; ++i) {
        pid_t pid = pids[i];
        if (pid <= 1 || pid == me) continue;
        char path[PROC_PIDPATHINFO_MAXSIZE] = "";
        if (proc_pidpath(pid, path, sizeof(path)) <= 0) continue;
        if (self_path[0] && strcmp(path, self_path)) continue;
        if (!kill(pid, SIGINFO)) ++signaled;
    }
    free(pids);
    return signaled;
}

static void clear_inspect_files(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    char full[512];
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "inspect-", 8)) continue;
        snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        unlink(full);
    }
    closedir(d);
}

// ============================================================================
// Waitgraph: cross-process blocked thread & Mach peer analyzer
// ============================================================================

typedef struct {
    int guest_pid;
    int host_pid;
    char comm[64];
} ProcEntry;

static const char *lookup_comm(const ProcEntry *procs, size_t n, int guest_pid) {
    for (size_t i = 0; i < n; ++i) {
        if (procs[i].guest_pid == guest_pid) return procs[i].comm;
    }
    return "?";
}

static void print_symbolized_bt(const char *bt_line, uint64_t cache_base, int max_frames) {
    const char *p = strstr(bt_line, "BT:");
    if (!p) return;
    p += 3;
    int printed = 0;
    while (*p && printed < max_frames) {
        while (*p && isspace((unsigned char)*p)) ++p;
        if (!*p) break;
        char *end = NULL;
        uint64_t addr = strtoull(p, &end, 16);
        if (end == p) {
            while (*p && !isspace((unsigned char)*p)) ++p;
            continue;
        }
        p = end;
        while (*p && !isspace((unsigned char)*p)) ++p; // skip (+0x...) suffix if present
        char sym[256];
        if (addr && darwin_trace_symbolize_addr(cache_base, addr, sym, sizeof(sym))) {
            printf("      #%d %#llx  %s\n", printed, (unsigned long long)addr, sym);
        } else if (addr) {
            printf("      #%d %#llx\n", printed, (unsigned long long)addr);
        }
        ++printed;
    }
}

static int trace_waitgraph(int argc, char **argv) {
    const char *dir = "/tmp/vmia-diag";
    int64_t min_ms = 500;
    int show_all = 0;
    const char *filter = NULL;
    for (int i = 0; i < argc; ++i) {
        if (!strcmp(argv[i], "--min-ms") && i + 1 < argc) min_ms = strtoll(argv[++i], NULL, 10);
        else if (!strcmp(argv[i], "--all")) show_all = 1;
        else if (!strcmp(argv[i], "--filter") && i + 1 < argc) filter = argv[++i];
    }

    clear_inspect_files(dir);
    int sent = signal_all_workers();
    if (sent > 0) usleep(450000);

    // Pass 1: build guest_pid -> comm table across all inspect-*.txt files.
    ProcEntry procs[512];
    size_t proc_count = 0;
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "vmia trace-darwin: cannot open %s: %s\n", dir, strerror(errno));
        return 1;
    }
    struct dirent *de;
    char full[512], line[2048];
    while ((de = readdir(d)) && proc_count < 512) {
        if (strncmp(de->d_name, "inspect-", 8)) continue;
        snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        FILE *f = fopen(full, "r");
        if (!f) continue;
        if (fgets(line, sizeof(line), f)) {
            int hp = 0, gp = 0;
            char comm[64] = "?";
            if (sscanf(line, "=== VMIA DARWIN INSPECT host_pid=%d guest_pid=%d comm=%63s", &hp, &gp, comm) == 3) {
                procs[proc_count++] = (ProcEntry){.guest_pid = gp, .host_pid = hp};
                snprintf(procs[proc_count - 1].comm, sizeof(procs[0].comm), "%s", comm);
            }
        }
        fclose(f);
    }
    rewinddir(d);

    printf("=== VMIA CROSS-PROCESS WAITGRAPH (%zu workers inspected, min_ms=%lld) ===\n",
           proc_count, (long long)min_ms);

    // Pass 2: print blocked non-idle threads with peer_pid resolution & symbolized BT.
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "inspect-", 8)) continue;
        snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        FILE *f = fopen(full, "r");
        if (!f) continue;
        int hp = 0, gp = 0;
        char comm[64] = "?";
        unsigned long long cache = 0;
        if (!fgets(line, sizeof(line), f) ||
            sscanf(line, "=== VMIA DARWIN INSPECT host_pid=%d guest_pid=%d comm=%63s cache=%llx",
                   &hp, &gp, comm, &cache) < 3) {
            fclose(f);
            continue;
        }
        if (filter && !strstr(comm, filter)) {
            fclose(f);
            continue;
        }
        int cur_print = 0;
        while (fgets(line, sizeof(line), f)) {
            if (strstr(line, "  TASK tid=")) {
                cur_print = 0;
                const char *blk = strstr(line, "BLOCKED ");
                if (!blk) continue;
                long long ms = strtoll(blk + 8, NULL, 10);
                if (!show_all) {
                    if (strstr(line, "workq_kernreturn(368)")) continue;
                    if (strstr(line, "__sigsuspend_nocancel(410)")) continue;
                    if (strstr(line, "kevent_id(375)")) continue;
                    if (strstr(line, "kevent_qos(374)")) continue;
                    if (ms < min_ms) continue;
                }
                int tid = 0;
                sscanf(line, "  TASK tid=%d", &tid);
                const char *in_pos = strstr(blk, " in ");
                if (in_pos) {
                    char sc[256] = "";
                    snprintf(sc, sizeof(sc), "%s", in_pos + 4);
                    char *nl = strchr(sc, '\n');
                    if (nl) *nl = 0;
                    // Skip idle CFRunLoop mach_msg2_trap receives unless --all
                    cur_print = 1;
                    printf("• %s (pid=%d tid=%d) BLOCKED %lldms in %s\n", comm, gp, tid, ms, sc);
                }
            } else if (cur_print && strstr(line, "    MSG ")) {
                // Check if MSG has peer_pid=N
                const char *pp = strstr(line, "peer_pid=");
                if (pp) {
                    int peer = atoi(pp + 9);
                    const char *ch = strstr(line, "ch=");
                    int ch_id = ch ? atoi(ch + 3) : 0;
                    const char *st = strstr(line, "st=");
                    if (st) {
                        char extra[160] = "";
                        const char *loc = strstr(st, " local=");
                        size_t len = loc ? (size_t)(loc - st) : strlen(st);
                        if (len >= sizeof(extra)) len = sizeof(extra) - 1;
                        memcpy(extra, st, len);
                        extra[len] = 0;
                        printf("    └── WAITING ON %s (pid=%d, ch=%d %s)\n",
                               lookup_comm(procs, proc_count, peer), peer, ch_id, extra);
                    } else {
                        printf("    └── WAITING ON %s (pid=%d, ch=%d)\n",
                               lookup_comm(procs, proc_count, peer), peer, ch_id);
                    }
                } else {
                    char *nl = strchr(line, '\n');
                    if (nl) *nl = 0;
                    printf("    %s\n", line + 4);
                }
            } else if (cur_print && strstr(line, "    BT:")) {
                print_symbolized_bt(line, (uint64_t)cache, 6);
            } else if (cur_print && strstr(line, "RING[") && strstr(line, ") = -")) {
                char *nl = strchr(line, '\n');
                if (nl) *nl = 0;
                printf("    [ERR] %s\n", line + 4);
            }
        }
        fclose(f);
    }
    closedir(d);
    return 0;
}

// ============================================================================
// Crashes: cluster & symbolize /tmp/vmia-diag/crash-*.txt
// ============================================================================

typedef struct {
    char comm[64];
    int count;
    char latest_path[512];
    time_t latest_mtime;
} CrashGroup;

static int trace_crashes(void) {
    const char *dir = "/tmp/vmia-diag";
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "vmia trace-darwin: cannot open %s: %s\n", dir, strerror(errno));
        return 1;
    }
    CrashGroup groups[128];
    size_t gcount = 0;
    struct dirent *de;
    char full[512];
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, "crash-", 6)) continue;
        snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        struct stat st;
        if (stat(full, &st)) continue;
        // Parse comm from crash-<pid>-<comm>.txt
        const char *p = strchr(de->d_name + 6, '-');
        if (!p) continue;
        ++p;
        char comm[64] = "";
        snprintf(comm, sizeof(comm), "%s", p);
        char *dot = strstr(comm, ".txt");
        if (dot) *dot = 0;
        size_t idx = gcount;
        for (size_t i = 0; i < gcount; ++i) {
            if (!strcmp(groups[i].comm, comm)) { idx = i; break; }
        }
        if (idx == gcount && gcount < 128) {
            groups[gcount] = (CrashGroup){.count = 0, .latest_mtime = 0};
            snprintf(groups[gcount].comm, sizeof(groups[0].comm), "%s", comm);
            ++gcount;
        }
        if (idx < gcount) {
            ++groups[idx].count;
            if (st.st_mtime >= groups[idx].latest_mtime) {
                groups[idx].latest_mtime = st.st_mtime;
                snprintf(groups[idx].latest_path, sizeof(groups[0].latest_path), "%s", full);
            }
        }
    }
    closedir(d);

    printf("=== VMIA CRASH SUMMARY (%zu unique processes) ===\n", gcount);
    for (size_t i = 0; i < gcount; ++i) {
        printf("\n[%3dx] %s  (%s)\n", groups[i].count, groups[i].comm, groups[i].latest_path);
        FILE *f = fopen(groups[i].latest_path, "r");
        if (!f) continue;
        char line[2048];
        unsigned long long cache = 0;
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "=== VMIA DARWIN CRASH", 21)) {
                printf("  %s", line);
            } else if (strstr(line, "  cache=")) {
                unsigned long long pc = 0, pc_off = 0;
                sscanf(line, "  cache=%llx pc=%llx pc_off=%llx", &cache, &pc, &pc_off);
                printf("  %s", line);
                char sym[256];
                if (darwin_trace_symbolize_addr((uint64_t)cache, (uint64_t)pc, sym, sizeof(sym)))
                    printf("    PC -> %s\n", sym);
            } else if (strstr(line, "  tid=") && strstr(line, "last_sc=")) {
                printf("  %s", line);
            } else if (strstr(line, "  BT:")) {
                print_symbolized_bt(line, (uint64_t)cache, 6);
            } else if (strstr(line, "RING[") && strstr(line, ") = -")) {
                printf("  [ERR] %s", line + 4);
            } else if (!strncmp(line, "=== VMIA DARWIN INSPECT", 23)) {
                break;
            }
        }
        fclose(f);
    }
    return 0;
}

// ============================================================================
// Pure-C PNG Screenshot via darwin_instance_display_frame + ImageIO
// ============================================================================

static int trace_screen(const char *sock_path, const char *out_path) {
    int control = darwin_instance_control_socket(sock_path, 0);
    if (control < 0) {
        fprintf(stderr, "vmia trace-darwin screen: cannot connect %s: %s\n", sock_path, strerror(errno));
        return 1;
    }
    DarwinInstanceFrame frame = {0};
    int fd = -1;
    int err = darwin_instance_display_frame(control, 0, &frame, &fd);
    close(control);
    if (err || frame.error || fd < 0 || !frame.width || !frame.height) {
        fprintf(stderr, "vmia trace-darwin screen: no frame (err=%d frame.error=%d)\n", err, frame.error);
        if (fd >= 0) close(fd);
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st) || (uint64_t)st.st_size < frame.pixel_offset + (uint64_t)frame.stride * frame.height) {
        fprintf(stderr, "vmia trace-darwin screen: invalid backing file size\n");
        close(fd);
        return 1;
    }
    void *mapped = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        fprintf(stderr, "vmia trace-darwin screen: mmap failed: %s\n", strerror(errno));
        return 1;
    }
    const uint8_t *pixels = (const uint8_t *)mapped + frame.pixel_offset;
    size_t nonblack = 0;
    for (uint32_t y = 0; y < frame.height; ++y) {
        const uint8_t *row = pixels + (size_t)y * frame.stride;
        for (uint32_t x = 0; x < frame.width; ++x) {
            if (row[x * 4] | row[x * 4 + 1] | row[x * 4 + 2]) ++nonblack;
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, pixels, (size_t)frame.stride * frame.height, NULL);
    CGImageRef img = CGImageCreate(frame.width, frame.height, 8, 32, frame.stride, cs,
                                   kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
                                   prov, NULL, false, kCGRenderingIntentDefault);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)out_path,
                                                           (CFIndex)strlen(out_path), false);
    CGImageDestinationRef dest = url ? CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL) : NULL;
    int ok = 0;
    if (img && dest) {
        CGImageDestinationAddImage(dest, img, NULL);
        ok = CGImageDestinationFinalize(dest) ? 1 : 0;
    }
    if (dest) CFRelease(dest);
    if (url) CFRelease(url);
    if (img) CGImageRelease(img);
    if (prov) CGDataProviderRelease(prov);
    if (cs) CGColorSpaceRelease(cs);
    munmap(mapped, (size_t)st.st_size);
    printf("frame serial=%llu %ux%u stride=%u nonblack=%zu -> %s (%s)\n",
           (unsigned long long)frame.serial, frame.width, frame.height, frame.stride,
           nonblack, out_path, ok ? "ok" : "failed");
    return ok ? 0 : 1;
}

// ============================================================================
// Pure-C HID Injection via darwin_instance_pointer / darwin_instance_keyboard
// ============================================================================

static uint8_t ascii_to_hid_usage(char c, uint8_t *mod) {
    *mod = 0;
    if (c >= 'a' && c <= 'z') return (uint8_t)(0x04 + (c - 'a'));
    if (c >= 'A' && c <= 'Z') { *mod = 0x02; return (uint8_t)(0x04 + (c - 'A')); }
    if (c >= '1' && c <= '9') return (uint8_t)(0x1e + (c - '1'));
    if (c == '0') return 0x27;
    if (c == '\n' || c == '\r') return 0x28;
    if (c == '\t') return 0x2b;
    if (c == ' ') return 0x2c;
    if (c == '-') return 0x2d;
    if (c == '=') return 0x2e;
    if (c == '.') return 0x37;
    if (c == '/') return 0x38;
    return 0;
}

static int hid_tap(int control, uint8_t mod, uint8_t usage) {
    uint64_t report = (uint64_t)mod | ((uint64_t)usage << 16);
    for (int up = 0; up <= 1; ++up) {
        int error = 0;
        // Retry only the rejected report. Replaying a press can duplicate input.
        for (int attempt = 0; attempt < 6; ++attempt) {
            if (attempt) usleep(5000);
            error = darwin_instance_keyboard(control, up ? 0 : report);
            if (error != EAGAIN && error != ENOBUFS) break;
        }
        if (error) {
            fprintf(stderr, "vmia trace-darwin hid: keyboard %s failed: %s\n", up ? "up" : "down", strerror(error));
            return 1;
        }
        usleep(60000);
    }
    return 0;
}

static int trace_hid(int argc, char **argv) {
    if (argc < 2) {
        fputs("usage: vmia trace-darwin hid CONTROL_SOCK <click X Y | type TEXT | key NAME_OR_HEX>\n", stderr);
        return 2;
    }
    int control = darwin_instance_control_socket(argv[0], 0);
    if (control < 0) {
        fprintf(stderr, "vmia trace-darwin hid: cannot connect %s: %s\n", argv[0], strerror(errno));
        return 1;
    }
    const char *action = argv[1];
    if (!strcmp(action, "click") && argc >= 4) {
        uint32_t x = (uint32_t)strtoul(argv[2], NULL, 10);
        uint32_t y = (uint32_t)strtoul(argv[3], NULL, 10);
        uint32_t xn = x * DARWIN_HID_POINTER_AXIS_MAX / DARWIN_FRAMEBUFFER_WIDTH;
        uint32_t yn = y * DARWIN_HID_POINTER_AXIS_MAX / DARWIN_FRAMEBUFFER_HEIGHT;
        // The viewer uses a nonblocking datagram queue. Retry only a
        // rejected report, never replay an accepted press or whole click.
        const char *phases[] = {"move", "down", "up"};
        for (int i = 0; i < 3; ++i) {
            int error = 0;
            for (int attempt = 0; attempt < 6; ++attempt) {
                if (attempt) usleep(5000);
                error = darwin_instance_pointer(control, xn, yn, i == 1);
                if (error != EAGAIN && error != ENOBUFS) break;
            }
            if (error) {
                fprintf(stderr, "vmia trace-darwin hid: pointer %s at %u %u failed: %s\n",
                        phases[i], x, y, strerror(error));
                close(control);
                return 1;
            }
            if (i != 2) usleep(60000);
        }
    } else if (!strcmp(action, "type") && argc >= 3) {
        // Reject unsupported text before sending a partial string. Never print the input.
        uint8_t mod;
        for (const char *s = argv[2]; *s; ++s) {
            if (!ascii_to_hid_usage(*s, &mod)) {
                fputs("vmia trace-darwin hid: unsupported keyboard character\n", stderr);
                close(control);
                return 2;
            }
        }
        for (const char *s = argv[2]; *s; ++s) {
            uint8_t usage = ascii_to_hid_usage(*s, &mod);
            if (hid_tap(control, mod, usage)) {
                close(control);
                return 1;
            }
        }
    } else if (!strcmp(action, "key") && argc >= 3) {
        uint8_t usage = 0;
        if (!strcasecmp(argv[2], "return") || !strcasecmp(argv[2], "enter")) usage = 0x28;
        else if (!strcasecmp(argv[2], "esc") || !strcasecmp(argv[2], "escape")) usage = 0x29;
        else if (!strcasecmp(argv[2], "backspace")) usage = 0x2a;
        else if (!strcasecmp(argv[2], "tab")) usage = 0x2b;
        else if (!strcasecmp(argv[2], "space")) usage = 0x2c;
        else {
            char *end;
            unsigned long code = strtoul(argv[2], &end, 0);
            if (!code || code > UINT8_MAX || *end) {
                fputs("vmia trace-darwin hid: invalid keyboard usage\n", stderr);
                close(control);
                return 2;
            }
            usage = (uint8_t)code;
        }
        int result = hid_tap(control, 0, usage);
        close(control);
        return result;
    } else {
        close(control);
        fputs("usage: vmia trace-darwin hid CONTROL_SOCK <click X Y | type TEXT | key NAME_OR_HEX>\n", stderr);
        return 2;
    }
    close(control);
    return 0;
}

int role_trace_darwin(int argc, char **argv) {
    if (argc < 3) {
        fputs("usage: vmia trace-darwin <waitgraph|crashes|sym|screen|hid> ...\n", stderr);
        return 2;
    }
    const char *sub = argv[2];
    if (!strcmp(sub, "waitgraph")) return trace_waitgraph(argc - 3, argv + 3);
    if (!strcmp(sub, "crashes")) return trace_crashes();
    if (!strcmp(sub, "sym")) {
        for (int i = 3; i < argc; ++i) {
            uint64_t off = strtoull(argv[i], NULL, 16);
            char sym[256];
            if (darwin_trace_symbolize_offset(off, sym, sizeof(sym)))
                printf("+%#llx -> %s\n", (unsigned long long)off, sym);
            else
                printf("+%#llx -> (unresolved)\n", (unsigned long long)off);
        }
        return 0;
    }
    if (!strcmp(sub, "screen")) {
        if (argc < 5) {
            fputs("usage: vmia trace-darwin screen CONTROL_SOCK OUT_PNG\n", stderr);
            return 2;
        }
        return trace_screen(argv[3], argv[4]);
    }
    if (!strcmp(sub, "hid")) return trace_hid(argc - 3, argv + 3);
    fprintf(stderr, "vmia trace-darwin: unknown subcommand '%s'\n", sub);
    return 2;
}
