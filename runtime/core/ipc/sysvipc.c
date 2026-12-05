#include "core/ipc/sysvipc.h"
#include "core/errno_map.h"
#include "core/mm/mm.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"

#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum {
    SYSV_MAX_MSGQ      = 16,
    SYSV_MAX_MSGS      = 32,
    SYSV_MAX_MSG_BYTES = 512,
    SYSV_MAX_SEMS      = 16,
    SYSV_MAX_NSEMS     = 32,
    SYSV_MAX_SHM       = 16,
    SYSV_SHM_SLOT_SIZE = 4 * 1024 * 1024, // 4 MiB per shm slot (sparse on APFS, multiple of 16 KiB page)
    SYSV_MAX_ATTACH    = 64,

    LINUX_IPC_PRIVATE  = 0,
    LINUX_IPC_CREAT    = 0x200,
    LINUX_IPC_EXCL     = 0x400,
    LINUX_IPC_NOWAIT   = 0x800,
    LINUX_IPC_RMID     = 0,
    LINUX_IPC_SET      = 1,
    LINUX_IPC_STAT     = 2,

    LINUX_MSG_NOERROR  = 0x1000,
    LINUX_SHM_RDONLY   = 0x1000,

    LINUX_SEM_GETPID   = 11,
    LINUX_SEM_GETVAL   = 12,
    LINUX_SEM_GETALL   = 13,
    LINUX_SEM_GETNCNT  = 14,
    LINUX_SEM_GETZCNT  = 15,
    LINUX_SEM_SETVAL   = 16,
    LINUX_SEM_SETALL   = 17,
};

// The caller's pid as the guest knows it, for msg_lspid, sempid and shm_cpid: the process table's
// where there is one (the arena is shared by processes of the instance), the host's otherwise.
static int32_t caller_pid(void) {
    int32_t pid = kernel_current_pid();
    return pid ? pid : (int32_t)getpid();
}


// Exact Linux 64-bit AArch64 / generic ABI layouts (verified against Alpine 3.21 musl).
typedef struct {
    int32_t  key;
    uint32_t uid, gid, cuid, cgid;
    uint32_t mode;
    uint16_t seq;
    uint16_t _pad1;
    uint64_t _unused1;
    uint64_t _unused2;
} LinuxIpcPerm;
_Static_assert(sizeof(LinuxIpcPerm) == 48, "Linux ipc_perm ABI");

typedef struct {
    LinuxIpcPerm msg_perm;
    int64_t  msg_stime;
    int64_t  msg_rtime;
    int64_t  msg_ctime;
    uint64_t msg_cbytes;
    uint64_t msg_qnum;
    uint64_t msg_qbytes;
    int32_t  msg_lspid;
    int32_t  msg_lrpid;
    uint64_t _unused[2];
} LinuxMsqidDs;
_Static_assert(sizeof(LinuxMsqidDs) == 120, "Linux msqid_ds ABI");

typedef struct {
    LinuxIpcPerm sem_perm;
    int64_t  sem_otime;
    int64_t  sem_ctime;
    uint64_t sem_nsems;
    uint64_t _unused[2];
} LinuxSemidDs;
_Static_assert(sizeof(LinuxSemidDs) == 88, "Linux semid_ds ABI");

typedef struct {
    LinuxIpcPerm shm_perm;
    uint64_t shm_segsz;
    int64_t  shm_atime;
    int64_t  shm_dtime;
    int64_t  shm_ctime;
    int32_t  shm_cpid;
    int32_t  shm_lpid;
    uint64_t shm_nattch;
    uint64_t _unused[2];
} LinuxShmidDs;
_Static_assert(sizeof(LinuxShmidDs) == 112, "Linux shmid_ds ABI");

typedef struct {
    uint16_t sem_num;
    int16_t  sem_op;
    int16_t  sem_flg;
} LinuxSembuf;
_Static_assert(sizeof(LinuxSembuf) == 6, "Linux sembuf ABI");

typedef struct {
    int64_t mtype;
    uint32_t size;
    unsigned char data[SYSV_MAX_MSG_BYTES];
} SysvMsgItem;

typedef struct {
    int in_use;
    int id;
    LinuxMsqidDs ds;
    uint32_t count;
    SysvMsgItem items[SYSV_MAX_MSGS];
} SysvMsgSlot;

typedef struct {
    int in_use;
    int id;
    LinuxSemidDs ds;
    int32_t val[SYSV_MAX_NSEMS];
    int32_t pid[SYSV_MAX_NSEMS];
    int32_t ncnt[SYSV_MAX_NSEMS];
    int32_t zcnt[SYSV_MAX_NSEMS];
} SysvSemSlot;

typedef struct {
    int in_use;
    int removed;
    int id;
    LinuxShmidDs ds;
} SysvShmSlot;

typedef struct {
    uint32_t magic;
    _Atomic uint32_t lock;
    int32_t next_id;
    SysvMsgSlot msg[SYSV_MAX_MSGQ];
    SysvSemSlot sem[SYSV_MAX_SEMS];
    SysvShmSlot shm[SYSV_MAX_SHM];
} SysvArenaHeader;

typedef struct {
    int active;
    int slot;
    uint64_t addr;
    uint64_t size;
} LocalShmAttach;

static int g_backing_fd = -1;
static SysvArenaHeader *g_arena = NULL;
static size_t g_shm_base_off = 0;
static size_t g_shm_page_size;
static LocalShmAttach g_attaches[SYSV_MAX_ATTACH];

