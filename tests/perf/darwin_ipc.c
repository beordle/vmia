// Time small Mach messages and pipe handoffs with the same two execution contexts.
// Keep setup, thread creation and spawn outside the measured batches.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { PORTS = 2048, BATCHES = 10, TIMEOUT = 3000 };
static int iterations = 32;
static int checking;

#define REQUIRE(test) do { if (!(test)) { fprintf(stderr, "IPC check failed at %d: %s\n", __LINE__, #test); _exit(1); } } while (0)

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
static void report(const char *label, const uint64_t *times, int count) {
    if (checking) return;
    printf("%s", label);
    for (int i = 0; i < BATCHES; ++i) printf(" %.2f", (double)times[i] / count);
    puts("");
    fflush(stdout);
}

static mach_port_t endpoint(void) {
    mach_port_t port;
    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    REQUIRE(!mach_port_construct(mach_task_self(), &options, 0, &port));
    return port;
}

static void release(mach_port_t port) {
    REQUIRE(!mach_port_destruct(mach_task_self(), port, -1, 0));
}

typedef struct {
    mach_msg_header_t head;
    uint32_t seq;
    mach_msg_max_trailer_t trailer;
} Packet;

static void send_packet(mach_port_t target, mach_msg_type_name_t right, mach_port_t reply, uint32_t seq) {
    Packet msg = {.head = {.msgh_bits = MACH_MSGH_BITS(right, reply ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0),
                           .msgh_remote_port = target, .msgh_local_port = reply, .msgh_id = 1234},
                  .seq = seq};
    REQUIRE(!mach_msg(&msg.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(msg.head) + sizeof(seq), 0,
                      MACH_PORT_NULL, TIMEOUT, MACH_PORT_NULL));
}

static mach_port_t receive_packet(mach_port_t port, uint32_t seq) {
    Packet msg = {0};
    REQUIRE(!mach_msg(&msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), port, TIMEOUT, MACH_PORT_NULL));
    if (msg.head.msgh_id != 1234 || msg.seq != seq || msg.head.msgh_local_port != port)
        fprintf(stderr, "id=%d size=%d seq=%u expected=%u local=%u expected=%u\n", msg.head.msgh_id, msg.head.msgh_size, msg.seq, seq, msg.head.msgh_local_port, port);
    REQUIRE(msg.head.msgh_id == 1234 && msg.seq == seq && msg.head.msgh_local_port == port);
    return msg.head.msgh_remote_port;
}

static void local(const char *label, mach_port_t port) {
    uint64_t times[BATCHES];
    for (int batch = -1; batch < BATCHES; ++batch) {
        uint64_t start = now();
        for (int i = 0; i < iterations; ++i) {
            send_packet(port, MACH_MSG_TYPE_COPY_SEND, MACH_PORT_NULL, i);
            REQUIRE(receive_packet(port, i) == MACH_PORT_NULL);
        }
        if (batch >= 0) times[batch] = now() - start;
    }
    report(label, times, iterations);
}

typedef struct {
    int request[2], response[2];
    mach_port_t port;
} Pair;

static void pipe_exchange(int from, int to, uint32_t seq) {
    uint32_t got;
    REQUIRE(read(from, &got, sizeof(got)) == sizeof(got) && got == seq);
    REQUIRE(write(to, &got, sizeof(got)) == sizeof(got));
}

