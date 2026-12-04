#include <stdint.h>

typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} Header;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} Segment;
typedef struct { uint64_t tag, value; } Dynamic;
typedef struct { uint32_t name, info; uint64_t value, size; } Symbol;
typedef struct {
    uint16_t version, flags, index, count;
    uint32_t hash, aux, next;
} Version;

typedef struct { int64_t seconds, fraction; } Time;
typedef int (*Clock)(int, Time *);
typedef int (*Gettimeofday)(Time *, void *);

#if defined(__x86_64__)
enum { MACHINE = 62, SYS_WRITE = 1, SYS_EXIT = 231, SYS_CLOCK_GETTIME = 228, SYS_GETTIMEOFDAY = 96 };
#define CLOCK_NAME "__vdso_"
#define LINUX_VERSION "LINUX_2.6"
__asm__(".text\n.global _start\n_start:\nmov %rsp, %rdi\ncall test_vdso\nud2\n");

static long call(long number, long a, long b, long c) {
    __asm__ volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return number;
}
#else
enum { MACHINE = 183, SYS_WRITE = 64, SYS_EXIT = 94, SYS_CLOCK_GETTIME = 113, SYS_GETTIMEOFDAY = 169 };
#define CLOCK_NAME "__kernel_"
#define LINUX_VERSION "LINUX_2.6.39"
__asm__(".text\n.global _start\n_start:\nmov x0, sp\nb test_vdso\n");

static long call(long number, long a, long b, long c) {
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x8 __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}
#endif

static _Noreturn void finish(int status) {
    call(SYS_EXIT, status, 0, 0);
    __builtin_trap();
}
#define CHECK(condition, status) do { if (!(condition)) finish(status); } while (0)
#define ADDRESS(pointer) ((uintptr_t)(pointer))

static int equal(const char *left, const char *right) {
    while (*left && *left == *right) { ++left; ++right; }
    return *left == *right;
}

typedef struct {
    uintptr_t bias;
    const char *strings;
    const Symbol *symbols;
    const uint16_t *versions;
    const Version *definitions;
    unsigned definition_count, symbol_count;
} Vdso;

static Vdso read_vdso(const Header *header) {
    CHECK(header && header->ident[0] == 0x7f && header->ident[1] == 'E' && header->ident[2] == 'L' &&
          header->ident[3] == 'F' && header->ident[4] == 2 && header->type == 3 && header->machine == MACHINE &&
          header->phentsize == sizeof(Segment) && header->phnum < 64, 71);
    const Segment *segments = (const void *)(ADDRESS(header) + header->phoff);
    const Segment *dynamic = 0;
    Vdso vdso = {0};
    for (unsigned i = 0; i < header->phnum; ++i) {
        if (segments[i].type == 1 && !segments[i].offset) vdso.bias = ADDRESS(header) - segments[i].vaddr;
        if (segments[i].type == 2) dynamic = &segments[i];
    }
    CHECK(dynamic && vdso.bias, 72);
    const Dynamic *table = (const void *)(vdso.bias + dynamic->vaddr);
    for (unsigned i = 0; i < dynamic->filesz / sizeof(*table) && table[i].tag; ++i) {
        const void *value = (const void *)(vdso.bias + table[i].value);
        switch (table[i].tag) {
        case 4: vdso.symbol_count = ((const uint32_t *)value)[1]; break;
        case 5: vdso.strings = value; break;
        case 6: vdso.symbols = value; break;
        case 0x6ffffff0: vdso.versions = value; break;
        case 0x6ffffffc: vdso.definitions = value; break;
        case 0x6ffffffd: vdso.definition_count = table[i].value; break;
        }
    }
    CHECK(vdso.symbol_count && vdso.strings && vdso.symbols && vdso.versions && vdso.definitions &&
          vdso.definition_count, 73);
    return vdso;
}

static uintptr_t symbol(Vdso vdso, const char *name, const char *version_name) {
    for (unsigned i = 1; i < vdso.symbol_count; ++i) {
        if (!vdso.symbols[i].value || !equal(name, vdso.strings + vdso.symbols[i].name)) continue;
        const Version *definition = vdso.definitions;
        for (unsigned n = 0; n < vdso.definition_count; ++n) {
            const uint32_t *name_offset = (const void *)(ADDRESS(definition) + definition->aux);
            if ((vdso.versions[i] & 0x7fff) == definition->index &&
                equal(version_name, vdso.strings + *name_offset)) return vdso.bias + vdso.symbols[i].value;
            if (!definition->next) break;
            definition = (const void *)(ADDRESS(definition) + definition->next);
        }
    }
    return 0;
}

static int ordered(Time before, Time after) {
    return before.seconds < after.seconds || (before.seconds == after.seconds && before.fraction <= after.fraction);
}

__attribute__((used)) static _Noreturn void test_vdso(const uint64_t *stack) {
    const uint64_t *aux = stack + stack[0] + 2;
    while (*aux++) {} // envp, followed by tag/value pairs.
    const Header *header = 0;
    for (; aux[0]; aux += 2)
        if (aux[0] == 33) header = (const void *)(uintptr_t)aux[1];
    Vdso vdso = read_vdso(header);
    Clock clock = (Clock)symbol(vdso, CLOCK_NAME "clock_gettime", LINUX_VERSION);
    Clock resolution = (Clock)symbol(vdso, CLOCK_NAME "clock_getres", LINUX_VERSION);
    Gettimeofday gettimeofday = (Gettimeofday)symbol(vdso, CLOCK_NAME "gettimeofday", LINUX_VERSION);
    CHECK(clock && resolution && gettimeofday &&
          !symbol(vdso, CLOCK_NAME "clock_gettime", "LINUX_99.0"), 74);

    Time before, value, after;
    CHECK(call(SYS_CLOCK_GETTIME, 1, ADDRESS(&before), 0) == 0 && clock(1, &value) == 0 &&
          call(SYS_CLOCK_GETTIME, 1, ADDRESS(&after), 0) == 0 && ordered(before, value) && ordered(value, after) &&
          value.fraction >= 0 && value.fraction < 1000000000, 75);
    CHECK(resolution(1, &value) == 0 && value.seconds == 0 && value.fraction > 0 && value.fraction < 1000000000 &&
          resolution(1, 0) == 0 && clock(-1, &value) == -22, 76);
    CHECK(clock(2, &value) == 0 && value.seconds >= 0 && value.fraction >= 0 && value.fraction < 1000000000, 77);
    CHECK(call(SYS_GETTIMEOFDAY, ADDRESS(&before), 0, 0) == 0 && gettimeofday(&value, 0) == 0 &&
          call(SYS_GETTIMEOFDAY, ADDRESS(&after), 0, 0) == 0 && ordered(before, value) && ordered(value, after) &&
          value.seconds > 1000000000 && value.fraction >= 0 && value.fraction < 1000000, 78);
#if defined(__x86_64__)
    int64_t (*time)(int64_t *) = (void *)symbol(vdso, "__vdso_time", LINUX_VERSION);
    int64_t seconds;
    CHECK(time, 79);
    int64_t returned = time(&seconds);
    CHECK(returned == seconds && seconds >= after.seconds && time(0) >= seconds, 79);
#endif
    const char message[] = "vDSO versioned clocks and syscall parity OK\n";
    CHECK(call(SYS_WRITE, 1, ADDRESS(message), sizeof(message) - 1) == sizeof(message) - 1, 80);
    finish(0);
}