static int ensure_arena(const KernelSysvIpcHost *host) {
    if (g_arena) return 0;
    size_t page = host->memory->page_size;
    size_t hdr_aligned = (sizeof(SysvArenaHeader) + page - 1) & ~(page - 1);
    size_t total = hdr_aligned + (size_t)SYSV_MAX_SHM * SYSV_SHM_SLOT_SIZE;
    int fd = host->open_backing(total);
    if (fd < 0) return fd;
    void *ptr = mmap(NULL, hdr_aligned, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        int e = errno;
        close(fd);
        return -linux_errno_from_posix(e);
    }
    flock(fd, LOCK_EX);
    SysvArenaHeader *h = (SysvArenaHeader *)ptr;
    if (h->magic != 0x56495045u) {
        memset(h, 0, sizeof(*h));
        atomic_init(&h->lock, 0u);
        h->magic = 0x56495045u;
        h->next_id = 100;
    }
    flock(fd, LOCK_UN);
    g_backing_fd = fd;
    g_arena = h;
    g_shm_base_off = hdr_aligned;
    g_shm_page_size = page;
    return 0;
}

static void arena_lock(void) {
    while (atomic_exchange_explicit(&g_arena->lock, 1u, memory_order_acquire) != 0u)
        sched_yield();
}

static void arena_unlock(void) {
    atomic_store_explicit(&g_arena->lock, 0u, memory_order_release);
}

// ipcperms: may the caller use an object as `flag` asks (its low nine bits: 0444 to read, 0222 to
// write, or the bits a get asks for)? The owner's bits for its owner or creator, the group's for
// a member of its group or its creator's, the others' else; CAP_IPC_OWNER grants all. 0 or -EACCES.
static int ipc_permitted(const LinuxIpcPerm *p, unsigned flag) {
    const KernelCredentials *cred = kernel_cred_current();
    unsigned requested = (flag >> 6 | flag >> 3 | flag) & 7, granted = p->mode;
    if (cred->euid == p->cuid || cred->euid == p->uid) granted >>= 6;
    else if (kernel_cred_in_group(cred, p->cgid) || kernel_cred_in_group(cred, p->gid)) granted >>= 3;
    if (requested & ~granted & 7 && !kernel_cred_capable(cred, KERNEL_CAP_IPC_OWNER)) return -LINUX_EACCES;
    return 0;
}

// IPC_SET and IPC_RMID: the owner, the creator, or CAP_SYS_ADMIN. 0 or -EPERM.
static int ipc_owner(const LinuxIpcPerm *p) {
    const KernelCredentials *cred = kernel_cred_current();
    return cred->euid == p->uid || cred->euid == p->cuid || kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN)
               ? 0
               : -LINUX_EPERM;
}

static void init_perm(LinuxIpcPerm *p, int32_t key, uint32_t mode, uint16_t seq) {
    uint32_t uid = kernel_cred_current()->euid;
    uint32_t gid = kernel_cred_current()->egid;
    memset(p, 0, sizeof(*p));
    p->key = key;
    p->uid = p->cuid = uid;
    p->gid = p->cgid = gid;
    p->mode = mode & 0777u;
    p->seq = seq;
}


// ---- Message Queues ----

static int64_t do_msgget(int32_t key, int32_t msgflg) {
    arena_lock();
    if (key != LINUX_IPC_PRIVATE) {
        for (int i = 0; i < SYSV_MAX_MSGQ; ++i) {
            if (g_arena->msg[i].in_use && g_arena->msg[i].ds.msg_perm.key == key) {
                int id = g_arena->msg[i].id;
                LinuxIpcPerm perm = g_arena->msg[i].ds.msg_perm;
                arena_unlock();
                if ((msgflg & (LINUX_IPC_CREAT | LINUX_IPC_EXCL)) == (LINUX_IPC_CREAT | LINUX_IPC_EXCL))
                    return -LINUX_EEXIST;
                int error = ipc_permitted(&perm, (unsigned)msgflg & 0777u);
                return error ? error : id;
            }
        }
        if (!(msgflg & LINUX_IPC_CREAT)) { arena_unlock(); return -LINUX_ENOENT; }
    }
    int slot = -1;
    for (int i = 0; i < SYSV_MAX_MSGQ; ++i)
        if (!g_arena->msg[i].in_use) { slot = i; break; }
    if (slot < 0) { arena_unlock(); return -LINUX_ENOSPC; }
    SysvMsgSlot *q = &g_arena->msg[slot];
    memset(q, 0, sizeof(*q));
    q->in_use = 1;
    q->id = g_arena->next_id++;
    init_perm(&q->ds.msg_perm, key, (uint32_t)msgflg, (uint16_t)q->id);
    q->ds.msg_ctime = (int64_t)time(NULL);
    q->ds.msg_qbytes = 16384;
    int id = q->id;
    arena_unlock();
    return id;
}

static SysvMsgSlot *find_msg_locked(int id) {
    for (int i = 0; i < SYSV_MAX_MSGQ; ++i)
        if (g_arena->msg[i].in_use && g_arena->msg[i].id == id) return &g_arena->msg[i];
    return NULL;
}

static int64_t do_msgctl(const GuestMemory *m, int id, int cmd, uint64_t buf_addr) {
    cmd &= ~0x100; // Strip IPC_64 if present
    arena_lock();
    SysvMsgSlot *q = find_msg_locked(id);
    if (!q) { arena_unlock(); return -LINUX_EINVAL; }
    int64_t ret = cmd == LINUX_IPC_RMID || cmd == LINUX_IPC_SET ? ipc_owner(&q->ds.msg_perm)
                  : cmd == LINUX_IPC_STAT                       ? ipc_permitted(&q->ds.msg_perm, 0444)
                                                                : 0;
    if (ret) { arena_unlock(); return ret; }
    if (cmd == LINUX_IPC_RMID) {
        memset(q, 0, sizeof(*q));
    } else if (cmd == LINUX_IPC_STAT) {
        LinuxMsqidDs snap = q->ds;
        arena_unlock();
        return guest_copy_out(m, buf_addr, &snap, sizeof(snap));
    } else if (cmd == LINUX_IPC_SET) {
        LinuxMsqidDs in;
        arena_unlock();
        int err = guest_copy_in(m, buf_addr, &in, sizeof(in));
        if (err) return err;
        arena_lock();
        q = find_msg_locked(id);
        if (!q) { arena_unlock(); return -LINUX_EINVAL; }
        q->ds.msg_perm.uid = in.msg_perm.uid;
        q->ds.msg_perm.gid = in.msg_perm.gid;
        q->ds.msg_perm.mode = in.msg_perm.mode & 0777u;
        q->ds.msg_qbytes = in.msg_qbytes;
        q->ds.msg_ctime = (int64_t)time(NULL);
    } else {
        ret = -LINUX_EINVAL;
    }
    arena_unlock();
    return ret;
}

