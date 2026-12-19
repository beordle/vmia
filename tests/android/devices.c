// Linux/Android device ABI smoke test. Run inside the guest and on Android kernels with ashmem.
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <linux/android/binder.h>
#include <netinet/in.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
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
            if (command != BR_NOOP && command != BR_TRANSACTION_COMPLETE &&
                command != BR_INCREFS && command != BR_ACQUIRE)
                fprintf(stderr, "Unexpected Binder command %#x while waiting for %#x (noop %#x)\n", command, want, BR_NOOP);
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

typedef struct { uint32_t count; int32_t fd; } FdArrayPayload;
typedef struct {
    struct binder_buffer_object buffer;
    struct binder_fd_array_object array;
} FdArrayObjects;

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

static void send_fd_array(int fd, int shared) {
    FdArrayPayload payload = {.count = 1, .fd = shared};
    FdArrayObjects objects = {
        .buffer = {.hdr.type = BINDER_TYPE_PTR, .buffer = (uintptr_t)&payload, .length = sizeof(payload)},
        .array = {.hdr.type = BINDER_TYPE_FDA, .num_fds = 1, .parent = 0,
                  .parent_offset = offsetof(FdArrayPayload, fd)},
    };
    const binder_size_t offsets[] = {0, offsetof(FdArrayObjects, array)};
    struct binder_transaction_data_sg message = {
        .transaction_data = {.code = 20, .data_size = sizeof(objects), .offsets_size = sizeof(offsets),
                             .data.ptr.buffer = (uintptr_t)&objects, .data.ptr.offsets = (uintptr_t)offsets},
        .buffers_size = sizeof(payload),
    };
    binder_send(fd, BC_TRANSACTION_SG, &message, sizeof(message));
}

static void binder(int delay_reply) {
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
        send_fd_array(fd, shared);
        binder_receive(fd, BR_REPLY, &tx);
        CHECK(tx.data_size == 0);
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        int stream[2];
        CHECK(!pipe(stream));
        const struct binder_fd_object output = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)stream[1]};
        const binder_size_t output_offset = 0;
        tx = (struct binder_transaction_data){.code = 21, .data_size = sizeof(output),
                                              .offsets_size = sizeof(output_offset),
                                              .data.ptr.buffer = (uintptr_t)&output,
                                              .data.ptr.offsets = (uintptr_t)&output_offset};
        binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
        CHECK(!close(stream[1])); // the queued transaction now owns this pipe end
        binder_receive(fd, BR_REPLY, &tx);
        char text[5];
        CHECK(read(stream[0], text, sizeof(text)) == sizeof(text) && !memcmp(text, "pipe", sizeof(text)));
        CHECK(!close(stream[0]));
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
    if (delay_reply) {
        // The server has freed the request buffer but still owes the client a reply.
        puts("reply pending");
        fflush(stdout);
        sleep(2);
    }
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
    binder_receive(fd, BR_TRANSACTION, &tx);
    CHECK(tx.code == 20 && tx.data_size == sizeof(struct binder_buffer_object) +
          sizeof(struct binder_fd_array_object));
    const struct binder_buffer_object *array_parent = (const void *)(uintptr_t)tx.data.ptr.buffer;
    const struct binder_fd_array_object *array = (const void *)(array_parent + 1);
    CHECK(array_parent->hdr.type == BINDER_TYPE_PTR && array->hdr.type == BINDER_TYPE_FDA &&
          array->num_fds == 1 && array->parent == 0);
    const FdArrayPayload *array_payload = (const void *)(uintptr_t)array_parent->buffer;
    CHECK(array_payload->count == 1 && fcntl(array_payload->fd, F_GETFD) == FD_CLOEXEC);
    char *array_area = mmap(NULL, 16384, PROT_READ, MAP_SHARED, array_payload->fd, 0);
    CHECK(array_area != MAP_FAILED && !strcmp(array_area, "from server"));
    CHECK(!munmap(array_area, 16384) && !close(array_payload->fd));
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    tx = (struct binder_transaction_data){0};
    binder_send(fd, BC_REPLY, &tx, sizeof(tx));
    binder_receive(fd, BR_TRANSACTION, &tx);
    CHECK(tx.code == 21 && tx.data_size == sizeof(struct binder_fd_object));
    const struct binder_fd_object *output = (const void *)(uintptr_t)tx.data.ptr.buffer;
    CHECK(output->hdr.type == BINDER_TYPE_FD && fcntl(output->fd, F_GETFD) == FD_CLOEXEC);
    CHECK(write(output->fd, "pipe", sizeof("pipe")) == sizeof("pipe"));
    CHECK(!close(output->fd));
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    tx = (struct binder_transaction_data){0};
    binder_send(fd, BC_REPLY, &tx, sizeof(tx));
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    close(fd);
}

