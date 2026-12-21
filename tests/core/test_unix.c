// The instance's AF_UNIX endpoints (core/net/unix.h; refactor/14-unix-sockets.md): queues and
// their rules, buffers, connections, names, credentials, files in flight and their collection, a
// dead holder, the table's capacity, and two real processes over shared memory.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/fd_events.h"
#include "net/unix.h"

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    KernelUnixArea area;
    KernelUnixData data;
} Shared;

static Shared *shared;
static KernelProcessTable table = {.self = 1};
static KernelWake wake;
static KernelUnix view;
static int released_holds;

static int release_hold(void *context, int64_t hold) {
    (void)context, (void)hold;
    ++released_holds;
    return 0;
}

static void reset(void) {
    memset(shared, 0, sizeof(*shared));
    kernel_unix_format(&shared->area);
    table.self = 1;
    kernel_wake_init(&wake, NULL, &table, NULL, NULL);
    kernel_unix_attach(&view, &shared->area, &shared->data, &table, &wake);
    view.release_hold = release_hold;
    released_holds = 0;
}

static const KernelUnixCredentials alice = {10, 1000, 1000}, bob = {11, 1001, 1001};

static int64_t send_bytes(uint32_t ref, const char *bytes, size_t length, const KernelUnixCredentials *who,
                          uint32_t *wait) {
    KernelUnixIovec vector = {(void *)bytes, length};
    uint32_t ignored;
    KernelUnixSendIdentity identity = {.sender = *who};
    return kernel_unix_send(&view, ref, NULL, &vector, 1, length, NULL, 0, &identity, 1024, wait ? wait : &ignored);
}

static int64_t receive_bytes(uint32_t ref, char *buffer, size_t length, unsigned flags, KernelUnixReceived *out) {
    KernelUnixIovec vector = {buffer, length};
    KernelUnixReceived ignored;
    return kernel_unix_receive(&view, ref, &vector, 1, length, flags, NULL, 0, NULL, out ? out : &ignored);
}

static KernelUnixName abstract(const char *text) {
    KernelUnixName name = {.kind = KERNEL_UNIX_NAME_ABSTRACT, .length = (uint8_t)(strlen(text) + 1)};
    memcpy(name.bytes + 1, text, strlen(text));
    return name;
}

