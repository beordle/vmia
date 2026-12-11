#ifndef ELF_RUNTIME_WORKER_WASM_AOT_RT_H
#define ELF_RUNTIME_WORKER_WASM_AOT_RT_H

// Shared WebAssembly AOT runtime engine for all guest architectures (x86-64, AArch64, ...):
//   - Direct-mapped jump cache (WasmAotJumps) with zero-overhead inline lookup
//   - IrWasmContext preparation + Contiguous RW Arena direct-map scanning
//   - Unified vmia_aot_access handler (lazy paging, COW split, 4 KiB page TLB, 64 MiB high bands)
//   - Online dynamic Wasm JIT (BFS hot-block discovery, ir_optimize_module, Super-Module merging)
//
// All hot-path helpers are static inline; architecture-specific callbacks (WasmAotLiftOps) are
// invoked only on the cold compilation path.

#include "../arch/ir/ir.h"
#include "../arch/ir/wasm.h"
#include "../host/wasm/memory.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __wasm__
#define WASM_AOT_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
WASM_AOT_IMPORT("aot_call") uint32_t wasm_aot_call(uint32_t function, IrWasmContext *context, int32_t fuel);
WASM_AOT_IMPORT("aot_jit") uint32_t wasm_aot_jit_import(const unsigned char *bytes, uint32_t length, uint32_t functions);
#else
static inline uint32_t wasm_aot_call(uint32_t function, IrWasmContext *context, int32_t fuel) {
    (void)function;
    (void)context;
    (void)fuel;
    return 0;
}
static inline uint32_t wasm_aot_jit_import(const unsigned char *bytes, uint32_t length, uint32_t functions) {
    (void)bytes;
    (void)length;
    (void)functions;
    return 0;
}
#endif

enum {
    WASM_AOT_JUMP_INIT = 65536,
    WASM_AOT_JUMP_MAX = 262144,
    WASM_AOT_HITS_SLOTS = 8192,
    WASM_AOT_JIT_THRESHOLD = 16,
    WASM_AOT_JIT_FLUSH_THRESHOLD = 32,
    WASM_AOT_BFS_MAX = 256,
    WASM_AOT_BATCH_MIN_BLOCKS = 16,
    WASM_AOT_BATCH_SEEDS = 16,
    WASM_AOT_SUPER_TRIGGER = 8,
    WASM_AOT_SUPER_MAX_BLOCKS = 1024,
    WASM_AOT_CROSS_TRIGGER = 512,
    WASM_AOT_SLICE_BLOCKS = 65536,
    WASM_AOT_GLOBAL_MAX_MODS = 128,
};

typedef struct WasmAotJumps {
    IrWasmJump *entries;
    uint32_t mask;
    uint32_t count;
    uint32_t alloc_gen;
    uint64_t min_pc;
    uint64_t max_pc;
} WasmAotJumps;

typedef struct WasmAotHitTable {
    uint64_t pc[WASM_AOT_HITS_SLOTS];
    uint32_t cnt[WASM_AOT_HITS_SLOTS];
} WasmAotHitTable;

typedef struct WasmAotLiveState {
    uint32_t modules;
    uint32_t super_mods;
    uint32_t super_stride;
    uint32_t cross_exits;
    uint32_t cross_stride;
    uint32_t pending_count;
    uint64_t pending_pcs[WASM_AOT_BATCH_SEEDS];
    uint64_t compiled_blocks;
} WasmAotLiveState;

typedef struct WasmAotLiftOps {
    const IrGuest *guest;
    int (*lift)(void *ctx, IrBlock *b, uint64_t pc);
    int (*writable)(void *ctx, uint64_t pc, size_t len);
    size_t (*fetch)(void *ctx, uint64_t pc, unsigned char *out, size_t max);
    uint32_t align_mask; // 3 for AArch64, 0 for x86-64
} WasmAotLiftOps;

typedef struct WasmAotCachedMod {
    uint64_t *pcs;
    uint32_t base;
    uint32_t nblocks;
    uint64_t first_pc;
    uint64_t first_bytes;
    uint64_t full_hash;
    uint8_t is_super;
} WasmAotCachedMod;

typedef struct WasmAotGlobalCache {
    WasmAotCachedMod mods[WASM_AOT_GLOBAL_MAX_MODS];
    uint32_t count;
    uint32_t next_slot;
    uint32_t wasm_flags; // IR_WASM_F_* flags (e.g. IR_WASM_F_CROSS_TAIL on non-WebKit hosts)
} WasmAotGlobalCache;

static inline uint32_t wasm_aot_jumps_lookup(const WasmAotJumps *j, uint64_t pc) {
    if (!j->entries) return 0;
    uint32_t s = ir_wasm_jump_slot(pc, j->mask);
    return j->entries[s].pc == pc ? j->entries[s].function : 0;
}

