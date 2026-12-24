// x86-64 addresses that lead to AArch64 functions (bridge.h). Nothing is generated at run time: the
// library holds one page of equal stubs, each of which loads its own record from the page after it
// and jumps to common code. A pool is that page mapped from the library's file and, after it, a page
// of anonymous memory with the records, so no memory is both writable and executable.

#include "bridge.h"

enum {
    PAGE = 4096,
    STUB_BYTES = 16,
    STUBS = PAGE / STUB_BYTES,
    PROT_RX = 5,
    MAP_FIXED_ = 0x10,
};

typedef struct {
    const Entry *entry;
    uint64_t common;
} StubRecord;
_Static_assert(sizeof(StubRecord) == STUB_BYTES, "a stub finds its record at its own offset in the next page");

__asm__(".section .text.bridge_stubs,\"ax\",@progbits\n"
        ".balign 4096\n"
        "bridge_stubs:\n"
        ".rept 256\n"
        "0:  movq 0b+4096(%rip), %r11\n"
        "    jmp *0b+4096+8(%rip)\n"
        "    .balign 16, 0xcc\n"
        ".endr\n"
        ".text\n"
        // The common code: rdi.. and xmm0.. into an EntryFrame, jni_enter(entry, frame, stack).
        ".balign 16\n"
        "bridge_entry:\n"
        ".cfi_startproc\n"
        "    pushq %rbp\n"
        ".cfi_def_cfa_offset 16\n"
        ".cfi_offset %rbp, -16\n"
        "    movq %rsp, %rbp\n"
        ".cfi_def_cfa_register %rbp\n"
        "    subq $128, %rsp\n"
        "    movsd %xmm0, 0(%rsp)\n"
        "    movsd %xmm1, 8(%rsp)\n"
        "    movsd %xmm2, 16(%rsp)\n"
        "    movsd %xmm3, 24(%rsp)\n"
        "    movsd %xmm4, 32(%rsp)\n"
        "    movsd %xmm5, 40(%rsp)\n"
        "    movsd %xmm6, 48(%rsp)\n"
        "    movsd %xmm7, 56(%rsp)\n"
        "    movq %rdi, 64(%rsp)\n"
        "    movq %rsi, 72(%rsp)\n"
        "    movq %rdx, 80(%rsp)\n"
        "    movq %rcx, 88(%rsp)\n"
        "    movq %r8, 96(%rsp)\n"
        "    movq %r9, 104(%rsp)\n"
        "    movq %r11, %rdi\n"
        "    movq %rsp, %rsi\n"
        "    leaq 16(%rbp), %rdx\n"
        "    call jni_enter\n"
        "    movq 112(%rsp), %rax\n"
        "    movsd 120(%rsp), %xmm0\n"
        "    leave\n"
        ".cfi_def_cfa %rsp, 8\n"
        "    ret\n"
        ".cfi_endproc\n");
_Static_assert(sizeof(EntryFrame) == 128, "bridge_entry's frame");
extern const unsigned char bridge_stubs[] __attribute__((visibility("hidden")));
extern const unsigned char bridge_entry[] __attribute__((visibility("hidden")));

static struct {
    int lock;
    Entry *entries[1024]; // by function
    unsigned char *pool;  // the newest: its stubs, then their records
    unsigned used;        // of its stubs
} table;

static void lock_table(void) {
    while (__atomic_exchange_n(&table.lock, 1, __ATOMIC_ACQUIRE)) gles_sys6(24 /* sched_yield */, 0, 0, 0, 0, 0, 0);
}
static void unlock_table(void) { __atomic_store_n(&table.lock, 0, __ATOMIC_RELEASE); }

// Where the stubs are in the library's file: through the program headers its image begins with.
static int64_t stubs_offset(const unsigned char *image) {
    uint64_t at = (uint64_t)(bridge_stubs - image), headers;
    uint16_t size, count;
    memcpy(&headers, image + 32, sizeof(headers));
    memcpy(&size, image + 54, sizeof(size));
    memcpy(&count, image + 56, sizeof(count));
    for (unsigned i = 0; i < count; ++i) {
        const unsigned char *header = image + headers + (size_t)i * size;
        uint32_t type;
        uint64_t offset, address, bytes;
        memcpy(&type, header, sizeof(type));
        memcpy(&offset, header + 8, sizeof(offset));
        memcpy(&address, header + 16, sizeof(address));
        memcpy(&bytes, header + 32, sizeof(bytes));
        if (type == 1 /* PT_LOAD */ && at >= address && at + PAGE <= address + bytes) return (int64_t)(offset + at - address);
    }
    return -1;
}

static bool new_pool(void) {
    Dl_info library;
    if (!dladdr(bridge_stubs, &library) || !library.dli_fname) return false;
    int64_t offset = stubs_offset(library.dli_fbase);
    if (offset < 0) return false;
    long file = gles_sys6(SYS_OPENAT, GLES_AT_FDCWD, (long)library.dli_fname, GLES_O_CLOEXEC, 0, 0, 0);
    if (file < 0) return false;
    unsigned char *pool = sys_mmap(NULL, 2 * PAGE, GLES_PROT_READ | GLES_PROT_WRITE,
                                   GLES_MAP_PRIVATE | GLES_MAP_ANONYMOUS, -1, 0);
    bool mapped = pool && sys_mmap(pool, PAGE, PROT_RX, GLES_MAP_PRIVATE | MAP_FIXED_, (int)file, offset);
    sys_close((int)file);
    if (!mapped) {
        if (pool) sys_munmap(pool, 2 * PAGE);
        return false;
    }
    table.pool = pool;
    table.used = 0;
    return true;
}

void *entry_get(EntryKind kind, uint64_t function, const char *shorty) {
    Entry **bucket = &table.entries[(function >> 2) % (sizeof(table.entries) / sizeof(table.entries[0]))];
    size_t size = strlen(shorty) + 1;
    lock_table();
    Entry *entry = *bucket;
    while (entry && (entry->function != function || entry->kind != kind || strcmp(entry->shorty, shorty)))
        entry = entry->next;
    if (!entry && ((table.pool && table.used < STUBS) || new_pool()) && (entry = malloc(sizeof(*entry) + size))) {
        *entry = (Entry){.next = *bucket, .function = function, .kind = kind, .code = table.pool + table.used * STUB_BYTES};
        memcpy(entry->shorty, shorty, size);
        StubRecord *record = (StubRecord *)(void *)(table.pool + PAGE) + table.used++;
        *record = (StubRecord){.entry = entry, .common = (uintptr_t)bridge_entry};
        *bucket = entry;
    }
    unlock_table();
    if (!entry) bridge_log(BRIDGE_ERROR, "no memory for an entry");
    return entry ? entry->code : NULL;
}