static int64_t do_msgsnd(const KernelSysvIpcHost *host, int id, uint64_t msgp, size_t msgsz, int msgflg) {
    if (msgsz > SYSV_MAX_MSG_BYTES) return -LINUX_EINVAL;
    int64_t mtype = 0;
    if (guest_copy_in(host->memory, msgp, &mtype, sizeof(mtype))) return -LINUX_EFAULT;
    if (mtype <= 0) return -LINUX_EINVAL;
    unsigned char buf[SYSV_MAX_MSG_BYTES];
    if (msgsz && guest_copy_in(host->memory, msgp + sizeof(mtype), buf, msgsz)) return -LINUX_EFAULT;
    for (;;) {
        arena_lock();
        SysvMsgSlot *q = find_msg_locked(id);
        if (!q) { arena_unlock(); return -LINUX_EINVAL; }
        int error = ipc_permitted(&q->ds.msg_perm, 0222);
        if (error) { arena_unlock(); return error; }
        if (q->count < SYSV_MAX_MSGS && q->ds.msg_cbytes + msgsz <= q->ds.msg_qbytes) {
            SysvMsgItem *it = &q->items[q->count++];
            it->mtype = mtype;
            it->size = (uint32_t)msgsz;
            if (msgsz) memcpy(it->data, buf, msgsz);
            q->ds.msg_cbytes += msgsz;
            q->ds.msg_qnum = q->count;
            q->ds.msg_lspid = caller_pid();
            q->ds.msg_stime = (int64_t)time(NULL);
            arena_unlock();
            return 0;
        }
        arena_unlock();
        if (msgflg & LINUX_IPC_NOWAIT) return -LINUX_EAGAIN;
        host->unlock();
        usleep(1000);
        host->lock();
    }
}

static int64_t do_msgrcv(const KernelSysvIpcHost *host, int id, uint64_t msgp, size_t msgsz,
                         int64_t msgtyp, int msgflg) {
    for (;;) {
        arena_lock();
        SysvMsgSlot *q = find_msg_locked(id);
        if (!q) { arena_unlock(); return -LINUX_EINVAL; }
        int error = ipc_permitted(&q->ds.msg_perm, 0444);
        if (error) { arena_unlock(); return error; }
        int pick = -1;
        if (msgtyp == 0) {
            if (q->count > 0) pick = 0;
        } else if (msgtyp > 0) {
            for (uint32_t i = 0; i < q->count; ++i)
                if (q->items[i].mtype == msgtyp) { pick = (int)i; break; }
        } else {
            int64_t limit = -msgtyp;
            int64_t best = INT64_MAX;
            for (uint32_t i = 0; i < q->count; ++i) {
                if (q->items[i].mtype <= limit && q->items[i].mtype < best) {
                    best = q->items[i].mtype;
                    pick = (int)i;
                }
            }
        }
        if (pick >= 0) {
            SysvMsgItem item = q->items[pick];
            if (item.size > msgsz && !(msgflg & LINUX_MSG_NOERROR)) {
                arena_unlock();
                return -LINUX_E2BIG;
            }
            size_t copy_n = item.size > msgsz ? msgsz : item.size;
            if ((uint32_t)pick + 1 < q->count)
                memmove(&q->items[pick], &q->items[pick + 1],
                        (q->count - (uint32_t)pick - 1) * sizeof(q->items[0]));
            --q->count;
            q->ds.msg_cbytes = q->ds.msg_cbytes >= item.size ? q->ds.msg_cbytes - item.size : 0;
            q->ds.msg_qnum = q->count;
            q->ds.msg_lrpid = caller_pid();
            q->ds.msg_rtime = (int64_t)time(NULL);
            arena_unlock();
            if (guest_copy_out(host->memory, msgp, &item.mtype, sizeof(item.mtype))) return -LINUX_EFAULT;
            if (copy_n && guest_copy_out(host->memory, msgp + sizeof(item.mtype), item.data, copy_n))
                return -LINUX_EFAULT;
            return (int64_t)copy_n;
        }
        arena_unlock();
        if (msgflg & LINUX_IPC_NOWAIT) return -LINUX_ENOMSG;
        host->unlock();
        usleep(1000);
        host->lock();
    }
}

// ---- Semaphores ----

static int64_t do_semget(int32_t key, int32_t nsems, int32_t semflg) {
    if (nsems < 0 || nsems > SYSV_MAX_NSEMS) return -LINUX_EINVAL;
    arena_lock();
    if (key != LINUX_IPC_PRIVATE) {
        for (int i = 0; i < SYSV_MAX_SEMS; ++i) {
            if (g_arena->sem[i].in_use && g_arena->sem[i].ds.sem_perm.key == key) {
                int id = g_arena->sem[i].id;
                uint64_t cur_n = g_arena->sem[i].ds.sem_nsems;
                LinuxIpcPerm perm = g_arena->sem[i].ds.sem_perm;
                arena_unlock();
                if ((semflg & (LINUX_IPC_CREAT | LINUX_IPC_EXCL)) == (LINUX_IPC_CREAT | LINUX_IPC_EXCL))
                    return -LINUX_EEXIST;
                int error = ipc_permitted(&perm, (unsigned)semflg & 0777u);
                if (error) return error;
                if (nsems > 0 && (uint64_t)nsems > cur_n) return -LINUX_EINVAL;
                return id;
            }
        }
        if (!(semflg & LINUX_IPC_CREAT)) { arena_unlock(); return -LINUX_ENOENT; }
    }
    if (nsems <= 0) { arena_unlock(); return -LINUX_EINVAL; }
    int slot = -1;
    for (int i = 0; i < SYSV_MAX_SEMS; ++i)
        if (!g_arena->sem[i].in_use) { slot = i; break; }
    if (slot < 0) { arena_unlock(); return -LINUX_ENOSPC; }
    SysvSemSlot *s = &g_arena->sem[slot];
    memset(s, 0, sizeof(*s));
    s->in_use = 1;
    s->id = g_arena->next_id++;
    init_perm(&s->ds.sem_perm, key, (uint32_t)semflg, (uint16_t)s->id);
    s->ds.sem_ctime = (int64_t)time(NULL);
    s->ds.sem_nsems = (uint64_t)nsems;
    int id = s->id;
    arena_unlock();
    return id;
}

