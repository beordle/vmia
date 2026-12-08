// A vfork child's execve whose clean worker the host starts later than it is asked
// (HostProc.start_exec answers -EINPROGRESS: refactor/35-exec-phases.md, vfork children): the call
// parks past the point of no return, a signal does not end the wait, and its run again finishes
// it once the host reports the end (kernel_exec_started). The record the host reads stays whole
// until then, even when the thread is gone first. A host that answers at once is served as
// before.

#include "check.h"
#include "instance.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/fd/files.h"
#include "core/linux_errno.h"
#include "core/task/exec_record.h"
#include "core/task/signal.h"
#include "core/task/sys_signal.h"
#include "core/task/vfork.h"

#include <stdlib.h>
#include <string.h>

enum { PARENT = 100, CHILD = 101, WORKER = 4242 };

// ---- The host ------------------------------------------------------------------------------------

static int wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    (void)process, (void)seen, (void)timeout_ns;
    return 0; // the test never sleeps: it asks again
}
static int posted;
static void signal_posted(KernelProcess *process) {
    (void)process;
    ++posted;
}
static void interrupt_task(KernelTask *task) { (void)task; }
static void no_default(int signal) { (void)signal; }

// What start_exec saw, and how it answers.
static struct {
    int later; // answers -EINPROGRESS
    int asked;
    const KernelHandoff *record;
    size_t size;
    KernelExecStart *start;
} host_side;

static int64_t start_exec(KernelTask *task, int32_t pid, const KernelHandoff *record, KernelExecStart *start) {
    (void)task;
    CHECK_EQ(pid, CHILD);
    ++host_side.asked;
    host_side.record = record;
    host_side.size = record->size;
    host_side.start = start;
    if (host_side.later && start) return -LINUX_EINPROGRESS;
    return WORKER;
}

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = interrupt_task};
static const HostProc host_proc = {.default_action = no_default, .start_exec = start_exec};
static const Host host = {.thread = &host_thread, .proc = &host_proc};

// Host files: every one travels, as a handle the stream's release drops.
static int dropped;
static int put_host_file(const KernelFiles *files, const GuestFdResource *resource, int share_description,
                         int64_t *handle, SnapshotWriter *out) {
    (void)files, (void)resource, (void)share_description, (void)out;
    *handle = 7;
    return 1;
}
static void drop_handle(int64_t handle) {
    CHECK_EQ(handle, 7);
    ++dropped;
}
static const KernelHandoffFiles handoff_host = {.put = put_host_file, .drop = drop_handle};

// ---- The program file ----------------------------------------------------------------------------

static int file_closed;
static void file_close(void *object) {
    (void)object;
    ++file_closed;
}
static const KernelFileOps file_ops = {.scope = KSCOPE_PROCESS, .close = file_close};

// ---- One vfork child ------------------------------------------------------------------------------

typedef struct {
    TestInstance test;
    GuestFdTable table;
    KernelFiles files;
    GuestHost guest_host;
    GuestSockets sockets;
    KernelVforkChild child;
    KernelProgram program;
    char *argv[2];
    GuestContext regs;
} Run;

static void run_start(Run *run) {
    memset(run, 0, sizeof(*run));
    test_instance_start(&run->test, PARENT);
    run->test.process.host = &host;
    run->test.process.machine = GUEST_X86_64;
    run->test.process.abi = &guest_abi_x86_64;
    run->test.task.regs = &run->regs;
    guest_fd_table_init(&run->table);
    CHECK_EQ(kernel_files_init(&run->files, &run->table, GUEST_X86_64, NULL), 0);
    run->guest_host = (GuestHost){.files = &run->table, .kernel_files = &run->files};
    run->sockets = (GuestSockets){.files = &run->table, .kernel_files = &run->files};
    KernelTask *task = &run->test.task;
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    CHECK_EQ(kernel_vfork_start(task, &run->child, &run->guest_host, &run->sockets, 0, NULL), 0);
    run->child.process.pid = CHILD;
    task->tid = CHILD;
    // The program, open on a descriptor of the parent's that the child inherits too.
    int fd = guest_fd_add(&run->table, (GuestFdResource){.kind = GUEST_FILE_KERNEL, .ops = &file_ops}, 0);
    CHECK(fd >= 0);
    run->argv[0] = "/bin/program";
    run->program.exec = (KernelExec){.path = "/bin/program", .program = "/bin/program", .argc = 1,
                                     .argv = run->argv, .file = guest_fd_acquire(&run->table, fd)};
    host_side = (__typeof__(host_side)){0};
    dropped = 0;
}