// A stream merges sends into one byte stream, but not across differing credentials, and a
// message with files ends a read.
static void check_stream(void) {
    reset();
    uint32_t pair[2];
    CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &alice, pair), 0);
    CHECK_EQ(kernel_unix_set_option(&view, pair[1], KERNEL_UNIX_OPTION_PASSCRED, 1), 0);
    CHECK_EQ(kernel_unix_count(&view), 2);
    char buffer[64];
    CHECK_EQ(send_bytes(pair[0], "abc", 3, &alice, NULL), 3);
    CHECK_EQ(send_bytes(pair[0], "def", 3, &alice, NULL), 3);
    CHECK_EQ(send_bytes(pair[0], "XY", 2, &bob, NULL), 2);
    KernelUnixReceived got;
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, &got), 6);
    CHECK(!memcmp(buffer, "abcdef", 6));
    CHECK_EQ(got.credentials.pid, alice.pid);
    CHECK_EQ(receive_bytes(pair[1], buffer, 1, KERNEL_UNIX_MSG_PEEK, NULL), 1);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, &got), 2);
    CHECK_EQ(got.credentials.uid, bob.uid);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), -LINUX_EAGAIN);
    // A continued MSG_WAITALL read leaves later bytes with different credentials queued.
    CHECK_EQ(send_bytes(pair[0], "first", 5, &alice, NULL), 5);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, &got), 5);
    CHECK_EQ(send_bytes(pair[0], "later", 5, &bob, NULL), 5);
    KernelUnixIovec next = {buffer, sizeof(buffer)};
    KernelUnixReceived remainder;
    CHECK_EQ(kernel_unix_receive(&view, pair[1], &next, 1, sizeof(buffer), 0, NULL, 0, &got, &remainder), 0);
    CHECK(remainder.stream_boundary);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, &got), 5);
    CHECK(!memcmp(buffer, "later", 5));
    // The sender's buffer: a send waits once its bytes in flight reach SO_SNDBUF.
    CHECK_EQ(kernel_unix_set_option(&view, pair[0], KERNEL_UNIX_OPTION_SNDBUF, 4096), 0);
    int64_t value;
    CHECK_EQ(kernel_unix_get_option(&view, pair[0], KERNEL_UNIX_OPTION_SNDBUF, &value), 0);
    CHECK_EQ(value, 8192);
    static char block[65536];
    uint32_t wait = 0;
    int64_t sent = send_bytes(pair[0], block, sizeof(block), &alice, &wait);
    CHECK(sent > 0 && sent < (int64_t)sizeof(block));
    CHECK_EQ(send_bytes(pair[0], block, sizeof(block), &alice, &wait), -LINUX_EAGAIN);
    CHECK_EQ(wait, pair[0]);
    CHECK(!(kernel_unix_poll(&view, pair[0]) & GUEST_EVENT_OUT));
    CHECK(kernel_unix_poll(&view, pair[1]) & GUEST_EVENT_IN);
    CHECK_EQ(kernel_unix_get_option(&view, pair[1], KERNEL_UNIX_OPTION_INQ, &value), 0);
    CHECK_EQ(value, sent);
    // Reading frees the room.
    static char sink[65536];
    CHECK_EQ(receive_bytes(pair[1], sink, sizeof(sink), 0, NULL), sent);
    CHECK(kernel_unix_poll(&view, pair[0]) & GUEST_EVENT_OUT);
    // Shut for writing: the peer reads the end; writing is EPIPE.
    CHECK_EQ(kernel_unix_shutdown(&view, pair[0], 1 /* shutdown(2)'s SHUT_WR */), 0);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), 0);
    CHECK(kernel_unix_poll(&view, pair[1]) & GUEST_EVENT_RDHUP);
    CHECK_EQ(send_bytes(pair[0], "x", 1, &alice, NULL), -LINUX_EPIPE);
    // Closed with unread data: ECONNRESET once, then the end.
    CHECK_EQ(send_bytes(pair[1], "unread", 6, &alice, NULL), 6);
    kernel_unix_drop(&view, pair[0], 1);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), -LINUX_ECONNRESET);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), 0);
    CHECK_EQ(send_bytes(pair[1], "x", 1, &alice, NULL), -LINUX_EPIPE);
    kernel_unix_drop(&view, pair[1], 1);
    CHECK_EQ(kernel_unix_count(&view), 0);
}

// Seqpackets and datagrams keep their bounds; a short read truncates and drops the rest.
static void check_records(void) {
    reset();
    uint32_t pair[2];
    char buffer[64];
    CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_SEQPACKET, &alice, pair), 0);
    CHECK_EQ(send_bytes(pair[0], "first", 5, &alice, NULL), 5);
    CHECK_EQ(send_bytes(pair[0], "", 0, &alice, NULL), 0);
    CHECK_EQ(send_bytes(pair[0], "second", 6, &alice, NULL), 6);
    KernelUnixReceived got;
    CHECK_EQ(receive_bytes(pair[1], buffer, 3, 0, &got), 3);
    CHECK(got.flags & KERNEL_UNIX_MSG_TRUNC);
    CHECK_EQ(got.length, 5);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), 0); // the empty record
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), 6);
    // Larger than the send buffer allows.
    static char big[300000];
    CHECK_EQ(send_bytes(pair[0], big, sizeof(big), &alice, NULL), -LINUX_EMSGSIZE);
    kernel_unix_drop(&view, pair[0], 1);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), 0);
    kernel_unix_drop(&view, pair[1], 1);

    // A bound datagram receiver: unconnected senders queue at most 10 (max_dgram_qlen) and then
    // wait for the receiver; the sender's name comes with each datagram.
    uint32_t server, client;
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_DGRAM, &server), 0);
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_DGRAM, &client), 0);
    KernelUnixName name = abstract("server");
    CHECK_EQ(kernel_unix_bind(&view, server, &name), 0);
    KernelUnixIovec vector = {"d", 1};
    const KernelUnixSendIdentity identity = {.sender = alice};
    uint32_t wait = 0;
    for (int index = 0; index < 11; ++index)
        CHECK_EQ(kernel_unix_send(&view, client, &name, &vector, 1, 1, NULL, 0, &identity, 1024, &wait), 1);
    CHECK_EQ(kernel_unix_send(&view, client, &name, &vector, 1, 1, NULL, 0, &identity, 1024, &wait), -LINUX_EAGAIN);
    CHECK_EQ(wait, server);
    CHECK_EQ(receive_bytes(server, buffer, sizeof(buffer), 0, &got), 1);
    CHECK_EQ(got.from.kind, KERNEL_UNIX_NAME_NONE);
    KernelUnixName nobody = abstract("nobody");
    CHECK_EQ(kernel_unix_send(&view, client, &nobody, &vector, 1, 1, NULL, 0, &identity, 1024, &wait),
             -LINUX_ECONNREFUSED);
    // Autobind: five hex digits after the NUL.
    KernelUnixName none = {.kind = KERNEL_UNIX_NAME_NONE};
    CHECK_EQ(kernel_unix_bind(&view, client, &none), 0);
    KernelUnixName bound;
    CHECK_EQ(kernel_unix_name(&view, client, 0, &bound), 0);
    CHECK_EQ(bound.kind, KERNEL_UNIX_NAME_ABSTRACT);
    CHECK_EQ(bound.length, 6);
    CHECK_EQ(kernel_unix_bind(&view, client, &name), -LINUX_EINVAL);
    kernel_unix_drop(&view, server, 1);
    kernel_unix_drop(&view, client, 1);
    // A closed socket's name is free again.
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_DGRAM, &server), 0);
    CHECK_EQ(kernel_unix_bind(&view, server, &name), 0);
    kernel_unix_drop(&view, server, 1);
    CHECK_EQ(kernel_unix_count(&view), 0);
}