static void *client(void *arg) {
    const Pair *pair = arg;
    mach_port_t reply = endpoint();
    for (int i = 0; i < (BATCHES + 1) * iterations; ++i) {
        send_packet(pair->port, MACH_MSG_TYPE_COPY_SEND, reply, i);
        REQUIRE(receive_packet(reply, i) == MACH_PORT_NULL);
    }
    for (int i = 0; i < (BATCHES + 1) * iterations; ++i)
        pipe_exchange(pair->request[0], pair->response[1], i);
    if (checking && pair->request[1] == -1) {
        // Send a train longer than the port's default depth while the
        // parent drains it. Refill must not need another sender to wake the port.
        for (uint32_t seq = 100; seq < 112; ++seq)
            send_packet(pair->port, MACH_MSG_TYPE_COPY_SEND, MACH_PORT_NULL, seq);
        // Give the parent time to post both receivers, then exercise the
        // relay after the short direct wait. Neither delay decides success.
        for (uint32_t seq = 42; seq <= 43; ++seq) {
            usleep(seq == 42 ? 20000 : 150000);
            send_packet(pair->port, MACH_MSG_TYPE_COPY_SEND, reply, seq);
            REQUIRE(receive_packet(reply, seq) == MACH_PORT_NULL);
        }
    }
    release(reply);
    return NULL;
}

static void *receive_one(void *arg) {
    const Pair *pair = arg;
    Packet msg = {0};
    REQUIRE(!mach_msg(&msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), pair->port, TIMEOUT,
                      MACH_PORT_NULL));
    REQUIRE(msg.head.msgh_id == 1234 && msg.head.msgh_local_port == pair->port);
    REQUIRE(MACH_PORT_VALID(msg.head.msgh_remote_port) && (msg.seq == 42 || msg.seq == 43));
    send_packet(msg.head.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, MACH_PORT_NULL, msg.seq);
    return NULL;
}

static void *delayed_send(void *arg) {
    const Pair *pair = arg;
    usleep(10000);
    send_packet(pair->port, MACH_MSG_TYPE_COPY_SEND, MACH_PORT_NULL, 42);
    return NULL;
}

static void handoff(char *path) {
    int process = path != NULL;
    Pair pair = {.port = endpoint()};
    REQUIRE(!pipe(pair.request) && !pipe(pair.response));
    pid_t child = 0;
    pthread_t thread = NULL;
    if (process) {
        posix_spawnattr_t attr;
        REQUIRE(!posix_spawnattr_init(&attr));
        REQUIRE(!posix_spawnattr_setspecialport_np(&attr, pair.port, TASK_BOOTSTRAP_PORT));
        char from[16], to[16], repeat[16];
        snprintf(from, sizeof(from), "%d", pair.request[0]);
        snprintf(to, sizeof(to), "%d", pair.response[1]);
        snprintf(repeat, sizeof(repeat), "%d", iterations);
        int spare = -1;
        if (checking) {
            spare = fcntl(pair.request[1], F_DUPFD, 64);
            REQUIRE(spare >= 64 && !fcntl(spare, F_SETFD, FD_CLOEXEC));
        }
        char closed[16];
        snprintf(closed, sizeof(closed), "%d", spare);
        char *args[] = {path, "--client", from, to, repeat, closed, NULL};
        char *env[] = {NULL};
        posix_spawn_file_actions_t actions;
        REQUIRE(!posix_spawn_file_actions_init(&actions));
        REQUIRE(!posix_spawn_file_actions_addclose(&actions, pair.request[1]));
        REQUIRE(!posix_spawn_file_actions_addclose(&actions, pair.response[0]));
        REQUIRE(!posix_spawn(&child, path, &actions, &attr, args, env));
        posix_spawn_file_actions_destroy(&actions);
        posix_spawnattr_destroy(&attr);
        if (spare >= 0) REQUIRE(!close(spare));
        REQUIRE(!close(pair.request[0]) && !close(pair.response[1]));
        pair.request[0] = pair.response[1] = -1;
    } else REQUIRE(!pthread_create(&thread, NULL, client, &pair));
    for (int pipes = 0; pipes <= 1; ++pipes) {
        uint64_t times[BATCHES];
        uint32_t seq = 0;
        for (int batch = -1; batch < BATCHES; ++batch) {
            uint64_t start = now();
            for (int i = 0; i < iterations; ++i, ++seq) {
                if (pipes) {
                    uint32_t got;
                    REQUIRE(write(pair.request[1], &seq, sizeof(seq)) == sizeof(seq));
                    REQUIRE(read(pair.response[0], &got, sizeof(got)) == sizeof(got) && got == seq);
                } else {
                    mach_port_t right = receive_packet(pair.port, seq);
                    REQUIRE(MACH_PORT_VALID(right));
                    send_packet(right, MACH_MSG_TYPE_MOVE_SEND_ONCE, MACH_PORT_NULL, seq);
                }
            }
            if (batch >= 0) times[batch] = now() - start;
        }
        report(process ? (pipes ? "pipe.process" : "mach.process") : (pipes ? "pipe.thread" : "mach.thread"),
               times, iterations);
    }
    if (process) {
        if (checking) {
            for (uint32_t seq = 100; seq < 112; ++seq)
                REQUIRE(receive_packet(pair.port, seq) == MACH_PORT_NULL);
            REQUIRE(!pthread_create(&thread, NULL, receive_one, &pair));
            receive_one(&pair);
            REQUIRE(!pthread_join(thread, NULL));
        }
        int status;
        REQUIRE(waitpid(child, &status, 0) == child && status == 0);
        if (checking) {
            // A timed-out wait on the exported port must release its slot.
            // A subsequent local delivery must also end an external wait.
            Packet msg = {0};
            REQUIRE(mach_msg(&msg.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), pair.port,
                             2, MACH_PORT_NULL) == MACH_RCV_TIMED_OUT);
            REQUIRE(!pthread_create(&thread, NULL, delayed_send, &pair));
            REQUIRE(receive_packet(pair.port, 42) == MACH_PORT_NULL);
            REQUIRE(!pthread_join(thread, NULL));
        }
    } else REQUIRE(!pthread_join(thread, NULL));
    release(pair.port);
    for (int i = 0; i < 2; ++i) {
        if (pair.request[i] >= 0) close(pair.request[i]);
        if (pair.response[i] >= 0) close(pair.response[i]);
    }
}

