// Descriptors carried over Binder while processes end. A client sends the context manager a
// transaction with a descriptor of a host file, over and over, and each is answered; beside them a
// third process makes orphans, whose ends the instance's broker takes in. Taking a file from a
// descriptor, installing one and letting go of one ask the broker, and the broker, as it takes in
// an end, waits for the Binder lock: a transaction that asked with the lock held would wait for
// the broker while the broker waited for it, and the instance would stop for good
// (runtime/refactor/43-android-devices.md, "在途文件与 broker"). Run inside the guest.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #x, errno); _exit(1); } } while (0)

enum { ROUNDS = 2000, CODE_FILE = 31 };

static int binder_open(void) {
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(mmap(NULL, 128 * 1024, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED);
    return fd;
}

static void binder_send(int fd, uint32_t command, const void *data, size_t size) {
    unsigned char buffer[sizeof(command) + sizeof(struct binder_transaction_data)];
    CHECK(size <= sizeof(buffer) - sizeof(command));
    memcpy(buffer, &command, sizeof(command));
    if (size) memcpy(buffer + sizeof(command), data, size);
    struct binder_write_read io = {.write_size = sizeof(command) + size, .write_buffer = (uintptr_t)buffer};
    CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0 && io.write_consumed == sizeof(command) + size);
}

static void binder_receive(int fd, uint32_t want, struct binder_transaction_data *transaction) {
    unsigned char buffer[256];
    for (;;) {
        struct binder_write_read io = {.read_size = sizeof(buffer), .read_buffer = (uintptr_t)buffer};
        CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0);
        for (size_t at = 0; at < io.read_consumed;) {
            uint32_t command;
            memcpy(&command, buffer + at, sizeof(command));
            at += sizeof(command);
            if (command == want) {
                CHECK(io.read_consumed - at >= sizeof(*transaction));
                memcpy(transaction, buffer + at, sizeof(*transaction));
                return;
            }
            CHECK(command == BR_NOOP || command == BR_TRANSACTION_COMPLETE || command == BR_SPAWN_LOOPER);
            at += (command >> 16) & 0x3fff;
        }
    }
}

// Sends descriptors of `path` to the context manager, one a transaction, and has each answered.
static void client(const char *path) {
    int fd = binder_open();
    for (int round = 0; round < ROUNDS; ++round) {
        int file = open(path, O_RDONLY | O_CLOEXEC);
        CHECK(file >= 0);
        const struct binder_fd_object object = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)file};
        const binder_size_t offset = 0;
        struct binder_transaction_data tx = {.code = CODE_FILE, .data_size = sizeof(object),
                                             .offsets_size = sizeof(offset),
                                             .data.ptr.buffer = (uintptr_t)&object,
                                             .data.ptr.offsets = (uintptr_t)&offset};
        binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
        CHECK(!close(file)); // the transaction holds the file
        binder_receive(fd, BR_REPLY, &tx);
        uint64_t size;
        CHECK(tx.data_size == sizeof(size));
        memcpy(&size, (const void *)(uintptr_t)tx.data.ptr.buffer, sizeof(size));
        struct stat status;
        CHECK(!stat(path, &status) && size == (uint64_t)status.st_size);
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    }
    _exit(0);
}

// Makes orphans until it is ended: each is the child of a process that ends before it does, so
// its own end is not its parent's to take in.
static void orphans(void) {
    CHECK(signal(SIGCHLD, SIG_DFL) != SIG_ERR); // it waits for the parents it makes
    for (;;) {
        pid_t parent = fork();
        CHECK(parent >= 0);
        if (!parent) {
            pid_t orphan = fork();
            if (!orphan) {
                usleep(200);
                _exit(0);
            }
            _exit(orphan < 0);
        }
        int status;
        CHECK(waitpid(parent, &status, 0) == parent && WIFEXITED(status) && !WEXITSTATUS(status));
    }
}

int main(int argc, char **argv) {
    CHECK(argc >= 1);
    // The orphans are this process's children once their parents end (it is the instance's
    // first): nobody waits for them.
    CHECK(signal(SIGCHLD, SIG_IGN) != SIG_ERR);
    int fd = binder_open();
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0);
    pid_t sender = fork();
    CHECK(sender >= 0);
    if (!sender) client(argv[0]);
    pid_t maker = fork();
    CHECK(maker >= 0);
    if (!maker) orphans();
    binder_send(fd, BC_ENTER_LOOPER, NULL, 0);
    for (int round = 0; round < ROUNDS; ++round) {
        struct binder_transaction_data tx;
        binder_receive(fd, BR_TRANSACTION, &tx);
        CHECK(tx.code == CODE_FILE && tx.sender_pid == sender && tx.data_size == sizeof(struct binder_fd_object));
        const struct binder_fd_object *object = (const void *)(uintptr_t)tx.data.ptr.buffer;
        CHECK(object->hdr.type == BINDER_TYPE_FD);
        int file = (int)object->fd;
        struct stat status;
        char magic[4];
        CHECK(fcntl(file, F_GETFD) == FD_CLOEXEC && !fstat(file, &status));
        CHECK(pread(file, magic, sizeof(magic), 0) == sizeof(magic) && !memcmp(magic, "\177ELF", sizeof(magic)));
        CHECK(!close(file));
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        const uint64_t size = (uint64_t)status.st_size;
        tx = (struct binder_transaction_data){.data_size = sizeof(size), .data.ptr.buffer = (uintptr_t)&size};
        binder_send(fd, BC_REPLY, &tx, sizeof(tx));
    }
    CHECK(!kill(maker, SIGKILL));
    puts("binder-fd-reap ok");
    return 0;
}
