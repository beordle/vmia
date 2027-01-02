// Instance message channels (core/instance/channel.h): one-way messages and their priorities, calls and
// replies between threads, posted messages, the size limit, withdrawal on a signal and INTERRUPT
// on a received call, abort, the last holder going, slot exhaustion, the payload pool kept apart
// from the records, and a dead process's holds and calls, with real processes over shared memory.

#include "check.h"
#include "core/instance/channel.h"
#include "core/task/task.h"
#include "linux_errno.h"
#include "core/instance/process_table.h"

#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { SIGCHLD_ = 17, SIGKILL_ = 9 };

// <signal.h> is core/task/signal.h here.
static int host_kill(int64_t pid, int signal) { return (int)syscall(SYS_kill, (pid_t)pid, signal); }

// The host: futex waits that look at `interrupt` every few milliseconds when a task waits (a
// signal for that task), and futex wakes.
static atomic_int interrupt;

static int futex_wait(void *context, struct KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
    (void)context;
    if (task && atomic_load(&interrupt)) return -LINUX_EINTR;
    struct timespec pause = {0, 5 * 1000 * 1000};
    syscall(SYS_futex, (uint32_t *)events, FUTEX_WAIT, seen, &pause, NULL, 0);
    return task && atomic_load(&interrupt) ? -LINUX_EINTR : 0;
}

static void futex_wake(void *context, const KernelPidNotice *notice) {
    (void)context;
    syscall(SYS_futex, (uint32_t *)notice->events, FUTEX_WAKE, 1 << 30, NULL, NULL, 0);
}

static void yield_host(void) { sched_yield(); }

static int host_alive(void *context, int64_t host) { return (void)context, host_kill(host, 0) == 0; }

static const KernelProcessTableHost host = {.yield = yield_host, .alive = host_alive, .wait = futex_wait,
                                            .notify = futex_wake};

// What every test uses: a process table with this process in it, and the channel area, both in
// shared memory, with the payloads in a region of their own.
typedef struct {
    KernelPidTable records;
    KernelChannelArea area;
} Shared;

static Shared *shared;
static KernelChannelPayloads *payloads;
static KernelProcessTable table;
static KernelChannels channels;

static void setup(void) {
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    payloads = mmap(NULL, sizeof(*payloads), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED || payloads == MAP_FAILED) abort();
    kernel_ptable_format(&shared->records);
    kernel_ptable_attach(&table, &shared->records, &host, NULL);
    table.self = kernel_ptable_add_process(&table, 0, 0, SIGCHLD_, getpid(), getpid(), "test");
    kernel_channel_format(&shared->area);
    kernel_channels_attach(&channels, &shared->area, payloads, &table);
}

static void fresh_area(void) {
    memset(&shared->area, 0, sizeof(shared->area));
    kernel_channel_format(&shared->area);
    atomic_store(&interrupt, 0);
}

static int64_t send_text(uint32_t channel, uint64_t id, uint32_t priority, const char *text) {
    KernelChannelPart part = {text, strlen(text) + 1};
    return kernel_channel_send(&channels, channel, id, priority, &part, 1);
}

static void check_records(void) {
    // The records hold no payload: the message bytes are a region of their own, which a snapshot
    // never saves.
    // The POSIX pool now contains 16K channels. Bound both record types and
    // the remaining metadata independently of the configured pool sizes.
    CHECK(sizeof(KernelChannel) <= 512);
    // The object array is host-sized (64 rights on POSIX, 16 by default).
    // Keep the fixed overhead bounded independently of its capacity.
    CHECK(sizeof(KernelChannelSlot) - sizeof(((KernelChannelSlot *)0)->objects.ids) <= 128);
    CHECK(sizeof(KernelChannelArea) - sizeof(shared->area.channels) - sizeof(shared->area.slots) <
          1024 * 1024);
    // The record budget scales with the configured number of channels and slots.
    CHECK(sizeof(KernelChannelArea) < (size_t)(KERNEL_CHANNELS + KERNEL_CHANNEL_SLOTS) * 1024);
    CHECK(sizeof(KernelChannelArea) < sizeof(KernelChannelPayloads));
    CHECK_EQ(sizeof(KernelChannelPayloads), (size_t)KERNEL_CHANNEL_SLOTS * KERNEL_CHANNEL_PAYLOAD);
    CHECK_EQ(kernel_channel_check(&shared->area), 0);
    KernelChannelArea *other = calloc(1, sizeof(*other));
    CHECK_EQ(kernel_channel_check(other), -LINUX_EINVAL);
    free(other);
}

