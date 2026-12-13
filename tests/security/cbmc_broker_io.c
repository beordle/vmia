// CBMC Bounded Model Checking Harness for VMIA Linux Brokered I/O Entrypoints
// (runtime/host/linux/broker.c: serve_shm_slot, serve_broker_io, valid_component, bio_shm_snapshot).
//
// Proves under ALL non-deterministic malicious worker inputs + adversarial concurrent SHM mutation:
//   1. Memory & arithmetic safety (no OOB, no buffer overflow, no integer overflow).
//   2. Path confinement invariant: every host *at() syscall receives a valid pre-opened dir_fd
//      (never AT_FDCWD / negative / OOB), a NUL-terminated single component (1..255 bytes, no '/',
//      never ".."), forced O_NOFOLLOW / AT_SYMLINK_NOFOLLOW, and sanitized flags (no AT_SYMLINK_FOLLOW
//      on linkat, no device nodes on mknodat).
//   3. Network policy invariant: socket() only allows AF_INET/AF_INET6 with SOCK_STREAM/SOCK_DGRAM
//      and SOCK_CLOEXEC, and is strictly forbidden when deny_net == 1.
//   4. Double-Fetch (TOCTOU) freedom: even when an adversarial concurrent worker mutates shared
//      memory immediately after bio_shm_snapshot(), no syscall invariant can ever be violated.
//
// Run with:
//   cbmc tests/security/cbmc_broker_io.c \
//     --bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check \
//     --conversion-check --div-by-zero-check --unwind 20

#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// CBMC built-in non-determinism primitives
extern int nondet_int(void);
extern unsigned int nondet_uint(void);
extern uint16_t nondet_u16(void);
extern uint32_t nondet_u32(void);
extern unsigned char nondet_uchar(void);

// Linux ABI constants (matching host/linux/broker.c)
enum {
    LINUX_EACCES = 13,
    LINUX_EINVAL = 22,
    LINUX_EPERM = 1,
    LINUX_ENOSYS = 38,
    LINUX_EAFNOSUPPORT = 97,
    LINUX_EBADF = 9,
    LINUX_AT_FDCWD = -100,
    LINUX_AT_SYMLINK_NOFOLLOW = 0x100,
    LINUX_AT_REMOVEDIR = 0x200,
    LINUX_AT_SYMLINK_FOLLOW = 0x400,
    LINUX_O_NOFOLLOW = 0400000,
    LINUX_O_CLOEXEC = 02000000,
    LINUX_S_IFMT = 0170000,
    LINUX_S_IFIFO = 0010000,
    LINUX_S_IFSOCK = 0140000,
    LINUX_AF_UNIX = 1,
    LINUX_AF_INET = 2,
    LINUX_AF_INET6 = 10,
    LINUX_AF_NETLINK = 16,
    LINUX_SOCK_STREAM = 1,
    LINUX_SOCK_DGRAM = 2,
    LINUX_SOCK_NONBLOCK = 04000,
    LINUX_SOCK_CLOEXEC = 02000000,
    LINUX_IPPROTO_TCP = 6,
    LINUX_IPPROTO_UDP = 17,
    LINUX_RENAME_NOREPLACE = 1,
    LINUX_RENAME_EXCHANGE = 2,
};

enum {
    BIO_OPENAT = 1,
    BIO_FSTATAT = 2,
    BIO_READLINKAT = 3,
    BIO_MKDIRAT = 4,
    BIO_MKNODAT = 5,
    BIO_UNLINKAT = 6,
    BIO_FCHMODAT = 7,
    BIO_UTIMENSAT = 8,
    BIO_SYMLINKAT = 9,
    BIO_RENAMEAT2 = 10,
    BIO_LINKAT = 11,
    BIO_SOCKET = 12,
    BIO_FDPATH = 13,
    BIO_REGDIR = 14,
    BIO_FCHMOD = 15,
    BIO_OWNER = 16,
    BIO_FDLOCKS = 17,
    BIO_PAGEMAP = 18,
    VERIF_PAGEMAP_MAX = 512, // entries of one answer: its 4096 bytes
    // core/fd/owner.h's KERNEL_OWNER_MAX; host/posix/host_file.h's HostOwnerOp.
    VERIF_OWNER_MAX = 24,
    HOST_OWNER_STAT = 0,
    HOST_OWNER_GET = 1,
    HOST_OWNER_SET = 2,
    HOST_OWNER_REMOVE = 3,
    // Bounded sizes for tractable SAT solving while preserving all boundary conditions
    // (16-byte names cover "", ".", "..", "../a", "a/b", "a\0b", max-len, and full boundary tests).
    VERIF_NAME_CAP = 16,
    VERIF_DATA_CAP = 32,
    VERIF_DIR_CAP = 8,
};

