#include "instance_jobs.h"
#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/proc.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

struct InstancePty {
    InstancePty *next;
    uint32_t id;
    int lifetime, locked;
    char path[PATH_MAX];
};

int instance_job_call(int broker, JobRequest request, int argument, JobReply *reply, int *file) {
    request.magic = INSTANCE_JOB_MAGIC;
    if (ipc_call(broker, &request, sizeof(request), argument, reply, sizeof(*reply), file)) return errno;
    if (reply->error && *file >= 0) { close(*file); *file = -1; }
    return reply->error;
}

int instance_jobs_init(InstanceJobs *instance) {
    *instance = (InstanceJobs){.events = kqueue(), .next_terminal = 1};
    if (instance->events < 0) return errno;
    instance->start_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    instance->jobs.proc_boot_epoch_ns = clock_gettime_nsec_np(CLOCK_REALTIME);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    instance->cpus = cpus > 0 ? (uint32_t)cpus : 1;
    size_t bytes = sizeof(instance->memory_capacity);
    (void)sysctlbyname("hw.memsize", &instance->memory_capacity, &bytes, NULL, 0);
    if (!fcntl(instance->events, F_SETFD, FD_CLOEXEC)) return 0;
    int error = errno;
    close(instance->events);
    instance->events = -1;
    return error;
}

static int sample_process(int32_t pid, KernelProcSample *sample) {
    // libproc reports CPU time in Mach absolute-time ticks.
    static mach_timebase_info_data_t timebase;
    if (!timebase.denom && mach_timebase_info(&timebase) != KERN_SUCCESS) return EIO;
    struct proc_taskallinfo info;
    if (proc_pidinfo(pid, PROC_PIDTASKALLINFO, 0, &info, sizeof(info)) != sizeof(info)) return ESRCH;
    uint32_t status = info.pbsd.pbi_status;
    char state = status == SSTOP ? 'T' : status == SZOMB ? 'Z' : info.ptinfo.pti_numrunning > 0 ? 'R' : 'S';
    *sample = (KernelProcSample){
        .start_epoch_ns = info.pbsd.pbi_start_tvsec * UINT64_C(1000000000) + info.pbsd.pbi_start_tvusec * 1000,
        .user_ns = (uint64_t)(((__uint128_t)info.ptinfo.pti_total_user * timebase.numer) / timebase.denom),
        .system_ns = (uint64_t)(((__uint128_t)info.ptinfo.pti_total_system * timebase.numer) / timebase.denom),
        .resident_bytes = info.ptinfo.pti_resident_size,
        .threads = info.ptinfo.pti_threadnum > 0 ? (uint32_t)info.ptinfo.pti_threadnum : 1,
        .state = state,
    };
    return 0;
}

static void close_pty(InstanceJobs *instance, InstancePty **entry) {
    InstancePty *terminal = *entry;
    *entry = terminal->next;
    guest_jobs_hangup(&instance->jobs, terminal->id);
    close(terminal->lifetime);
    free(terminal);
}

void instance_jobs_destroy(InstanceJobs *instance) {
    while (instance->terminals) close_pty(instance, &instance->terminals);
    guest_jobs_destroy(&instance->jobs);
    if (instance->events >= 0) close(instance->events);
}

void instance_jobs_reap(InstanceJobs *instance) {
    struct timespec now = {0};
    struct kevent ready[32];
    int count;
    while ((count = kevent(instance->events, NULL, 0, ready, 32, &now)) > 0) {
        for (int i = 0; i < count; ++i) {
            if (ready[i].filter == EVFILT_PROC) {
                int32_t host_pid = (int32_t)ready[i].ident;
                int32_t guest_pid = (int32_t)(uintptr_t)ready[i].udata;
                if (!guest_pid || guest_jobs_guest_pid(&instance->jobs, host_pid) != guest_pid) continue;
                KernelProcTask task;
                (void)guest_jobs_proc_task(&instance->jobs, guest_pid, sample_process, &task);
                guest_jobs_exit(&instance->jobs, guest_pid);
            } else if (ready[i].flags & EV_EOF) {
                InstancePty **entry = &instance->terminals;
                while (*entry && (*entry)->lifetime != (int)ready[i].ident) entry = &(*entry)->next;
                if (*entry) close_pty(instance, entry);
            }
        }
    }
}

static int register_process(InstanceJobs *instance, pid_t host_pid, int32_t guest_parent) {
    // Keep the runtime's current guest PID allocation policy for new workers.
    int32_t guest_pid = host_pid;
    int error = guest_jobs_start_bound(&instance->jobs, guest_pid, guest_parent, host_pid);
    if (error) return error;
    struct kevent change;
    EV_SET(&change, (uintptr_t)host_pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0,
           (void *)(uintptr_t)guest_pid);
    if (!kevent(instance->events, &change, 1, NULL, 0, NULL)) {
        KernelProcTask task;
        (void)guest_jobs_proc_task(&instance->jobs, guest_pid, sample_process, &task);
        return 0;
    }
    error = errno;
    guest_jobs_exit(&instance->jobs, guest_pid);
    return error;
}