static inline uint32_t wasm_aot_hit_bump(WasmAotHitTable *ht, uint64_t serial, uint64_t pc, uint32_t shift) {
    uint64_t key = pc ^ (serial << 48);
    uint32_t mask = WASM_AOT_HITS_SLOTS - 1u;
    uint32_t base = (uint32_t)((pc >> shift) ^ (pc >> (shift + 12u)) ^ (pc >> (shift + 23u)) ^ serial) & mask;
    uint32_t victim = base;
    uint32_t min_cnt = UINT32_MAX;
    for (uint32_t k = 0; k < 4u; ++k) {
        uint32_t s = (base + k) & mask;
        if (ht->pc[s] == key) return ++ht->cnt[s];
        if (ht->cnt[s] < min_cnt) {
            min_cnt = ht->cnt[s];
            victim = s;
        }
    }
    ht->pc[victim] = key;
    ht->cnt[victim] = 1u;
    return 1u;
}

void wasm_aot_jumps_clear(WasmAotJumps *j);
void wasm_aot_jumps_invalidate_range(WasmAotJumps *j, uint64_t start, uint64_t size);
void wasm_aot_jumps_clone(WasmAotJumps *dst, const WasmAotJumps *src);
void wasm_aot_jumps_destroy(WasmAotJumps *j);
void wasm_aot_jumps_put(WasmAotJumps *j, uint64_t pc, uint32_t fn);

void wasm_aot_global_destroy(WasmAotGlobalCache *gc);
void wasm_aot_global_preload(const WasmAotGlobalCache *gc, WasmAotJumps *jumps, void *ctx, const WasmAotLiftOps *ops);

// Populates IrWasmContext fields and scans contiguous RW chunks (flat table + 64 MiB high bands)
// for zero-TLB Arena direct-mapping.
void wasm_aot_ctx_prepare(IrWasmContext *ctx, void *guest_state, const GuestWindow *window,
                          const IrWasmJump *jumps, uint32_t jump_mask, uint64_t gen, uint64_t serial);

// Shared slow-path access handler for vmia_aot_access: optional lazy snapshot paging, COW split,
// 4 KiB direct-mapped page TLB caching, and 64 MiB high-address band caching.
uint32_t wasm_aot_access_common(IrWasmContext *wasm, WasmSpace *space, _Atomic uint64_t *generation,
                                uint64_t address, uint32_t size);

// Discovers up to WASM_AOT_BFS_MAX reachable read-only blocks from `seed_pc` (plus any batched
// pending seeds), runs ir_optimize_module, compiles to Wasm, and registers in `jumps`.
// When `force == 0` and fewer than WASM_AOT_BATCH_MIN_BLOCKS new blocks are found, queues `seed_pc`
// until WASM_AOT_BATCH_SEEDS accumulate (or `force != 0` on a hot tight loop) to avoid tiny module storms.
void wasm_aot_live_compile_hot(WasmAotJumps *jumps, WasmAotLiveState *st, WasmAotGlobalCache *gcache, void *ctx,
                               const WasmAotLiftOps *ops, uint64_t seed_pc, int force, uint64_t *total_modules,
                               uint64_t *total_compiled);

// Consolidates all hot blocks in `jumps` into one single Super-Module for zero cross-module exits.
void wasm_aot_live_consolidate(WasmAotJumps *jumps, WasmAotLiveState *st, WasmAotGlobalCache *gcache, void *ctx,
                               const WasmAotLiftOps *ops, uint64_t *total_modules);