static void check_receive_hint(void) {
    fresh_area();
    uint32_t channel = (uint32_t)kernel_channel_open_message(&channels, table.self, getpid());
    CHECK(!kernel_channel_may_receive(&channels, channel));
    CHECK_EQ(send_text(channel, 1, 0, "one"), 0);
    CHECK(kernel_channel_may_receive(&channels, channel));
    char buffer[8];
    KernelChannelObjects objects;
    CHECK_EQ(kernel_channel_receive_objects(&channels, channel, buffer, sizeof(buffer), NULL, &objects), 4);
    CHECK(!strcmp(buffer, "one"));
    CHECK(!kernel_channel_may_receive(&channels, channel));
    // A backup is deliverable even with zero ordinary messages in the queue.
    uint32_t source = (uint32_t)kernel_channel_open_message(&channels, table.self, getpid());
    CHECK_EQ(kernel_channel_set_backup(&channels, source, channel, "backup", 7), 0);
    kernel_channel_release(&channels, source, table.self);
    CHECK(kernel_channel_may_receive(&channels, channel));
    CHECK_EQ(kernel_channel_receive_objects(&channels, channel, buffer, sizeof(buffer), NULL, &objects), 7);
    CHECK(!strcmp(buffer, "backup"));
    CHECK(!kernel_channel_may_receive(&channels, channel));
    kernel_channel_shut(&channels, channel, -LINUX_ENODEV);
    CHECK(kernel_channel_may_receive(&channels, channel));
    CHECK_EQ(kernel_channel_receive_objects(&channels, channel, buffer, sizeof(buffer), NULL, &objects), -LINUX_ENODEV);
    kernel_channel_release(&channels, channel, table.self);
    uint32_t next = (uint32_t)kernel_channel_open_message(&channels, table.self, getpid());
    CHECK(channel != next);
    CHECK(kernel_channel_may_receive(&channels, channel));
    CHECK(!kernel_channel_may_receive(&channels, next));
    kernel_channel_release(&channels, next, table.self);
}

// The receiver may drain a higher-priority Mach packet first. Correlate by
// the actual channel sequence even when neither message has a call ID.
static void check_tracked_delivery(void) {
    fresh_area();
    uint32_t channel = (uint32_t)kernel_channel_open(&channels, table.self, getpid());
    KernelRecording *log = calloc(1, sizeof(*log));
    if (!log) abort();
    static KernelTask sender;
    sender.record.log = log;
    sender.record.current = (RecordEvent){.abi = REC_DARWIN, .identity = 1};
    KernelTask *saved = kernel_current;
    kernel_current = &sender;
    CHECK_EQ(send_text(channel, 0, 0, "a"), 0);
    CHECK_EQ(send_text(channel, 0, 1, "b"), 0);
    kernel_current = saved;
    CHECK_EQ(log->shards[1].next, 2);
    uint64_t sequence = 0;
    char buffer[8];
    for (int i = 1; i >= 0; --i) {
        RecordEvent *sent = &log->shards[1].slots[i].event;
        CHECK_EQ(sent->kind, REC_MACH_SEND);
        CHECK_EQ(sent->object, channel);
        CHECK_EQ(kernel_channel_receive_tracked(&channels, channel, buffer, sizeof(buffer),
                                                NULL, NULL, &sequence), 2);
        CHECK_EQ(buffer[0], 'a' + i);
        CHECK(sequence && sequence == sent->transaction);
    }
    CHECK_EQ(kernel_channel_receive_tracked(&channels, channel, buffer, sizeof(buffer),
                                            NULL, NULL, &sequence), -LINUX_EAGAIN);
    CHECK_EQ(sequence, 0);
    sender.record.log = NULL;
    free(log);
}

// Serial traffic should not fault in a new shared payload page for every
// packet. Alternate channels, reusing a hole while an older message is live.
static void check_slot_reuse(void) {
    fresh_area();
    uint32_t a = (uint32_t)kernel_channel_open_message(&channels, table.self, getpid());
    uint32_t b = (uint32_t)kernel_channel_open_message(&channels, table.self, getpid());
    char buffer[16];
    CHECK_EQ(send_text(a, 1, 0, "first"), 0);
    CHECK_EQ(send_text(a, 2, 0, "second"), 0);
    CHECK_EQ(kernel_channel_receive(&channels, a, buffer, sizeof(buffer), 1, NULL), 6);
    CHECK(!strcmp(buffer, "first"));
    for (unsigned i = 0; i < 32; ++i) {
        CHECK_EQ(send_text(b, 3, 0, "other"), 0);
        CHECK_EQ(kernel_channel_receive(&channels, b, buffer, sizeof(buffer), 1, NULL), 6);
        CHECK(!strcmp(buffer, "other"));
    }
    CHECK_EQ(send_text(a, 4, 0, "last"), 0);
    CHECK_EQ(kernel_channel_receive(&channels, a, buffer, sizeof(buffer), 1, NULL), 7);
    CHECK(!strcmp(buffer, "second"));
    CHECK_EQ(kernel_channel_receive(&channels, a, buffer, sizeof(buffer), 1, NULL), 5);
    CHECK(!strcmp(buffer, "last"));
    unsigned touched = 0;
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOTS; ++i)
        if (shared->area.slots[i].sequence) ++touched;
    CHECK_EQ(touched, 2);
    CHECK_EQ(atomic_load(&shared->area.used_slots), 0);
    kernel_channel_release(&channels, a, table.self);
    kernel_channel_release(&channels, b, table.self);
}