// Files of every kind travel in a transaction, as in SCM_RIGHTS: a device the instance makes
// (/dev/null), an eventfd and a host UDP socket. The receiver's descriptors are of the same open
// files: the eventfd's count and the socket's queue are the sender's too.
typedef struct {
    struct binder_fd_object null, event, inet;
} KindsParcel;

static void binder_file_kinds(void) {
    int fd = binder_open();
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        fd = binder_open();
        int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
        int event = eventfd(5, EFD_CLOEXEC);
        int inet = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        CHECK(null >= 0 && event >= 0 && inet >= 0);
        struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        CHECK(!bind(inet, (struct sockaddr *)&address, sizeof(address)));
        const KindsParcel parcel = {
            .null = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)null},
            .event = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)event},
            .inet = {.hdr.type = BINDER_TYPE_FD, .fd = (uint32_t)inet},
        };
        const binder_size_t offsets[] = {offsetof(KindsParcel, null), offsetof(KindsParcel, event),
                                         offsetof(KindsParcel, inet)};
        struct binder_transaction_data tx = {.code = 22, .data_size = sizeof(parcel), .offsets_size = sizeof(offsets),
                                              .data.ptr.buffer = (uintptr_t)&parcel,
                                              .data.ptr.offsets = (uintptr_t)offsets};
        binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
        binder_receive(fd, BR_REPLY, &tx);
        CHECK(tx.data_size == 0);
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        uint64_t value;
        CHECK(read(event, &value, sizeof(value)) == sizeof(value) && value == 7);
        struct pollfd ready = {.fd = inet, .events = POLLIN};
        char byte;
        CHECK(poll(&ready, 1, 5000) == 1 && recv(inet, &byte, 1, 0) == 1 && byte == 'u');
        _exit(0);
    }
    binder_send(fd, BC_ENTER_LOOPER, NULL, 0);
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    CHECK(poll(&pfd, 1, 5000) == 1 && (pfd.revents & POLLIN));
    struct binder_transaction_data tx;
    binder_receive(fd, BR_TRANSACTION, &tx);
    CHECK(tx.code == 22 && tx.sender_pid == child && tx.data_size == sizeof(KindsParcel));
    const KindsParcel *parcel = (const void *)(uintptr_t)tx.data.ptr.buffer;
    CHECK(parcel->null.hdr.type == BINDER_TYPE_FD && parcel->event.hdr.type == BINDER_TYPE_FD &&
          parcel->inet.hdr.type == BINDER_TYPE_FD);
    int null = (int)parcel->null.fd, event = (int)parcel->event.fd, inet = (int)parcel->inet.fd;
    CHECK(fcntl(null, F_GETFD) == FD_CLOEXEC && fcntl(event, F_GETFD) == FD_CLOEXEC &&
          fcntl(inet, F_GETFD) == FD_CLOEXEC);
    struct stat status;
    CHECK(!fstat(null, &status) && S_ISCHR(status.st_mode) && status.st_rdev == makedev(1, 3));
    CHECK((fcntl(null, F_GETFL) & O_ACCMODE) == O_WRONLY && write(null, "gone", 4) == 4);
    uint64_t value;
    CHECK(read(event, &value, sizeof(value)) == sizeof(value) && value == 5);
    value = 7;
    CHECK(write(event, &value, sizeof(value)) == sizeof(value));
    struct sockaddr_in address;
    socklen_t length = sizeof(address);
    CHECK(!getsockname(inet, (struct sockaddr *)&address, &length) && address.sin_family == AF_INET &&
          address.sin_port != 0 && address.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(sendto(inet, "u", 1, 0, (struct sockaddr *)&address, length) == 1);
    CHECK(!close(null) && !close(event) && !close(inet));
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    tx = (struct binder_transaction_data){0};
    binder_send(fd, BC_REPLY, &tx, sizeof(tx));
    int child_status;
    CHECK(waitpid(child, &child_status, 0) == child && child_status == 0);
    close(fd);
}

typedef struct {
    unsigned char bytes[256];
    size_t at, size;
} BinderReplies;

static void expect_binder_command(int fd, BinderReplies *replies, uint32_t expected, void *payload, size_t size) {
    for (;;) {
        if (replies->at == replies->size) {
            replies->at = 0;
            binder_exchange(fd, NULL, 0, replies->bytes, sizeof(replies->bytes), &replies->size);
            CHECK(replies->size);
        }
        uint32_t command;
        CHECK(replies->size - replies->at >= sizeof(command));
        memcpy(&command, replies->bytes + replies->at, sizeof(command));
        replies->at += sizeof(command);
        size_t bytes = (command >> 16) & 0x3fff;
        CHECK(bytes <= replies->size - replies->at);
        if (command == BR_NOOP) continue;
        if (command != expected || bytes != size)
            fprintf(stderr, "Binder reply %#x (%zu bytes), expected %#x (%zu bytes)\n",
                    command, bytes, expected, size);
        CHECK(command == expected && bytes == size);
        if (size) memcpy(payload, replies->bytes + replies->at, size);
        replies->at += size;
        return;
    }
}