int instance_jobs_start(InstanceJobs *instance, pid_t pid) {
    return register_process(instance, pid, 0);
}

void instance_jobs_signal_foreground(InstanceJobs *instance, pid_t host_leader, int signal) {
    int32_t leader = guest_jobs_guest_pid(&instance->jobs, host_leader);
    guest_jobs_signal_foreground(&instance->jobs, leader, signal, kill);
}

static int register_terminal(InstanceJobs *instance, const char *path, int lifetime, int locked,
                             int32_t *value) {
    if (instance->next_terminal > INT32_MAX) return ENOSPC;
    if (strlen(path) >= PATH_MAX) return ENAMETOOLONG;
    InstancePty *terminal = calloc(1, sizeof(*terminal));
    if (!terminal) return ENOMEM;
    int watch = -1, error;
    strcpy(terminal->path, path);
    watch = fcntl(lifetime, F_DUPFD_CLOEXEC, 0);
    if (watch < 0) { error = errno; goto failed; }
    struct kevent change;
    EV_SET(&change, (uintptr_t)watch, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(instance->events, &change, 1, NULL, 0, NULL)) { error = errno; goto failed; }
    terminal->next = instance->terminals;
    terminal->id = instance->next_terminal++;
    terminal->lifetime = watch;
    terminal->locked = locked;
    instance->terminals = terminal;
    *value = (int32_t)terminal->id;
    return 0;

failed:
    if (watch >= 0) close(watch);
    free(terminal);
    return error;
}

int instance_jobs_attach_stdio(InstanceJobs *instance, pid_t host_pid, int slave, int lifetime) {
    int32_t guest_pid = guest_jobs_guest_pid(&instance->jobs, host_pid);
    if (!guest_pid) return ESRCH;
    char path[PATH_MAX];
    int error = ttyname_r(slave, path, sizeof(path));
    if (error) return error;
    int32_t terminal;
    error = register_terminal(instance, path, lifetime, 0, &terminal);
    if (error) return error;
    int32_t ignored;
    error = guest_jobs_apply(&instance->jobs, guest_pid, JOB_TTY_ATTACH, 0, (uint32_t)terminal, 0, &ignored);
    if (error) close_pty(instance, &instance->terminals);
    return error;
}

static int open_master(InstanceJobs *instance, int lifetime, int32_t *value, int *file) {
    if (lifetime < 0) return EINVAL;
    int fd = posix_openpt(O_RDWR | O_NOCTTY);
    if (fd < 0) return errno;
    int error = 0;
    if (grantpt(fd) || unlockpt(fd)) error = errno;
    const char *path = error ? NULL : ptsname(fd);
    if (!error) error = path ? register_terminal(instance, path, lifetime, 1, value) : errno;
    if (error) close(fd);
    else *file = fd;
    return error;
}

static InstancePty *find_terminal(InstanceJobs *instance, uint32_t id) {
    for (InstancePty *term = instance->terminals; term; term = term->next)
        if (term->id == id) return term;
    return NULL;
}

static int matches_terminal(const InstancePty *terminal, int fd, int master) {
    if (fd < 0) return 0;
    if (master) {
        const char *path = ptsname(fd);
        return path && !strcmp(path, terminal->path);
    }
    struct stat supplied, replica;
    return !fstat(fd, &supplied) && S_ISCHR(supplied.st_mode) &&
           !stat(terminal->path, &replica) && supplied.st_rdev == replica.st_rdev &&
           supplied.st_dev == replica.st_dev && supplied.st_ino == replica.st_ino;
}

static int proc_summary(InstanceJobs *instance, int list, KernelProcSummary *summary, int *file) {
    *summary = (KernelProcSummary){
        .boot_epoch_ns = instance->jobs.proc_boot_epoch_ns,
        .elapsed_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - instance->start_ns,
        .memory_capacity_bytes = instance->memory_capacity,
        .cpus = instance->cpus,
    };
    int32_t *pids = NULL;
    int error = guest_jobs_proc_summary(&instance->jobs, sample_process, summary, list ? &pids : NULL);
    if (!error && pids && summary->processes) {
        FILE *output = tmpfile();
        if (!output) error = errno;
        else {
            if (fwrite(pids, sizeof(*pids), summary->processes, output) != summary->processes || fflush(output))
                error = errno ? errno : EIO;
            if (!error) {
                *file = fcntl(fileno(output), F_DUPFD_CLOEXEC, 0);
                if (*file < 0) error = errno;
            }
            fclose(output);
        }
    }
    free(pids);
    return error;
}