static void check_one_way(void) {
    fresh_area();
    int64_t channel = kernel_channel_open(&channels, table.self, getpid());
    CHECK(channel > 0);
    char buffer[64];
    CHECK_EQ(kernel_channel_receive(&channels, (uint32_t)channel, buffer, sizeof(buffer), 1, NULL), -LINUX_EAGAIN);
    CHECK(!kernel_channel_ready(&channels, (uint32_t)channel));
    // Highest priority first, in order within one.
    CHECK_EQ(send_text((uint32_t)channel, 1, 0, "low1"), 0);
    CHECK_EQ(send_text((uint32_t)channel, 2, 2, "high"), 0);
    CHECK_EQ(send_text((uint32_t)channel, 3, 1, "middle"), 0);
    CHECK_EQ(send_text((uint32_t)channel, 4, 0, "low2"), 0);
    CHECK(kernel_channel_ready(&channels, (uint32_t)channel));
    const char *order[] = {"high", "middle", "low1", "low2"};
    for (int i = 0; i < 4; ++i) {
        int64_t length = kernel_channel_receive(&channels, (uint32_t)channel, buffer, sizeof(buffer), 1, NULL);
        CHECK_EQ(length, (int64_t)strlen(order[i]) + 1);
        CHECK(length > 0 && !strcmp(buffer, order[i]));
    }
    // One-way messages free their slot once received: a reply finds nothing.
    KernelChannelPart none = {NULL, 0};
    CHECK_EQ(kernel_channel_reply(&channels, (uint32_t)channel, 1, &none, 1), -LINUX_ENOENT);
    // A message larger than a payload is refused.
    static char huge[KERNEL_CHANNEL_PAYLOAD + 1];
    KernelChannelPart big = {huge, sizeof(huge)};
    CHECK_EQ(kernel_channel_send(&channels, (uint32_t)channel, 9, 0, &big, 1), -LINUX_EMSGSIZE);
    // A receive buffer too small for the message: EINVAL, and the message is gone.
    CHECK_EQ(send_text((uint32_t)channel, 5, 0, "does not fit"), 0);
    CHECK_EQ(kernel_channel_receive(&channels, (uint32_t)channel, buffer, 4, 1, NULL), -LINUX_EINVAL);
    CHECK(!kernel_channel_ready(&channels, (uint32_t)channel));
    kernel_channel_release(&channels, (uint32_t)channel, table.self);
    CHECK_EQ(kernel_channel_hold(&channels, (uint32_t)channel, table.self, getpid()), -LINUX_EBADF);
}

// A receiver thread: answers `count` calls with "re:" and the request, unless told to hold the
// next one until `release` is set.
typedef struct {
    uint32_t channel;
    int count;
    atomic_int taken;
    atomic_int release;
    int hold;
    int64_t last_error;
} Receiver;

static void *receiver_main(void *argument) {
    Receiver *receiver = argument;
    for (int i = 0; i < receiver->count; ++i) {
        char buffer[256];
        int64_t length = kernel_channel_receive(&channels, receiver->channel, buffer, sizeof(buffer), 0, NULL);
        if (length < 0) {
            receiver->last_error = length;
            return NULL;
        }
        uint64_t id;
        memcpy(&id, buffer, sizeof(id));
        atomic_fetch_add(&receiver->taken, 1);
        if (receiver->hold)
            while (!atomic_load(&receiver->release)) sched_yield();
        char answer[300];
        int written = snprintf(answer, sizeof(answer), "re:%s", buffer + sizeof(id));
        KernelChannelPart part = {answer, (size_t)written + 1};
        receiver->last_error = kernel_channel_reply(&channels, receiver->channel, id, &part, 1);
    }
    return NULL;
}