static void send_local_objects(int fd, binder_uintptr_t pointer, binder_uintptr_t cookie, int fail) {
    const struct flat_binder_object objects[] = {
        {.hdr.type = BINDER_TYPE_BINDER, .binder = pointer, .cookie = cookie},
        {.hdr.type = BINDER_TYPE_BINDER, .binder = pointer, .cookie = cookie},
    };
    const binder_size_t offsets[] = {0, fail ? UINT64_C(0x10000004c) : sizeof(objects[0])};
    struct binder_transaction_data tx = {.code = 7, .data_size = sizeof(objects),
                                         .offsets_size = sizeof(offsets), .data.ptr.buffer = (uintptr_t)objects,
                                         .data.ptr.offsets = (uintptr_t)offsets};
    binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
}

static void expect_node_notice(int fd, BinderReplies *replies, uint32_t command, uint32_t ack,
                               binder_uintptr_t pointer, binder_uintptr_t cookie) {
    struct binder_ptr_cookie value;
    expect_binder_command(fd, replies, command, &value, sizeof(value));
    CHECK(value.ptr == pointer && value.cookie == cookie);
    if (ack) binder_send(fd, ack, &value, sizeof(value));
}

static void binder_refs(void) {
    const binder_uintptr_t pointer = 0x12345000, cookie = 0x12346000;
    int ready[2], acquired[2], released[2];
    CHECK(!pipe(ready) && !pipe(acquired) && !pipe(released));
    int endpoint = binder_open();
    CHECK(ioctl(endpoint, BINDER_SET_CONTEXT_MGR, 0) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int fd = binder_open();
        BinderReplies replies = {0};
        struct binder_transaction_data tx;
        char phase;

        // The first object is a valid export. Failure on the second must undo
        // its ref and leave no delayed refcount notification for its cookie.
        send_local_objects(fd, pointer, cookie - 1, 1);
        expect_binder_command(fd, &replies, BR_FAILED_REPLY, NULL, 0);

        // Reuse the address with a new cookie immediately. Both instances of
        // this node in the received buffer share one owner notification.
        send_local_objects(fd, pointer, cookie, 0);
        expect_node_notice(fd, &replies, BR_INCREFS, BC_INCREFS_DONE, pointer, cookie);
        expect_node_notice(fd, &replies, BR_ACQUIRE, BC_ACQUIRE_DONE, pointer, cookie);
        CHECK(write(acquired[1], "a", 1) == 1);
        expect_binder_command(fd, &replies, BR_TRANSACTION_COMPLETE, NULL, 0);
        expect_binder_command(fd, &replies, BR_REPLY, &tx, sizeof(tx));
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));

        binder_send(fd, BC_ENTER_LOOPER, NULL, 0);
        CHECK(read(ready[0], &phase, 1) == 1 && phase == 's');
        expect_node_notice(fd, &replies, BR_RELEASE, 0, pointer, cookie);
        CHECK(write(released[1], "r", 1) == 1);
        CHECK(read(ready[0], &phase, 1) == 1 && phase == 'w');
        expect_node_notice(fd, &replies, BR_DECREFS, 0, pointer, cookie);

        send_local_objects(fd, pointer, cookie + 1, 0);
        expect_node_notice(fd, &replies, BR_INCREFS, BC_INCREFS_DONE, pointer, cookie + 1);
        expect_node_notice(fd, &replies, BR_ACQUIRE, BC_ACQUIRE_DONE, pointer, cookie + 1);
        expect_binder_command(fd, &replies, BR_TRANSACTION_COMPLETE, NULL, 0);
        expect_binder_command(fd, &replies, BR_REPLY, &tx, sizeof(tx));
        binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
        _exit(0);
    }

    binder_send(endpoint, BC_ENTER_LOOPER, NULL, 0);
    struct binder_transaction_data tx;
    binder_receive(endpoint, BR_TRANSACTION, &tx);
    const struct flat_binder_object *objects = (const void *)(uintptr_t)tx.data.ptr.buffer;
    CHECK(tx.data_size == 2 * sizeof(*objects) && tx.offsets_size == 2 * sizeof(binder_size_t));
    CHECK(objects[0].hdr.type == BINDER_TYPE_HANDLE && objects[1].hdr.type == BINDER_TYPE_HANDLE);
    uint32_t handle = objects[0].handle;
    CHECK(handle && handle == objects[1].handle);
    binder_send(endpoint, BC_INCREFS, &handle, sizeof(handle));
    binder_send(endpoint, BC_ACQUIRE, &handle, sizeof(handle));
    binder_send(endpoint, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    tx = (struct binder_transaction_data){0};
    binder_send(endpoint, BC_REPLY, &tx, sizeof(tx));

    // Keep the strong ref until the exporter has observed and acknowledged
    // BR_ACQUIRE. Linux may coalesce an undelivered acquire with a release.
    char phase;
    CHECK(read(acquired[0], &phase, 1) == 1 && phase == 'a');
    binder_send(endpoint, BC_RELEASE, &handle, sizeof(handle));
    CHECK(write(ready[1], "s", 1) == 1);
    CHECK(read(released[0], &phase, 1) == 1 && phase == 'r');
    binder_send(endpoint, BC_DECREFS, &handle, sizeof(handle));
    CHECK(write(ready[1], "w", 1) == 1);

    binder_receive(endpoint, BR_TRANSACTION, &tx);
    binder_uintptr_t last = tx.data.ptr.buffer;
    tx = (struct binder_transaction_data){0};
    binder_send(endpoint, BC_REPLY, &tx, sizeof(tx));
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    binder_send(endpoint, BC_FREE_BUFFER, &last, sizeof(last));
    CHECK(!close(endpoint) && !close(ready[0]) && !close(ready[1]) &&
          !close(acquired[0]) && !close(acquired[1]) &&
          !close(released[0]) && !close(released[1]));
}


