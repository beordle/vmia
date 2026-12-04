// Open file descriptions that more than one process holds (core/fd/description.c): promotion as a
// fork's child comes to hold one, the state that real processes then share over MAP_SHARED memory
// (the child's memory a copy of the parent's, as the Linux worker's fork makes it), a process that
// has the description again from a file of its own (a Windows fork child, an SCM_RIGHTS
// receiver), the pin of a description in flight, and the record's end with its last holder,
// whether that closes it or dies.

#include "check.h"
#include "errno_map.h"
#include "fd/description.h"
#include "fd/fd_table.h"
#include "instance/object.h"
#include "instance/process_table.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { PARENT = 1, CHILD = 2, RECEIVER = 3, FLAGS = 02 /* O_RDWR */, APPEND = 02000 };

typedef struct {
    KernelPidTable records;
    KernelObjectTable objects;
    KernelDescriptionTable descriptions;
} Shared;

static Shared *shared;
static KernelProcessTable table;
static KernelObjects objects;
static KernelDescriptions descriptions;
static GuestFdTable files;
static int closed;

// A file that keeps an offset and flags as a tmpfs file does: in itself, or where `share` says.
typedef struct {
    KernelFileState own;
    KernelFileState *state;
    int refuse; // its share fails
} Fake;

static int fake_share(void *object, KernelFileState *state, int adopt, struct KernelObjectKey *underlying) {
    Fake *fake = object;
    if (fake->refuse) return -LINUX_EOPNOTSUPP;
    if (!adopt) {
        *state = *fake->state;
        if (underlying) *underlying = kernel_object_tmpfs_key(99);
    }
    fake->state = state;
    return 0;
}

static int fake_get_flags(void *object) { return (int)((Fake *)object)->state->flags; }

static void fake_close(void *object) {
    ++closed;
    free(object);
}

static const KernelFileOps fake_ops = {.share = fake_share, .get_flags = fake_get_flags, .close = fake_close};

static Fake *fake_new(int64_t offset) {
    Fake *fake = calloc(1, sizeof(*fake));
    fake->own = (KernelFileState){.offset = offset, .flags = FLAGS};
    fake->state = &fake->own;
    return fake;
}

static GuestFdResource resource_of(Fake *fake) {
    return (GuestFdResource){.metadata = fake, .kind = GUEST_FILE_KERNEL, .ops = &fake_ops};
}

static Fake *fake_at(int fd) { return guest_fd_get(&files, fd)->metadata; }

// This process as process `self` of the instance.
static void open_process(int32_t self) {
    kernel_ptable_attach(&table, &shared->records, NULL, NULL);
    table.self = self;
    kernel_objects_attach(&objects, &shared->objects, &table);
    kernel_descriptions_attach(&descriptions, &shared->descriptions, &objects);
    guest_fd_table_init(&files);
    files.descriptions = &descriptions;
}

static int live(KernelObjectId id) {
    KernelObjectKey key;
    return kernel_object_key(&objects, id, &key) == 0;
}

