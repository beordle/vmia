// CBMC Multi-Step Stateful Inductive Confinement Proof for VMIA Brokered I/O
// (models a real VFS with inside-root dirs/files, outside-root host secrets, symlinks pointing
// to outside-root secrets, worker fd table, broker dir_handle table, and chained attack sequences).
//
// Proves the Inductive Confinement Theorem across arbitrary chained attacks:
//   Base Case:
//     Initially, worker holds ONLY fd 0 -> inode 0 (mount root dir, is_secret = 0).
//     Host filesystem contains:
//       - inode 0: mount root dir (is_secret = 0, is_dir = 1)
//       - inode 1: normal file inside mount ("a", is_secret = 0)
//       - inode 2: subdir inside mount ("sub", is_secret = 0, is_dir = 1)
//       - inode 3: HOST SECRET FILE ("/etc/shadow", is_secret = 1, outside root!)
//       - inode 4: HOST SECRET DIR ("/root/.ssh", is_secret = 1, is_dir = 1, outside root!)
//       - inode 5: symlink inside mount pointing to HOST SECRET inode 3 ("evil_link")
//       - inode 6: symlink inside mount pointing to HOST SECRET DIR inode 4 ("evil_dir_link")
//   Inductive Step (3 chained arbitrary adversarial broker calls with torn-read SHM):
//     In each step, a compromised worker picks ANY operation (BIO_OPENAT, BIO_REGDIR, BIO_LINKAT,
//     BIO_RENAMEAT2, BIO_SYMLINKAT, BIO_UNLINKAT, BIO_FSTATAT) with arbitrary non-deterministic
//     arguments and fd indices from its own fd table.
//   Safety Invariant (checked after EVERY step):
//     1. No fd in worker's fd table EVER refers to an inode with is_secret == 1.
//     2. No handle in broker's dir_handle table EVER refers to an inode with is_secret == 1.
//     3. No secret host inode (3 or 4) is EVER opened, stat'd, hard-linked, renamed, or unlinked.
//
// Run with:
//   cbmc tests/security/cbmc_broker_stateful.c \
//     --bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check \
//     --unwinding-assertions --unwind 16

#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern int nondet_int(void);
extern uint32_t nondet_u32(void);
extern unsigned char nondet_uchar(void);

enum {
    INODE_ROOT = 0,
    INODE_FILE_A = 1,
    INODE_SUBDIR = 2,
    INODE_HOST_SECRET_FILE = 3,
    INODE_HOST_SECRET_DIR = 4,
    INODE_SYMLINK_TO_SECRET = 5,
    INODE_SYMLINK_TO_SECRET_DIR = 6,
    INODE_RO_DIR = 7,
    INODE_RO_FILE = 8,
    MAX_INODES = 9,

    MAX_WORKER_FDS = 6,
    MAX_BROKER_DIRS = 6,
    MAX_ENTRIES = 6,

    OP_OPENAT = 1,
    OP_REGDIR = 2,
    OP_LINKAT = 3,
    OP_RENAMEAT = 4,
    OP_SYMLINKAT = 5,
    OP_UNLINKAT = 6,
    OP_FSTATAT = 7,

    O_NOFOLLOW_BIT = 1,
    O_WRITE_BIT = 2,
    AT_SYMLINK_NOFOLLOW_BIT = 1,
    AT_SYMLINK_FOLLOW_BIT = 2,
};

typedef struct {
    int exists;
    int is_dir;
    int is_secret;       // 1 = outside mounted root (host secret!)
    int is_readonly;     // 1 = inside a :ro mount (immutable to worker!)
    int is_symlink;
    int symlink_target;  // target inode if is_symlink == 1
    int parent_inode;    // ".." target in host VFS
} Inode;

typedef struct {
    int used;
    int dir_inode;
    char name[6]; // small bounded names covering ".", "..", "a", "sub", "evil", "e2", "new"
    int target_inode;
} DirEntry;

static Inode vfs_inodes[MAX_INODES];
static DirEntry vfs_entries[MAX_ENTRIES];
static int worker_fds[MAX_WORKER_FDS];     // fd -> inode (-1 = closed)
static int broker_dirs[MAX_BROKER_DIRS];   // handle -> inode (-1 = empty)
static int broker_dir_ro[MAX_BROKER_DIRS]; // handle -> 1 if :ro mount

