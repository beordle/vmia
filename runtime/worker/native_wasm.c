#include "worker/native_wasm.h"

#include "abi/guest_abi.h"
#include "core/event/kernel_lock.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"
#include "engine/wasm_jit/instrument.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap) snprintf(buf, cap, "%s", msg);
}

static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

int native_wasm_is_magic(const uint8_t *bytes, size_t len) {
    return bytes && len >= 8 && bytes[0] == 0x00 && bytes[1] == 0x61 && bytes[2] == 0x73 && bytes[3] == 0x6d;
}

typedef struct {
    KernelTask *task;
    GuestMemory *memory;
    int32_t syscall_import_idx;
    int exited;
    int exit_code;
} NativeWasmCtx;

static void refresh_memory(GuestMemory *mem, WasmJitInstance *inst) {
    mem->page_size = 4096;
    mem->fixed_start = 0;
    mem->fixed_end = inst->mem_size;
    mem->fixed_backing = inst->mem;
    mem->stack.start.value = 0;
    mem->stack.size = inst->mem_size;
    mem->stack.permissions = GUEST_READ | GUEST_WRITE;
}

static int native_wasm_import_dispatch(WasmJitInstance *inst, uint32_t import_idx, uint64_t *ar, void *user_ctx) {
    NativeWasmCtx *ctx = (NativeWasmCtx *)user_ctx;
    if ((int32_t)import_idx != ctx->syscall_import_idx) {
        ar[0] = (uint64_t)(int64_t)(-LINUX_ENOSYS);
        return 0;
    }

    refresh_memory(ctx->memory, inst);

    uint64_t nr = ar[0];
    uint64_t a0 = ar[1];
    uint64_t a1 = ar[2];
    uint64_t a2 = ar[3];
    uint64_t a3 = ar[4];
    uint64_t a4 = ar[5];
    uint64_t a5 = ar[6];

    // Native WASM single-process runner does not yet support OS-level clone/vfork.
    if (nr == 220) {
        ar[0] = (uint64_t)(int64_t)(-LINUX_ENOSYS);
        return 0;
    }

    ctx->task->regs = NULL;
    GuestSyscall call = {
        .number = nr,
        .args = {a0, a1, a2, a3, a4, a5},
        .regs = NULL,
    };
    GuestSyscallResult result = linux_aarch64_syscall(ctx->task, &call);
    ctx->task->regs = NULL;

    if (result.exited) {
        kernel_lock_release(ctx->task);
        ctx->exited = 1;
        ctx->exit_code = (int)(a0 & 0xffu);
        return WASM_TRAP_IMPORT_ABORT;
    }

    (void)kernel_syscall_exit(ctx->task, nr, result.value);
    kernel_lock_release(ctx->task);

    ar[0] = (uint64_t)result.value;
    return 0;
}