static int64_t call_text(uint32_t channel, uint64_t id, const char *text, char *reply, size_t capacity,
                         struct KernelTask *task, const KernelChannelCall *how) {
    KernelChannelPart parts[] = {{&id, sizeof(id)}, {text, strlen(text) + 1}};
    return kernel_channel_call(&channels, channel, id, 0, parts, 2, reply, capacity, task, how);
}

static void check_calls(void) {
    fresh_area();
    uint32_t channel = (uint32_t)kernel_channel_open(&channels, table.self, getpid());
    Receiver receiver = {.channel = channel, .count = 3};
    pthread_t thread;
    pthread_create(&thread, NULL, receiver_main, &receiver);
    char reply[64];
    CHECK_EQ(call_text(channel, 10, "one", reply, sizeof(reply), NULL, NULL), 7);
    CHECK(!strcmp(reply, "re:one"));
    CHECK_EQ(call_text(channel, 12, "two", reply, sizeof(reply), NULL, NULL), 7);
    CHECK(!strcmp(reply, "re:two"));
    // A reply longer than the caller's buffer: its whole length, the start copied.
    memset(reply, 0, sizeof(reply));
    CHECK_EQ(call_text(channel, 14, "three", reply, 4, NULL, NULL), 9);
    CHECK(!memcmp(reply, "re:t", 4) && !reply[4]);
    pthread_join(thread, NULL);
    CHECK_EQ(receiver.last_error, 0);

    // A posted message is answered with nobody waiting: the reply frees its slot.
    uint64_t id = 20;
    KernelChannelPart parts[] = {{&id, sizeof(id)}, {"posted", 7}};
    CHECK_EQ(kernel_channel_post(&channels, channel, id, 0, parts, 2), 0);
    receiver = (Receiver){.channel = channel, .count = 1};
    receiver_main(&receiver);
    CHECK_EQ(receiver.last_error, 0);
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOTS; ++i) CHECK_EQ(shared->area.slots[i].state, KERNEL_SLOT_FREE);
    kernel_channel_release(&channels, channel, table.self);
}

static atomic_int interrupted_calls;

static void count_interrupt(void *context, uint64_t id) {
    (void)context;
    CHECK_EQ(id, 32);
    atomic_fetch_add(&interrupted_calls, 1);
}

// A caller on a thread of its own, whose wait a "signal" (`interrupt`) ends.
typedef struct {
    uint32_t channel;
    uint64_t id;
    int64_t result;
    char reply[64];
} Caller;

static void *caller_main(void *argument) {
    Caller *caller = argument;
    KernelChannelCall how = {.interrupted = count_interrupt};
    struct KernelTask *task = (struct KernelTask *)caller; // any non-NULL task: the host decides
    caller->result = call_text(caller->channel, caller->id, "slow", caller->reply, sizeof(caller->reply), task, &how);
    return NULL;
}

static void check_signals(void) {
    fresh_area();
    uint32_t channel = (uint32_t)kernel_channel_open(&channels, table.self, getpid());
    char buffer[64];
    // A signal before the message was received: withdrawn, EINTR, nothing left to receive.
    atomic_store(&interrupt, 1);
    Caller caller = {.channel = channel, .id = 30};
    caller_main(&caller);
    CHECK_EQ(caller.result, -LINUX_EINTR);
    CHECK_EQ(kernel_channel_receive(&channels, channel, buffer, sizeof(buffer), 1, NULL), -LINUX_EAGAIN);
    CHECK_EQ(atomic_load(&interrupted_calls), 0);
    atomic_store(&interrupt, 0);

    // A signal once the message was received: the caller tells the receiver once (FUSE's
    // INTERRUPT) and waits on for the answer, which signals no longer end.
    Receiver receiver = {.channel = channel, .count = 1, .hold = 1};
    pthread_t receiving, calling;
    pthread_create(&receiving, NULL, receiver_main, &receiver);
    caller = (Caller){.channel = channel, .id = 32};
    pthread_create(&calling, NULL, caller_main, &caller);
    while (!atomic_load(&receiver.taken)) sched_yield();
    atomic_store(&interrupt, 1);
    while (!atomic_load(&interrupted_calls)) sched_yield();
    struct timespec pause = {0, 20 * 1000 * 1000};
    nanosleep(&pause, NULL); // the caller waits on, signal or not
    atomic_store(&receiver.release, 1);
    pthread_join(calling, NULL);
    pthread_join(receiving, NULL);
    CHECK_EQ(caller.result, 8);
    CHECK(!strcmp(caller.reply, "re:slow"));
    CHECK_EQ(atomic_load(&interrupted_calls), 1);
    atomic_store(&interrupt, 0);
    kernel_channel_release(&channels, channel, table.self);
}

