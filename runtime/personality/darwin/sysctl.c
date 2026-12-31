// Darwin sysctl and kern.proc MIB queries.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "personality/darwin/devices.h"
#include "personality/darwin/shared.h"
#include "core/linux_errno.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int darwin_sysctl_kern_proc(KernelTask *task, const int *mib, size_t count, const uint64_t args[6]) {
    enum {
        KERN_PROC_ALL = 0, KERN_PROC_PID = 1, KERN_PROC_PGRP = 2, KERN_PROC_UID = 5, KERN_PROC_RUID = 6,
        KINFO_PROC_SIZE = 648, P_LP64 = 0x00004000, SRUN = 2, SSTOP = 4, SZOMB = 5,
    };
    if (args[4]) return -LINUX_EPERM;
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!table) return -LINUX_ENOENT;
    int which = mib[2];
    if (which != KERN_PROC_ALL && which != KERN_PROC_PID && which != KERN_PROC_PGRP &&
        which != KERN_PROC_UID && which != KERN_PROC_RUID)
        return -LINUX_ENOENT;
    if (which != KERN_PROC_ALL && count < 4) return -LINUX_EINVAL;
    static const char *const names[] = {
        [KERN_PROC_ALL] = "kern.proc.all", [KERN_PROC_PID] = "kern.proc.pid", [KERN_PROC_PGRP] = "kern.proc.pgrp",
        [KERN_PROC_UID] = "kern.proc.uid", [KERN_PROC_RUID] = "kern.proc.ruid",
    };
    int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, names[which], 0);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    int32_t ids[512];
    int n = 0;
    if (which == KERN_PROC_PID) {
        ids[0] = mib[3];
        n = 1;
    } else {
        n = kernel_ptable_darwin_listpids(table, task->process->pid, 1 /* PROC_ALL_PIDS */, 0, ids, 512);
        if (n < 0) return n;
    }
    uint64_t avail = 0;
    if (args[3] && guest_copy_in(memory, args[3], &avail, sizeof(avail))) return -LINUX_EFAULT;
    size_t out_count = 0;
    size_t max_entries = args[2] ? (size_t)(avail / KINFO_PROC_SIZE) : 0;
    int truncated = 0;
    for (int i = 0; i < n; ++i) {
        KernelPidRecord rec = {0};
        KernelDarwinRecord rec_darwin;
        if (kernel_ptable_darwin_pidinfo(table, task->process->pid, ids[i], 0, NULL, &rec, &rec_darwin)) continue;
        uint32_t ruid = kernel_cred_guest_id(task, KERNEL_UID_MAP, rec.cred.uid);
        uint32_t rgid = kernel_cred_guest_id(task, KERNEL_GID_MAP, rec.cred.gid);
        uint32_t euid = kernel_cred_guest_id(task, KERNEL_UID_MAP, rec.cred.euid);
        uint32_t egid = kernel_cred_guest_id(task, KERNEL_GID_MAP, rec.cred.egid);
        if (which == KERN_PROC_PGRP && rec.pgid != mib[3]) continue;
        if (which == KERN_PROC_UID && euid != (uint32_t)mib[3]) continue;
        if (which == KERN_PROC_RUID && ruid != (uint32_t)mib[3]) continue;
        if (args[2]) {
            if (out_count < max_entries) {
                uint8_t kp[KINFO_PROC_SIZE];
                memset(kp, 0, sizeof(kp));
                uint32_t p_flag = P_LP64;
                uint8_t p_stat = rec.state == KERNEL_PID_STOPPED ? SSTOP :
                                 rec.state == KERNEL_PID_ZOMBIE ? SZOMB : SRUN;
                int32_t p_pid = rec.id, e_ppid = rec.parent, e_pgid = rec.pgid;
                memcpy(kp + 32, &p_flag, sizeof(p_flag));
                kp[36] = p_stat;
                memcpy(kp + 40, &p_pid, sizeof(p_pid));
                char path[256] = {0};
                if (!kernel_ptable_darwin_pidpath(table, task->process->pid, ids[i], path, sizeof(path)) && path[0]) {
                    const char *base = strrchr(path, '/');
                    base = base ? base + 1 : path;
                    size_t blen = strlen(base);
                    if (blen > 16) blen = 16;
                    memcpy(kp + 243, base, blen);
                }
                memcpy(kp + 392, &ruid, sizeof(ruid));
                memcpy(kp + 400, &rgid, sizeof(rgid));
                memcpy(kp + 420, &euid, sizeof(euid));
                memcpy(kp + 428, &egid, sizeof(egid));
                memcpy(kp + 560, &e_ppid, sizeof(e_ppid));
                memcpy(kp + 564, &e_pgid, sizeof(e_pgid));
                if (guest_copy_out(memory, args[2] + (uint64_t)out_count * KINFO_PROC_SIZE, kp, sizeof(kp)))
                    return -LINUX_EFAULT;
            } else {
                truncated = 1;
            }
        }
        ++out_count;
    }
    uint64_t total = (uint64_t)(truncated ? max_entries : out_count) * KINFO_PROC_SIZE;
    if (args[3] && guest_copy_out(memory, args[3], &total, sizeof(total))) return -LINUX_EFAULT;
    return truncated ? -LINUX_ENOMEM : 0;
}