// listen, a full backlog, connect, accept, and SO_PEERCRED on both ends.
static void check_connections(void) {
    reset();
    uint32_t listener, first, second, accepted, wait = 0;
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_STREAM, &listener), 0);
    CHECK_EQ(kernel_unix_listen(&view, listener, 1, &alice), -LINUX_EINVAL); // unbound
    KernelUnixName name = abstract("listener");
    CHECK_EQ(kernel_unix_bind(&view, listener, &name), 0);
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_STREAM, &first), 0);
    CHECK_EQ(kernel_unix_connect(&view, first, &name, &bob, &wait), -LINUX_ECONNREFUSED);
    CHECK_EQ(kernel_unix_listen(&view, listener, 1, &alice), 0);
    CHECK_EQ(kernel_unix_connect(&view, first, &name, &bob, &wait), 0);
    CHECK(kernel_unix_poll(&view, listener) & GUEST_EVENT_IN);
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_STREAM, &second), 0);
    CHECK_EQ(kernel_unix_connect(&view, second, &name, &bob, &wait), 0); // backlog + 1, as Linux
    uint32_t third;
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_STREAM, &third), 0);
    CHECK_EQ(kernel_unix_connect(&view, third, &name, &bob, &wait), -LINUX_EAGAIN);
    CHECK_EQ(wait, listener);
    KernelUnixCredentials peer;
    CHECK_EQ(kernel_unix_peer_credentials(&view, first, &peer), 0);
    CHECK_EQ(peer.pid, alice.pid);
    CHECK_EQ(kernel_unix_accept(&view, listener, &accepted), 0);
    CHECK_EQ(kernel_unix_peer_credentials(&view, accepted, &peer), 0);
    CHECK_EQ(peer.pid, bob.pid);
    KernelUnixName seen;
    CHECK_EQ(kernel_unix_name(&view, accepted, 0, &seen), 0);
    CHECK_EQ(seen.length, name.length);
    CHECK_EQ(kernel_unix_name(&view, first, 1, &seen), 0);
    CHECK(!memcmp(seen.bytes, name.bytes, name.length));
    // Data written before accept is there.
    char buffer[8];
    CHECK_EQ(send_bytes(first, "hi", 2, &bob, NULL), 2);
    CHECK_EQ(receive_bytes(accepted, buffer, sizeof(buffer), 0, NULL), 2);
    // A listener that closes resets its embryos' clients.
    kernel_unix_drop(&view, listener, 1);
    CHECK_EQ(receive_bytes(second, buffer, sizeof(buffer), 0, NULL), -LINUX_ECONNRESET);
    uint32_t refs[] = {first, second, third, accepted};
    for (unsigned index = 0; index < 4; ++index) kernel_unix_drop(&view, refs[index], 1);
    CHECK_EQ(kernel_unix_count(&view), 0);
}