static void check_abort(void) {
    fresh_area();
    uint32_t channel = (uint32_t)kernel_channel_open(&channels, table.self, getpid());
    CHECK_EQ(kernel_channel_reference(&channels, channel), 0); // a mount's
    // A call the receiver took, and one still queued, both end with ENOTCONN.
    Receiver receiver = {.channel = channel, .count = 1, .hold = 1};
    pthread_t receiving, first, second;
    pthread_create(&receiving, NULL, receiver_main, &receiver);
    Caller taken = {.channel = channel, .id = 40}, queued = {.channel = channel, .id = 42};
    pthread_create(&first, NULL, caller_main, &taken);
    while (!atomic_load(&receiver.taken)) sched_yield();
    pthread_create(&second, NULL, caller_main, &queued);
    while (!kernel_channel_ready(&channels, channel)) sched_yield();
    kernel_channel_abort(&channels, channel, -LINUX_ENODEV);
    pthread_join(first, NULL);
    pthread_join(second, NULL);
    CHECK_EQ(taken.result, -LINUX_ENOTCONN);
    CHECK_EQ(queued.result, -LINUX_ENOTCONN);
    CHECK(kernel_channel_aborted(&channels, channel));
    // The receiver's late reply finds nothing; receive answers the shut error; new calls ENOTCONN.
    atomic_store(&receiver.release, 1);
    pthread_join(receiving, NULL);
    CHECK_EQ(receiver.last_error, -LINUX_ENOENT);
    char buffer[64];
    CHECK_EQ(kernel_channel_receive(&channels, channel, buffer, sizeof(buffer), 0, NULL), -LINUX_ENODEV);
    CHECK_EQ(send_text(channel, 44, 0, "late"), -LINUX_ENOTCONN);
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOTS; ++i) CHECK_EQ(shared->area.slots[i].state, KERNEL_SLOT_FREE);
    // The mount's reference keeps the channel until it goes too.
    kernel_channel_release(&channels, channel, table.self);
    CHECK(kernel_channel_user(&channels, channel) != NULL);
    kernel_channel_unreference(&channels, channel);
    CHECK(kernel_channel_user(&channels, channel) == NULL);

    // The last holder going aborts an open channel: its calls end with ENOTCONN.
    channel = (uint32_t)kernel_channel_open(&channels, table.self, getpid());
    CHECK_EQ(kernel_channel_reference(&channels, channel), 0);
    CHECK_EQ(kernel_channel_hold(&channels, channel, table.self, getpid()), 0);
    kernel_channel_release(&channels, channel, table.self);
    CHECK(!kernel_channel_aborted(&channels, channel));
    kernel_channel_release(&channels, channel, table.self);
    CHECK(kernel_channel_aborted(&channels, channel));
    CHECK_EQ(kernel_channel_receive(&channels, channel, buffer, sizeof(buffer), 0, NULL), -LINUX_ENODEV);
    kernel_channel_unreference(&channels, channel);
}

static void check_capacities(void) {
    fresh_area();
    // Record-backed and message-only channels reserve space independently.
    int64_t opened[KERNEL_CHANNELS];
    for (int i = 0; i < KERNEL_CHANNEL_USER_SLOTS; ++i) opened[i] = kernel_channel_open(&channels, table.self, getpid());
    CHECK(opened[KERNEL_CHANNEL_USER_SLOTS - 1] > 0);
    CHECK_EQ(kernel_channel_open(&channels, table.self, getpid()), -LINUX_ENFILE);
    for (int i = KERNEL_CHANNEL_USER_SLOTS; i < KERNEL_CHANNELS; ++i)
        opened[i] = kernel_channel_open_message(&channels, table.self, getpid());
    CHECK(opened[KERNEL_CHANNELS - 1] > 0);
    CHECK_EQ(kernel_channel_open_message(&channels, table.self, getpid()), -LINUX_ENFILE);
    for (int i = 1; i < KERNEL_CHANNELS; ++i) kernel_channel_release(&channels, (uint32_t)opened[i], table.self);
    uint32_t channel = (uint32_t)opened[0];
    // Every holder record in use: ENFILE.
    for (int pid = 100; pid < 100 + KERNEL_CHANNEL_HOLDERS - 1; ++pid)
        CHECK_EQ(kernel_channel_hold(&channels, channel, pid, getpid()), 0);
    CHECK_EQ(kernel_channel_hold(&channels, channel, 999, getpid()), -LINUX_ENFILE);
    CHECK_EQ(kernel_channel_hold(&channels, channel, 100, getpid()), 0); // a holder holds again
    // Every slot in use: a sender sleeps until a receive frees one.
    for (int i = 0; i < KERNEL_CHANNEL_SLOTS; ++i) CHECK_EQ(send_text(channel, (uint64_t)i, 0, "fill"), 0);
    const KernelChannelPart part = {"try", sizeof("try")};
    CHECK_EQ(kernel_channel_try_send(&channels, channel, &part, 1), -LINUX_EAGAIN);
    Caller blocked = {.channel = channel, .id = 1000};
    pthread_t calling;
    pthread_create(&calling, NULL, caller_main, &blocked);
    struct timespec pause = {0, 20 * 1000 * 1000};
    nanosleep(&pause, NULL);
    CHECK_EQ(blocked.result, 0); // still waiting for a slot
    Receiver receiver = {.channel = channel, .count = 1};
    char buffer[64];
    CHECK_EQ(kernel_channel_receive(&channels, channel, buffer, sizeof(buffer), 1, NULL), 5); // frees one
    // Then its call is queued after the others; drain them, and answer it.
    for (int i = 1; i < KERNEL_CHANNEL_SLOTS; ++i)
        CHECK_EQ(kernel_channel_receive(&channels, channel, buffer, sizeof(buffer), 0, NULL), 5);
    receiver_main(&receiver);
    pthread_join(calling, NULL);
    CHECK_EQ(blocked.result, 8);
    kernel_channel_abort(&channels, channel, -LINUX_ENODEV);
}

