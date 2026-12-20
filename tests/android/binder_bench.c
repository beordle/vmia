// Binder round trips between two processes: a client's BC_TRANSACTION to the context manager
// and the manager's BC_REPLY, each side one BINDER_WRITE_READ per step as libbinder does (the
// buffer's BC_FREE_BUFFER goes with the next command). Not a check: it prints the time per round
// trip, for comparing two builds (refactor/43-android-devices.md, "Binder 的待办队列").
//
//   vmia run --root / binder_bench [ROUND_TRIPS [BACKLOG]]
//
// BACKLOG one-way calls are first left unread in a third process, as a busy receiver leaves them.
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <linux/android/binder.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); _exit(1); } } while (0)

static int open_binder(void) {
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(mmap(NULL, 1024 * 1024, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED);
    return fd;
}

typedef struct {
    unsigned char bytes[512];
    size_t size;
} Commands;

static void put(Commands *out, uint32_t command, const void *data, size_t size) {
    memcpy(out->bytes + out->size, &command, sizeof(command));
    if (size) memcpy(out->bytes + out->size + sizeof(command), data, size);
    out->size += sizeof(command) + size;
}

// Writes the commands, then reads until `want`; returns its transaction data.
static struct binder_transaction_data exchange(int fd, Commands *out, uint32_t want) {
    unsigned char in[512];
    for (;;) {
        struct binder_write_read io = {.write_size = out->size, .write_buffer = (uintptr_t)out->bytes,
                                       .read_size = sizeof(in), .read_buffer = (uintptr_t)in};
        CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0);
        out->size = 0;
        for (size_t at = 0; at < io.read_consumed;) {
            uint32_t command;
            memcpy(&command, in + at, sizeof(command));
            at += sizeof(command);
            if (command == want) {
                struct binder_transaction_data tx;
                memcpy(&tx, in + at, sizeof(tx));
                return tx;
            }
            CHECK(command == BR_NOOP || command == BR_TRANSACTION_COMPLETE || command == BR_SPAWN_LOOPER);
            at += (command >> 16) & 0x3fff;
        }
    }
}

int main(int argc, char **argv) {
    long rounds = argc > 1 ? atol(argv[1]) : 20000, backlog = argc > 2 ? atol(argv[2]) : 0;
    int manager = open_binder();
    CHECK(ioctl(manager, BINDER_SET_CONTEXT_MGR, 0) == 0);
    int ready[2];
    CHECK(pipe(ready) == 0);
    pid_t idle = -1;
    if (backlog) {
        // A process that exports a node, takes calls to it and never reads them.
        int gate[2];
        CHECK(pipe(gate) == 0);
        idle = fork();
        CHECK(idle >= 0);
        if (!idle) {
            int fd = open_binder();
            const struct flat_binder_object object = {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x1000, .cookie = 0x1001};
            const binder_size_t offset = 0;
            struct binder_transaction_data tx = {.flags = TF_ONE_WAY, .data_size = sizeof(object),
                                                 .offsets_size = sizeof(offset), .data.ptr.buffer = (uintptr_t)&object,
                                                 .data.ptr.offsets = (uintptr_t)&offset};
            Commands out = {0};
            put(&out, BC_TRANSACTION, &tx, sizeof(tx));
            struct binder_write_read io = {.write_size = out.size, .write_buffer = (uintptr_t)out.bytes};
            CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0);
            char done;
            CHECK(read(gate[0], &done, 1) == 1);
            _exit(0);
        }
        Commands out = {0};
        put(&out, BC_ENTER_LOOPER, NULL, 0);
        struct binder_transaction_data tx = exchange(manager, &out, BR_TRANSACTION);
        const struct flat_binder_object *object = (const void *)(uintptr_t)tx.data.ptr.buffer;
        CHECK(object->hdr.type == BINDER_TYPE_HANDLE);
        uint32_t handle = object->handle;
        put(&out, BC_ACQUIRE, &handle, sizeof(handle));
        put(&out, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        for (long i = 0; i < backlog; ++i) {
            struct binder_transaction_data call = {.target.handle = handle, .flags = TF_ONE_WAY};
            put(&out, BC_TRANSACTION, &call, sizeof(call));
            if (out.size > sizeof(out.bytes) - 128 || i == backlog - 1) {
                struct binder_write_read io = {.write_size = out.size, .write_buffer = (uintptr_t)out.bytes};
                CHECK(ioctl(manager, BINDER_WRITE_READ, &io) == 0);
                out.size = 0;
            }
        }
        // Take the completions, so that the round trips start with empty todo lists.
        for (long completed = 0; completed < backlog;) {
            unsigned char in[512];
            struct binder_write_read io = {.read_size = sizeof(in), .read_buffer = (uintptr_t)in};
            CHECK(ioctl(manager, BINDER_WRITE_READ, &io) == 0);
            for (size_t at = 0; at < io.read_consumed;) {
                uint32_t command;
                memcpy(&command, in + at, sizeof(command));
                at += sizeof(command) + ((command >> 16) & 0x3fff);
                completed += command == BR_TRANSACTION_COMPLETE;
                CHECK(command == BR_NOOP || command == BR_TRANSACTION_COMPLETE || command == BR_SPAWN_LOOPER);
            }
        }
        close(gate[0]); // gate[1] stays open: the idle process waits until it is killed
    }
    pid_t client = fork();
    CHECK(client >= 0);
    if (!client) {
        int fd = open_binder();
        char go;
        CHECK(read(ready[0], &go, 1) == 1);
        Commands out = {0};
        struct timespec start, end;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (long i = 0; i < rounds; ++i) {
            uint64_t value = (uint64_t)i;
            struct binder_transaction_data call = {.code = 1, .data_size = sizeof(value), .data.ptr.buffer = (uintptr_t)&value};
            put(&out, BC_TRANSACTION, &call, sizeof(call));
            struct binder_transaction_data reply = exchange(fd, &out, BR_REPLY);
            CHECK(reply.data_size == sizeof(value));
            put(&out, BC_FREE_BUFFER, &reply.data.ptr.buffer, sizeof(reply.data.ptr.buffer));
        }
        clock_gettime(CLOCK_MONOTONIC, &end);
        double ns = (double)(end.tv_sec - start.tv_sec) * 1e9 + (double)(end.tv_nsec - start.tv_nsec);
        printf("binder round trip: %.0f ns (%ld rounds, backlog %ld)\n", ns / (double)rounds, rounds, backlog);
        _exit(0);
    }
    Commands out = {0};
    if (!backlog) put(&out, BC_ENTER_LOOPER, NULL, 0);
    CHECK(write(ready[1], "g", 1) == 1);
    for (long i = 0; i < rounds; ++i) {
        struct binder_transaction_data call = exchange(manager, &out, BR_TRANSACTION);
        uint64_t value;
        memcpy(&value, (const void *)(uintptr_t)call.data.ptr.buffer, sizeof(value));
        put(&out, BC_FREE_BUFFER, &call.data.ptr.buffer, sizeof(call.data.ptr.buffer));
        struct binder_transaction_data reply = {.data_size = sizeof(value), .data.ptr.buffer = (uintptr_t)&value};
        put(&out, BC_REPLY, &reply, sizeof(reply));
        if (i == rounds - 1) {
            struct binder_write_read io = {.write_size = out.size, .write_buffer = (uintptr_t)out.bytes};
            CHECK(ioctl(manager, BINDER_WRITE_READ, &io) == 0);
        }
    }
    int status;
    CHECK(waitpid(client, &status, 0) == client && status == 0);
    if (idle > 0) kill(idle, 9), waitpid(idle, &status, 0);
    return 0;
}