int main(int argc, char **argv) {
    if (argc == 6 && !strcmp(argv[1], "--client")) {
        checking = atoi(argv[5]) >= 0;
        if (checking) REQUIRE(fcntl(atoi(argv[5]), F_GETFD) == -1 && errno == EBADF);
        Pair pair = {0};
        pair.request[0] = atoi(argv[2]);
        pair.request[1] = -1;
        pair.response[1] = atoi(argv[3]);
        iterations = atoi(argv[4]);
        REQUIRE(!task_get_special_port(mach_task_self(), TASK_BOOTSTRAP_PORT, &pair.port));
        client(&pair);
        return 0;
    }
    checking = argc == 2 && !strcmp(argv[1], "--check");
    if (checking) iterations = 2;
    int crowded = argc == 2 && !strcmp(argv[1], "--crowded");
    if (!crowded && (argc < 2 || strcmp(argv[1], "--local"))) {
        handoff(argv[0]);
        handoff(NULL);
    }
    mach_port_t first = endpoint();
    local("mach.local", first);
    mach_port_t ports[PORTS];
    for (int i = 0; i < PORTS; ++i) ports[i] = endpoint();
    if (crowded || checking) handoff(argv[0]);
    local("mach.first", first);
    local("mach.last", ports[PORTS - 1]);
    // A cached slot may have been recycled between two lookups.
    mach_port_name_t stale = ports[PORTS - 1];
    release(stale);
    ports[PORTS - 1] = endpoint();
    mach_port_type_t type;
    REQUIRE(mach_port_type(mach_task_self(), stale, &type) == KERN_INVALID_NAME);
    for (int i = PORTS - 1; i >= 0; --i) {
        REQUIRE(!mach_port_type(mach_task_self(), ports[i], &type));
        REQUIRE(type & MACH_PORT_TYPE_RECEIVE);
        release(ports[i]);
    }
    release(first);
    if (checking) puts("Mach messages, port reuse, spawn and pipe handoffs OK");
    return 0;
}