// A process that dies: its holds go, its queued call is withdrawn, and the reply to its received
// call frees the slot. The processes are real ones, sharing the area.
static void check_process_gone(void) {
    fresh_area();
    uint32_t channel = (uint32_t)kernel_channel_open(&channels, table.self, getpid());
    CHECK_EQ(kernel_channel_reference(&channels, channel), 0); // a mount's: the channel stays, aborted
    int32_t guest = kernel_ptable_add_process(&table, 0, table.self, SIGCHLD_, 0, 0, NULL);
    pid_t child = fork();
    if (!child) {
        table.self = guest;
        kernel_ptable_set_host(&table, guest, getpid(), getpid());
        kernel_channel_hold(&channels, channel, guest, getpid());
        char reply[16];
        call_text(channel, 50, "received", reply, sizeof(reply), NULL, NULL); // never answered
        _exit(1);
    }
    char buffer[64];
    CHECK_EQ(kernel_channel_receive(&channels, channel, buffer, sizeof(buffer), 0, NULL), 17);
    host_kill(child, SIGKILL_);
    waitpid(child, NULL, 0);
    CHECK_EQ(shared->area.channels[(channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1].holders[1].count, 1);
    kernel_channel_process_gone(&channels, guest, child);
    CHECK_EQ(shared->area.channels[(channel & KERNEL_CHANNEL_HANDLE_INDEX_MASK) - 1].holders[1].count, 0);
    CHECK(!kernel_channel_aborted(&channels, channel)); // this process still holds it
    uint64_t id = 50;
    KernelChannelPart part = {&id, sizeof(id)};
    CHECK_EQ(kernel_channel_reply(&channels, channel, 50, &part, 1), 0);
    for (unsigned i = 0; i < KERNEL_CHANNEL_SLOTS; ++i) CHECK_EQ(shared->area.slots[i].state, KERNEL_SLOT_FREE);
    // The receiving process dies: the channel is aborted, and a caller elsewhere sees ENOTCONN.
    kernel_channel_process_gone(&channels, table.self, getpid());
    CHECK(kernel_channel_aborted(&channels, channel));
    CHECK_EQ(send_text(channel, 52, 0, "after"), -LINUX_ENOTCONN);
}

static void check_receive_moves(void) {
    fresh_area();
    const int32_t sender = table.self;
    const int32_t receiver = kernel_ptable_add_process(&table, 0, sender, SIGCHLD_, getpid(), 0, NULL);
    uint32_t carrier = (uint32_t)kernel_channel_open_message(&channels, receiver, getpid());
    uint32_t moved = (uint32_t)kernel_channel_open_message(&channels, sender, getpid());
    const KernelChannelPart part = {&moved, sizeof(moved)}, queued = {"head", sizeof("head")};
    const KernelChannelMessage prefix = {.parts = &queued, .count = 1}, message = {.parts = &part, .count = 1};
    const KernelChannelMove transfer = {.channel = moved, .prefix = &prefix, .count = 1};
    CHECK_EQ(kernel_channel_send_moves(&channels, moved, message, &transfer, 1), -LINUX_EINVAL);
    CHECK_EQ(send_text(moved, 0, 0, "queued"), 0);
    CHECK_EQ(kernel_channel_send_moves(&channels, carrier, message, &transfer, 1), 0);
    CHECK_EQ(kernel_channel_claim_moves(&channels, carrier, &moved, 1), -LINUX_EPERM);
    // A port in transit can have messages but cannot be received from yet.
    CHECK(kernel_channel_may_receive(&channels, moved));
    CHECK(!kernel_channel_ready(&channels, moved));
    char buffer[32];
    CHECK_EQ(kernel_channel_receive(&channels, moved, buffer, sizeof(buffer), 1, NULL), -LINUX_EAGAIN);
    CHECK_EQ(send_text(moved, 0, 0, "tail"), 0);
    kernel_channel_process_gone(&channels, sender, getpid());
    table.self = receiver;
    uint32_t payload = 0;
    CHECK_EQ(kernel_channel_receive(&channels, carrier, &payload, sizeof(payload), 1, NULL), sizeof(payload));
    CHECK_EQ(payload, moved);
    CHECK_EQ(kernel_channel_claim_moves(&channels, carrier, &payload, 1), 0);
    static const char *const expected[] = {"head", "queued", "tail"};
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        CHECK_EQ(kernel_channel_receive(&channels, moved, buffer, sizeof(buffer), 1, NULL), strlen(expected[i]) + 1);
        CHECK(!strcmp(buffer, expected[i]));
    }
    kernel_channel_release(&channels, moved, receiver);
    CHECK(kernel_channel_aborted(&channels, moved));
    table.self = sender;

    uint32_t abandoned = (uint32_t)kernel_channel_open_message(&channels, sender, getpid());
    uint32_t nested = (uint32_t)kernel_channel_open_message(&channels, sender, getpid());
    KernelChannelMove drop = {.channel = nested};
    CHECK_EQ(kernel_channel_send_moves(&channels, abandoned, message, &drop, 1), 0);
    drop.channel = abandoned;
    CHECK_EQ(kernel_channel_send_moves(&channels, carrier, message, &drop, 1), 0);
    kernel_channel_release(&channels, carrier, receiver);
    CHECK(kernel_channel_aborted(&channels, abandoned));
    CHECK(kernel_channel_aborted(&channels, nested));

    // A receive right with a backup (MACH_NOTIFY_PORT_DESTROYED) that is dropped while in transit
    // — because the carrier's receiver dies before claiming it, or discards the move — must still
    // deliver its backup notification rather than silently aborting the moved channel.
    uint32_t notify = (uint32_t)kernel_channel_open_message(&channels, sender, getpid());
    int32_t transient = kernel_ptable_add_process(&table, 0, sender, SIGCHLD_, getpid(), 0, NULL);
    uint32_t reply_carrier = (uint32_t)kernel_channel_open_message(&channels, transient, getpid());
    uint32_t service = (uint32_t)kernel_channel_open_message(&channels, sender, getpid());
    CHECK_EQ(kernel_channel_set_backup(&channels, service, notify, "pd-died", 8), 0);
    const KernelChannelPart svc_part = {&service, sizeof(service)};
    const KernelChannelMessage svc_msg = {.parts = &svc_part, .count = 1};
    const KernelChannelMove svc_move = {.channel = service};
    CHECK_EQ(kernel_channel_send_moves(&channels, reply_carrier, svc_msg, &svc_move, 1), 0);
    kernel_channel_process_gone(&channels, transient, getpid());
    CHECK(!kernel_channel_aborted(&channels, service));
    CHECK(kernel_channel_may_receive(&channels, notify));
    CHECK_EQ(kernel_channel_receive(&channels, notify, buffer, sizeof(buffer), 1, NULL), 8);
    CHECK(!strcmp(buffer, "pd-died"));
    CHECK_EQ(kernel_channel_claim_moves(&channels, notify, &service, 1), 0);

    // Same when the receiver stages the move and then discards it without claiming.
    int32_t discarder = kernel_ptable_add_process(&table, 0, sender, SIGCHLD_, getpid(), 0, NULL);
    uint32_t disc_carrier = (uint32_t)kernel_channel_open_message(&channels, discarder, getpid());
    CHECK_EQ(kernel_channel_set_backup(&channels, service, notify, "pd-disc", 8), 0);
    CHECK_EQ(kernel_channel_send_moves(&channels, disc_carrier, svc_msg, &svc_move, 1), 0);
    table.self = discarder;
    CHECK_EQ(kernel_channel_receive(&channels, disc_carrier, &payload, sizeof(payload), 1, NULL), sizeof(payload));
    kernel_channel_stage_moves(&channels, disc_carrier, &service, 1);
    kernel_channel_discard_move(&channels, disc_carrier, service);
    table.self = sender;
    CHECK(!kernel_channel_aborted(&channels, service));
    CHECK_EQ(kernel_channel_receive(&channels, notify, buffer, sizeof(buffer), 1, NULL), 8);
    CHECK(!strcmp(buffer, "pd-disc"));
    CHECK_EQ(kernel_channel_claim_moves(&channels, notify, &service, 1), 0);
    kernel_channel_release(&channels, disc_carrier, discarder);
    kernel_channel_release(&channels, service, sender);
    kernel_channel_release(&channels, notify, sender);
}