static SysvSemSlot *find_sem_locked(int id) {
    for (int i = 0; i < SYSV_MAX_SEMS; ++i)
        if (g_arena->sem[i].in_use && g_arena->sem[i].id == id) return &g_arena->sem[i];
    return NULL;
}

static int64_t do_semctl(const GuestMemory *m, int id, int semnum, int cmd, uint64_t arg) {
    cmd &= ~0x100;
    arena_lock();
    SysvSemSlot *s = find_sem_locked(id);
    if (!s) { arena_unlock(); return -LINUX_EINVAL; }
    int64_t ret = cmd == LINUX_IPC_RMID || cmd == LINUX_IPC_SET ? ipc_owner(&s->ds.sem_perm)
                  : ipc_permitted(&s->ds.sem_perm, cmd == LINUX_SEM_SETVAL || cmd == LINUX_SEM_SETALL ? 0222 : 0444);
    if (ret) { arena_unlock(); return ret; }
    switch (cmd) {
    case LINUX_IPC_RMID:
        memset(s, 0, sizeof(*s));
        break;
    case LINUX_IPC_STAT: {
        LinuxSemidDs snap = s->ds;
        arena_unlock();
        return guest_copy_out(m, arg, &snap, sizeof(snap));
    }
    case LINUX_IPC_SET: {
        LinuxSemidDs in;
        arena_unlock();
        int err = guest_copy_in(m, arg, &in, sizeof(in));
        if (err) return err;
        arena_lock();
        s = find_sem_locked(id);
        if (!s) { arena_unlock(); return -LINUX_EINVAL; }
        s->ds.sem_perm.uid = in.sem_perm.uid;
        s->ds.sem_perm.gid = in.sem_perm.gid;
        s->ds.sem_perm.mode = in.sem_perm.mode & 0777u;
        s->ds.sem_ctime = (int64_t)time(NULL);
        break;
    }
    case LINUX_SEM_GETVAL:
        if (semnum < 0 || (uint64_t)semnum >= s->ds.sem_nsems) ret = -LINUX_EINVAL;
        else ret = s->val[semnum];
        break;
    case LINUX_SEM_SETVAL:
        if (semnum < 0 || (uint64_t)semnum >= s->ds.sem_nsems) ret = -LINUX_EINVAL;
        else {
            s->val[semnum] = (int32_t)arg;
            s->pid[semnum] = caller_pid();
            s->ds.sem_ctime = (int64_t)time(NULL);
        }
        break;
    case LINUX_SEM_GETPID:
        if (semnum < 0 || (uint64_t)semnum >= s->ds.sem_nsems) ret = -LINUX_EINVAL;
        else ret = s->pid[semnum];
        break;
    case LINUX_SEM_GETNCNT:
        if (semnum < 0 || (uint64_t)semnum >= s->ds.sem_nsems) ret = -LINUX_EINVAL;
        else ret = s->ncnt[semnum];
        break;
    case LINUX_SEM_GETZCNT:
        if (semnum < 0 || (uint64_t)semnum >= s->ds.sem_nsems) ret = -LINUX_EINVAL;
        else ret = s->zcnt[semnum];
        break;
    case LINUX_SEM_GETALL: {
        uint16_t arr[SYSV_MAX_NSEMS];
        size_t n = (size_t)s->ds.sem_nsems;
        for (size_t i = 0; i < n; ++i) arr[i] = (uint16_t)s->val[i];
        arena_unlock();
        return guest_copy_out(m, arg, arr, n * sizeof(uint16_t));
    }
    case LINUX_SEM_SETALL: {
        uint16_t arr[SYSV_MAX_NSEMS];
        size_t n = (size_t)s->ds.sem_nsems;
        arena_unlock();
        int err = guest_copy_in(m, arg, arr, n * sizeof(uint16_t));
        if (err) return err;
        arena_lock();
        s = find_sem_locked(id);
        if (!s) { arena_unlock(); return -LINUX_EINVAL; }
        for (size_t i = 0; i < n; ++i) s->val[i] = arr[i];
        s->ds.sem_ctime = (int64_t)time(NULL);
        break;
    }
    default:
        ret = -LINUX_EINVAL;
        break;
    }
    arena_unlock();
    return ret;
}