// Sockets in flight: held by the queue while no process holds them, given to the receiver, and
// a cycle that nothing reaches is collected. A broker hold in a dropped queue is released.
static void check_rights(void) {
    reset();
    uint32_t pair[2], carried[2];
    CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &alice, pair), 0);
    CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &alice, carried), 0);
    KernelFileRight rights[2] = {{.kind = KERNEL_FILE_RIGHT_ENDPOINT, .endpoint = carried[0]},
                                 {.kind = KERNEL_FILE_RIGHT_HANDLE, .hold = 77}};
    KernelUnixIovec vector = {"R", 1};
    uint32_t wait;
    KernelUnixSendIdentity identity = {.sender = alice};
    CHECK_EQ(kernel_unix_send(&view, pair[0], NULL, &vector, 1, 1, rights, 2, &identity, 1024, &wait), 1);
    // A message with files is not merged into.
    CHECK_EQ(send_bytes(pair[0], "S", 1, &alice, NULL), 1);
    kernel_unix_drop(&view, carried[0], 1); // only the queue refers to it now
    CHECK_EQ(kernel_unix_count(&view), 4);
    char buffer[8];
    KernelFileRight got[2];
    KernelUnixReceived info;
    KernelUnixIovec into = {buffer, sizeof(buffer)};
    // Room for one: the other is dropped (and its broker hold released), MSG_CTRUNC.
    CHECK_EQ(kernel_unix_receive(&view, pair[1], &into, 1, sizeof(buffer), 0, got, 1, NULL, &info), 1);
    CHECK_EQ(info.right_count, 1);
    CHECK(info.flags & KERNEL_UNIX_MSG_CTRUNC);
    CHECK_EQ(released_holds, 1);
    CHECK_EQ(got[0].kind, KERNEL_FILE_RIGHT_ENDPOINT);
    CHECK_EQ(got[0].endpoint, carried[0]);
    CHECK(kernel_unix_held(&view, carried[0], 1));
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), 1); // the next message
    // The received socket works.
    CHECK_EQ(send_bytes(carried[1], "z", 1, &alice, NULL), 1);
    CHECK_EQ(receive_bytes(carried[0], buffer, sizeof(buffer), 0, NULL), 1);

    // A cycle: carried[0] in its own peer's queue... and pair[1] in carried[1]'s queue, then every
    // holder goes.
    rights[0] = (KernelFileRight){.kind = KERNEL_FILE_RIGHT_ENDPOINT, .endpoint = carried[1]};
    CHECK_EQ(kernel_unix_send(&view, carried[0], NULL, &vector, 1, 1, rights, 1, &identity, 1024, &wait), 1);
    rights[0].endpoint = carried[0];
    CHECK_EQ(kernel_unix_send(&view, carried[1], NULL, &vector, 1, 1, rights, 1, &identity, 1024, &wait), 1);
    kernel_unix_drop(&view, carried[0], 1);
    CHECK_EQ(kernel_unix_count(&view), 4);
    kernel_unix_drop(&view, carried[1], 1);
    CHECK_EQ(kernel_unix_count(&view), 2); // collected
    // The per-user limit on files in flight, as Linux's too_many_unix_fds: refused only when more
    // than the sender's soft RLIMIT_NOFILE are in flight already, so a sender at 0 sends one message.
    rights[0].endpoint = pair[0];
    const KernelUnixCredentials claimed = {.pid = alice.pid, .uid = 0, .gid = alice.gid};
    identity.claimed = &claimed;
    CHECK_EQ(kernel_unix_send(&view, pair[0], NULL, &vector, 1, 1, rights, 1, &identity, 0, &wait), 1);
    CHECK_EQ(kernel_unix_send(&view, pair[0], NULL, &vector, 1, 1, rights, 1, &identity, 0, &wait), -LINUX_ETOOMANYREFS);
    CHECK_EQ(kernel_unix_send(&view, pair[0], NULL, &vector, 1, 1, rights, 1, &identity, 1, &wait), 1);
    kernel_unix_drop(&view, pair[0], 1);
    kernel_unix_drop(&view, pair[1], 1);
    CHECK_EQ(kernel_unix_count(&view), 0);
}

