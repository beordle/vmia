#ifndef ELF_RUNTIME_ARCH_IR_IR_CODE_H
#define ELF_RUNTIME_ARCH_IR_IR_CODE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The guest's code as one lift sees it: each line of it is read once and stays as it was read,
// however often the lift asks for it. So a block and the bytes kept to tell later whether it still is
// what the guest has there (IrCacheBlock.code, IrJitOwn.orig_code, a guard: ir_guard.h) are of the
// same code, though another of the guest's threads writes it meanwhile. Read again after the lift they
// could be newer than the block, which would then run on as if it were made of them.
//
// A line lies within a page; what can be read of it is read, from its start. More lines than there is
// room for are as code that cannot be read: a front end's block ends before them.
enum { IR_CODE_LINE = 64, IR_CODE_LINES = 64 };
typedef struct IrCodeCopy {
    void *ctx;
    size_t (*read)(void *ctx, uint64_t pc, unsigned char *out, size_t max); // as IrCacheHost.read_code
    int (*writable)(void *ctx, uint64_t pc, size_t len); // as IrCacheHost.writable, or NULL
    uint32_t count;
    uint8_t len[IR_CODE_LINES];
    uint64_t at[IR_CODE_LINES];
    unsigned char line[IR_CODE_LINES][IR_CODE_LINE];
} IrCodeCopy;

static inline void ir_code_copy_start(IrCodeCopy *c, void *ctx,
                                      size_t (*read)(void *ctx, uint64_t pc, unsigned char *out, size_t max),
                                      int (*writable)(void *ctx, uint64_t pc, size_t len)) {
    c->ctx = ctx, c->read = read, c->writable = writable, c->count = 0;
}

// X86LiftOptions.writable with the copy as its ctx: 1 where nothing says that it is not.
static inline int ir_code_writable(void *copy, uint64_t pc, size_t len) {
    const IrCodeCopy *c = copy;
    return !c->writable || c->writable(c->ctx, pc, len);
}

// The index of the line at `at`, or -1 without room for it.
static inline int ir_code_copy_line(IrCodeCopy *c, uint64_t at) {
    for (uint32_t i = c->count; i-- > 0;) // the last one mostly
        if (c->at[i] == at) return (int)i;
    if (c->count == IR_CODE_LINES) return -1;
    c->at[c->count] = at;
    c->len[c->count] = (uint8_t)c->read(c->ctx, at, c->line[c->count], IR_CODE_LINE);
    return (int)c->count++;
}

// Up to `max` bytes at `pc`, how many: a front end's fetch, with the copy as its ctx.
static inline size_t ir_code_fetch(void *copy, uint64_t pc, unsigned char *out, size_t max) {
    IrCodeCopy *c = copy;
    size_t got = 0;
    while (got < max) {
        const uint32_t in = (uint32_t)(pc + got) % IR_CODE_LINE;
        const int i = ir_code_copy_line(c, pc + got - in);
        if (i < 0 || c->len[i] <= in) break;
        size_t n = c->len[i] - in < max - got ? c->len[i] - in : max - got;
        memcpy(out + got, c->line[i] + in, n);
        got += n;
        if (c->len[i] < IR_CODE_LINE) break;
    }
    return got;
}

#endif