// Returns 1 if a 64-bit Linux x86-64 syscall is strictly non-blocking (never returns KERNEL_PARK,
// never alters VMA/page tables, never exits) and safe for in-module zero-exit dispatch (id=0x2000).
// `rootfs_fd` is nonzero when arg0 is known to refer to a synchronous GUEST_FILE_ROOTFS regular file.
static inline int wasm_aot_fast_syscall_ok_x86_64(uint64_t nr, uint64_t arg1, uint64_t arg2, uint64_t arg3,
                                                  int rootfs_fd) {
    switch (nr) {
    case 0:   // read (regular rootfs file only)
    case 1:   // write (regular rootfs file only)
    case 19:  // readv (regular rootfs file only)
    case 20:  // writev (regular rootfs file only)
        return rootfs_fd != 0;
    case 7:   // poll (timeout == 0 pure non-blocking check)
        return (int32_t)arg2 == 0;
    case 232: // epoll_wait (timeout == 0 pure non-blocking check)
    case 281: // epoll_pwait (timeout == 0 pure non-blocking check)
        return (int32_t)arg3 == 0;
    case 3:   // close
    case 4:   // stat
    case 5:   // fstat
    case 6:   // lstat
    case 8:   // lseek
    case 17:  // pread64
    case 18:  // pwrite64
    case 21:  // access
    case 22:  // pipe
    case 32:  // dup
    case 33:  // dup2
    case 36:  // getitimer
    case 39:  // getpid
    case 41:  // socket
    case 48:  // shutdown
    case 49:  // bind
    case 50:  // listen
    case 51:  // getsockname
    case 52:  // getpeername
    case 53:  // socketpair
    case 54:  // setsockopt
    case 55:  // getsockopt
    case 63:  // uname
    case 78:  // getdents
    case 79:  // getcwd
    case 89:  // readlink
    case 95:  // umask
    case 96:  // gettimeofday
    case 97:  // getrlimit
    case 98:  // getrusage
    case 99:  // sysinfo
    case 100: // times
    case 102: // getuid
    case 104: // getgid
    case 107: // geteuid
    case 108: // getegid
    case 110: // getppid
    case 111: // getpgrp
    case 115: // getgroups
    case 118: // getresuid
    case 120: // getresgid
    case 121: // getpgid
    case 124: // getsid
    case 125: // capget
    case 137: // statfs
    case 138: // fstatfs
    case 140: // getpriority
    case 143: // sched_getparam
    case 145: // sched_getscheduler
    case 146: // sched_get_priority_max
    case 147: // sched_get_priority_min
    case 186: // gettid
    case 201: // time
    case 204: // sched_getaffinity
    case 213: // epoll_create
    case 217: // getdents64
    case 221: // fadvise64
    case 224: // timer_gettime
    case 225: // timer_getoverrun
    case 228: // clock_gettime
    case 229: // clock_getres
    case 233: // epoll_ctl
    case 262: // newfstatat
    case 267: // readlinkat
    case 269: // faccessat
    case 274: // get_robust_list
    case 283: // timerfd_create
    case 284: // eventfd
    case 286: // timerfd_settime
    case 287: // timerfd_gettime
    case 290: // eventfd2
    case 291: // epoll_create1
    case 292: // dup3
    case 293: // pipe2
    case 302: // prlimit64
    case 309: // getcpu
    case 318: // getrandom
    case 324: // membarrier
    case 332: // statx
    case 334: // rseq
    case 439: // faccessat2
        return 1;
    case 72:  // fcntl (all non-blocking cmds: exclude F_SETLKW=7 and F_OFD_SETLKW=38)
        return arg1 != 7u && arg1 != 38u;
    case 202: // futex (FUTEX_WAKE / FUTEX_WAKE_PRIVATE only)
        return (arg1 & 0x7fu) == 1u;
    default:
        return 0;
    }
}

// Same strictly non-blocking zero-exit syscall classifier for Linux AArch64 (asm-generic/unistd.h).
static inline int wasm_aot_fast_syscall_ok_aarch64(uint64_t nr, uint64_t arg1, uint64_t arg3, int rootfs_fd) {
    switch (nr) {
    case 63:  // read (regular rootfs file only)
    case 64:  // write (regular rootfs file only)
    case 65:  // readv (regular rootfs file only)
    case 66:  // writev (regular rootfs file only)
        return rootfs_fd != 0;
    case 22:  // epoll_pwait (timeout == 0 pure non-blocking check)
        return (int32_t)arg3 == 0;
    case 17:  // getcwd
    case 19:  // eventfd2
    case 20:  // epoll_create1
    case 21:  // epoll_ctl
    case 23:  // dup
    case 24:  // dup3
    case 43:  // statfs
    case 44:  // fstatfs
    case 48:  // faccessat
    case 57:  // close
    case 59:  // pipe2
    case 61:  // getdents64
    case 62:  // lseek
    case 67:  // pread64
    case 68:  // pwrite64
    case 78:  // readlinkat
    case 79:  // newfstatat
    case 80:  // fstat
    case 85:  // timerfd_create
    case 86:  // timerfd_settime
    case 87:  // timerfd_gettime
    case 90:  // capget
    case 100: // get_robust_list
    case 102: // getitimer
    case 108: // timer_gettime
    case 109: // timer_getoverrun
    case 113: // clock_gettime
    case 114: // clock_getres
    case 120: // sched_getscheduler
    case 121: // sched_getparam
    case 123: // sched_getaffinity
    case 125: // sched_get_priority_max
    case 126: // sched_get_priority_min
    case 141: // getpriority
    case 148: // getresuid
    case 150: // getresgid
    case 153: // times
    case 155: // getpgid
    case 156: // getsid
    case 158: // getgroups
    case 160: // uname
    case 163: // getrlimit
    case 165: // getrusage
    case 166: // umask
    case 168: // getcpu
    case 169: // gettimeofday
    case 172: // getpid
    case 173: // getppid
    case 174: // getuid
    case 175: // geteuid
    case 176: // getgid
    case 177: // getegid
    case 178: // gettid
    case 179: // sysinfo
    case 198: // socket
    case 199: // socketpair
    case 200: // bind
    case 201: // listen
    case 204: // getsockname
    case 205: // getpeername
    case 208: // setsockopt
    case 209: // getsockopt
    case 210: // shutdown
    case 223: // fadvise64
    case 261: // prlimit64
    case 278: // getrandom
    case 283: // membarrier
    case 291: // statx
    case 293: // rseq
    case 439: // faccessat2
        return 1;
    case 25:  // fcntl (all non-blocking cmds: exclude F_SETLKW=7 and F_OFD_SETLKW=38)
        return arg1 != 7u && arg1 != 38u;
    case 98:  // futex (FUTEX_WAKE / FUTEX_WAKE_PRIVATE only)
        return (arg1 & 0x7fu) == 1u;
    default:
        return 0;
    }
}

#endif