static void check_object_attachments(void) {
    fresh_area();
    KernelObjectTable *records = calloc(1, sizeof(*records));
    if (!records) abort();
    KernelObjects objects;
    kernel_object_table_format(records);
    kernel_objects_attach(&objects, records, &table);
    channels.objects = &objects;

    int32_t sender = table.self;
    int32_t receiver = kernel_ptable_add_process(&table, 0, sender, SIGCHLD_, getpid(), 0, NULL);
    uint32_t carrier = (uint32_t)kernel_channel_open_message(&channels, receiver, getpid());
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_BACKED_SURFACE, .key = {17, 65536}};
    KernelObjectId surface = {0};
    CHECK_EQ(kernel_object_get(&objects, &key, &surface), 0);

    const KernelChannelPart part = {"surface", sizeof("surface")};
    KernelChannelObjects attached = {.count = 2, .ids = {surface, {0}}};
    const KernelChannelMessage message = {.parts = &part, .count = 1, .objects = &attached};
    CHECK_EQ(kernel_channel_send_moves(&channels, carrier, message, NULL, 0), -LINUX_ESTALE);
    --attached.count;
    CHECK_EQ(kernel_channel_send_moves(&channels, carrier, message, NULL, 0), 0);
    CHECK_EQ(kernel_channel_send_moves(&channels, carrier, message, NULL, 0), 0);
    kernel_object_put(&objects, surface);
    CHECK_EQ(kernel_object_take_retired_backing(&objects), 0);

    char received[sizeof("surface")];
    KernelChannelObjects receipt;
    CHECK_EQ(kernel_channel_receive_objects(&channels, carrier, received, sizeof(received), NULL, &receipt),
             -LINUX_EPERM);
    table.self = receiver;
    CHECK_EQ(kernel_channel_receive_objects(&channels, carrier, received, sizeof(received), NULL, &receipt),
             sizeof(received));
    CHECK_EQ(receipt.count, 1);
    CHECK(kernel_object_same(receipt.ids[0], surface));
    CHECK(!strcmp(received, "surface"));
    kernel_channel_process_gone(&channels, receiver, getpid()); // discard the second queued reference
    CHECK_EQ(kernel_object_take_retired_backing(&objects), 0);
    kernel_objects_process_gone(&objects, receiver); // discard the first, already received reference
    CHECK_EQ(kernel_object_take_retired_backing(&objects), key.key[0]);
    CHECK_EQ(kernel_object_take_retired_backing(&objects), 0);

    table.self = sender;
    channels.objects = NULL;
    free(records);
}

