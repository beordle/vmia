// Linux/Android device ABI smoke test. Run inside the guest and on Android kernels with ashmem.
#include <errno.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s (errno %d)\n", __LINE__, #x, errno); _exit(1); } } while (0)
#define ASHMEM_SET_NAME _IOW(0x77, 1, char[256])
#define ASHMEM_GET_NAME _IOR(0x77, 2, char[256])
#define ASHMEM_SET_SIZE _IOW(0x77, 3, size_t)
#define ASHMEM_GET_SIZE _IO(0x77, 4)
#define ASHMEM_SET_PROT_MASK _IOW(0x77, 5, unsigned long)
#define ASHMEM_PIN _IOW(0x77, 7, uint32_t[2])
#define ASHMEM_UNPIN _IOW(0x77, 8, uint32_t[2])
#define ASHMEM_GET_PIN_STATUS _IO(0x77, 9)
#define ASHMEM_PURGE_ALL_CACHES _IO(0x77, 10)

static void ashmem(void) {
    int fd = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    char name[256] = "vmia";
    CHECK(ioctl(fd, ASHMEM_SET_NAME, name) == 0);
    memset(name, 0xff, sizeof(name));
    CHECK(ioctl(fd, ASHMEM_GET_NAME, name) == 0 && !strcmp(name, "vmia"));
    CHECK(ioctl(fd, ASHMEM_SET_SIZE, 16384ul) == 0);
    CHECK(ioctl(fd, ASHMEM_GET_SIZE) == 16384);
    char *a = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(a != MAP_FAILED);
    uint32_t range[2] = {0, (uint32_t)sysconf(_SC_PAGESIZE)};
    CHECK(ioctl(fd, ASHMEM_GET_PIN_STATUS, range) == 1);
    a[0] = 'x';
    CHECK(ioctl(fd, ASHMEM_UNPIN, range) == 0);
    CHECK(ioctl(fd, ASHMEM_GET_PIN_STATUS, range) == 0);
    int purged = ioctl(fd, ASHMEM_PURGE_ALL_CACHES, 0);
    CHECK(purged >= 1 || (purged == -1 && errno == EPERM));
    CHECK(ioctl(fd, ASHMEM_PIN, range) == (purged >= 1));
    if (purged >= 1) CHECK(a[0] == 0);
    CHECK(ioctl(fd, ASHMEM_SET_SIZE, 32768ul) == -1 && errno == EINVAL);
    CHECK(ioctl(fd, ASHMEM_SET_PROT_MASK, (unsigned long)PROT_READ) == 0);
    char *b = mmap(NULL, 16384, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(b != MAP_FAILED);
    CHECK(mprotect(b, 16384, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(mmap(NULL, 16384, PROT_WRITE, MAP_SHARED, fd, 0) == MAP_FAILED);
    a[0] = 'a';
    CHECK(b[0] == 'a');
    CHECK(close(fd) == 0);
    CHECK(munmap(a, 16384) == 0 && munmap(b, 16384) == 0);
}

static void binder_exchange(int fd, const void *write, size_t size, void *read, size_t capacity,
                            size_t *read_size) {
    struct binder_write_read io = {.write_size = size, .write_buffer = (uintptr_t)write,
                                   .read_size = capacity, .read_buffer = (uintptr_t)read};
    CHECK(ioctl(fd, BINDER_WRITE_READ, &io) == 0 && io.write_consumed == size);
    if (read_size) *read_size = io.read_consumed;
}

static int binder_open(void) {
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    struct binder_version version = {0};
    CHECK(ioctl(fd, BINDER_VERSION, &version) == 0 && version.protocol_version == 8);
    CHECK(mmap(NULL, 128 * 1024, PROT_READ, MAP_PRIVATE, fd, 0) != MAP_FAILED);
    return fd;
}

static void binder_send(int fd, uint32_t command, const void *data, size_t size) {
    unsigned char buffer[sizeof(command) + sizeof(struct binder_transaction_data_sg)];
    CHECK(size <= sizeof(buffer) - sizeof(command));
    memcpy(buffer, &command, sizeof(command));
    if (size) memcpy(buffer + sizeof(command), data, size);
    binder_exchange(fd, buffer, sizeof(command) + size, NULL, 0, NULL);
}

static void binder_receive(int fd, uint32_t want, struct binder_transaction_data *transaction) {
    unsigned char buffer[256];
    for (;;) {
        size_t size = 0;
        binder_exchange(fd, NULL, 0, buffer, sizeof(buffer), &size);
        for (size_t at = 0; at < size;) {
            uint32_t command;
            memcpy(&command, buffer + at, sizeof(command));
            at += sizeof(command);
            if (command == want) {
                CHECK(size - at >= sizeof(*transaction));
                memcpy(transaction, buffer + at, sizeof(*transaction));
                return;
            }
            CHECK(command == BR_NOOP || command == BR_TRANSACTION_COMPLETE ||
                  command == BR_INCREFS || command == BR_ACQUIRE);
            at += (command >> 16) & 0x3fff;
        }
    }
}

typedef struct {
    char message[8];
    struct binder_fd_object fd;
} FileParcel;

typedef struct {
    binder_uintptr_t child;
    uint64_t marker;
} ParentBuffer;

static void send_nested(int fd) {
    const char child[] = "nested";
    const ParentBuffer parent = {.child = (uintptr_t)child, .marker = 0x98765432};
    const struct binder_buffer_object objects[] = {
        {.hdr.type = BINDER_TYPE_PTR, .buffer = (uintptr_t)&parent, .length = sizeof(parent)},
        {.hdr.type = BINDER_TYPE_PTR, .flags = BINDER_BUFFER_FLAG_HAS_PARENT, .buffer = (uintptr_t)child,
         .length = sizeof(child), .parent = 0, .parent_offset = offsetof(ParentBuffer, child)},
    };
    const binder_size_t offsets[] = {0, sizeof(objects[0])};
    struct binder_transaction_data_sg message = {
        .transaction_data = {.code = 18, .data_size = sizeof(objects), .offsets_size = sizeof(offsets),
                             .data.ptr.buffer = (uintptr_t)objects, .data.ptr.offsets = (uintptr_t)offsets},
        .buffers_size = sizeof(parent) + (sizeof(child) + 7) / 8 * 8,
    };
    binder_send(fd, BC_TRANSACTION_SG, &message, sizeof(message));
}

static void binder(void) {
    int fd = binder_open();
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0);
    int child = fork();
    CHECK(child >= 0);
    if (!child) {
        fd = binder_open();
        int shared = open("/dev/ashmem", O_RDWR | O_CLOEXEC);
        CHECK(shared >= 0 && ioctl(shared, ASHMEM_SET_SIZE, 16384ul) == 0);
        char *area = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
        CHECK(area != MAP_FAILED);
        strcpy(area, "via ashmem");
        const FileParcel parcel = {.message = "ping", .fd = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)shared}};
        const binder_size_t fd_offset = offsetof(FileParcel, fd);
        struct binder_transaction_data tx = {.code = 17, .data_size = sizeof(parcel),
                                              .offsets_size = sizeof(fd_offset),
                                              .data.ptr.buffer = (uintptr_t)&parcel,
                                              .data.ptr.offsets = (uintptr_t)&fd_offset};
        binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
        binder_receive(fd, BR_REPLY, &tx);
        CHECK(tx.data_size == sizeof("pong") && !strcmp((const char *)(uintptr_t)tx.data.ptr.buffer, "pong"));
        CHECK(!strcmp(area, "from server"));
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        send_nested(fd);
        binder_receive(fd, BR_REPLY, &tx);
        CHECK(tx.data_size == 0);
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        tx = (struct binder_transaction_data){.code = 19, .flags = TF_ACCEPT_FDS};
        binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
        binder_receive(fd, BR_REPLY, &tx);
        CHECK(tx.data_size == sizeof(struct binder_fd_object));
        const struct binder_fd_object *endpoint = (const void *)(uintptr_t)tx.data.ptr.buffer;
        CHECK(endpoint->hdr.type == BINDER_TYPE_FD && fcntl(endpoint->fd, F_GETFD) == FD_CLOEXEC);
        CHECK((fcntl(endpoint->fd, F_GETFL) & O_NONBLOCK) == O_NONBLOCK);
        char event[8];
        CHECK(read(endpoint->fd, event, sizeof(event)) == sizeof("vsync") && !strcmp(event, "vsync"));
        CHECK(!close(endpoint->fd));
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        _exit(0);
    }
    binder_send(fd, BC_ENTER_LOOPER, NULL, 0);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    CHECK(poll(&pfd, 1, 5000) == 1 && (pfd.revents & POLLIN));
    struct binder_transaction_data tx;
    binder_receive(fd, BR_TRANSACTION, &tx);
    const FileParcel *parcel = (const FileParcel *)(uintptr_t)tx.data.ptr.buffer;
    CHECK(tx.sender_pid == child && tx.code == 17 && tx.data_size == sizeof(*parcel) &&
          !strcmp(parcel->message, "ping") && parcel->fd.hdr.type == BINDER_TYPE_FD);
    int shared = (int)parcel->fd.fd;
    CHECK(fcntl(shared, F_GETFD) == FD_CLOEXEC);
    char *area = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_SHARED, shared, 0);
    CHECK(area != MAP_FAILED && !strcmp(area, "via ashmem"));
    strcpy(area, "from server");
    CHECK(close(shared) == 0);
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    const char message[] = "pong";
    tx = (struct binder_transaction_data){.data_size = sizeof(message), .data.ptr.buffer = (uintptr_t)message};
    binder_send(fd, BC_REPLY, &tx, sizeof(tx));
    CHECK(poll(&pfd, 1, 5000) == 1 && (pfd.revents & POLLIN));
    binder_receive(fd, BR_TRANSACTION, &tx);
    CHECK(tx.code == 18 && tx.sender_pid == child && tx.data_size == 2 * sizeof(struct binder_buffer_object));
    const struct binder_buffer_object *objects = (const void *)(uintptr_t)tx.data.ptr.buffer;
    CHECK(objects[0].hdr.type == BINDER_TYPE_PTR && objects[0].length == sizeof(ParentBuffer));
    CHECK(objects[1].hdr.type == BINDER_TYPE_PTR && objects[1].length == sizeof("nested"));
    const ParentBuffer *parent = (const void *)(uintptr_t)objects[0].buffer;
    CHECK(parent->marker == 0x98765432 && parent->child == objects[1].buffer);
    CHECK(!strcmp((const char *)(uintptr_t)parent->child, "nested"));
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    tx = (struct binder_transaction_data){0};
    binder_send(fd, BC_REPLY, &tx, sizeof(tx));
    CHECK(poll(&pfd, 1, 5000) == 1 && (pfd.revents & POLLIN));
    binder_receive(fd, BR_TRANSACTION, &tx);
    CHECK(tx.code == 19 && !tx.data_size);
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    int tube[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, tube));
    CHECK(write(tube[1], "vsync", sizeof("vsync")) == sizeof("vsync"));
    const struct binder_fd_object endpoint = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)tube[0]};
    const binder_size_t endpoint_offset = 0;
    tx = (struct binder_transaction_data){.data_size = sizeof(endpoint), .offsets_size = sizeof(endpoint_offset),
                                          .data.ptr.buffer = (uintptr_t)&endpoint,
                                          .data.ptr.offsets = (uintptr_t)&endpoint_offset};
    binder_send(fd, BC_REPLY, &tx, sizeof(tx));
    CHECK(!close(tube[0]) && !close(tube[1]));
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    close(fd);
}

int main(void) {
    ashmem();
    binder();
    puts("android devices: ashmem and binder round trip passed");
    return 0;
}