// A process gone: its holds go with it, and what only it held closes; a fork child's hold.
static void check_holders(void) {
    reset();
    uint32_t pair[2];
    CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &alice, pair), 0);
    CHECK_EQ(kernel_unix_hold(&view, pair[0], 2), 0); // the child of a fork
    CHECK(kernel_unix_held(&view, pair[0], 2));
    CHECK(!kernel_unix_held(&view, pair[1], 2));
    kernel_unix_process_gone(&view, 1);
    CHECK_EQ(kernel_unix_count(&view), 1);
    char buffer[4];
    CHECK_EQ(receive_bytes(pair[0], buffer, sizeof(buffer), 0, NULL), 0); // its peer closed
    kernel_unix_process_gone(&view, 2);
    CHECK_EQ(kernel_unix_count(&view), 0);
    CHECK_EQ(kernel_unix_hold(&view, pair[0], 2), -LINUX_EBADF); // a stale reference
}

// The table full: ENFILE, and nothing leaks.
static void check_capacity(void) {
    reset();
    static uint32_t refs[KERNEL_UNIX_ENDPOINTS];
    for (unsigned index = 0; index < KERNEL_UNIX_ENDPOINTS; ++index)
        CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_DGRAM, &refs[index]), 0);
    uint32_t more, pair[2];
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_DGRAM, &more), -LINUX_ENFILE);
    kernel_unix_drop(&view, refs[0], 1);
    CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &alice, pair), -LINUX_ENFILE);
    CHECK_EQ(kernel_unix_count(&view), KERNEL_UNIX_ENDPOINTS - 1);
    for (unsigned index = 1; index < KERNEL_UNIX_ENDPOINTS; ++index) kernel_unix_drop(&view, refs[index], 1);
    CHECK_EQ(kernel_unix_count(&view), 0);
    // Reused slots: an old reference finds nothing.
    CHECK_EQ(kernel_unix_open(&view, KERNEL_UNIX_DGRAM, &more), 0);
    CHECK(more != refs[0]);
    CHECK(kernel_unix_point(&view, refs[0]) == NULL);
    kernel_unix_drop(&view, more, 1);
}

// Two processes over the same memory: the child sends what the parent receives, and its exit
// leaves the end of the stream.
static void check_processes(void) {
    reset();
    uint32_t pair[2];
    CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &alice, pair), 0);
    CHECK_EQ(kernel_unix_set_option(&view, pair[1], KERNEL_UNIX_OPTION_PASSCRED, 1), 0);
    CHECK_EQ(kernel_unix_hold(&view, pair[0], 2), 0);
    CHECK_EQ(kernel_unix_hold(&view, pair[1], 2), 0);
    pid_t child = fork();
    if (!child) {
        table.self = 2;
        kernel_unix_drop(&view, pair[1], 2);
        int ok = send_bytes(pair[0], "from the child", 14, &bob, NULL) == 14;
        kernel_unix_drop(&view, pair[0], 2);
        _exit(ok ? 0 : 1);
    }
    kernel_unix_drop(&view, pair[0], 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    char buffer[32];
    KernelUnixReceived got;
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, &got), 14);
    CHECK_EQ(got.credentials.pid, bob.pid);
    CHECK_EQ(receive_bytes(pair[1], buffer, sizeof(buffer), 0, NULL), 0);
    kernel_unix_drop(&view, pair[1], 1);
    CHECK_EQ(kernel_unix_count(&view), 0);
}

// The data path (14-unix-sockets.md, section 2) beside the area's lock: threads stream numbered
// bytes through their own pairs, sending and receiving without the area's lock, while another
// thread looks at those same endpoints under it (poll, options, buffer sizes) and makes, uses and
// closes pairs of its own, closing a sender whose messages are still queued (its release and its
// last message's receiver race to free it). Every byte arrives once, in order, and nothing leaks.
enum { STREAMS = 2, STREAM_BYTES = 200000 };

typedef struct {
    uint32_t pair[2];
    int failed;
} Stream;

static _Atomic int streams_running;

static void *stream_writer(void *argument) {
    Stream *stream = argument;
    unsigned char block[37];
    for (uint32_t sent = 0; sent < STREAM_BYTES;) {
        size_t length = sizeof(block) < STREAM_BYTES - sent ? sizeof(block) : STREAM_BYTES - sent;
        for (size_t index = 0; index < length; ++index) block[index] = (unsigned char)(sent + index);
        int64_t result = send_bytes(stream->pair[0], (const char *)block, length, &alice, NULL);
        if (result == -LINUX_EAGAIN) sched_yield();
        else if (result <= 0) return stream->failed = 1, NULL;
        else sent += (uint32_t)result;
    }
    return NULL;
}