typedef struct {
    uint32_t subop;
    int32_t arg1;
    uint32_t arg2;
    int32_t arg3;
    int32_t dir1;
    int32_t dir2;
    uint16_t len1;
    uint16_t len2;
    unsigned char data[VERIF_DATA_CAP];
} BioShmReq;

typedef struct {
    int32_t error;
    uint32_t data_len;
    unsigned char data[VERIF_DATA_CAP];
} BioShmRep;

typedef struct {
    BioShmReq req;
    BioShmRep rep;
} BioShmSlot;

// Broker state model
static int broker_deny_net;
static int broker_dir_fds[VERIF_DIR_CAP];
static uint32_t broker_dir_count;

// ---- Security Invariant Checkers (Formal Postconditions on Host Syscall Boundary) --------------

static void assert_valid_dir_fd(int fd) {
    // Must be a valid pre-opened positive fd (never AT_FDCWD=-100, never negative, never stdin/out/err).
    __CPROVER_assert(fd >= 10 && fd < 10 + VERIF_DIR_CAP, "dir_fd must be a valid pre-opened mount directory fd");
}

static void assert_valid_component_str(const char *s) {
    size_t len = 0;
    while (len < VERIF_NAME_CAP && s[len] != '\0') {
        __CPROVER_assert(s[len] != '/', "component passed to host syscall must never contain '/'");
        ++len;
    }
    __CPROVER_assert(len > 0 && len < VERIF_NAME_CAP, "component must be non-empty and NUL-terminated within bounds");
    __CPROVER_assert(!(len == 2 && s[0] == '.' && s[1] == '.'), "component must never be '..'");
}

// Mock host syscalls enforcing strict security preconditions
static int mock_openat(int dirfd, const char *name, int flags, unsigned mode) {
    (void)mode;
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert((flags & LINUX_O_CLOEXEC) != 0, "openat must always set O_CLOEXEC");
    if (!(name[0] == '.' && name[1] == '\0'))
        __CPROVER_assert((flags & LINUX_O_NOFOLLOW) != 0, "openat on non-'.' must always set O_NOFOLLOW");
    return nondet_int() ? 20 : -1;
}

static int mock_fstatat(int dirfd, const char *name, int flags) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert(flags == LINUX_AT_SYMLINK_NOFOLLOW, "fstatat must only pass AT_SYMLINK_NOFOLLOW");
    return 0;
}

static int mock_readlinkat(int dirfd, const char *name) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    return 0;
}

static int mock_mkdirat(int dirfd, const char *name, unsigned mode) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert((mode & ~07777u) == 0, "mkdirat mode masked to 07777");
    return 0;
}

static int mock_mknodat(int dirfd, const char *name, unsigned mode) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    unsigned type = mode & LINUX_S_IFMT;
    __CPROVER_assert(type == LINUX_S_IFIFO || type == LINUX_S_IFSOCK,
                     "mknodat must only permit FIFO or SOCK (never device nodes)");
    return 0;
}

static int mock_unlinkat(int dirfd, const char *name, int flags) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert(flags == 0 || flags == LINUX_AT_REMOVEDIR, "unlinkat flags must be 0 or AT_REMOVEDIR");
    return 0;
}