int darwin_sysctl(KernelTask *task, const DarwinHost *darwin, const uint64_t args[6], int byname) {
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
#undef PAGE_SIZE
    enum { BOOTARGS, OSTYPE, OSRELEASE, VERSION, OSVERSION, OSPRODUCTVERSION,
           OSRELEASETYPE, IOSSUPPORTVERSION,
           PAGE_SIZE, PAGE_SIZE_COMPAT, PAGE_SIZE_32, MAXPROC, HOSTNAME, HOSTID, BOOTTIME, BOOTSESSIONUUID, WQ_MAX_THREADS, NETBOOT, MEMPATH,
           MEMSIZE, HW_NCPU, HW_AVAILCPU, HW_LOGICALCPU, HW_PHYSICALCPU,
           HW_LOGICALCPU_MAX, HW_PHYSICALCPU_MAX, HW_CACHELINE, HW_L1DCACHESIZE, HW_L2CACHESIZE,
           HW_MODEL, HW_MACHINE, HW_PRODUCT, HW_TARGET, HW_TARGETTYPE,
           HW_CPUTYPE, HW_CPUSUBTYPE, HW_CPU64BIT, HW_CPUFAMILY,
           HW_OPT_ARM64, HW_OPT_ATOMICS, SANDBOX_SENTINEL, PRNG_RESEED, PRNG_SCHED_RESEED,
           PRNG_SCHED_MAX_SAMPLES, HV_VMM_PRESENT, WILLSHUTDOWN, SAFEBOOT, VFS_VFSIDLIST };
    static const struct { int mib[3]; uint8_t len; } guest_mibs[] = {
        [OSTYPE] = {{1, 1}, 2},   // CTL_KERN, KERN_OSTYPE
        [VERSION] = {{1, 4}, 2},  // CTL_KERN, KERN_VERSION
        // HW_PAGESIZE has a distinct name and 32-bit result on arm64 Darwin.
        [PAGE_SIZE_COMPAT] = {{6, 7}, 2},
        [MAXPROC] = {{1, 6}, 2},   // CTL_KERN, KERN_MAXPROC
        [HOSTNAME] = {{1, 10}, 2}, // CTL_KERN, KERN_HOSTNAME
        [HOSTID] = {{1, 11}, 2},   // CTL_KERN, KERN_HOSTID
        [BOOTTIME] = {{1, 21}, 2}, // CTL_KERN, KERN_BOOTTIME
        [BOOTSESSIONUUID] = {{1, 0x10001}, 2}, // VMIA's number for kern.bootsessionuuid
        [WQ_MAX_THREADS] = {{1, 0x10002}, 2},  // VMIA's number for kern.wq_max_threads
        [SANDBOX_SENTINEL] = {{1, 0x10003}, 2}, // VMIA's number for security.mac.sandbox.sentinel
        [PRNG_RESEED] = {{1, 0x10004}, 2}, // VMIA's number for kern.prng.user_reseed_count
        [PRNG_SCHED_RESEED] = {{1, 0x10005}, 2}, // VMIA's number for kern.prng.scheduled_reseed_count
        [PRNG_SCHED_MAX_SAMPLES] = {{1, 0x10006}, 2}, // VMIA's number for kern.prng.scheduled_reseed_max_sample_count
        [HV_VMM_PRESENT] = {{1, 0x10007}, 2}, // VMIA's number for kern.hv_vmm_present
        [WILLSHUTDOWN] = {{1, 0x10008}, 2},   // VMIA's number for kern.willshutdown
        [SAFEBOOT] = {{1, 0x10009}, 2},       // VMIA's number for kern.safeboot
        [VFS_VFSIDLIST] = {{14, 0x10001}, 2}, // VMIA's number for vfs.generic.vfsidlist
        [NETBOOT] = {{1, 40}, 2},  // CTL_KERN, KERN_NETBOOT
        [MEMPATH] = {{6, 0x10000}, 2}, // VMIA's number for the dynamically assigned hw.mempath
        [MEMSIZE] = {{6, 24}, 2},  // CTL_HW, HW_MEMSIZE
        [HW_NCPU] = {{6, 3}, 2},   // CTL_HW, HW_NCPU
        [HW_AVAILCPU] = {{6, 25}, 2}, // CTL_HW, HW_AVAILCPU
        [HW_CACHELINE] = {{6, 16}, 2}, // CTL_HW, HW_CACHELINE
        [HW_L1DCACHESIZE] = {{6, 19}, 2}, // CTL_HW, HW_L1DCACHESIZE
        [HW_L2CACHESIZE] = {{6, 20}, 2}, // CTL_HW, HW_L2CACHESIZE
        [HW_MODEL] = {{6, 2}, 2},  // CTL_HW, HW_MODEL
        [HW_MACHINE] = {{6, 1}, 2}, // CTL_HW, HW_MACHINE
        [HW_PRODUCT] = {{6, 0x10007}, 2}, // hw.product
        [HW_TARGET] = {{6, 26}, 2}, // CTL_HW, HW_TARGET
        [HW_TARGETTYPE] = {{6, 0x10008}, 2}, // hw.targettype
        [HW_CPUTYPE] = {{6, 108}, 2},
        [HW_CPUSUBTYPE] = {{6, 109}, 2},
        [HW_CPU64BIT] = {{6, 110}, 2},
        [HW_CPUFAMILY] = {{6, 111}, 2},
        [HW_OPT_ARM64] = {{6, 102, 144}, 3},
        [HW_OPT_ATOMICS] = {{6, 102, 136}, 3},
    };
    static const char *const supported[] = {
        [BOOTARGS] = "kern.bootargs", [OSTYPE] = "kern.ostype", [OSRELEASE] = "kern.osrelease",
        [VERSION] = "kern.version", [OSVERSION] = "kern.osversion",
        [OSPRODUCTVERSION] = "kern.osproductversion",
        [OSRELEASETYPE] = "kern.osreleasetype", [IOSSUPPORTVERSION] = "kern.iossupportversion",
        [PAGE_SIZE] = "hw.pagesize", [PAGE_SIZE_COMPAT] = "hw.pagesize_compat",
        [PAGE_SIZE_32] = "hw.pagesize32", [MAXPROC] = "kern.maxproc",
        [HOSTNAME] = "kern.hostname", [HOSTID] = "kern.hostid", [BOOTTIME] = "kern.boottime",
        [BOOTSESSIONUUID] = "kern.bootsessionuuid", [WQ_MAX_THREADS] = "kern.wq_max_threads",
        [NETBOOT] = "kern.netboot",
        [MEMPATH] = "hw.mempath",
        [MEMSIZE] = "hw.memsize",
        [HW_NCPU] = "hw.ncpu",
        [HW_AVAILCPU] = "hw.activecpu",
        [HW_LOGICALCPU] = "hw.logicalcpu",
        [HW_PHYSICALCPU] = "hw.physicalcpu",
        [HW_LOGICALCPU_MAX] = "hw.logicalcpu_max",
        [HW_PHYSICALCPU_MAX] = "hw.physicalcpu_max",
        [HW_CACHELINE] = "hw.cachelinesize",
        [HW_L1DCACHESIZE] = "hw.l1dcachesize",
        [HW_L2CACHESIZE] = "hw.l2cachesize",
        [HW_MODEL] = "hw.model",
        [HW_MACHINE] = "hw.machine",
        [HW_PRODUCT] = "hw.product",
        [HW_TARGET] = "hw.target",
        [HW_TARGETTYPE] = "hw.targettype",
        [HW_CPUTYPE] = "hw.cputype",
        [HW_CPUSUBTYPE] = "hw.cpusubtype",
        [HW_CPU64BIT] = "hw.cpu64bit_capable",
        [HW_CPUFAMILY] = "hw.cpufamily",
        [HW_OPT_ARM64] = "hw.optional.arm64",
        [HW_OPT_ATOMICS] = "hw.optional.armv8_1_atomics",
        [SANDBOX_SENTINEL] = "security.mac.sandbox.sentinel",
        [PRNG_RESEED] = "kern.prng.user_reseed_count",
        [PRNG_SCHED_RESEED] = "kern.prng.scheduled_reseed_count",
        [PRNG_SCHED_MAX_SAMPLES] = "kern.prng.scheduled_reseed_max_sample_count",
        [HV_VMM_PRESENT] = "kern.hv_vmm_present",
        [WILLSHUTDOWN] = "kern.willshutdown",
        [SAFEBOOT] = "kern.safeboot",
        [VFS_VFSIDLIST] = "vfs.generic.vfsidlist",
    };
    enum {
        DARWIN_CTLTYPE_INT = 2u,
        DARWIN_CTLTYPE_STRING = 3u,
        DARWIN_CTLTYPE_QUAD = 4u,
        DARWIN_CTLTYPE_STRUCT = 5u,
        DARWIN_CTLFLAG_RD = 0x80000000u,
        DARWIN_CTLFLAG_RW = 0xc0000000u,
    };
    static const struct { uint32_t kind; const char *fmt; } sysctl_meta[] = {
        [BOOTARGS] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [OSTYPE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [OSRELEASE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [VERSION] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [OSVERSION] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [OSPRODUCTVERSION] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [OSRELEASETYPE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [IOSSUPPORTVERSION] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [PAGE_SIZE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_QUAD, "Q"},
        [PAGE_SIZE_COMPAT] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [PAGE_SIZE_32] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_QUAD, "Q"},
        [MAXPROC] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HOSTNAME] = {DARWIN_CTLFLAG_RW | DARWIN_CTLTYPE_STRING, "A"},
        [HOSTID] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [BOOTTIME] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRUCT, "S,timeval"},
        [BOOTSESSIONUUID] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [WQ_MAX_THREADS] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [NETBOOT] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [MEMPATH] = {DARWIN_CTLFLAG_RW | DARWIN_CTLTYPE_STRING, "A"},
        [MEMSIZE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_QUAD, "Q"},
        [HW_NCPU] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_AVAILCPU] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_LOGICALCPU] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_PHYSICALCPU] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_LOGICALCPU_MAX] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_PHYSICALCPU_MAX] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_CACHELINE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_QUAD, "Q"},
        [HW_L1DCACHESIZE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_QUAD, "Q"},
        [HW_L2CACHESIZE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_QUAD, "Q"},
        [HW_MODEL] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [HW_MACHINE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [HW_TARGET] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [HW_PRODUCT] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [HW_TARGETTYPE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [HW_CPUTYPE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_CPUSUBTYPE] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_CPU64BIT] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_CPUFAMILY] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_OPT_ARM64] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HW_OPT_ATOMICS] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [SANDBOX_SENTINEL] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_STRING, "A"},
        [PRNG_RESEED] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [PRNG_SCHED_RESEED] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [PRNG_SCHED_MAX_SAMPLES] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
        [HV_VMM_PRESENT] = {DARWIN_CTLFLAG_RD | DARWIN_CTLTYPE_INT, "I"},
    };
    int mib[DARWIN_CTL_MAXNAME];
    size_t count = (size_t)args[1];
    char name[64] = {0};
    if (byname) {
        if (!count || count >= sizeof(name)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[0], name, count)) return -LINUX_EFAULT;
    } else {
        if (!count || count > DARWIN_CTL_MAXNAME) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[0], mib, count * sizeof(*mib))) return -LINUX_EFAULT;
        // CTL_NET, PF_ROUTE, 0, family, NET_RT_IFLIST(3) | NET_RT_IFLIST2(6), ifindex
        if (count == 6 && mib[0] == 4 && mib[1] == 17 && !mib[2] && (mib[4] == 3 || mib[4] == 6)) {
            if (args[4]) return -LINUX_EPERM;
            char route_name[64] = "net.routetable";
            size_t pos = 14;
            for (int k = 2; k < 6 && pos + 13 < sizeof(route_name); ++k) {
                route_name[pos++] = '.';
                unsigned v = (unsigned)mib[k];
                char digits[12];
                size_t dn = 0;
                do { digits[dn++] = (char)('0' + (v % 10)); v /= 10; } while (v);
                while (dn) route_name[pos++] = digits[--dn];
            }
            route_name[pos] = '\0';
            int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, route_name, 0);
            if (access) return access > 0 ? -LINUX_EPERM : access;
            if (!args[3]) return -LINUX_EFAULT;
            uint8_t list[KNET_INTERFACES * DARWIN_IFLIST_PER_INTERFACE];
            size_t length = darwin_device_iflist(task->process->instance, mib[3], mib[5], mib[4] == 6, list);
            size_t capacity = length;
            if (args[2] && guest_copy_in(memory, args[3], &capacity, sizeof(capacity))) return -LINUX_EFAULT;
            size_t used = capacity < length ? capacity : length;
            if ((args[2] && used && guest_copy_out(memory, args[2], list, used)) ||
                guest_copy_out(memory, args[3], &used, sizeof(used))) return -LINUX_EFAULT;
            return used < length ? -LINUX_ENOMEM : 0;
        }
        if (count >= 3 && mib[0] == 1 && mib[1] == 14) // CTL_KERN, KERN_PROC
            return darwin_sysctl_kern_proc(task, mib, count, args);
    }
    int lookup = !byname && count == 2 && mib[0] == 0 && mib[1] == 3; // sysctlnametomib
    int oidname = !byname && count > 2 && mib[0] == 0 && mib[1] == 1; // sysctl.name
    int oidfmt = !byname && count > 2 && mib[0] == 0 && mib[1] == 4;  // sysctl.oidfmt
    if (lookup) {
        if (!args[5] || args[5] >= sizeof(name)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[4], name, (size_t)args[5])) return -LINUX_EFAULT;
    }
    const int *match_mib = (oidname || oidfmt) ? mib + 2 : mib;
    size_t match_count = (oidname || oidfmt) ? count - 2 : count;
    char output[KERNEL_DARWIN_MEMPATH_BYTES] = {0};
    char mempath[KERNEL_DARWIN_MEMPATH_BYTES] = {0};
    char new_hostname[KERNEL_HOSTNAME_BYTES] = {0};
    int write_control = -1;
    size_t length = 0;
    for (size_t i = 0; i < sizeof(supported) / sizeof(supported[0]); ++i) {
        if ((byname || lookup) && strcmp(name, supported[i])) continue;
        if (!byname) {
            int candidate[DARWIN_CTL_MAXNAME];
            size_t size = DARWIN_CTL_MAXNAME;
            if (i < sizeof(guest_mibs) / sizeof(guest_mibs[0]) && guest_mibs[i].len) {
                size = guest_mibs[i].len;
                memcpy(candidate, guest_mibs[i].mib, size * sizeof(*candidate));
            } else if (!darwin->sysctl_mib || darwin->sysctl_mib(supported[i], candidate, &size)) {
                continue;
            }
            if (lookup) {
                length = size * sizeof(*candidate);
                memcpy(output, candidate, length);
                break;
            }
            if (match_count != size || memcmp(match_mib, candidate, size * sizeof(*match_mib))) continue;
            if (oidname) {
                length = strlen(supported[i]) + 1;
                memcpy(output, supported[i], length);
                break;
            }
            if (oidfmt) {
                uint32_t kind = sysctl_meta[i].kind;
                const char *fmt = sysctl_meta[i].fmt ? sysctl_meta[i].fmt : "I";
                size_t flen = strlen(fmt) + 1;
                memcpy(output, &kind, sizeof(kind));
                memcpy(output + sizeof(kind), fmt, flen);
                length = sizeof(kind) + flen;
                break;
            }
        }
        if (!args[4] || args[2] || args[3]) {
            int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, supported[i], 0);
            if (access) return access > 0 ? -LINUX_EPERM : access;
        }
        if (args[4]) {
            if (i != HOSTNAME && i != MEMPATH) return -LINUX_EPERM;
            if (!kernel_cred_capable(kernel_task_cred(task), KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
            int access = kernel_ptable_darwin_sandbox_sysctl(table, task->process->pid, supported[i], 1);
            if (access) return access > 0 ? -LINUX_EPERM : access;
            write_control = (int)i;
        }
        if (i == HOSTNAME) {
            char hostname[KERNEL_HOSTNAME_BYTES] = {0};
            kernel_ptable_hostname(table, hostname, 0);
            const char *previous = hostname[0] ? hostname : kernel_net_identity.hostname;
            length = strlen(previous) + 1;
            memcpy(output, previous, length);
            if (write_control == HOSTNAME) {
                if (!args[5] || args[5] >= sizeof(new_hostname)) return -LINUX_EINVAL;
                if (guest_copy_in(memory, args[4], new_hostname, args[5])) return -LINUX_EFAULT;
            }
        } else if (i == MEMPATH) {
            int error = kernel_ptable_darwin_mempath(table, output, 0);
            if (error) return error;
            length = strlen(output) + 1;
            if (write_control == MEMPATH) {
                if (kernel_task_cred(task)->euid) return -LINUX_EPERM;
                if (args[5] >= sizeof(mempath)) return -LINUX_EINVAL;
                if (args[5] && guest_copy_in(memory, args[4], mempath, args[5])) return -LINUX_EFAULT;
                if (*mempath && *mempath != '/') return -LINUX_EINVAL;
            }
        } else if (i == BOOTTIME) {
            int64_t real_ns = kernel_clock_realtime_ns();
            int64_t mono_ns = kernel_clock_monotonic_ns();
            int64_t boot_ns = real_ns > mono_ns ? real_ns - mono_ns : 0;
            struct { int64_t sec; int32_t usec; int32_t pad; } boottime = {
                .sec = boot_ns / 1000000000,
                .usec = (int32_t)((boot_ns % 1000000000) / 1000),
            };
            length = sizeof(boottime);
            memcpy(output, &boottime, length);
        } else if (i == HW_MODEL || i == HW_PRODUCT) {
            length = sizeof(DARWIN_PLATFORM_MODEL);
            memcpy(output, DARWIN_PLATFORM_MODEL, length);
        } else if (i == HW_TARGET) {
            length = sizeof(DARWIN_PLATFORM_TARGET);
            memcpy(output, DARWIN_PLATFORM_TARGET, length);
        } else if (i == HW_TARGETTYPE) {
            length = sizeof(DARWIN_PLATFORM_TARGET_TYPE);
            memcpy(output, DARWIN_PLATFORM_TARGET_TYPE, length);
        } else if (i == BOOTSESSIONUUID) {
            const KernelDarwinDevices *dev = kernel_darwin_devices(task->process->instance);
            const KernelDarwinIdentity *id = darwin_device_identity(dev);
            length = sizeof(id->boot_session);
            memcpy(output, id->boot_session, length);
        } else if (i == SANDBOX_SENTINEL) {
            static const char sentinel[] = ".sb-vmia0001";
            length = sizeof(sentinel);
            memcpy(output, sentinel, length);
        } else if (i == OSTYPE) {
            static const char ostype[] = "Darwin";
            length = sizeof(ostype);
            memcpy(output, ostype, length);
        } else if (i == BOOTARGS) {
            length = 1;
        } else if (i == PAGE_SIZE || i == PAGE_SIZE_32) {
            uint64_t page_size = memory->page_size;
            length = sizeof(page_size);
            memcpy(output, &page_size, length);
        } else if (i == HW_CACHELINE || i == HW_L1DCACHESIZE || i == HW_L2CACHESIZE) {
            uint64_t v = i == HW_CACHELINE ? 64u : i == HW_L1DCACHESIZE ? 131072u : 4194304u;
            length = sizeof(v);
            memcpy(output, &v, length);
        } else if (i == VFS_VFSIDLIST) {
            KernelFiles *files = task->process->files;
            size_t max_entries = sizeof(output) / (2 * sizeof(int32_t));
            int32_t fsids[KERNEL_MOUNT_MAX * 2][2];
            size_t n = 0;
            for (unsigned m = 0; m < files->fs->mount_count && n < max_entries &&
                                 n < sizeof(fsids) / sizeof(fsids[0]); ++m) {
                const KernelMount *mount = &files->fs->mounts[m];
                if (mount->detached || !mount->ops->stat) continue;
                KernelStat st = {0};
                if (mount->ops->stat(mount->fs, mount->root, "", 1, &st) ||
                    (st.mode & KERNEL_S_IFMT) != KERNEL_S_IFDIR) continue;
                darwin_volume_identity(&st, mount);
                KernelStatfs status = {0};
                if (mount->ops->statfs && !mount->ops->statfs_needs_server)
                    (void)mount->ops->statfs(mount->fs, mount->root, "", &status);
                int is_devfs = !strcmp(mount->prefix, "/dev");
                int is_apfs = !is_devfs && mount->ops != &kernel_tmpfs_ops;
                uint32_t ftype = is_apfs ? 25u : (is_devfs ? 19u : 20u);
                fsids[n][0] = darwin_mount_fsid0(mount, mount->prefix, &status, st.dev);
                fsids[n][1] = status.f_fsid[1] ? status.f_fsid[1] : (int32_t)ftype;
                ++n;
            }
            length = n * sizeof(fsids[0]);
            if (length) memcpy(output, fsids, length);
        } else if (i == PAGE_SIZE_COMPAT || i == MAXPROC || i == HOSTID || i == WQ_MAX_THREADS || i == NETBOOT ||
                   i == PRNG_RESEED || i == PRNG_SCHED_RESEED || i == PRNG_SCHED_MAX_SAMPLES ||
                   i == HV_VMM_PRESENT || i == WILLSHUTDOWN || i == SAFEBOOT ||
                   i == HW_CPUTYPE || i == HW_CPUSUBTYPE ||
                   i == HW_CPU64BIT || i == HW_CPUFAMILY || i == HW_OPT_ARM64 || i == HW_OPT_ATOMICS) {
            int value = i == PAGE_SIZE_COMPAT ? (int)memory->page_size :
                i == MAXPROC ? KERNEL_PID_SLOTS :
                i == WQ_MAX_THREADS ? 512 :
                (i == PRNG_RESEED || i == PRNG_SCHED_RESEED) ? 1 :
                (i == HV_VMM_PRESENT || i == WILLSHUTDOWN || i == SAFEBOOT || i == HOSTID) ? 0 :
                i == HW_CPUTYPE ? 0x0100000c :
                i == HW_CPUSUBTYPE ? 2 :
                (i == HW_CPU64BIT || i == HW_OPT_ARM64 || i == HW_OPT_ATOMICS) ? 1 :
                i == HW_CPUFAMILY ? 0x1b588bb3 :
                i == PRNG_SCHED_MAX_SAMPLES ? 1024 : kernel_ptable_darwin_external_root(table);
            length = sizeof(value);
            memcpy(output, &value, length);
        } else {
            length = sizeof(output);
            if (!darwin->sysctl_read) return -LINUX_ENOSYS;
            int error = darwin->sysctl_read(supported[i], output, &length);
            if (error) return error;
        }
        break;
    }
    if (!length) return -LINUX_ENOENT;
    if (!args[3] && args[2]) return -LINUX_EFAULT;
    if (args[3]) {
        size_t capacity = 0;
        if (args[2] && guest_copy_in(memory, args[3], &capacity, sizeof(capacity))) return -LINUX_EFAULT;
        size_t used = args[2] && capacity < length ? capacity : length;
        if ((args[2] && guest_copy_out(memory, args[2], output, used)) ||
            guest_copy_out(memory, args[3], &used, sizeof(used))) return -LINUX_EFAULT;
        if (used < length) return -LINUX_ENOMEM;
    }
    if (write_control == HOSTNAME) return kernel_ptable_hostname(table, new_hostname, 1);
    if (write_control == MEMPATH) return kernel_ptable_darwin_mempath(table, mempath, 1);
    return 0;
}