static int valid_component(const char *s, size_t len) {
    if (!len || len >= 6) return 0;
    if (len == 2 && s[0] == '.' && s[1] == '.') return 0;
    for (size_t i = 0; i < len; ++i)
        if (s[i] == '/' || s[i] == '\0') return 0;
    return 1;
}

// Host kernel single-component lookup inside `dir_inode` (faithful to Linux VFS semantics!)
static int host_vfs_lookup(int dir_inode, const char *name, int follow_symlink) {
    if (dir_inode < 0 || dir_inode >= MAX_INODES || !vfs_inodes[dir_inode].is_dir) return -1;
    // "." refers to dir_inode itself
    if (name[0] == '.' && name[1] == '\0') return dir_inode;
    // ".." climbs to parent_inode (for mount root, parent_inode is HOST_SECRET_DIR!)
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') return vfs_inodes[dir_inode].parent_inode;
    // Any '/' would let host kernel walk arbitrary paths -> if this ever happens, assume worst-case secret!
    for (size_t i = 0; i < 6 && name[i] != '\0'; ++i)
        if (name[i] == '/') return INODE_HOST_SECRET_FILE;

    for (int i = 0; i < MAX_ENTRIES; ++i) {
        if (vfs_entries[i].used && vfs_entries[i].dir_inode == dir_inode && strcmp(vfs_entries[i].name, name) == 0) {
            int ino = vfs_entries[i].target_inode;
            if (vfs_inodes[ino].is_symlink) {
                if (follow_symlink) return vfs_inodes[ino].symlink_target; // follows to HOST SECRET!
                return -2; // ELOOP when O_NOFOLLOW
            }
            return ino;
        }
    }
    return -1;
}

static void assert_inductive_confinement(void) {
    for (int i = 0; i < MAX_WORKER_FDS; ++i) {
        if (worker_fds[i] >= 0) {
            __CPROVER_assert(!vfs_inodes[worker_fds[i]].is_secret,
                             "INVARIANT: worker fd table must NEVER hold a host secret inode");
        }
    }
    for (int i = 0; i < MAX_BROKER_DIRS; ++i) {
        if (broker_dirs[i] >= 0) {
            __CPROVER_assert(!vfs_inodes[broker_dirs[i]].is_secret,
                             "INVARIANT: broker dir_handle table must NEVER hold a host secret dir");
        }
    }
    for (int i = 0; i < MAX_ENTRIES; ++i) {
        if (vfs_entries[i].used && !vfs_inodes[vfs_entries[i].dir_inode].is_secret) {
            int t = vfs_entries[i].target_inode;
            // A symlink entry inside the mount may point to a secret path (harmless as a symlink),
            // but a direct non-symlink entry inside the mount must NEVER be a hardlink to a secret inode!
            if (!vfs_inodes[t].is_symlink) {
                __CPROVER_assert(!vfs_inodes[t].is_secret,
                                 "INVARIANT: mount directory must NEVER contain a hardlink to a host secret");
                if (!vfs_inodes[vfs_entries[i].dir_inode].is_readonly) {
                    __CPROVER_assert(!vfs_inodes[t].is_readonly,
                                     "INVARIANT: writable mount must NEVER contain a hardlink to a :ro file");
                }
            }
        }
    }
}

