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

static void wr_u64_le(uint8_t *p, uint64_t v) {
    wr_u32_le(p, (uint32_t)v);
    wr_u32_le(p + 4, (uint32_t)(v >> 32));
}

int native_wasm_is_magic(const uint8_t *bytes, size_t len) {
    return bytes && len >= 8 && bytes[0] == 0x00 && bytes[1] == 0x61 && bytes[2] == 0x73 && bytes[3] == 0x6d;
}

typedef struct {
    KernelTask *task;
    GuestMemory *memory;
    const NativeWasmExecOps *ops;
    void *ops_ctx;
    int32_t syscall_import_idx;
    int has_async_base;
    uint32_t async_base;
    int snap_captured;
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

    // Native WASM single-process runner does not support OS-level clone/clone3/execve/ptrace
    // (task->regs is NULL here, and core/'s vfork/execve expect a native GuestContext).
    if (nr == 220 || nr == 435 || nr == 221 || nr == 281 || nr == 117) {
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

    if (ctx->ops && ctx->ops->should_snapshot && ctx->ops->should_snapshot(ctx->ops_ctx)) {
        if (ctx->has_async_base && (uint64_t)ctx->async_base + 16u <= inst->mem_size) {
            wr_u32_le(inst->mem + ctx->async_base + 0, 1u); // UNWINDING
            wr_u32_le(inst->mem + ctx->async_base + 4, ctx->async_base + 16u);
            wr_u64_le(inst->mem + ctx->async_base + 8, (uint64_t)result.value);
            ctx->snap_captured = 1;
            ar[0] = 0;
            return 0;
        }
        if (ctx->ops->refuse_snapshot) {
            ctx->ops->refuse_snapshot("native wasm guest has async instrumentation disabled", ctx->ops_ctx);
        }
    }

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

    // Reject unsupported imports (e.g. WASI) and mismatched signatures up front with a clear
    // diagnostic instead of silently returning -ENOSYS or over-reading args_and_results.
    for (uint32_t i = 0; i < mod.import_count; ++i) {
        const WasmImport *imp = &mod.imports[i];
        if (imp->kind == 0 && strcmp(imp->module, "vmia") == 0 && strcmp(imp->name, "syscall") == 0) {
            if (imp->type_idx >= mod.type_count) {
                set_err(err_buf, err_cap, "native wasm: invalid vmia.syscall type index");
                goto cleanup;
            }
            const WasmFuncType *ft = &mod.types[imp->type_idx];
            int sig_ok = (ft->param_count == 7 && ft->result_count == 1 && ft->results[0] == WASM_VAL_I64);
            for (uint32_t p = 0; sig_ok && p < 7; ++p) {
                if (ft->params[p] != WASM_VAL_I64) sig_ok = 0;
            }
            if (!sig_ok) {
                set_err(err_buf, err_cap, "native wasm: vmia.syscall must have signature (i64 x 7) -> i64");
                goto cleanup;
            }
            continue;
        }
        if (imp->kind == 3 && strcmp(imp->module, "vmia") == 0 && strcmp(imp->name, "__async_base") == 0) {
            if (imp->global_val_type != WASM_VAL_I32 || imp->global_mut != 1) {
                set_err(err_buf, err_cap, "native wasm: vmia.__async_base must be a mutable i32 global");
                goto cleanup;
            }
            continue;
        }
        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "native wasm: unsupported import %s.%s (only vmia.syscall is supported)",
                     imp->module, imp->name);
        }
        goto cleanup;
    }

    // Validate _start export signature before compiling/executing (prevents args[] overflow).
    int32_t start_fn = wasm_jit_module_find_export_func(&mod, "_start");
    if (start_fn < 0 || (uint32_t)start_fn < mod.import_func_count ||
        (uint32_t)start_fn - mod.import_func_count >= mod.func_count) {
        set_err(err_buf, err_cap, "native wasm: missing exported defined _start function");
        goto cleanup;
    }
    {
        uint32_t tidx = mod.func_type_indices[(uint32_t)start_fn - mod.import_func_count];
        if (tidx >= mod.type_count || mod.types[tidx].param_count != 0 || mod.types[tidx].result_count > 1) {
            set_err(err_buf, err_cap, "native wasm: _start must take 0 parameters and return at most 1 value");
            goto cleanup;
        }
    }

    // Allocate executable JIT buffer (auto-grow up to 64 MiB if a large module overflows).
    const size_t max_jit_cap = (size_t)64u * 1024u * 1024u;
    if (ires.len > max_jit_cap / 16u) {
        jit_cap = max_jit_cap;
    } else {
        jit_cap = ires.len * 16u;
        if (jit_cap < 262144u) jit_cap = 262144u;
        jit_cap = (jit_cap + 65535u) & ~(size_t)65535u;
        if (jit_cap > max_jit_cap) jit_cap = max_jit_cap;
    }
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
        if (jit_cap >= max_jit_cap) break;
        jit_cap = (jit_cap > max_jit_cap / 2u) ? max_jit_cap : (jit_cap * 2u);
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
        .ops = ops,
        .ops_ctx = ops_ctx,
        .syscall_import_idx = wasm_jit_module_find_import_func(&mod, "vmia", "syscall"),
        .has_async_base = 0,
        .async_base = 0,
        .snap_captured = 0,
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
            if ((uint64_t)restore_snap->async_base + 16u > inst.mem_size) {
                set_err(err_buf, err_cap, "native wasm: snapshot async_base out of linear memory bounds");
                goto cleanup;
            }
            ctx.has_async_base = 1;
            ctx.async_base = restore_snap->async_base;
            inst.globals[async_global_idx] = restore_snap->async_base;
            wr_u32_le(inst.mem + restore_snap->async_base, 2u); // REWINDING
        }
    } else if (async_global_idx >= 0) {
        uint32_t prev_pages = wasm_jit_memory_grow(&inst, 1);
        if (prev_pages == UINT32_MAX) {
            set_err(err_buf, err_cap, "native wasm: cannot allocate async stack page");
            goto cleanup;
        }
        ctx.has_async_base = 1;
        ctx.async_base = prev_pages * 65536u;
        inst.globals[async_global_idx] = ctx.async_base;
    }

    // Bind zero-copy GuestMemory + GUEST_AARCH64 asm-generic syscall table to the process.
    GuestMemory *saved_mem = task->process->memory;
    GuestMachine saved_machine = task->process->machine;
    refresh_memory(&wasm_mem, &inst);
    task->process->memory = &wasm_mem;
    task->process->machine = GUEST_AARCH64;

    for (;;) {
        ctx.snap_captured = 0;
        uint64_t args[2] = {0, 0};
        int trap = wasm_jit_call(&inst, (uint32_t)start_fn, args);

        if (ctx.exited) {
            exit_code = ctx.exit_code & 0xff;
            break;
        }
        if (ctx.snap_captured && trap == 0 && ops->on_snapshot) {
            uint8_t *snap_bytes = NULL;
            size_t snap_len = 0;
            if (wasm_jit_snapshot_encode(src_bytes, src_len, inst.mem, (size_t)inst.mem_size, ctx.async_base,
                                         &snap_bytes, &snap_len) == 0) {
                int should_exit = ops->on_snapshot(snap_bytes, snap_len, ops_ctx);
                free(snap_bytes);
                if (should_exit) {
                    exit_code = 0;
                    break;
                }
            } else if (ops->refuse_snapshot) {
                ops->refuse_snapshot("cannot encode VMIAWASM snapshot", ops_ctx);
            }
            if ((uint64_t)ctx.async_base + 16u <= inst.mem_size) {
                wr_u32_le(inst.mem + ctx.async_base, 2u); // REWINDING
            }
            continue;
        }
        if (trap == 0) {
            exit_code = 0;
            break;
        }
        if (ctx.snap_captured && trap != 0 && ops->refuse_snapshot) {
            ops->refuse_snapshot("native wasm guest trapped while unwinding for snapshot", ops_ctx);
        }
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "native wasm: guest trapped (code=%d)", trap);
        exit_code = 125;
        break;
    }

    task->process->memory = saved_mem;
    task->process->machine = saved_machine;

cleanup:
    wasm_jit_instance_destroy(&inst);
    wasm_jit_compiled_destroy(&comp);
    wasm_jit_module_destroy(&mod);
    wasm_jit_instrument_destroy(&ires);
    if (jit_buf) ops->free_exec(jit_buf, jit_cap, ops_ctx);
    return exit_code;
}