static int64_t do_semop(const KernelSysvIpcHost *host, int id, uint64_t sops_addr, size_t nsops,
                        uint64_t timeout_addr) {
    if (!nsops || nsops > 32) return -LINUX_EINVAL;
    LinuxSembuf sops[32];
    if (guest_copy_in(host->memory, sops_addr, sops, nsops * sizeof(sops[0]))) return -LINUX_EFAULT;
    struct timespec dl = {0, 0};
    int has_dl = 0;
    if (timeout_addr) {
        int64_t ts[2];
        if (guest_copy_in(host->memory, timeout_addr, ts, sizeof(ts))) return -LINUX_EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -LINUX_EINVAL;
        clock_gettime(CLOCK_MONOTONIC, &dl);
        dl.tv_sec += (time_t)ts[0];
        dl.tv_nsec += (long)ts[1];
        if (dl.tv_nsec >= 1000000000L) { dl.tv_sec += 1; dl.tv_nsec -= 1000000000L; }
        has_dl = 1;
    }
    for (;;) {
        arena_lock();
        SysvSemSlot *s = find_sem_locked(id);
        if (!s) { arena_unlock(); return -LINUX_EINVAL; }
        int alters = 0;
        for (size_t i = 0; i < nsops; ++i) alters |= sops[i].sem_op != 0;
        int error = ipc_permitted(&s->ds.sem_perm, alters ? 0222 : 0444);
        if (error) { arena_unlock(); return error; }
        int32_t trial[SYSV_MAX_NSEMS];
        memcpy(trial, s->val, sizeof(trial));
        int ok = 1, nowait = 0, bad_num = 0;
        for (size_t i = 0; i < nsops; ++i) {
            if (sops[i].sem_num >= s->ds.sem_nsems) { bad_num = 1; break; }
            if (sops[i].sem_flg & LINUX_IPC_NOWAIT) nowait = 1;
            int32_t v = trial[sops[i].sem_num];
            if (sops[i].sem_op == 0) {
                if (v != 0) ok = 0;
            } else if (sops[i].sem_op < 0) {
                if (v + sops[i].sem_op < 0) ok = 0;
                else trial[sops[i].sem_num] = v + sops[i].sem_op;
            } else {
                trial[sops[i].sem_num] = v + sops[i].sem_op;
            }
        }
        if (bad_num) { arena_unlock(); return -LINUX_EFBIG; }
        if (ok) {
            memcpy(s->val, trial, sizeof(trial));
            int32_t mypid = caller_pid();
            for (size_t i = 0; i < nsops; ++i) s->pid[sops[i].sem_num] = mypid;
            s->ds.sem_otime = (int64_t)time(NULL);
            arena_unlock();
            return 0;
        }
        arena_unlock();
        if (nowait) return -LINUX_EAGAIN;
        if (has_dl) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec > dl.tv_sec || (now.tv_sec == dl.tv_sec && now.tv_nsec >= dl.tv_nsec))
                return -LINUX_EAGAIN;
        }
        host->unlock();
        usleep(1000);
        host->lock();
    }
}

// ---- Shared Memory ----

static int64_t do_shmget(int32_t key, size_t size, int32_t shmflg) {
    arena_lock();
    if (key != LINUX_IPC_PRIVATE) {
        for (int i = 0; i < SYSV_MAX_SHM; ++i) {
            if (g_arena->shm[i].in_use && !g_arena->shm[i].removed &&
                g_arena->shm[i].ds.shm_perm.key == key) {
                int id = g_arena->shm[i].id;
                uint64_t cur_sz = g_arena->shm[i].ds.shm_segsz;
                LinuxIpcPerm perm = g_arena->shm[i].ds.shm_perm;
                arena_unlock();
                if ((shmflg & (LINUX_IPC_CREAT | LINUX_IPC_EXCL)) == (LINUX_IPC_CREAT | LINUX_IPC_EXCL))
                    return -LINUX_EEXIST;
                int error = ipc_permitted(&perm, (unsigned)shmflg & 0777u);
                if (error) return error;
                if (size > 0 && size > cur_sz) return -LINUX_EINVAL;
                return id;
            }
        }
        if (!(shmflg & LINUX_IPC_CREAT)) { arena_unlock(); return -LINUX_ENOENT; }
    }
    if (size == 0 || size > SYSV_SHM_SLOT_SIZE) { arena_unlock(); return -LINUX_EINVAL; }
    int slot = -1;
    for (int i = 0; i < SYSV_MAX_SHM; ++i)
        if (!g_arena->shm[i].in_use) { slot = i; break; }
    if (slot < 0) { arena_unlock(); return -LINUX_ENOSPC; }
    SysvShmSlot *sh = &g_arena->shm[slot];
    memset(sh, 0, sizeof(*sh));
    sh->in_use = 1;
    sh->id = g_arena->next_id++;
    init_perm(&sh->ds.shm_perm, key, (uint32_t)shmflg, (uint16_t)sh->id);
    sh->ds.shm_segsz = size;
    sh->ds.shm_ctime = (int64_t)time(NULL);
    sh->ds.shm_cpid = caller_pid();
    // Zero-initialize backing slice for the fresh segment.
    off_t off = (off_t)(g_shm_base_off + (size_t)slot * SYSV_SHM_SLOT_SIZE);
    static const unsigned char zeros[65536];
    size_t span = (size + g_shm_page_size - 1) & ~(g_shm_page_size - 1);
    for (size_t done = 0; done < span;) {
        size_t chunk = span - done > sizeof(zeros) ? sizeof(zeros) : span - done;
        ssize_t wrote = pwrite(g_backing_fd, zeros, chunk, off + (off_t)done);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) {
            // A segment whose old contents could not be cleared must not be handed out.
            sh->in_use = 0;
            arena_unlock();
            return -LINUX_ENOMEM;
        }
        done += (size_t)wrote;
    }
    int id = sh->id;
    arena_unlock();
    return id;
}

static int find_shm_slot_locked(int id) {
    for (int i = 0; i < SYSV_MAX_SHM; ++i)
        if (g_arena->shm[i].in_use && g_arena->shm[i].id == id) return i;
    return -1;
}

static int64_t do_shmctl(const GuestMemory *m, int id, int cmd, uint64_t buf_addr) {
    cmd &= ~0x100;
    arena_lock();
    int slot = find_shm_slot_locked(id);
    if (slot < 0) { arena_unlock(); return -LINUX_EINVAL; }
    SysvShmSlot *sh = &g_arena->shm[slot];
    int64_t ret = cmd == LINUX_IPC_RMID || cmd == LINUX_IPC_SET ? ipc_owner(&sh->ds.shm_perm)
                  : cmd == LINUX_IPC_STAT                       ? ipc_permitted(&sh->ds.shm_perm, 0444)
                                                                : 0;
    if (ret) { arena_unlock(); return ret; }
    if (cmd == LINUX_IPC_RMID) {
        sh->removed = 1;
        sh->ds.shm_perm.key = 0;
        if (sh->ds.shm_nattch == 0) memset(sh, 0, sizeof(*sh));
    } else if (cmd == LINUX_IPC_STAT) {
        LinuxShmidDs snap = sh->ds;
        arena_unlock();
        return guest_copy_out(m, buf_addr, &snap, sizeof(snap));
    } else if (cmd == LINUX_IPC_SET) {
        LinuxShmidDs in;
        arena_unlock();
        int err = guest_copy_in(m, buf_addr, &in, sizeof(in));
        if (err) return err;
        arena_lock();
        slot = find_shm_slot_locked(id);
        if (slot < 0) { arena_unlock(); return -LINUX_EINVAL; }
        sh = &g_arena->shm[slot];
        sh->ds.shm_perm.uid = in.shm_perm.uid;
        sh->ds.shm_perm.gid = in.shm_perm.gid;
        sh->ds.shm_perm.mode = in.shm_perm.mode & 0777u;
        sh->ds.shm_ctime = (int64_t)time(NULL);
    } else {
        ret = -LINUX_EINVAL;
    }
    arena_unlock();
    return ret;
}