static void binder_capacity(void) {
    int fd = binder_open();
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0);
    binder_send(fd, BC_ENTER_LOOPER, NULL, 0);
    static unsigned char bytes[128 * 1024 + 8];
    struct binder_transaction_data tx = {.data_size = sizeof(bytes), .data.ptr.buffer = (uintptr_t)bytes};
    BinderReplies replies = {0};
    binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
    expect_binder_command(fd, &replies, BR_FAILED_REPLY, NULL, 0);
    tx.flags = TF_ONE_WAY;
    tx.data_size = 64 * 1024;
    binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
    expect_binder_command(fd, &replies, BR_FAILED_REPLY, NULL, 0);
    // Rejected submissions must leave the receiver's budget available.
    tx.data_size = 64 * 1024 - 104;
    binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
    binder_receive(fd, BR_TRANSACTION, &tx);
    CHECK(tx.data_size == 64 * 1024 - 104);
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    CHECK(!close(fd));
}

static void binder_thread_order(void) {
    int fd = binder_open();
    CHECK(ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) == 0);
    uint32_t max_threads = 1;
    CHECK(ioctl(fd, BINDER_SET_MAX_THREADS, &max_threads) == 0);
    binder_send(fd, BC_ENTER_LOOPER, NULL, 0);
    struct binder_transaction_data tx = {.flags = TF_ONE_WAY};
    binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
    binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));

    // Both completions are on this thread's todo list. The older incoming
    // transaction is process work and cannot jump ahead of either one.
    unsigned char buffer[256];
    size_t size = 0, at = 0;
    binder_exchange(fd, NULL, 0, buffer, sizeof(buffer), &size);
    uint32_t command;
    CHECK(size >= sizeof(command));
    memcpy(&command, buffer + at, sizeof(command));
    CHECK(command == BR_SPAWN_LOOPER);
    at += sizeof(command);
    for (int i = 0; i < 2; ++i) {
        CHECK(size - at >= sizeof(command));
        memcpy(&command, buffer + at, sizeof(command));
        CHECK(command == BR_TRANSACTION_COMPLETE);
        at += sizeof(command);
    }
    // Even with room left, a read that started with thread work cannot
    // append an unrelated process call to the completion batch.
    CHECK(at == size);
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    CHECK(poll(&ready, 1, 0) == 1 && (ready.revents & POLLIN));
    binder_receive(fd, BR_TRANSACTION, &tx);
    // The next one-way call becomes readable when the first buffer is freed.
    CHECK(poll(&ready, 1, 0) == 0);
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    CHECK(poll(&ready, 1, 0) == 1 && (ready.revents & POLLIN));
    binder_receive(fd, BR_TRANSACTION, &tx);
    binder_send(fd, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    CHECK(close(fd) == 0);
}

