// A busy hwbinder recipient must not consume the transaction capacity of /dev/binder.
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)

static int endpoint(const char *path) {
    int fd = open(path, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(mmap(NULL, 128 * 1024, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED);
    return fd;
}

static void send_transaction(int fd, uint32_t command, uint32_t code, uint32_t flags) {
    unsigned char bytes[sizeof(command) + sizeof(struct binder_transaction_data)];
    struct binder_transaction_data data = {.code = code, .flags = flags};
    memcpy(bytes, &command, sizeof(command));
    memcpy(bytes + sizeof(command), &data, sizeof(data));
    struct binder_write_read io = {.write_size = sizeof(bytes), .write_buffer = (uintptr_t)bytes};
    CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0 && io.write_consumed == sizeof(bytes));
}

static void enter_looper(int fd) {
    uint32_t command = BC_ENTER_LOOPER;
    struct binder_write_read io = {.write_size = sizeof(command), .write_buffer = (uintptr_t)&command};
    CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0 && io.write_consumed == sizeof(command));
}

static uint32_t receive_transaction(int fd) {
    unsigned char bytes[256] = {0};
    for (int attempt = 0; attempt < 8; ++attempt) {
        struct binder_write_read io = {.read_size = sizeof(bytes), .read_buffer = (uintptr_t)bytes};
        CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0);
        for (size_t at = 0; at + sizeof(uint32_t) <= io.read_consumed;) {
            uint32_t command;
            memcpy(&command, bytes + at, sizeof(command));
            at += sizeof(command);
            if (command == BR_TRANSACTION || command == BR_REPLY || command == BR_FAILED_REPLY) return command;
            CHECK(command == BR_NOOP || command == BR_TRANSACTION_COMPLETE);
        }
    }
    return 0;
}

int main(void) {
    int busy = endpoint("/dev/hwbinder");
    CHECK(ioctl(busy, BINDER_SET_CONTEXT_MGR, 0) == 0);
    int flood = endpoint("/dev/hwbinder");
    for (int i = 0; i < 700; ++i) send_transaction(flood, BC_TRANSACTION, 3, TF_ONE_WAY);

    int manager = endpoint("/dev/binder");
    CHECK(ioctl(manager, BINDER_SET_CONTEXT_MGR, 0) == 0);
    enter_looper(manager);
    int client = endpoint("/dev/binder");
    alarm(5);
    send_transaction(client, BC_TRANSACTION, 19, 0);
    CHECK(receive_transaction(manager) == BR_TRANSACTION);
    send_transaction(manager, BC_REPLY, 0, 0);
    CHECK(receive_transaction(client) == BR_REPLY);

    send_transaction(client, BC_TRANSACTION, 20, 0);
    CHECK(receive_transaction(manager) == BR_TRANSACTION);
    struct binder_transaction_data invalid = {.data_size = 256 * 1024 + 8};
    uint32_t reply = BC_REPLY;
    unsigned char bytes[sizeof(reply) + sizeof(invalid)];
    memcpy(bytes, &reply, sizeof(reply));
    memcpy(bytes + sizeof(reply), &invalid, sizeof(invalid));
    struct binder_write_read io = {.write_size = sizeof(bytes), .write_buffer = (uintptr_t)bytes};
    CHECK(ioctl(manager, BINDER_WRITE_READ, &io) == 0 && io.write_consumed == sizeof(bytes));
    CHECK(receive_transaction(client) == BR_FAILED_REPLY);
    alarm(0);
    CHECK(close(client) == 0 && close(manager) == 0 && close(flood) == 0 && close(busy) == 0);
    int stats = open("/proc/binder/stats", O_RDONLY);
    CHECK(stats >= 0);
    char text[1024] = {0};
    CHECK(read(stats, text, sizeof(text) - 1) > 0);
    CHECK(strstr(text, " tx=0/") && strstr(text, "reserved:0 async_bytes:0 payload_blocks:0/"));
    CHECK(close(stats) == 0);
    puts("Binder recipient isolation passed");
    return 0;
}