static int64_t do_shmat(const KernelSysvIpcHost *host, int id, uint64_t shmaddr, int shmflg) {
    if (shmaddr != 0) return -LINUX_EINVAL;
    arena_lock();
    int slot = find_shm_slot_locked(id);
    if (slot < 0) { arena_unlock(); return -LINUX_EINVAL; }
    SysvShmSlot *sh = &g_arena->shm[slot];
    int error = ipc_permitted(&sh->ds.shm_perm, shmflg & LINUX_SHM_RDONLY ? 0444 : 0666);
    if (error) { arena_unlock(); return error; }
    size_t page = host->memory->page_size;
    size_t aligned = (sh->ds.shm_segsz + page - 1) & ~(page - 1);
    int attachment = 0;
    while (attachment < SYSV_MAX_ATTACH && g_attaches[attachment].active) ++attachment;
    if (attachment == SYSV_MAX_ATTACH) {
        arena_unlock();
        return -LINUX_EMFILE;
    }
    int readonly = (shmflg & LINUX_SHM_RDONLY) != 0;
    unsigned perms = GUEST_READ | (readonly ? 0 : GUEST_WRITE);
    uint64_t offset = g_shm_base_off + (size_t)slot * SYSV_SHM_SLOT_SIZE;
    int64_t addr;
    if (host->map_shared) {
        perms |= GUEST_SYSV_SHARED | GUEST_SHARED | (readonly ? GUEST_SHARED_NO_WRITE : 0);
        addr = host->map_shared(aligned, perms, g_backing_fd, offset);
    } else {
        int prot = PROT_READ | (readonly ? 0 : PROT_WRITE);
        void *ptr = mmap(NULL, aligned, prot, MAP_SHARED, g_backing_fd, (off_t)offset);
        addr = ptr == MAP_FAILED ? -linux_errno_from_posix(errno) : (int64_t)(uintptr_t)ptr;
        if (addr >= 0 && (error = host->map_add((uintptr_t)ptr, aligned, perms))) {
            munmap(ptr, aligned);
            addr = error;
        }
    }
    if (addr < 0) {
        arena_unlock();
        return addr;
    }
    g_attaches[attachment] = (LocalShmAttach){.active = 1, .slot = slot, .addr = (uint64_t)addr, .size = aligned};
    ++sh->ds.shm_nattch;
    sh->ds.shm_lpid = caller_pid();
    sh->ds.shm_atime = (int64_t)time(NULL);
    arena_unlock();
    return addr;
}

static int64_t do_shmdt(const KernelSysvIpcHost *host, uint64_t addr) {
    int idx = -1;
    for (int i = 0; i < SYSV_MAX_ATTACH; ++i)
        if (g_attaches[i].active && g_attaches[i].addr == addr) { idx = i; break; }
    if (idx < 0) return -LINUX_EINVAL;
    int slot = g_attaches[idx].slot;
    uint64_t size = g_attaches[idx].size;
    if (host->unmap_shared) {
        int error = host->unmap_shared(addr, size);
        if (error) return error;
    } else {
        host->map_remove(addr, size);
        munmap((void *)(uintptr_t)addr, (size_t)size);
    }
    g_attaches[idx].active = 0;
    arena_lock();
    if (slot >= 0 && slot < SYSV_MAX_SHM && g_arena->shm[slot].in_use) {
        SysvShmSlot *sh = &g_arena->shm[slot];
        if (sh->ds.shm_nattch > 0) --sh->ds.shm_nattch;
        sh->ds.shm_lpid = caller_pid();
        sh->ds.shm_dtime = (int64_t)time(NULL);
        if (sh->removed && sh->ds.shm_nattch == 0) memset(sh, 0, sizeof(*sh));
    }
    arena_unlock();
    return 0;
}

void kernel_sysvipc_on_exec(void) {
    if (g_arena) {
        arena_lock();
        for (int i = 0; i < SYSV_MAX_ATTACH; ++i) {
            if (!g_attaches[i].active) continue;
            int slot = g_attaches[i].slot;
            if (slot >= 0 && slot < SYSV_MAX_SHM && g_arena->shm[slot].in_use) {
                SysvShmSlot *sh = &g_arena->shm[slot];
                if (sh->ds.shm_nattch > 0) --sh->ds.shm_nattch;
                if (sh->removed && sh->ds.shm_nattch == 0) memset(sh, 0, sizeof(*sh));
            }
        }
        arena_unlock();
    }
    memset(g_attaches, 0, sizeof(g_attaches));
}

void kernel_sysvipc_after_fork(void) {
    if (!g_arena) return;
    arena_lock();
    for (int i = 0; i < SYSV_MAX_ATTACH; ++i) {
        if (!g_attaches[i].active) continue;
        int slot = g_attaches[i].slot;
        if (slot >= 0 && slot < SYSV_MAX_SHM && g_arena->shm[slot].in_use)
            ++g_arena->shm[slot].ds.shm_nattch;
    }
    arena_unlock();
}