static void check_bindings(void) {
    fresh_area();
    int64_t first = kernel_channel_open_message(&channels, table.self, getpid());
    int64_t second = kernel_channel_open_message(&channels, table.self, getpid());
    CHECK(first > 0 && second > 0);
    CHECK_EQ(kernel_channel_lookup(&channels, "fixture"), 0);
    CHECK_EQ(kernel_channel_bind(&channels, (uint32_t)first, "fixture"), 0);
    CHECK_EQ(kernel_channel_bind(&channels, (uint32_t)second, "fixture"), -LINUX_EEXIST);
    CHECK_EQ(kernel_channel_lookup(&channels, "fixture"), first);
    kernel_channel_release(&channels, (uint32_t)first, table.self);
    CHECK_EQ(kernel_channel_lookup(&channels, "fixture"), 0);
    CHECK_EQ(kernel_channel_bind(&channels, (uint32_t)second, "fixture"), 0);
    CHECK_EQ(kernel_channel_lookup(&channels, "fixture"), second);
    kernel_channel_release(&channels, (uint32_t)second, table.self);
}

int main(void) {
    setup();
    check_records();
    check_bindings();
    check_receive_hint();
    check_tracked_delivery();
    check_slot_reuse();
    check_one_way();
    check_calls();
    check_signals();
    check_abort();
    check_capacities();
    check_process_gone();
    check_receive_moves();
    check_object_attachments();
    return check_result();
}