int native_wasm_run_task(KernelTask *task, const uint8_t *raw_wasm, size_t raw_len, const NativeWasmExecOps *ops,
                         void *ops_ctx, const WasmJitSnapshot *restore_snap, char *err_buf, size_t err_cap) {
    if (!task || !task->process || !ops || !ops->alloc_exec || !ops->free_exec || !ops->compile) {
        set_err(err_buf, err_cap, "native wasm: invalid runner arguments");
        return 125;
    }

    const uint8_t *src_bytes = restore_snap ? restore_snap->raw_wasm : raw_wasm;
    size_t src_len = restore_snap ? restore_snap->raw_wasm_len : raw_len;
    if (!native_wasm_is_magic(src_bytes, src_len)) {
        set_err(err_buf, err_cap, "native wasm: not a WebAssembly binary");
        return 125;
    }

    WasmJitInstrumentResult ires;
    memset(&ires, 0, sizeof(ires));
    WasmJitModule mod;
    memset(&mod, 0, sizeof(mod));
    WasmJitCompiled comp;
    memset(&comp, 0, sizeof(comp));
    WasmJitInstance inst;
    memset(&inst, 0, sizeof(inst));
    void *jit_buf = NULL;
    size_t jit_cap = 0;
    int exit_code = 125;

    if (wasm_jit_instrument(src_bytes, src_len, &ires) != 0) {
        set_err(err_buf, err_cap, "native wasm: failed to instrument module");
        goto cleanup;
    }
    if (wasm_jit_module_parse(&mod, ires.bytes, ires.len) != 0) {
        set_err(err_buf, err_cap, "native wasm: failed to parse module");
        goto cleanup;
    }

    // Reject unsupported imports (e.g. WASI) up front with a clear diagnostic instead of
    // silently returning -ENOSYS mid-execution.
    for (uint32_t i = 0; i < mod.import_count; ++i) {
        const WasmImport *imp = &mod.imports[i];
        int ok = 0;
        if (imp->kind == 0 && strcmp(imp->module, "vmia") == 0 && strcmp(imp->name, "syscall") == 0) ok = 1;
        if (imp->kind == 3 && strcmp(imp->module, "vmia") == 0 && strcmp(imp->name, "__async_base") == 0) ok = 1;
        if (!ok) {
            if (err_buf && err_cap) {
                snprintf(err_buf, err_cap, "native wasm: unsupported import %s.%s (only vmia.syscall is supported)",
                         imp->module, imp->name);
            }
            goto cleanup;
        }
    }

    // Allocate executable JIT buffer (auto-grow up to 64 MiB if a large module overflows).
    jit_cap = ires.len * 16u;
    if (jit_cap < 262144u) jit_cap = 262144u;
    // Page-align up to 64 KiB.
    jit_cap = (jit_cap + 65535u) & ~(size_t)65535u;
    int compiled_ok = 0;
    for (int attempt = 0; attempt < 4; ++attempt) {
        jit_buf = ops->alloc_exec(jit_cap, ops_ctx);
        if (!jit_buf) {
            set_err(err_buf, err_cap, "native wasm: cannot allocate executable JIT memory");
            goto cleanup;
        }
        if (ops->begin_write) ops->begin_write(jit_buf, jit_cap, ops_ctx);
        int crc = ops->compile(&mod, jit_buf, jit_cap, &comp);
        if (ops->end_write) ops->end_write(jit_buf, crc == 0 ? comp.code_bytes : 0, jit_cap, ops_ctx);
        if (crc == 0) {
            compiled_ok = 1;
            break;
        }
        ops->free_exec(jit_buf, jit_cap, ops_ctx);
        jit_buf = NULL;
        if (jit_cap >= (size_t)64u * 1024u * 1024u) break;
        jit_cap *= 2u;
    }
    if (!compiled_ok) {
        set_err(err_buf, err_cap, "native wasm: JIT compilation failed");
        goto cleanup;
    }

    GuestMemory wasm_mem;
    memset(&wasm_mem, 0, sizeof(wasm_mem));
    NativeWasmCtx ctx = {
        .task = task,
        .memory = &wasm_mem,
        .syscall_import_idx = wasm_jit_module_find_import_func(&mod, "vmia", "syscall"),
        .exited = 0,
        .exit_code = 0,
    };

    if (wasm_jit_instance_init(&inst, &comp, native_wasm_import_dispatch, &ctx) != 0) {
        set_err(err_buf, err_cap, "native wasm: instance initialization failed");
        goto cleanup;
    }

    int32_t async_global_idx = wasm_jit_module_find_import_global(&mod, "vmia", "__async_base");
    if (restore_snap) {
        if (wasm_jit_snapshot_apply_mem(restore_snap, &inst) != 0) {
            set_err(err_buf, err_cap, "native wasm: failed to restore snapshot memory");
            goto cleanup;
        }
        if (async_global_idx >= 0) {
            inst.globals[async_global_idx] = restore_snap->async_base;
            if ((uint64_t)restore_snap->async_base + 16u <= inst.mem_size) {
                wr_u32_le(inst.mem + restore_snap->async_base, 2u); // REWINDING
            }
        }
    } else if (async_global_idx >= 0) {
        uint32_t prev_pages = wasm_jit_memory_grow(&inst, 1);
        if (prev_pages == UINT32_MAX) {
            set_err(err_buf, err_cap, "native wasm: cannot allocate async stack page");
            goto cleanup;
        }
        inst.globals[async_global_idx] = (uint64_t)prev_pages * 65536u;
    }

    int32_t start_fn = wasm_jit_module_find_export_func(&mod, "_start");
    if (start_fn < 0) {
        set_err(err_buf, err_cap, "native wasm: missing exported _start function");
        goto cleanup;
    }

    // Bind zero-copy GuestMemory + GUEST_AARCH64 asm-generic syscall table to the process.
    GuestMemory *saved_mem = task->process->memory;
    GuestMachine saved_machine = task->process->machine;
    refresh_memory(&wasm_mem, &inst);
    task->process->memory = &wasm_mem;
    task->process->machine = GUEST_AARCH64;

    uint64_t args[2] = {0, 0};
    int trap = wasm_jit_call(&inst, (uint32_t)start_fn, args);

    task->process->memory = saved_mem;
    task->process->machine = saved_machine;

    if (ctx.exited) {
        exit_code = ctx.exit_code & 0xff;
    } else if (trap == 0) {
        exit_code = 0;
    } else {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "native wasm: guest trapped (code=%d)", trap);
        exit_code = 125;
    }

cleanup:
    wasm_jit_instance_destroy(&inst);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
    wasm_jit_instrument_destroy(&ires);
    if (jit_buf) ops->free_exec(jit_buf, jit_cap, ops_ctx);
    return exit_code;
}