int64_t kernel_sysvipc_op(const KernelSysvIpcHost *host, uint64_t op, const uint64_t args[5]) {
    int err = ensure_arena(host);
    if (err < 0) return err;
    switch (op) {
    case SYSV_OP_MSGGET:     return do_msgget((int32_t)args[0], (int32_t)args[1]);
    case SYSV_OP_MSGCTL:     return do_msgctl(host->memory, (int)args[0], (int)args[1], args[2]);
    case SYSV_OP_MSGRCV:     return do_msgrcv(host, (int)args[0], args[1], (size_t)args[2], (int64_t)args[3], (int)args[4]);
    case SYSV_OP_MSGSND:     return do_msgsnd(host, (int)args[0], args[1], (size_t)args[2], (int)args[3]);
    case SYSV_OP_SEMGET:     return do_semget((int32_t)args[0], (int32_t)args[1], (int32_t)args[2]);
    case SYSV_OP_SEMCTL:     return do_semctl(host->memory, (int)args[0], (int)args[1], (int)args[2], args[3]);
    case SYSV_OP_SEMTIMEDOP: return do_semop(host, (int)args[0], args[1], (size_t)args[2], args[3]);
    case SYSV_OP_SEMOP:      return do_semop(host, (int)args[0], args[1], (size_t)args[2], 0);
    case SYSV_OP_SHMGET:     return do_shmget((int32_t)args[0], (size_t)args[1], (int32_t)args[2]);
    case SYSV_OP_SHMCTL:     return do_shmctl(host->memory, (int)args[0], (int)args[1], args[2]);
    case SYSV_OP_SHMAT:      return do_shmat(host, (int)args[0], args[1], (int)args[2]);
    case SYSV_OP_SHMDT:      return do_shmdt(host, args[0]);
    default:                 return -LINUX_ENOSYS;
    }
}

// The checkpoint stores Linux IPC records and live segments, without the host's lock or backing fd.
static void put_perm(SnapshotWriter *out, const LinuxIpcPerm *perm) {
    snapshot_put_u32(out, (uint32_t)perm->key);
    snapshot_put_u32(out, perm->uid);
    snapshot_put_u32(out, perm->gid);
    snapshot_put_u32(out, perm->cuid);
    snapshot_put_u32(out, perm->cgid);
    snapshot_put_u32(out, perm->mode);
    snapshot_put_u16(out, perm->seq);
}

static void get_perm(SnapshotReader *in, LinuxIpcPerm *perm) {
    perm->key = (int32_t)snapshot_get_u32(in);
    perm->uid = snapshot_get_u32(in);
    perm->gid = snapshot_get_u32(in);
    perm->cuid = snapshot_get_u32(in);
    perm->cgid = snapshot_get_u32(in);
    perm->mode = snapshot_get_u32(in);
    perm->seq = snapshot_get_u16(in);
}