static void run_end(Run *run) {
    KernelTask *task = &run->test.task;
    kernel_park_release(task);
    guest_file_release(run->program.exec.file);
    int64_t result = 0;
    kernel_vfork_join(task, &result);
    kernel_vfork_release(&run->child);
    kernel_lock_release(task);
    guest_fd_table_close_all(&run->table);
    kernel_files_release(&run->files);
    kernel_local_instance_destroy(&run->test.local);
}

static int64_t exec_child(Run *run) {
    return kernel_exec_record_start(&run->test.task, &run->program, &handoff_host, KERNEL_HANDOFF_EVERY);
}

// The host answers at once: as before, with nothing kept.
static void test_at_once(void) {
    Run run;
    run_start(&run);
    KernelTask *task = &run.test.task;
    int was = kernel_park_open(task);
    CHECK_EQ(exec_child(&run), WORKER);
    CHECK_EQ(host_side.asked, 1);
    CHECK(host_side.start != NULL); // offered, and not taken
    CHECK_EQ(dropped, 1);           // the record is gone
    int64_t started = -1;
    CHECK_EQ(kernel_exec_record_pending(task, &started), 0);
    CHECK_EQ((int)task->park.kept_count, 0);
    kernel_park_close(task, was);
    run_end(&run);
}

// Without a park window nothing is offered: the host answers at once.
static void test_no_window(void) {
    Run run;
    run_start(&run);
    host_side.later = 1;
    CHECK_EQ(exec_child(&run), WORKER);
    CHECK(host_side.start == NULL);
    CHECK_EQ(dropped, 1);
    run_end(&run);
}

// The host goes on: the call parks, past the point of no return, and a signal does not end the
// wait; once the host reports the end, the run again finishes it.
static void test_later(void) {
    Run run;
    run_start(&run);
    KernelTask *task = &run.test.task;
    host_side.later = 1;
    int was = kernel_park_open(task);
    CHECK_EQ(exec_child(&run), KERNEL_PARK);
    CHECK(host_side.start != NULL);
    CHECK(host_side.size > 0);
    CHECK_EQ(dropped, 0); // the host reads the record still
    CHECK(task->park.wait_word == &kernel_signal_word_wait);

    // A signal it could take does not end the wait: the run again parks again.
    kernel_park_settle(task);
    LinuxSignalfdSiginfo info = {.ssi_signo = 10, .ssi_code = LINUX_SI_USER};
    kernel_signal_post(task->process, task, HOST_SIGNAL_THREAD, &info);
    int64_t started = 0;
    CHECK_EQ(kernel_exec_record_pending(task, &started), 1);
    CHECK_EQ(started, KERNEL_PARK);
    CHECK_EQ(host_side.record->size, host_side.size);

    // The host is done: the waiter is woken, and its run again ends the call.
    uint32_t seen = atomic_load(&task->process->signal_events);
    kernel_park_settle(task);
    kernel_exec_started(host_side.start, WORKER);
    CHECK(atomic_load(&task->process->signal_events) != seen);
    CHECK_EQ(dropped, 0); // the call's still
    CHECK_EQ(kernel_exec_record_pending(task, &started), 1);
    CHECK_EQ(started, WORKER);
    CHECK_EQ(dropped, 1);
    CHECK_EQ(kernel_exec_record_pending(task, &started), 0);
    kernel_park_done(task);
    kernel_park_close(task, was);
    run_end(&run);
}

// The host could not start it after all: the child ends as killed by SIGSEGV, as Linux's execve
// past the point of no return.
static void test_later_fails(void) {
    Run run;
    run_start(&run);
    KernelTask *task = &run.test.task;
    host_side.later = 1;
    int was = kernel_park_open(task);
    CHECK_EQ(exec_child(&run), KERNEL_PARK);
    kernel_park_settle(task);
    kernel_exec_started(host_side.start, -LINUX_ENOMEM);
    int64_t started = -1;
    CHECK_EQ(kernel_exec_record_pending(task, &started), 1);
    CHECK_EQ(started, 0); // the child ended (kernel_vfork_exit)
    CHECK_EQ(dropped, 1);
    kernel_park_done(task);
    kernel_park_close(task, was);
    run_end(&run);
}

// The thread is gone before the host is done: the record stays the host's until it reports.
static void test_thread_gone(void) {
    Run run;
    run_start(&run);
    KernelTask *task = &run.test.task;
    host_side.later = 1;
    int was = kernel_park_open(task);
    CHECK_EQ(exec_child(&run), KERNEL_PARK);
    kernel_park_close(task, was);
    kernel_park_release(task); // as the thread ends
    CHECK_EQ(dropped, 0);
    int before = posted;
    kernel_exec_started(host_side.start, WORKER);
    CHECK_EQ(posted, before); // nobody to wake
    CHECK_EQ(dropped, 1);
    run_end(&run);
}

int main(void) {
    test_at_once();
    test_no_window();
    test_later();
    test_later_fails();
    test_thread_gone();
    return check_result();
}