static int operate(InstanceJobs *instance, pid_t host_sender, const JobRequest *request, int argument,
                   JobReply *reply, int *file) {
    unsigned operation = request->operation;
    int32_t sender = guest_jobs_guest_pid(&instance->jobs, host_sender);
    if (!sender) return ESRCH;
    if (operation == JOB_FORK) {
        pid_t host_child = request->target;
        int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, request->target};
        struct kinfo_proc info;
        size_t bytes = sizeof(info);
        if (host_child <= 1 || sysctl(mib, 4, &info, &bytes, NULL, 0) ||
            bytes != sizeof(info) || info.kp_eproc.e_ppid != host_sender) return ESRCH;
        int error = register_process(instance, host_child, sender);
        if (error) return error;
        int32_t child = guest_jobs_guest_pid(&instance->jobs, host_child);
        return guest_jobs_proc_identity(&instance->jobs, child, &request->identity, 0);
    }
    if (operation == JOB_PROC_IDENTITY)
        return guest_jobs_proc_identity(&instance->jobs, sender, &request->identity, request->proc_version);
    if (operation == JOB_PROC_TASK) return guest_jobs_proc_task(&instance->jobs, request->target, sample_process, &reply->task);
    if (operation == JOB_PROC_SUMMARY)
        return proc_summary(instance, request->argument != 0, &reply->summary, file);
    if (operation == JOB_TTY_OPEN) return open_master(instance, argument, &reply->value, file);
    if (operation < JOB_TTY_OPEN || operation == JOB_TTY_CURRENT)
        return guest_jobs_apply(&instance->jobs, sender, operation, request->target, 0, request->argument, &reply->value);
    if (operation == JOB_TTY_IDENTIFY) {
        for (InstancePty *term = instance->terminals; term; term = term->next) {
            if (!matches_terminal(term, argument, 0)) continue;
            reply->value = (int32_t)term->id;
            return 0;
        }
        return ENOTTY;
    }

    InstancePty *terminal = find_terminal(instance, request->terminal);
    if (!terminal) return operation == JOB_TTY_PEER ? ENOENT : ENOTTY;
    if (operation == JOB_TTY_PEER) {
        if (terminal->locked) return EIO;
        if (request->argument < 0 || request->argument > 2) return EINVAL;
        const int modes[] = {O_RDONLY, O_WRONLY, O_RDWR};
        *file = open(terminal->path, modes[request->argument] | O_NOCTTY | O_CLOEXEC);
        return *file < 0 ? errno : 0;
    }
    if (operation == JOB_TTY_LOCK) {
        if (!matches_terminal(terminal, argument, 1)) return ENOTTY;
        terminal->locked = request->argument != 0;
        return 0;
    }
    if (operation >= JOB_TTY_SET_SIZE) {
        if (!matches_terminal(terminal, argument, request->target)) return ENOTTY;
        if (operation == JOB_TTY_GET_MODE) return darwin_tty_get_mode(argument, &reply->mode);
        if (operation == JOB_TTY_SET_MODE) return darwin_tty_set_mode(argument, &request->mode, TCSANOW);
        if (operation == JOB_TTY_BYTES) return ioctl(argument, FIONREAD, &reply->value) ? errno : 0;
        _Static_assert(sizeof(struct winsize) == sizeof(request->window), "PTY window layout");
        return ioctl(argument, TIOCSWINSZ, request->window) ? errno : 0;
    }
    return guest_jobs_apply(&instance->jobs, sender, operation, request->target, terminal->id,
                            request->argument, &reply->value);
}

void instance_jobs_serve(InstanceJobs *instance, const JobRequest *request, int reply, int argument) {
    JobReply response = {.error = EINVAL};
    int file = -1;
    if (request->operation == JOB_TTY_SET_STREAM_MODE) {
        static const int actions[] = {TCSANOW, TCSADRAIN, TCSAFLUSH};
        if (argument >= 0 && request->argument >= 0 && request->argument < 3)
            response.error = darwin_tty_set_mode(argument, &request->mode, actions[request->argument]);
    } else if (instance && request->operation <= JOB_PROC_TASK) {
        pid_t sender;
        socklen_t size = sizeof(sender);
        if (getsockopt(reply, SOL_LOCAL, LOCAL_PEERPID, &sender, &size)) response.error = errno;
        else response.error = operate(instance, sender, request, argument, &response, &file);
    }
    ipc_send(reply, &response, sizeof(response), &file, file >= 0, MSG_DONTWAIT);
    if (file >= 0) close(file);
}