// The next command but BR_NOOP, BR_SPAWN_LOOPER and node notices; it acknowledges the notices.
static uint32_t next_command(int fd, BinderReplies *replies, void *payload, size_t capacity) {
    for (;;) {
        if (replies->at == replies->size) {
            replies->at = 0;
            binder_exchange(fd, NULL, 0, replies->bytes, sizeof(replies->bytes), &replies->size);
            CHECK(replies->size);
        }
        uint32_t command;
        CHECK(replies->size - replies->at >= sizeof(command));
        memcpy(&command, replies->bytes + replies->at, sizeof(command));
        replies->at += sizeof(command);
        size_t bytes = (command >> 16) & 0x3fff;
        CHECK(bytes <= replies->size - replies->at);
        const unsigned char *data = replies->bytes + replies->at;
        replies->at += bytes;
        if (command == BR_NOOP || command == BR_SPAWN_LOOPER || command == BR_RELEASE || command == BR_DECREFS)
            continue;
        if (command == BR_INCREFS || command == BR_ACQUIRE) {
            binder_send(fd, command == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE, data, bytes);
            continue;
        }
        CHECK(bytes <= capacity);
        if (bytes) memcpy(payload, data, bytes);
        return command;
    }
}

static struct binder_transaction_data expect_call(int fd, BinderReplies *replies, uint32_t command, uint32_t code) {
    struct binder_transaction_data tx = {0};
    uint32_t got = next_command(fd, replies, &tx, sizeof(tx));
    if (got != command || (command == BR_TRANSACTION && tx.code != code))
        fprintf(stderr, "Binder command %#x code %u, expected %#x code %u\n", got, tx.code, command, code);
    CHECK(got == command && (command != BR_TRANSACTION || tx.code == code));
    return tx;
}

static void expect_complete(int fd, BinderReplies *replies) {
    CHECK(next_command(fd, replies, NULL, 0) == BR_TRANSACTION_COMPLETE);
}

static void free_call(int fd, const struct binder_transaction_data *tx) {
    binder_send(fd, BC_FREE_BUFFER, &tx->data.ptr.buffer, sizeof(tx->data.ptr.buffer));
}

static void send_call(int fd, uint32_t command, uint32_t handle, uint32_t code, uint32_t flags,
                      const void *objects, size_t size, const binder_size_t *offsets, size_t count) {
    struct binder_transaction_data tx = {
        .target.handle = handle, .code = code, .flags = flags, .data_size = size,
        .offsets_size = count * sizeof(*offsets), .data.ptr.buffer = (uintptr_t)objects,
        .data.ptr.offsets = (uintptr_t)offsets,
    };
    binder_send(fd, command, &tx, sizeof(tx));
}