static void *stream_reader(void *argument) {
    Stream *stream = argument;
    unsigned char block[53];
    for (uint32_t got = 0; got < STREAM_BYTES;) {
        int64_t result = receive_bytes(stream->pair[1], (char *)block, sizeof(block), 0, NULL);
        if (result == -LINUX_EAGAIN) {
            sched_yield();
            continue;
        }
        if (result <= 0) return stream->failed = 1, NULL;
        for (int64_t index = 0; index < result; ++index)
            if (block[index] != (unsigned char)(got + index)) stream->failed = 1;
        got += (uint32_t)result;
    }
    atomic_fetch_sub(&streams_running, 1);
    return NULL;
}

static void *structure(void *argument) {
    Stream *streams = argument;
    unsigned rounds = 0;
    while (atomic_load(&streams_running) || rounds < 100) {
        ++rounds;
        for (int index = 0; index < STREAMS; ++index) {
            uint32_t ready;
            kernel_unix_poll_state(&view, streams[index].pair[0], &ready, NULL, NULL);
            int64_t value;
            kernel_unix_get_option(&view, streams[index].pair[1], KERNEL_UNIX_OPTION_OUTQ, &value);
            kernel_unix_set_option(&view, streams[index].pair[0], KERNEL_UNIX_OPTION_SNDBUF, 8192 + rounds % 4096);
        }
        uint32_t pair[2];
        if (kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &bob, pair)) continue;
        char bytes[700] = {0};
        send_bytes(pair[0], bytes, sizeof(bytes), &bob, NULL);
        send_bytes(pair[0], bytes, sizeof(bytes), &bob, NULL);
        kernel_unix_drop(&view, pair[0], 1); // its messages stay queued, charged to it
        receive_bytes(pair[1], bytes, 300, 0, NULL);
        if (rounds % 2) receive_bytes(pair[1], bytes, sizeof(bytes), 0, NULL);
        kernel_unix_drop(&view, pair[1], 1);
    }
    return NULL;
}

static void check_data_path(void) {
    reset();
    Stream streams[STREAMS];
    pthread_t threads[2 * STREAMS + 1];
    atomic_store(&streams_running, STREAMS);
    for (int index = 0; index < STREAMS; ++index) {
        streams[index].failed = 0;
        CHECK_EQ(kernel_unix_pair(&view, KERNEL_UNIX_STREAM, &alice, streams[index].pair), 0);
        CHECK_EQ(kernel_unix_set_option(&view, streams[index].pair[0], KERNEL_UNIX_OPTION_SNDBUF, 8192), 0);
        pthread_create(&threads[2 * index], NULL, stream_writer, &streams[index]);
        pthread_create(&threads[2 * index + 1], NULL, stream_reader, &streams[index]);
    }
    pthread_create(&threads[2 * STREAMS], NULL, structure, streams);
    for (int index = 0; index < 2 * STREAMS + 1; ++index) pthread_join(threads[index], NULL);
    for (int index = 0; index < STREAMS; ++index) {
        CHECK(!streams[index].failed);
        kernel_unix_drop(&view, streams[index].pair[0], 1);
        kernel_unix_drop(&view, streams[index].pair[1], 1);
    }
    CHECK_EQ(kernel_unix_count(&view), 0);
    // Every message and chunk is back in its pool: the spares of the freed endpoints too.
    unsigned free_messages = 0, free_chunks = 0;
    for (uint32_t index = shared->area.free_message; index; index = shared->area.messages[index - 1].next)
        ++free_messages;
    for (uint32_t index = shared->area.free_chunk[KERNEL_TRANSPORT_UNIX]; index;
         index = shared->area.chunk_next[index - 1])
        ++free_chunks;
    CHECK_EQ(free_messages, shared->area.messages_used);
    CHECK_EQ(free_chunks, shared->area.chunks_used[KERNEL_TRANSPORT_UNIX]);
}

int main(void) {
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return 1;
    check_stream();
    check_records();
    check_connections();
    check_rights();
    check_holders();
    check_capacity();
    check_processes();
    check_data_path();
    return check_result();
}