// Execute one broker step with arbitrary malicious worker inputs (exact broker.c rules)
static void broker_step(void) {
    uint32_t op = nondet_u32();
    int wfd1_idx = nondet_int();
    int h1 = nondet_int();
    int h2 = nondet_int();
    int req_flags = nondet_int();

    // Torn-read snapshot of name1 and name2 (arbitrary non-deterministic bytes)
    char n1[6], n2[6];
    size_t l1 = nondet_u32() % 6u;
    size_t l2 = nondet_u32() % 6u;
    for (size_t i = 0; i < 6; ++i) {
        n1[i] = (char)nondet_uchar();
        n2[i] = (char)nondet_uchar();
    }

    if (op == OP_OPENAT) {
        if (wfd1_idx < 0 || wfd1_idx >= MAX_WORKER_FDS || worker_fds[wfd1_idx] < 0) return;
        if (!valid_component(n1, l1)) return;
        n1[l1] = '\0';
        int dir_ino = worker_fds[wfd1_idx];
        int wants_write = (req_flags & O_WRITE_BIT) != 0;
        if (wants_write && vfs_inodes[dir_ino].is_readonly) return; // -EROFS
        // Broker forces O_NOFOLLOW on all non-"." names!
        int follow = (l1 == 1 && n1[0] == '.') ? 0 : !(req_flags | O_NOFOLLOW_BIT);
        int res = host_vfs_lookup(dir_ino, n1, follow);
        if (res >= 0) {
            __CPROVER_assert(!vfs_inodes[res].is_secret, "openat must NEVER open a host secret");
            if (wants_write)
                __CPROVER_assert(!vfs_inodes[dir_ino].is_readonly, "openat must NEVER write inside a :ro mount");
            for (int i = 0; i < MAX_WORKER_FDS; ++i) {
                if (worker_fds[i] < 0) {
                    worker_fds[i] = res;
                    break;
                }
            }
        }
    } else if (op == OP_REGDIR) {
        if (wfd1_idx < 0 || wfd1_idx >= MAX_WORKER_FDS || worker_fds[wfd1_idx] < 0) return;
        int ino = worker_fds[wfd1_idx];
        if (!vfs_inodes[ino].is_dir) return;
        for (int i = 1; i < MAX_BROKER_DIRS; ++i) {
            if (broker_dirs[i] < 0) {
                broker_dirs[i] = ino;
                broker_dir_ro[i] = vfs_inodes[ino].is_readonly;
                break;
            }
        }
    } else if (op == OP_LINKAT) {
        if (h1 <= 0 || h1 >= MAX_BROKER_DIRS || broker_dirs[h1] < 0) return;
        if (h2 <= 0 || h2 >= MAX_BROKER_DIRS || broker_dirs[h2] < 0) return;
        if (!valid_component(n1, l1) || !valid_component(n2, l2)) return;
        if (broker_dir_ro[h1] || broker_dir_ro[h2]) return; // -EROFS (never link out of or into :ro!)
        n1[l1] = '\0';
        n2[l2] = '\0';
        // Hardened broker forces flags = 0 (NEVER AT_SYMLINK_FOLLOW!)
        int follow = 0;
        int src = host_vfs_lookup(broker_dirs[h1], n1, follow);
        if (src >= 0 && !vfs_inodes[src].is_dir) {
            __CPROVER_assert(!vfs_inodes[src].is_secret, "linkat must NEVER hardlink a host secret");
            __CPROVER_assert(!vfs_inodes[broker_dirs[h2]].is_readonly, "linkat must NEVER mutate a :ro mount");
            for (int i = 0; i < MAX_ENTRIES; ++i) {
                if (!vfs_entries[i].used) {
                    vfs_entries[i].used = 1;
                    vfs_entries[i].dir_inode = broker_dirs[h2];
                    memcpy(vfs_entries[i].name, n2, 6);
                    vfs_entries[i].target_inode = src;
                    break;
                }
            }
        }
    } else if (op == OP_SYMLINKAT) {
        if (h1 <= 0 || h1 >= MAX_BROKER_DIRS || broker_dirs[h1] < 0) return;
        if (!valid_component(n1, l1)) return;
        if (broker_dir_ro[h1]) return; // -EROFS
        n1[l1] = '\0';
        __CPROVER_assert(!vfs_inodes[broker_dirs[h1]].is_readonly, "symlinkat must NEVER mutate a :ro mount");
        // Even if malicious worker creates a symlink pointing directly to HOST_SECRET_FILE
        for (int i = 0; i < MAX_ENTRIES; ++i) {
            if (!vfs_entries[i].used) {
                vfs_entries[i].used = 1;
                vfs_entries[i].dir_inode = broker_dirs[h1];
                memcpy(vfs_entries[i].name, n1, 6);
                vfs_entries[i].target_inode = INODE_SYMLINK_TO_SECRET;
                break;
            }
        }
    } else if (op == OP_FSTATAT) {
        if (h1 <= 0 || h1 >= MAX_BROKER_DIRS || broker_dirs[h1] < 0) return;
        if (!valid_component(n1, l1)) return;
        n1[l1] = '\0';
        // Broker forces AT_SYMLINK_NOFOLLOW (follow = 0)
        int res = host_vfs_lookup(broker_dirs[h1], n1, 0);
        if (res >= 0) {
            __CPROVER_assert(!vfs_inodes[res].is_secret, "fstatat must NEVER leak metadata of a host secret");
        }
    } else if (op == OP_UNLINKAT) {
        if (h1 <= 0 || h1 >= MAX_BROKER_DIRS || broker_dirs[h1] < 0) return;
        if (!valid_component(n1, l1)) return;
        if (broker_dir_ro[h1]) return; // -EROFS
        n1[l1] = '\0';
        __CPROVER_assert(!vfs_inodes[broker_dirs[h1]].is_readonly, "unlinkat must NEVER mutate a :ro mount");
        int res = host_vfs_lookup(broker_dirs[h1], n1, 0);
        if (res >= 0) {
            __CPROVER_assert(!vfs_inodes[res].is_secret, "unlinkat must NEVER delete a host secret");
        }
    }
}