static int child_status(pid_t child) {
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// A file of one process has no record; a fork makes one, which the child holds, and the child's
// read moves the parent's offset, its F_SETFL the parent's flags.
static void check_fork(void) {
    open_process(PARENT);
    int fd = guest_fd_add(&files, resource_of(fake_new(0)), 0);
    CHECK_EQ(fd, 0);
    int dup = guest_fd_dup(&files, fd, 5, 0);
    CHECK_EQ(dup, 5);
    GuestFileDescription *file = guest_fd_file(&files, fd);
    CHECK(!kernel_object_valid(kernel_description_id(file)));
    CHECK(fake_at(fd)->state == &fake_at(fd)->own); // one process: nothing shared, nothing paid

    CHECK_EQ(kernel_descriptions_fork(&descriptions, &files, CHILD, 0), 0);
    KernelObjectId id = kernel_description_id(file);
    CHECK(kernel_object_valid(id));
    CHECK(fake_at(fd)->state == &shared->descriptions.records[id.index].state);
    CHECK(fake_at(dup)->state == fake_at(fd)->state); // one description, two descriptors

    pid_t pid = fork();
    if (pid == 0) {
        // The host's fork copied the memory: the same file, the same record, at the same address.
        table.self = CHILD;
        kernel_descriptions_forked(&descriptions);
        Fake *fake = fake_at(fd);
        fake->state->offset += 3;
        __atomic_store_n(&fake->state->flags, FLAGS | APPEND, __ATOMIC_RELEASE);
        guest_fd_close(&files, fd);
        guest_fd_close(&files, dup); // the last: the child's hold goes
        _exit(closed == 1 && live(id) ? 0 : 1);
    }
    CHECK_EQ(child_status(pid), 0);
    CHECK_EQ(fake_at(fd)->state->offset, 3);
    CHECK_EQ(fake_get_flags(fake_at(fd)), FLAGS | APPEND);

    // A failed fork: the undo lets go of the child's hold, and only of it.
    CHECK_EQ(kernel_descriptions_fork(&descriptions, &files, 7, 0), 0);
    CHECK_EQ(kernel_descriptions_fork(&descriptions, &files, 7, 1), 0);
    kernel_objects_process_gone(&objects, 7);
    CHECK(live(id));

    // The parent's last descriptor: the record goes with it.
    guest_fd_close(&files, dup);
    CHECK(live(id));
    guest_fd_close(&files, fd);
    CHECK(!live(id));
    CHECK_EQ(closed, 1);
}

// A file whose share fails stays its process's: the fork child gets a copy, as before records.
static void check_refused(void) {
    open_process(PARENT);
    Fake *fake = fake_new(4);
    fake->refuse = 1;
    int fd = guest_fd_add(&files, resource_of(fake), 0);
    CHECK_EQ(kernel_descriptions_fork(&descriptions, &files, CHILD, 0), 0);
    CHECK(!kernel_object_valid(kernel_description_id(guest_fd_file(&files, fd))));
    CHECK(fake->state == &fake->own);
    guest_fd_close(&files, fd);
}

// SCM_RIGHTS: the sender pins the record; a process that existed before receives it with a file
// of its own, which then keeps its state in the record; the pin goes; the receiver dies without
// closing, and its hold goes with it.
static void check_passed(void) {
    open_process(PARENT);
    closed = 0;
    int fd = guest_fd_add(&files, resource_of(fake_new(0)), 0);
    GuestFileDescription *file = guest_fd_file(&files, fd);
    int pipe_ends[2];
    CHECK_EQ(pipe(pipe_ends), 0);
    pid_t pid = fork();
    if (pid == 0) {
        table.self = RECEIVER;
        kernel_descriptions_forked(&descriptions);
        guest_fd_table_close_all(&files); // a process of its own, with none of the parent's files
        KernelObjectId id;
        if (read(pipe_ends[0], &id, sizeof(id)) != sizeof(id)) _exit(2);
        int had = closed;
        // Its file of the description: opened again (here: made), then adopted.
        GuestFileDescription *mine = guest_file_create(&files, resource_of(fake_new(0)));
        if (kernel_description_adopt(&descriptions, mine, id)) _exit(3);
        if (kernel_object_pin(&objects, id, -1)) _exit(4); // the right is consumed
        // A second receipt in the same process is the same file (kernel_description_receive).
        int error;
        GuestFileDescription *again = kernel_description_receive(&descriptions, &files, NULL, id, FLAGS, &error);
        if (again != mine || error) _exit(5);
        guest_file_release(again);
        Fake *fake = guest_file_resource(mine)->metadata;
        fake->state->offset += 5;
        if (fake->state->offset != 12 || closed != had) _exit(6);
        _exit(0); // without closing: process_gone lets go of its hold
    }
    CHECK_EQ(kernel_description_share(&descriptions, file), 0);
    KernelObjectId id = kernel_description_id(file);
    CHECK_EQ(kernel_object_pin(&objects, id, 1), 0);
    fake_at(fd)->state->offset = 7;
    CHECK_EQ(write(pipe_ends[1], &id, sizeof(id)), (ssize_t)sizeof(id));
    CHECK_EQ(child_status(pid), 0);
    CHECK_EQ(fake_at(fd)->state->offset, 12);
    kernel_objects_process_gone(&objects, RECEIVER);
    CHECK(live(id));
    close(pipe_ends[0]);
    close(pipe_ends[1]);

    // A description in flight outlives its sender's close; the pin's end ends it.
    CHECK_EQ(kernel_object_pin(&objects, id, 1), 0);
    guest_fd_close(&files, fd);
    CHECK(live(id));
    CHECK_EQ(shared->descriptions.records[id.index].underlying.kind, KERNEL_OBJECT_TMPFS_NODE);
    CHECK_EQ(kernel_object_pin(&objects, id, -1), 0);
    CHECK(!live(id));
    CHECK_EQ(kernel_object_pin(&objects, id, 1), -LINUX_ESTALE);
}

int main(void) {
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return 1;
    kernel_ptable_format(&shared->records);
    kernel_object_table_format(&shared->objects);
    check_fork();
    check_refused();
    check_passed();
    return check_result();
}