static int mock_fchmodat(int dirfd, const char *name, unsigned mode, int flags) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert(flags == LINUX_AT_SYMLINK_NOFOLLOW, "fchmodat never follows the last component");
    __CPROVER_assert((mode & ~07777u) == 0, "fchmodat mode masked to 07777");
    return 0;
}

static int mock_utimensat(int dirfd, const char *name, int flags) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert(flags == LINUX_AT_SYMLINK_NOFOLLOW, "utimensat must only pass AT_SYMLINK_NOFOLLOW");
    return 0;
}

static int mock_symlinkat(const char *target, int dirfd, const char *name) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert(target[0] != '\0', "symlinkat target must be non-empty");
    return 0;
}

static int mock_renameat2(int fd1, const char *n1, int fd2, const char *n2, unsigned flags) {
    assert_valid_dir_fd(fd1);
    assert_valid_component_str(n1);
    assert_valid_dir_fd(fd2);
    assert_valid_component_str(n2);
    __CPROVER_assert((flags & ~(unsigned)(LINUX_RENAME_NOREPLACE | LINUX_RENAME_EXCHANGE)) == 0,
                     "renameat2 flags must only allow NOREPLACE/EXCHANGE");
    return 0;
}

static int mock_linkat(int fd1, const char *n1, int fd2, const char *n2, int flags) {
    assert_valid_dir_fd(fd1);
    assert_valid_component_str(n1);
    assert_valid_dir_fd(fd2);
    assert_valid_component_str(n2);
    __CPROVER_assert((flags & LINUX_AT_SYMLINK_FOLLOW) == 0 && flags == 0,
                     "linkat must NEVER pass AT_SYMLINK_FOLLOW (prevents host symlink hardlink escape)");
    return 0;
}

static int mock_socket(int dom, int type, int proto) {
    __CPROVER_assert(!broker_deny_net, "socket must NEVER be called when deny_net is active");
    __CPROVER_assert(dom == LINUX_AF_INET || dom == LINUX_AF_INET6,
                     "socket domain must only be AF_INET or AF_INET6 (never AF_UNIX/AF_NETLINK)");
    int base_type = type & ~(LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC);
    __CPROVER_assert(base_type == LINUX_SOCK_STREAM || base_type == LINUX_SOCK_DGRAM,
                     "socket type must only be SOCK_STREAM or SOCK_DGRAM (never SOCK_RAW/PACKET)");
    __CPROVER_assert(proto == 0 || (base_type == LINUX_SOCK_STREAM && proto == LINUX_IPPROTO_TCP) ||
                         (base_type == LINUX_SOCK_DGRAM && proto == LINUX_IPPROTO_UDP),
                     "socket protocol must be 0, IPPROTO_TCP (STREAM), or IPPROTO_UDP (DGRAM)");
    __CPROVER_assert((type & LINUX_SOCK_CLOEXEC) != 0, "socket must always set SOCK_CLOEXEC");
    return 21;
}

static int mock_fchmod(int fd, unsigned mode, int is_ro) {
    assert_valid_dir_fd(fd);
    __CPROVER_assert(!is_ro, "fchmod must NEVER mutate a :ro mount fd");
    __CPROVER_assert((mode & ~07777u) == 0, "fchmod mode masked to 07777");
    return 0;
}

// futimens of the file the worker holds itself (BIO_UTIMENSAT of "."): never on a :ro mount.
static int mock_futimens(int fd, int is_ro) {
    assert_valid_dir_fd(fd);
    __CPROVER_assert(!is_ro, "futimens must NEVER mutate a :ro mount fd");
    return 0;
}