static int put_segment(SnapshotWriter *out, uint64_t offset, uint64_t size) {
    unsigned char bytes[16384];
    while (size) {
        size_t count = size < sizeof(bytes) ? (size_t)size : sizeof(bytes);
        ssize_t n = pread(g_backing_fd, bytes, count, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -LINUX_EIO;
        snapshot_put_bytes(out, bytes, (size_t)n);
        if (out->error) return out->error;
        offset += (uint64_t)n;
        size -= (uint64_t)n;
    }
    return 0;
}

int kernel_sysvipc_snapshot_save(SnapshotWriter *out) {
    if (!g_arena) return 0;
    arena_lock();
    int error = 0;
    for (size_t i = 0; i < SYSV_MAX_MSGQ; ++i) {
        if (g_arena->msg[i].in_use) {
            error = -LINUX_ENOTSUP;
            goto done;
        }
    }
    snapshot_put_u32(out, (uint32_t)g_arena->next_id);
    for (size_t i = 0; i < SYSV_MAX_SEMS; ++i) {
        const SysvSemSlot *slot = &g_arena->sem[i];
        snapshot_put_u32(out, slot->in_use ? (uint32_t)slot->id : 0);
        if (!slot->in_use) continue;
        put_perm(out, &slot->ds.sem_perm);
        snapshot_put_u64(out, (uint64_t)slot->ds.sem_otime);
        snapshot_put_u64(out, (uint64_t)slot->ds.sem_ctime);
        snapshot_put_u32(out, (uint32_t)slot->ds.sem_nsems);
        for (size_t j = 0; j < slot->ds.sem_nsems; ++j) {
            snapshot_put_u32(out, (uint32_t)slot->val[j]);
            snapshot_put_u32(out, (uint32_t)slot->pid[j]);
        }
    }
    for (size_t i = 0; i < SYSV_MAX_SHM; ++i) {
        const SysvShmSlot *slot = &g_arena->shm[i];
        snapshot_put_u32(out, slot->in_use ? (uint32_t)slot->id : 0);
        if (!slot->in_use) continue;
        snapshot_put_u8(out, slot->removed != 0);
        put_perm(out, &slot->ds.shm_perm);
        snapshot_put_u64(out, slot->ds.shm_segsz);
        snapshot_put_u64(out, (uint64_t)slot->ds.shm_atime);
        snapshot_put_u64(out, (uint64_t)slot->ds.shm_dtime);
        snapshot_put_u64(out, (uint64_t)slot->ds.shm_ctime);
        snapshot_put_u32(out, (uint32_t)slot->ds.shm_cpid);
        snapshot_put_u32(out, (uint32_t)slot->ds.shm_lpid);
        uint64_t attachments = 0;
        for (size_t j = 0; j < SYSV_MAX_ATTACH; ++j)
            attachments += g_attaches[j].active && g_attaches[j].slot == (int)i;
        if (attachments != slot->ds.shm_nattch) {
            error = -LINUX_EBUSY;
            goto done;
        }
        size_t mask = g_shm_page_size - 1;
        uint64_t span = (slot->ds.shm_segsz + mask) & ~mask;
        error = put_segment(out, g_shm_base_off + i * SYSV_SHM_SLOT_SIZE, span);
        if (error) goto done;
    }
    for (size_t i = 0; i < SYSV_MAX_ATTACH; ++i) {
        const LocalShmAttach *attachment = &g_attaches[i];
        snapshot_put_u64(out, attachment->active ? attachment->addr : 0);
        if (!attachment->active) continue;
        snapshot_put_u32(out, (uint32_t)attachment->slot);
        snapshot_put_u64(out, attachment->size);
    }
done:
    arena_unlock();
    return error ? error : out->error;
}

static int restore_segment(const unsigned char *data, size_t size, uint64_t offset) {
    while (size) {
        ssize_t n = pwrite(g_backing_fd, data, size, (off_t)offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -LINUX_EIO;
        size -= (size_t)n;
        data += n;
        offset += (uint64_t)n;
    }
    return 0;
}

int kernel_sysvipc_snapshot_restore(const KernelSysvIpcHost *host, SnapshotReader *in, uint64_t low, uint64_t high) {
    if (g_arena) return -LINUX_EINVAL;
    int error = ensure_arena(host);
    if (error) return error;
    uint32_t next_id = snapshot_get_u32(in);
    if (next_id < 100 || next_id > INT32_MAX) return -LINUX_EINVAL;
    g_arena->next_id = (int32_t)next_id;
    for (size_t i = 0; i < SYSV_MAX_SEMS; ++i) {
        uint32_t id = snapshot_get_u32(in);
        if (!id) continue;
        if (id < 100 || id >= next_id) return -LINUX_EINVAL;
        SysvSemSlot *slot = &g_arena->sem[i];
        slot->id = (int)id;
        slot->in_use = 1;
        get_perm(in, &slot->ds.sem_perm);
        slot->ds.sem_otime = (int64_t)snapshot_get_u64(in);
        slot->ds.sem_ctime = (int64_t)snapshot_get_u64(in);
        slot->ds.sem_nsems = snapshot_get_u32(in);
        if (!slot->ds.sem_nsems || slot->ds.sem_nsems > SYSV_MAX_NSEMS) return -LINUX_EINVAL;
        for (size_t j = 0; j < slot->ds.sem_nsems; ++j) {
            uint32_t value = snapshot_get_u32(in);
            if (value > 32767) return -LINUX_EINVAL;
            slot->val[j] = (int32_t)value;
            slot->pid[j] = (int32_t)snapshot_get_u32(in);
        }
    }
    for (size_t i = 0; i < SYSV_MAX_SHM; ++i) {
        uint32_t id = snapshot_get_u32(in);
        if (!id) continue;
        if (id < 100 || id >= next_id) return -LINUX_EINVAL;
        SysvShmSlot *slot = &g_arena->shm[i];
        slot->id = (int)id;
        slot->in_use = 1;
        slot->removed = snapshot_get_u8(in);
        get_perm(in, &slot->ds.shm_perm);
        slot->ds.shm_segsz = snapshot_get_u64(in);
        slot->ds.shm_atime = (int64_t)snapshot_get_u64(in);
        slot->ds.shm_dtime = (int64_t)snapshot_get_u64(in);
        slot->ds.shm_ctime = (int64_t)snapshot_get_u64(in);
        slot->ds.shm_cpid = (int32_t)snapshot_get_u32(in);
        slot->ds.shm_lpid = (int32_t)snapshot_get_u32(in);
        if (slot->removed > 1 || !slot->ds.shm_segsz || slot->ds.shm_segsz > SYSV_SHM_SLOT_SIZE)
            return -LINUX_EINVAL;
        size_t mask = g_shm_page_size - 1;
        size_t span = (slot->ds.shm_segsz + mask) & ~mask;
        const unsigned char *data = snapshot_get_view(in, span);
        if (!data) return -LINUX_EINVAL;
        error = restore_segment(data, span, g_shm_base_off + i * SYSV_SHM_SLOT_SIZE);
        if (error) return error;
    }
    uint64_t mask = host->memory->page_size - 1;
    for (size_t i = 0; i < SYSV_MAX_ATTACH; ++i) {
        uint64_t addr = snapshot_get_u64(in);
        if (!addr) continue;
        uint32_t slot = snapshot_get_u32(in);
        uint64_t size = snapshot_get_u64(in);
        if (in->error || (addr & mask) || addr < low || addr >= high || size > high - addr ||
            slot >= SYSV_MAX_SHM || !g_arena->shm[slot].in_use ||
            size != ((g_arena->shm[slot].ds.shm_segsz + mask) & ~mask))
            return -LINUX_EINVAL;
        for (size_t j = 0; j < i; ++j) {
            LocalShmAttach other = g_attaches[j];
            if (other.active && addr < other.addr + other.size && other.addr < addr + size)
                return -LINUX_EINVAL;
        }
        g_attaches[i] = (LocalShmAttach){.active = 1, .slot = (int)slot, .addr = addr, .size = size};
        ++g_arena->shm[slot].ds.shm_nattch;
    }
    for (size_t i = 0; i < SYSV_MAX_SHM; ++i)
        if (g_arena->shm[i].removed && !g_arena->shm[i].ds.shm_nattch) return -LINUX_EINVAL;
    return in->error;
}

int kernel_sysvipc_snapshot_source(const GuestRegion *region, MmSource *source, uint64_t *offset) {
    for (size_t i = 0; i < SYSV_MAX_ATTACH; ++i) {
        LocalShmAttach attachment = g_attaches[i];
        if (!attachment.active || region->start.value < attachment.addr) continue;
        uint64_t displacement = region->start.value - attachment.addr;
        if (displacement >= attachment.size || region->size > attachment.size - displacement) continue;
        struct stat status;
        if (fstat(g_backing_fd, &status)) return -linux_errno_from_posix(errno);
        int readonly = !!(region->permissions & GUEST_SHARED_NO_WRITE);
        *source = (MmSource){.host_file = g_backing_fd, .writable = !readonly, .shared_no_write = readonly,
                             .object = {.kind = KERNEL_OBJECT_HOST_FILE, .key = {status.st_dev, status.st_ino}}};
        *offset = g_shm_base_off + (size_t)attachment.slot * SYSV_SHM_SLOT_SIZE + displacement;
        return 0;
    }
    return -LINUX_ENOENT;
}
