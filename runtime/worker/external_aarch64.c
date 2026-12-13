// A kernel supplies the address space and receives precise user-mode exits.
// Keep the cached translations for only one slice until we have an invalidation ABI.
#include "external_aarch64.h"
#include "arch/aarch64/lift.h"
#include "host/nommu/paged_space.h"

#include <stdlib.h>
#include <string.h>

enum { PAGE_BYTES = 4096 };

typedef struct {
    NommuSpace space;
    const ExternalMemory *memory;
    ExternalExit *stop;
    int failed;
} Slice;

static void borrowed(void *context, uintptr_t addr) { (void)context; (void)addr; }
static void writable(void *context, uintptr_t addr, size_t size) { (void)context; (void)addr; (void)size; }

static uintptr_t translate(Slice *slice, uint64_t addr, enum ExternalAccess op) {
    uint64_t page = addr & ~(uint64_t)(PAGE_BYTES - 1);
    uintptr_t frame = 0;
    unsigned permissions = 0;
    int result = addr >= slice->space.high ? 0 :
        slice->memory->resolve(slice->memory->context, page, op, &frame, &permissions);
    if (result <= 0) {
        slice->failed = result < 0;
        slice->stop->reason = EXT_FAULT;
        slice->stop->access = op;
        slice->stop->address = addr;
        return 0;
    }
    if (!frame || (frame & (PAGE_BYTES - 1))) {
        slice->failed = 1;
        return 0;
    }
    if (op == EXT_EXEC) return frame + (addr - page);
    unsigned need = op == EXT_WRITE ? GUEST_WINDOW_PAGE_WRITE : GUEST_WINDOW_PAGE_READ;
    if (nommu_space_cache_page(&slice->space, page, permissions, frame)) {
        slice->failed = 1;
        return 0;
    }
    uintptr_t ptr = guest_window_paged_access(slice->space.memory.window, addr, 1, need);
    if (!ptr) slice->failed = 1;
    return ptr;
}

// Resolve both pages before committing any part of a split store.
static int transfer(Slice *slice, uint64_t addr, void *out, const void *in, size_t size) {
    enum ExternalAccess op = in ? EXT_WRITE : EXT_READ;
    size_t first = PAGE_BYTES - (addr & (PAGE_BYTES - 1));
    if (size > PAGE_BYTES) { slice->failed = 1; return IR_FAULT_GENERAL; }
    if (first > size) first = size;
    uintptr_t p = translate(slice, addr, op);
    if (!p) return IR_FAULT_MAPERR;
    uintptr_t q = size > first ? translate(slice, addr + first, op) : 0;
    if (size > first && !q) return IR_FAULT_MAPERR;
    if (in) {
        memcpy((void *)p, in, first);
        if (q) memcpy((void *)q, (const unsigned char *)in + first, size - first);
    } else {
        memcpy(out, (void *)p, first);
        if (q) memcpy((unsigned char *)out + first, (void *)q, size - first);
    }
    return 0;
}

static int read_data(void *ctx, uint64_t addr, void *out, size_t n) { return transfer(ctx, addr, out, NULL, n); }
static int write_data(void *ctx, uint64_t addr, const void *in, size_t n) { return transfer(ctx, addr, NULL, in, n); }

static size_t fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t n) {
    Slice *s = ctx;
    uintptr_t p = translate(s, pc, EXT_EXEC);
    if (!p || n < 4) return 0;
    memcpy(buf, (void *)p, 4);
    memcpy(&s->stop->instruction, buf, 4);
    return 4;
}

int external_aarch64_run(AArch64CpuState *state, const ExternalMemory *memory, uint64_t budget, ExternalExit *stop) {
    *stop = (ExternalExit){0};
    if (!budget) return 0;
    const GuestPagedHost frames = {.hold = borrowed, .give = borrowed, .dirty = writable};
    const NommuSpaceConfig config = {.chunks = &frames, .chunk_shift = 12, .low_bytes = 1 << 21, .high_band_shift = 21};
    Slice s = {.memory = memory, .stop = stop};
    if (nommu_space_init(&s.space, &config, PAGE_BYTES)) return -1;
    nommu_space_enable_64bit(&s.space);
    const IrMemory mem = {.ctx = &s, .paged = s.space.memory.window, .read = read_data, .write = write_data};
    const AArch64LiftSource source = {&s, fetch};
    const AArch64LiftOptions options = {.max_insns = 1};
    IrInterp *interp = malloc(sizeof(*interp));
    if (!interp) { nommu_space_discard_window(&s.space); return -1; }
    ir_interp_init(interp);
    IrBlock block;
    ir_block_init(&block, &aarch64_ir_guest);
    while (stop->retired < budget) {
        if (memory->pending && memory->pending(memory->context)) { stop->reason = EXT_INTERRUPT; break; }
        uint64_t pc = state->pc;
        if (pc & 3) { stop->reason = EXT_ALIGNMENT; stop->address = pc; break; }
        if (aarch64_lift_block(&block, pc, &source, &options)) { s.failed = 1; break; }
        if (s.failed || stop->reason == EXT_FAULT) break;
        IrExit exit;
        if (ir_interp_run(interp, &block, state, &mem, &exit)) { s.failed = 1; break; }
        if (exit.kind == IR_EXIT_FAULT || exit.kind == IR_EXIT_TRAP) {
            state->pc = pc;
            if (exit.kind == IR_EXIT_TRAP)
                stop->reason = exit.trap == IR_TRAP_BREAKPOINT ? EXT_BREAK : EXT_ILLEGAL;
            else if (stop->reason != EXT_FAULT) {
                stop->reason = EXT_ALIGNMENT;
                stop->address = exit.info;
            }
            break;
        }
        stop->retired++;
        if (exit.kind == IR_EXIT_SYSCALL) { stop->reason = EXT_SVC; break; }
    }
    ir_block_destroy(&block);
    ir_interp_destroy(interp);
    free(interp);
    nommu_space_discard_window(&s.space);
    return s.failed ? -1 : 0;
}