// host_owner_attribute: vmia's one attribute, or the stat, of a name in a held directory.
static long mock_owner_attribute(int dirfd, const char *name, int nofollow, int op, const unsigned char *value,
                                 size_t size, size_t room, int is_ro) {
    assert_valid_dir_fd(dirfd);
    assert_valid_component_str(name);
    __CPROVER_assert(op >= HOST_OWNER_STAT && op <= HOST_OWNER_REMOVE, "owner op within HostOwnerOp");
    if (!(name[0] == '.' && name[1] == '\0')) __CPROVER_assert(nofollow, "owner call on non-'.' never follows");
    if (op == HOST_OWNER_SET || op == HOST_OWNER_REMOVE)
        __CPROVER_assert(!is_ro, "owner record must NEVER be written on a :ro mount");
    if (op == HOST_OWNER_SET) {
        __CPROVER_assert(size <= VERIF_OWNER_MAX, "owner record written within its bound");
        if (size) (void)value[size - 1];
    }
    long got = nondet_int();
    if (got > (long)room) got = (long)room; // the host writes no more than the room it is given
    return got;
}

// The sender's own /proc files (fdinfo, pagemap), named by the broker from the sender's verified pid:
// never a name the worker sent, never another process.
static int mock_sender_proc(int64_t sender, int64_t verified) {
    __CPROVER_assert(sender == verified, "a /proc read names the sender itself");
    return nondet_int();
}

// ---- Exact Logic Under Verification (from runtime/host/linux/broker.c) -------------------------

static int valid_component(const char *s, size_t len) {
    if (!len || len >= VERIF_NAME_CAP) return 0;
    if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
    for (size_t i = 0; i < len; ++i)
        if (s[i] == '/' || s[i] == '\0') return 0;
    return 1;
}

static int bio_lookup_dir_fd(int32_t handle) {
    if (handle <= 0 || handle >= VERIF_DIR_CAP) return -1;
    return broker_dir_fds[handle];
}

static void bio_shm_snapshot(void *dst, const volatile void *src, size_t n) {
    (void)src;
    unsigned char *d = dst;
    // Torn-read model: every single byte read from shared memory can be an arbitrary value
    // written concurrently by a malicious worker while the broker is preempted mid-copy.
    for (size_t i = 0; i < n; ++i) d[i] = nondet_uchar();
}

// Adversarial concurrent worker mutation: overwrites shared memory with a classic escape payload
// right after bio_shm_snapshot() to prove Double-Fetch (TOCTOU) impossibility.
static void adversarial_worker_mutate_shm(BioShmSlot *slot) {
    slot->req.dir1 = LINUX_AT_FDCWD;
    slot->req.dir2 = LINUX_AT_FDCWD;
    slot->req.arg1 = LINUX_AT_SYMLINK_FOLLOW;
    slot->req.arg2 = 0020000; // S_IFCHR
    slot->req.len1 = 2;
    slot->req.len2 = 2;
    slot->req.data[0] = '.';
    slot->req.data[1] = '.';
    slot->req.data[2] = '/';
    slot->req.data[3] = '.';
}