// One-way calls to a node run one at a time: the next waits in the node's queue until the buffer
// of the one before is freed, and then goes to the end of the process's todo (binder_free_buf), so
// the order the buffers are freed in is the order the waiting calls come in.
static void binder_async_order(void) {
    int go[2];
    CHECK(pipe(go) == 0);
    int manager = binder_open();
    CHECK(ioctl(manager, BINDER_SET_CONTEXT_MGR, 0) == 0);
    binder_send(manager, BC_ENTER_LOOPER, NULL, 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int fd = binder_open();
        BinderReplies replies = {0};
        const struct flat_binder_object objects[] = {
            {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x51000, .cookie = 0x51001},
            {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x52000, .cookie = 0x52001},
        };
        const binder_size_t offsets[] = {0, sizeof(objects[0])};
        send_call(fd, BC_TRANSACTION, 0, 1, 0, objects, sizeof(objects), offsets, 2);
        expect_complete(fd, &replies);
        struct binder_transaction_data tx = expect_call(fd, &replies, BR_REPLY, 0);
        free_call(fd, &tx);
        binder_send(fd, BC_ENTER_LOOPER, NULL, 0);
        char phase;
        CHECK(read(go[0], &phase, 1) == 1 && phase == 'g');
        struct binder_transaction_data a1 = expect_call(fd, &replies, BR_TRANSACTION, 11);
        CHECK(a1.target.ptr == 0x51000 && a1.cookie == 0x51001 && (a1.flags & TF_ONE_WAY));
        // The second call to the first node waits for the first's buffer; the second node's runs.
        struct binder_transaction_data b1 = expect_call(fd, &replies, BR_TRANSACTION, 21);
        CHECK(b1.target.ptr == 0x52000 && b1.cookie == 0x52001);
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        CHECK(replies.at == replies.size && poll(&ready, 1, 0) == 0);
        free_call(fd, &b1);
        free_call(fd, &a1);
        struct binder_transaction_data b2 = expect_call(fd, &replies, BR_TRANSACTION, 22);
        struct binder_transaction_data a2 = expect_call(fd, &replies, BR_TRANSACTION, 12);
        CHECK(b2.target.ptr == 0x52000 && a2.target.ptr == 0x51000);
        free_call(fd, &b2);
        free_call(fd, &a2);
        _exit(0);
    }
    BinderReplies replies = {0};
    struct binder_transaction_data tx = expect_call(manager, &replies, BR_TRANSACTION, 1);
    const struct flat_binder_object *objects = (const void *)(uintptr_t)tx.data.ptr.buffer;
    CHECK(objects[0].hdr.type == BINDER_TYPE_HANDLE && objects[1].hdr.type == BINDER_TYPE_HANDLE);
    uint32_t first = objects[0].handle, second = objects[1].handle;
    send_call(manager, BC_REPLY, 0, 0, 0, NULL, 0, NULL, 0);
    send_call(manager, BC_TRANSACTION, first, 11, TF_ONE_WAY, NULL, 0, NULL, 0);
    send_call(manager, BC_TRANSACTION, first, 12, TF_ONE_WAY, NULL, 0, NULL, 0);
    send_call(manager, BC_TRANSACTION, second, 21, TF_ONE_WAY, NULL, 0, NULL, 0);
    send_call(manager, BC_TRANSACTION, second, 22, TF_ONE_WAY, NULL, 0, NULL, 0);
    CHECK(write(go[1], "g", 1) == 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    free_call(manager, &tx); // its handles held the nodes until now
    CHECK(close(manager) == 0 && close(go[0]) == 0 && close(go[1]) == 0);
}

// A synchronous call back to a caller goes to the calling thread, ahead of older process work,
// and a thread waiting for a reply takes no process work; replies unwind the transaction stacks
// of both threads, the newest request first.
static void binder_nested_order(void) {
    int manager = binder_open();
    CHECK(ioctl(manager, BINDER_SET_CONTEXT_MGR, 0) == 0);
    binder_send(manager, BC_ENTER_LOOPER, NULL, 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int fd = binder_open();
        BinderReplies replies = {0};
        binder_send(fd, BC_ENTER_LOOPER, NULL, 0); // a looper, which a waiting caller is not
        const struct flat_binder_object object = {.hdr.type = BINDER_TYPE_BINDER, .binder = 0x61000, .cookie = 0x61001};
        const binder_size_t offset = 0;
        send_call(fd, BC_TRANSACTION, 0, 1, 0, &object, sizeof(object), &offset, 1);   // T1
        expect_complete(fd, &replies);
        // The manager queued a one-way call (9) to this process, then called back (2): the
        // callback is this thread's work; the one-way call waits until T1 is answered.
        struct binder_transaction_data t2 = expect_call(fd, &replies, BR_TRANSACTION, 2);
        CHECK(t2.target.ptr == 0x61000 && t2.cookie == 0x61001 && !(t2.flags & TF_ONE_WAY));
        send_call(fd, BC_TRANSACTION, 0, 3, 0, NULL, 0, NULL, 0);                          // T3
        expect_complete(fd, &replies);
        struct binder_transaction_data reply = expect_call(fd, &replies, BR_REPLY, 0);
        CHECK(reply.data_size == sizeof(uint32_t) && *(const uint32_t *)(uintptr_t)reply.data.ptr.buffer == 3);
        free_call(fd, &reply);
        free_call(fd, &t2);
        const uint32_t answer2 = 2;
        send_call(fd, BC_REPLY, 0, 0, 0, &answer2, sizeof(answer2), NULL, 0);
        expect_complete(fd, &replies);
        reply = expect_call(fd, &replies, BR_REPLY, 0);
        CHECK(reply.data_size == sizeof(uint32_t) && *(const uint32_t *)(uintptr_t)reply.data.ptr.buffer == 1);
        free_call(fd, &reply);
        struct binder_transaction_data oneway = expect_call(fd, &replies, BR_TRANSACTION, 9);
        CHECK(oneway.flags & TF_ONE_WAY);
        free_call(fd, &oneway);
        _exit(0);
    }
    BinderReplies replies = {0};
    struct binder_transaction_data t1 = expect_call(manager, &replies, BR_TRANSACTION, 1);
    const struct flat_binder_object *object = (const void *)(uintptr_t)t1.data.ptr.buffer;
    CHECK(object->hdr.type == BINDER_TYPE_HANDLE);
    uint32_t handle = object->handle;
    send_call(manager, BC_TRANSACTION, handle, 9, TF_ONE_WAY, NULL, 0, NULL, 0);
    send_call(manager, BC_TRANSACTION, handle, 2, 0, NULL, 0, NULL, 0);                  // T2
    expect_complete(manager, &replies);
    expect_complete(manager, &replies);
    // T3 comes back to this thread, which waits for T2 with T1 on its stack: answer T3 first.
    struct binder_transaction_data t3 = expect_call(manager, &replies, BR_TRANSACTION, 3);
    free_call(manager, &t3);
    const uint32_t answer3 = 3, answer1 = 1;
    send_call(manager, BC_REPLY, 0, 0, 0, &answer3, sizeof(answer3), NULL, 0);
    expect_complete(manager, &replies);
    struct binder_transaction_data reply = expect_call(manager, &replies, BR_REPLY, 0);
    CHECK(reply.data_size == sizeof(uint32_t) && *(const uint32_t *)(uintptr_t)reply.data.ptr.buffer == 2);
    free_call(manager, &reply);
    send_call(manager, BC_REPLY, 0, 0, 0, &answer1, sizeof(answer1), NULL, 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    free_call(manager, &t1);
    CHECK(close(manager) == 0);
}

// A Binder endpoint belongs to the open file description, as Linux's binder_proc: a child the
// node's owner forks shares the description, and its exit (or its exec, which closes it) is not
// the owner's death. Android's debuggerd handler forks so to dump a service's process, and the
// service then answered as dead (servicemanager: "service 'media.audio_policy' died").
static int binder_death_order_forks;

// debuggerd's pseudothread: a thread with a table of its own (no CLONE_FILES) that closes every
// descriptor in it, then exits. x86-64 only: the child runs without a libc thread.
#if defined(__x86_64__)
static volatile int pseudothread_tid;
static char *const exit_now[] = {"/proc/self/exe", "--exit", NULL};
__attribute__((used, noreturn)) void devices_pseudothread(void) {
    // It closes every descriptor of its own table, then forks with no exit signal (clone(0)), and
    // the child execs (crash_dump): the child's process has the thread's table, in which the
    // process's Binder descriptor no longer is.
    for (int fd = 0; fd < 1024; ++fd) syscall(SYS_close, fd);
    long child = syscall(SYS_clone, 0L, 0L, 0L, 0L, 0L);
    if (!child) {
        syscall(SYS_execve, exit_now[0], exit_now, NULL);
        syscall(SYS_exit_group, 127);
    }
    if (child > 0) syscall(SYS_wait4, child, NULL, __WCLONE, NULL);
    syscall(SYS_exit, 0);
    __builtin_unreachable();
}
static void close_all_in_pseudothread(void) {
    enum { STACK = 64 << 10 };
    static char stack[STACK] __attribute__((aligned(16)));
    pseudothread_tid = 1;
    unsigned long flags = CLONE_VM | CLONE_THREAD | CLONE_SIGHAND | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    long ret;
    register long r10 __asm__("r10") = (long)&pseudothread_tid;
    register long r8 __asm__("r8") = 0;
    __asm__ volatile("syscall\n test %%rax, %%rax\n jnz 1f\n xor %%ebp, %%ebp\n call devices_pseudothread\n 1:"
                     : "=a"(ret)
                     : "a"(SYS_clone), "D"(flags), "S"(stack + STACK), "d"(0L), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    CHECK(ret > 0);
    while (pseudothread_tid) syscall(SYS_futex, &pseudothread_tid, 0 /* FUTEX_WAIT */, pseudothread_tid, NULL, NULL, 0);
}
#else
static void close_all_in_pseudothread(void) {}
#endif

static void binder_death_order(void) {
    int gate[2], back[2];
    CHECK(pipe(gate) == 0 && pipe(back) == 0);
    int manager = binder_open();
    CHECK(ioctl(manager, BINDER_SET_CONTEXT_MGR, 0) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int fd = binder_open();
        const struct flat_binder_object object = {
            .hdr.type = BINDER_TYPE_BINDER, .binder = 0x76543000, .cookie = 0x76544000,
        };
        const binder_size_t offset = 0;
        const struct binder_transaction_data tx = {
            .flags = TF_ONE_WAY, .data_size = sizeof(object), .offsets_size = sizeof(offset),
            .data.ptr.buffer = (uintptr_t)&object, .data.ptr.offsets = (uintptr_t)&offset,
        };
        binder_send(fd, BC_TRANSACTION, &tx, sizeof(tx));
        char done;
        CHECK(read(gate[0], &done, 1) == 1 && done == 'x');
        if (binder_death_order_forks) {
            // A plain fork, then a child sharing the descriptor table (CLONE_FILES), as debuggerd's
            // create_vm_process makes one, where the platform runs that; then its pseudothread.
            pid_t grandchild = fork();
            if (!grandchild) _exit(0);
            int status;
            CHECK(grandchild > 0 && waitpid(grandchild, &status, 0) == grandchild && status == 0);
            long shared = syscall(SYS_clone, (long)(CLONE_FILES | SIGCHLD), 0L, 0L, 0L, 0L);
            if (!shared) _exit(0);
            CHECK(shared > 0 || shared == -1);
            if (shared > 0) CHECK(waitpid((pid_t)shared, &status, 0) == shared && status == 0);
            close_all_in_pseudothread();
            CHECK(write(back[1], "y", 1) == 1); // the manager looks for a death now
            CHECK(read(gate[0], &done, 1) == 1 && done == 'z');
        }
        _exit(0);
    }

    binder_send(manager, BC_ENTER_LOOPER, NULL, 0);
    struct binder_transaction_data tx;
    binder_receive(manager, BR_TRANSACTION, &tx);
    const struct flat_binder_object *object = (const void *)(uintptr_t)tx.data.ptr.buffer;
    CHECK(object->hdr.type == BINDER_TYPE_HANDLE);
    uint32_t handle = object->handle;
    binder_send(manager, BC_INCREFS, &handle, sizeof(handle));
    binder_send(manager, BC_ACQUIRE, &handle, sizeof(handle));
    binder_send(manager, BC_FREE_BUFFER, &tx.data.ptr.buffer, sizeof(tx.data.ptr.buffer));
    uint64_t cookie = UINT64_C(0x13456789);
    unsigned char notification[sizeof(handle) + sizeof(cookie)];
    memcpy(notification, &handle, sizeof(handle));
    memcpy(notification + sizeof(handle), &cookie, sizeof(cookie));
    binder_send(manager, BC_REQUEST_DEATH_NOTIFICATION, notification, sizeof(notification));
    CHECK(write(gate[1], "x", 1) == 1);
    if (binder_death_order_forks) {
        char seen_y;
        CHECK(read(back[0], &seen_y, 1) == 1 && seen_y == 'y');
        struct pollfd quiet = {.fd = manager, .events = POLLIN};
        CHECK(poll(&quiet, 1, 200) == 0); // no BR_DEAD_BINDER: the owner lives
        CHECK(write(gate[1], "z", 1) == 1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);

    BinderReplies replies = {0};
    uint64_t seen;
    expect_binder_command(manager, &replies, BR_DEAD_BINDER, &seen, sizeof(seen));
    CHECK(seen == cookie);
    binder_send(manager, BC_CLEAR_DEATH_NOTIFICATION, notification, sizeof(notification));
    binder_send(manager, BC_DEAD_BINDER_DONE, &cookie, sizeof(cookie));
    expect_binder_command(manager, &replies, BR_CLEAR_DEATH_NOTIFICATION_DONE, &seen, sizeof(seen));
    CHECK(seen == cookie);
    CHECK(close(manager) == 0);
    CHECK(close(gate[0]) == 0 && close(gate[1]) == 0);
    CHECK(close(back[0]) == 0 && close(back[1]) == 0);
}

static void binder_trace(void) {
    int fd = open("/proc/binder/stats", O_RDONLY);
    CHECK(fd >= 0);
    char text[4096];
    ssize_t size = read(fd, text, sizeof(text) - 1);
    CHECK(size > 0);
    text[size] = 0;
    CHECK(strstr(text, "enabled=1") != NULL);
    CHECK(strstr(text, "procs=") != NULL);
    CHECK(strstr(text, "total_queue=") != NULL);
    CHECK(close(fd) == 0);

    fd = open("/proc/binder/trace", O_RDONLY);
    CHECK(fd >= 0);
    FILE *trace = fdopen(fd, "r");
    CHECK(trace != NULL);
    int queued = 0, delivered = 0, notices = 0, refs = 0, deaths = 0, failures = 0;
    while (fgets(text, sizeof(text), trace)) {
        CHECK(strstr(text, "result=-32766") == NULL); // internal park is not a Binder failure
        queued |= strstr(text, "event=queue") != NULL;
        delivered |= strstr(text, "event=deliver") != NULL;
        notices |= strstr(text, "event=notice") != NULL;
        refs |= strstr(text, "event=ref") != NULL;
        deaths |= strstr(text, "event=death") != NULL;
        failures |= strstr(text, "event=fail") != NULL;
    }
    CHECK(!ferror(trace) && queued && delivered && notices && refs && deaths && failures);
    CHECK(fclose(trace) == 0);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--exit")) return 0; // devices_pseudothread's child
    // --binder: the Binder checks alone (runtime/tools/wine_smoke.sh, where ashmem's purge fails).
    if (argc < 2 || strcmp(argv[1], "--binder")) ashmem();
    binder(argc > 1 && !strcmp(argv[1], "--delay-reply"));
    binder_file_kinds();
    binder_refs();
    binder_capacity();
    binder_thread_order();
    binder_async_order();
    binder_nested_order();
    binder_death_order();
    binder_death_order_forks = 1;
    binder_death_order();
    if (argc > 1 && !strcmp(argv[1], "--check-trace")) binder_trace();
    puts(argc > 1 && !strcmp(argv[1], "--binder") ? "android devices: binder round trip passed"
                                                    : "android devices: ashmem and binder round trip passed");
    return 0;
}
