#ifndef ELF_RUNTIME_CORE_TASK_BINFMT_MISC_H
#define ELF_RUNTIME_CORE_TASK_BINFMT_MISC_H

// Linux binfmt_misc (fs/binfmt_misc.c): instance-wide registry of binary format
// handlers exposed at /proc/sys/fs/binfmt_misc (and mountable as -t binfmt_misc),
// consulted during execve (core/task/sys_exec.c) before shebang/ELF dispatch.
//
// Zeroed is empty and globally enabled, matching KernelInstanceShared's
// "Zeroed is empty" invariant (core/instance/instance.h).

#include "core/fs/fs.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_BINFMT_MAX = 32,
    KERNEL_BINFMT_NAME_MAX = 64,
    KERNEL_BINFMT_INTERP_MAX = 256,
    KERNEL_BINFMT_MAGIC_MAX = 128,

    KERNEL_BINFMT_PRESERVE_ARGV0 = 1u << 0, // 'P'
    KERNEL_BINFMT_OPEN_BINARY = 1u << 1,    // 'O'
    KERNEL_BINFMT_CREDENTIALS = 1u << 2,    // 'C'
    KERNEL_BINFMT_FIX_BINARY = 1u << 3,     // 'F'
};

typedef struct {
    uint8_t used;
    uint8_t enabled;
    uint8_t type;      // 'M' (magic) or 'E' (extension)
    uint8_t has_mask;
    uint8_t magic_len;
    uint32_t offset;
    uint32_t flags;
    char name[KERNEL_BINFMT_NAME_MAX];
    char interpreter[KERNEL_BINFMT_INTERP_MAX];
    unsigned char magic[KERNEL_BINFMT_MAGIC_MAX];
    unsigned char mask[KERNEL_BINFMT_MAGIC_MAX];
} KernelBinfmtRule;

typedef struct KernelBinfmtMisc {
    _Atomic uint32_t lock;
    uint32_t disabled; // 0 = enabled (Linux default when zero-initialized), 1 = disabled
    KernelBinfmtRule rules[KERNEL_BINFMT_MAX];
} KernelBinfmtMisc;

// Registers one rule in Linux's `:name:type:offset:magic:mask:interpreter:flags` syntax.
// Returns 0 on success or a negative Linux errno (-EINVAL, -EEXIST, -ENOSPC).
int kernel_binfmt_register(KernelBinfmtMisc *bm, const char *buf, size_t len);

// Matches an executable path and its leading bytes against enabled binfmt_misc rules.
// Returns 1 on match (filling `interpreter` and `*flags_out`), 0 otherwise.
int kernel_binfmt_match(KernelBinfmtMisc *bm, const char *path, const unsigned char *head, size_t head_len,
                        char interpreter[KERNEL_BINFMT_INTERP_MAX], uint32_t *flags_out);

// Reads/writes global `status` ("enabled\n"/"disabled\n"; accepts "0", "1", "-1").
size_t kernel_binfmt_format_status(KernelBinfmtMisc *bm, char *out, size_t cap);
int kernel_binfmt_write_status(KernelBinfmtMisc *bm, const char *buf, size_t len);

// Reads/writes a single rule entry by name (accepts "0", "1", "-1").
int kernel_binfmt_format_rule(KernelBinfmtMisc *bm, const char *name, char *out, size_t cap, size_t *out_len);
int kernel_binfmt_write_rule(KernelBinfmtMisc *bm, const char *name, const char *buf, size_t len);

// Virtual filesystem mounted at /proc/sys/fs/binfmt_misc (and via mount -t binfmt_misc).
struct KernelFsType;
extern const KernelFsOps kernel_binfmt_fs_ops;
extern const struct KernelFsType kernel_binfmt_fs_type;

#endif