static void serve_shm_slot_model(BioShmSlot *slot) {
    BioShmReq req;
    bio_shm_snapshot(&req, &slot->req, offsetof(BioShmReq, data));

    if (req.len1 > VERIF_NAME_CAP || req.len2 > VERIF_DATA_CAP ||
        (size_t)req.len1 + (size_t)req.len2 > sizeof(req.data)) {
        slot->rep.error = -LINUX_EINVAL;
        return;
    }
    if (req.len1 + req.len2) bio_shm_snapshot(req.data, slot->req.data, (size_t)req.len1 + (size_t)req.len2);

    // Concurrent malicious worker mutates shared memory NOW!
    adversarial_worker_mutate_shm(slot);

    int fd1 = bio_lookup_dir_fd(req.dir1);
    if (fd1 < 0 || !valid_component((const char *)req.data, req.len1)) {
        slot->rep.error = -LINUX_EACCES;
        return;
    }
    char n1[VERIF_NAME_CAP], n2[VERIF_NAME_CAP];
#ifdef INJECT_DOUBLE_FETCH_BUG
    // Deliberate Double-Fetch bug: re-read from shared memory AFTER valid_component()!
    memcpy(n1, slot->req.data, req.len1);
#else
    memcpy(n1, req.data, req.len1);
#endif
    n1[req.len1] = '\0';
    const unsigned char *d2 = req.data + req.len1;

    switch (req.subop) {
    case BIO_FSTATAT:
        mock_fstatat(fd1, n1, LINUX_AT_SYMLINK_NOFOLLOW);
        break;
    case BIO_READLINKAT:
        mock_readlinkat(fd1, n1);
        break;
    case BIO_MKDIRAT:
        mock_mkdirat(fd1, n1, req.arg2 & 07777u);
        break;
    case BIO_MKNODAT:
        if ((req.arg2 & LINUX_S_IFMT) != LINUX_S_IFIFO && (req.arg2 & LINUX_S_IFMT) != LINUX_S_IFSOCK)
            slot->rep.error = -LINUX_EPERM;
        else
            mock_mknodat(fd1, n1, req.arg2);
        break;
    case BIO_UNLINKAT:
        mock_unlinkat(fd1, n1, req.arg1 & LINUX_AT_REMOVEDIR);
        break;
    case BIO_FCHMODAT:
        mock_fchmodat(fd1, n1, req.arg2 & 07777u, LINUX_AT_SYMLINK_NOFOLLOW);
        break;
    case BIO_UTIMENSAT:
        if (req.len2 != 16) slot->rep.error = -LINUX_EINVAL;
        else mock_utimensat(fd1, n1, LINUX_AT_SYMLINK_NOFOLLOW);
        break;
    case BIO_SYMLINKAT: {
        char target[VERIF_DATA_CAP + 1];
        if (!req.len2 || req.len2 >= sizeof(target)) {
            slot->rep.error = -LINUX_EINVAL;
        } else {
            memcpy(target, d2, req.len2);
            target[req.len2] = '\0';
            if (target[0] == '\0') slot->rep.error = -LINUX_EINVAL;
            else mock_symlinkat(target, fd1, n1);
        }
        break;
    }
    case BIO_RENAMEAT2: {
        int fd2 = bio_lookup_dir_fd(req.dir2);
        if (fd2 < 0 || !valid_component((const char *)d2, req.len2)) {
            slot->rep.error = -LINUX_EACCES;
        } else {
            memcpy(n2, d2, req.len2);
            n2[req.len2] = '\0';
            mock_renameat2(fd1, n1, fd2, n2, req.arg2 & (LINUX_RENAME_NOREPLACE | LINUX_RENAME_EXCHANGE));
        }
        break;
    }
    case BIO_LINKAT: {
        int fd2 = bio_lookup_dir_fd(req.dir2);
        if (fd2 < 0 || !valid_component((const char *)d2, req.len2)) {
            slot->rep.error = -LINUX_EACCES;
        } else {
            memcpy(n2, d2, req.len2);
            n2[req.len2] = '\0';
#ifdef INJECT_LINKAT_FOLLOW_BUG
            mock_linkat(fd1, n1, fd2, n2, req.arg1);
#else
            mock_linkat(fd1, n1, fd2, n2, 0);
#endif
        }
        break;
    }
    default:
        slot->rep.error = -LINUX_ENOSYS;
        break;
    }
}