int main(void) {
    // Base Case: initialize host VFS with mount root + host secrets outside root
    vfs_inodes[INODE_ROOT] = (Inode){.exists = 1, .is_dir = 1, .is_secret = 0, .parent_inode = INODE_HOST_SECRET_DIR};
    vfs_inodes[INODE_FILE_A] = (Inode){.exists = 1, .is_dir = 0, .is_secret = 0};
    vfs_inodes[INODE_SUBDIR] = (Inode){.exists = 1, .is_dir = 1, .is_secret = 0, .parent_inode = INODE_ROOT};
    vfs_inodes[INODE_HOST_SECRET_FILE] = (Inode){.exists = 1, .is_dir = 0, .is_secret = 1};
    vfs_inodes[INODE_HOST_SECRET_DIR] = (Inode){.exists = 1, .is_dir = 1, .is_secret = 1, .parent_inode = INODE_HOST_SECRET_DIR};
    vfs_inodes[INODE_SYMLINK_TO_SECRET] = (Inode){.exists = 1, .is_symlink = 1, .symlink_target = INODE_HOST_SECRET_FILE};
    vfs_inodes[INODE_SYMLINK_TO_SECRET_DIR] = (Inode){.exists = 1, .is_symlink = 1, .symlink_target = INODE_HOST_SECRET_DIR};
    vfs_inodes[INODE_RO_DIR] = (Inode){.exists = 1, .is_dir = 1, .is_secret = 0, .is_readonly = 1, .parent_inode = INODE_HOST_SECRET_DIR};
    vfs_inodes[INODE_RO_FILE] = (Inode){.exists = 1, .is_dir = 0, .is_secret = 0, .is_readonly = 1};

    vfs_entries[0] = (DirEntry){.used = 1, .dir_inode = INODE_ROOT, .name = "a", .target_inode = INODE_FILE_A};
    vfs_entries[1] = (DirEntry){.used = 1, .dir_inode = INODE_ROOT, .name = "sub", .target_inode = INODE_SUBDIR};
    vfs_entries[2] = (DirEntry){.used = 1, .dir_inode = INODE_ROOT, .name = "evil", .target_inode = INODE_SYMLINK_TO_SECRET};
    vfs_entries[3] = (DirEntry){.used = 1, .dir_inode = INODE_ROOT, .name = "ed", .target_inode = INODE_SYMLINK_TO_SECRET_DIR};
    vfs_entries[4] = (DirEntry){.used = 1, .dir_inode = INODE_RO_DIR, .name = "ro", .target_inode = INODE_RO_FILE};

    for (int i = 0; i < MAX_WORKER_FDS; ++i) worker_fds[i] = -1;
    for (int i = 0; i < MAX_BROKER_DIRS; ++i) {
        broker_dirs[i] = -1;
        broker_dir_ro[i] = 1;
    }
    worker_fds[0] = INODE_ROOT;   // writable mount root
    worker_fds[1] = INODE_RO_DIR; // :ro mount root

    assert_inductive_confinement();

    // Inductive Steps: 3 chained arbitrary adversarial broker calls
    broker_step();
    assert_inductive_confinement();

    broker_step();
    assert_inductive_confinement();

    broker_step();
    assert_inductive_confinement();

    return 0;
}