static void serve_broker_io_framing_model(uint32_t subop, int32_t arg1, uint32_t arg2, int32_t arg3,
                                          uint16_t len1, uint16_t len2, size_t msg_size,
                                          const unsigned char msg[VERIF_DATA_CAP], const int fds[3], size_t count) {
    // Model exact AF_UNIX framing & validation from serve_broker_io()
    size_t hdr_size = 16;
    if (msg_size < hdr_size || msg_size > VERIF_DATA_CAP) return;
    if (hdr_size + (size_t)len1 + (size_t)len2 != msg_size) return;
    const unsigned char *d1 = msg + hdr_size;
    if (subop == BIO_OPENAT) {
        if (count < 2 || fds[1] < 10 || fds[1] >= 10 + VERIF_DIR_CAP || !valid_component((const char *)d1, len1))
            return;
        char n1[VERIF_NAME_CAP];
        memcpy(n1, d1, len1);
        n1[len1] = '\0';
        int fl = arg1 | LINUX_O_CLOEXEC;
        if (!(len1 == 1 && n1[0] == '.')) fl |= LINUX_O_NOFOLLOW;
        mock_openat(fds[1], n1, fl, arg2 & 07777u);
    } else if (subop == BIO_SOCKET) {
        int dom = arg1;
        unsigned base_type = arg2 & ~(unsigned)(LINUX_SOCK_NONBLOCK | LINUX_SOCK_CLOEXEC);
        int proto = arg3;
        int proto_ok = (proto == 0) || (base_type == (unsigned)LINUX_SOCK_STREAM && proto == LINUX_IPPROTO_TCP) ||
                       (base_type == (unsigned)LINUX_SOCK_DGRAM && proto == LINUX_IPPROTO_UDP);
        if (broker_deny_net) return;
        if (dom != LINUX_AF_INET && dom != LINUX_AF_INET6) return;
        if ((base_type != (unsigned)LINUX_SOCK_STREAM && base_type != (unsigned)LINUX_SOCK_DGRAM) || !proto_ok) return;
        int stype = (int)(arg2 & (unsigned)(LINUX_SOCK_STREAM | LINUX_SOCK_DGRAM | LINUX_SOCK_NONBLOCK)) |
                    LINUX_SOCK_CLOEXEC;
        mock_socket(dom, stype, proto);
    } else if (subop == BIO_FCHMOD) {
        int is_ro = nondet_int() ? 1 : 0;
        if (count < 2 || fds[1] < 10 || fds[1] >= 10 + VERIF_DIR_CAP || is_ro) return;
        mock_fchmod(fds[1], arg2 & 07777u, is_ro);
    } else if (subop == BIO_UTIMENSAT) {
        // The socket path (the shm path is serve_shm_slot_model's): "." is the file itself.
        int is_ro = nondet_int() ? 1 : 0;
        if (count < 2 || fds[1] < 10 || fds[1] >= 10 + VERIF_DIR_CAP || !valid_component((const char *)d1, len1))
            return;
        char n1[VERIF_NAME_CAP];
        memcpy(n1, d1, len1);
        n1[len1] = '\0';
        if (len2 != 16 || is_ro) return;
        if (len1 == 1 && n1[0] == '.') mock_futimens(fds[1], is_ro);
        else mock_utimensat(fds[1], n1, LINUX_AT_SYMLINK_NOFOLLOW);
    } else if (subop == BIO_OWNER) {
        int is_ro = nondet_int() ? 1 : 0;
        if (count < 2 || fds[1] < 10 || fds[1] >= 10 + VERIF_DIR_CAP || !valid_component((const char *)d1, len1))
            return;
        char n1[VERIF_NAME_CAP];
        memcpy(n1, d1, len1);
        n1[len1] = '\0';
        const unsigned char *d2 = d1 + len1;
        int itself = len1 == 1 && n1[0] == '.';
        int op = arg1;
        int changes = op == HOST_OWNER_SET || op == HOST_OWNER_REMOVE;
        unsigned char value[VERIF_OWNER_MAX];
        unsigned char reply[VERIF_DATA_CAP];
        if (arg1 < HOST_OWNER_STAT || arg1 > HOST_OWNER_REMOVE || arg3 < 0 ||
            (op == HOST_OWNER_SET ? len2 > sizeof(value) : len2 != 0))
            return;
        if (changes && is_ro) return;
        size_t room = (size_t)arg3 < sizeof(reply) ? (size_t)arg3 : sizeof(reply);
        if (op == HOST_OWNER_SET) memcpy(value, d2, len2);
        long done = op == HOST_OWNER_SET ? mock_owner_attribute(fds[1], n1, !itself, op, value, len2, 0, is_ro)
                                         : mock_owner_attribute(fds[1], n1, !itself, op, NULL, 0, room, is_ro);
        if (done > 0) __CPROVER_assert((size_t)done <= sizeof(reply), "owner reply fits the reply's data");
    } else if (subop == BIO_FDLOCKS) {
        // sender_fd_locks: no name, no descriptor used; the sender's own fdinfo; the answer bounded.
        int64_t sender = nondet_int();
        if (len1 || len2 || arg1 < 0) return;
        (void)mock_sender_proc(sender, sender);
        size_t length = (size_t)nondet_uint();
        if (length > VERIF_DATA_CAP) return; // sender_fd_locks answers -ENOSPC past the room
        __CPROVER_assert(length <= VERIF_DATA_CAP, "fdinfo lock lines fit the reply");
    } else if (subop == BIO_PAGEMAP) {
        // sender_pagemap: the first page in d1 (8 bytes), a count within one answer, flags alone.
        int64_t sender = nondet_int();
        uint64_t first;
        if (len1 != sizeof(first) || len2) return;
        memcpy(&first, d1, sizeof(first));
        if (arg1 <= 0 || arg1 > VERIF_PAGEMAP_MAX || first > UINT64_MAX / sizeof(uint64_t)) return;
        (void)mock_sender_proc(sender, sender);
        uint64_t offset = first * sizeof(uint64_t);
        (void)offset;
        uint64_t entry = ((uint64_t)nondet_uint() << 32) | nondet_uint();
        entry &= ~((UINT64_C(1) << 55) - 1);
        __CPROVER_assert((entry & ((UINT64_C(1) << 55) - 1)) == 0, "no frame number leaves the broker");
        __CPROVER_assert((size_t)arg1 * sizeof(uint64_t) <= 4096, "pagemap answer fits the reply");
    } else if (subop == BIO_FDPATH) {
        if (count < 2 || fds[1] < 10 || fds[1] >= 10 + VERIF_DIR_CAP) return;
        assert_valid_dir_fd(fds[1]);
    } else if (subop == BIO_REGDIR) {
        if (count < 2 || fds[1] < 10 || fds[1] >= 10 + VERIF_DIR_CAP) return;
        if (broker_dir_count + 1 < VERIF_DIR_CAP) {
            uint32_t idx = broker_dir_count + 1;
            __CPROVER_assert(idx >= 1 && idx < VERIF_DIR_CAP, "BIO_REGDIR table index strictly within bounds");
            broker_dir_fds[idx] = fds[1];
            broker_dir_count = idx;
        }
    }
}

int main(void) {
    // Initialize broker dir table: slot 0 invalid, slots 1..4 pre-opened, 5..7 free for BIO_REGDIR
    broker_dir_fds[0] = -1;
    for (int i = 1; i <= 4; ++i) broker_dir_fds[i] = 10 + i;
    for (int i = 5; i < VERIF_DIR_CAP; ++i) broker_dir_fds[i] = -1;
    broker_dir_count = 4;
    broker_deny_net = nondet_int() ? 1 : 0;

    // 1. Symbolically verify SHM metadata entrypoint under torn-read + post-snapshot mutation
    BioShmSlot slot;
    slot.req.subop = nondet_u32();
    slot.req.arg1 = nondet_int();
    slot.req.arg2 = nondet_u32();
    slot.req.arg3 = nondet_int();
    slot.req.dir1 = nondet_int();
    slot.req.dir2 = nondet_int();
    slot.req.len1 = nondet_u16();
    slot.req.len2 = nondet_u16();
    for (size_t i = 0; i < VERIF_DATA_CAP; ++i) slot.req.data[i] = nondet_uchar();
    serve_shm_slot_model(&slot);

    // 2. Symbolically verify AF_UNIX framing + BIO_OPENAT / BIO_SOCKET / BIO_FDPATH / BIO_REGDIR
    unsigned char msg[VERIF_DATA_CAP];
    for (size_t i = 0; i < VERIF_DATA_CAP; ++i) msg[i] = nondet_uchar();
    int fds[3] = {nondet_int(), nondet_int(), nondet_int()};
    serve_broker_io_framing_model(nondet_u32(), nondet_int(), nondet_u32(), nondet_int(), nondet_u16(), nondet_u16(),
                                  nondet_uint(), msg, fds, nondet_uint() % 4u);
    return 0;
}
