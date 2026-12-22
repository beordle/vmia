// The AArch64 half's start (bridge.h; refactor/60-native-bridge.md, section 6.2): maps one ELF
// object and builds the stack Linux would start it on. The object is the AArch64 dynamic linker,
// run as a program that loads the program its argument names; or, when vmia_bridge_arm needs no
// linker, that program itself. Neither needs anything of the loader but its segments: both are
// position-independent and relocate themselves.

#include "bridge.h"

enum {
    PAGE = 4096,
    ARM_STACK = 8 << 20,
    PT_LOAD = 1,
    PT_INTERP = 3,
    EM_AARCH64 = 183,
    PROT_EXEC_ = 4,
    MAP_FIXED_ = 0x10,
    MAP_NORESERVE_ = 0x4000,
    X64_PREAD64 = 17,
    X64_MPROTECT = 10,
    X64_GETRANDOM = 318,
};

typedef struct {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} ElfHeader;
typedef struct {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} ElfSegment;

typedef struct {
    int file;
    ElfHeader header;
    ElfSegment segments[32];
    uint64_t base;
} Object;

static const char *open_object(Object *object, const char *path) {
    object->file = (int)gles_sys6(SYS_OPENAT, GLES_AT_FDCWD, (long)path, GLES_O_CLOEXEC, 0, 0, 0);
    if (object->file < 0) return "cannot be opened";
    ElfHeader *header = &object->header;
    if (gles_sys6(X64_PREAD64, object->file, (long)header, sizeof(*header), 0, 0, 0) != sizeof(*header) ||
        memcmp(header->ident, "\177ELF\2\1", 6) || header->machine != EM_AARCH64 || header->type != 3 /* ET_DYN */ ||
        header->phentsize != sizeof(ElfSegment) || !header->phnum ||
        header->phnum > sizeof(object->segments) / sizeof(object->segments[0]))
        return "is not a position-independent AArch64 program";
    long size = (long)(header->phnum * sizeof(ElfSegment));
    if (gles_sys6(X64_PREAD64, object->file, (long)object->segments, size, (long)header->phoff, 0, 0) != size)
        return "cannot be read";
    return NULL;
}

static const char *map_object(Object *object) {
    uint64_t low = UINT64_MAX, high = 0;
    for (unsigned i = 0; i < object->header.phnum; ++i) {
        const ElfSegment *s = &object->segments[i];
        if (s->type != PT_LOAD) continue;
        if (s->offset % PAGE != s->vaddr % PAGE || s->filesz > s->memsz || s->vaddr + s->memsz > 1ull << 40) return "has a wrong segment";
        if (s->vaddr / PAGE * PAGE < low) low = s->vaddr / PAGE * PAGE;
        if (s->vaddr + s->memsz > high) high = s->vaddr + s->memsz;
    }
    if (low >= high) return "has no segment";
    unsigned char *room = sys_mmap(NULL, high - low, 0, GLES_MAP_PRIVATE | GLES_MAP_ANONYMOUS | MAP_NORESERVE_, -1, 0);
    if (!room) return "finds no room";
    object->base = (uintptr_t)room - low;
    for (unsigned i = 0; i < object->header.phnum; ++i) {
        const ElfSegment *s = &object->segments[i];
        if (s->type != PT_LOAD || !s->memsz) continue;
        int prot = (s->flags & 4 ? GLES_PROT_READ : 0) | (s->flags & 2 ? GLES_PROT_WRITE : 0) | (s->flags & 1 ? PROT_EXEC_ : 0);
        uint64_t start = object->base + s->vaddr / PAGE * PAGE, file_end = object->base + s->vaddr + s->filesz;
        uint64_t file_pages = (file_end + PAGE - 1) / PAGE * PAGE, end = object->base + s->vaddr + s->memsz;
        if (s->filesz && !sys_mmap((void *)(uintptr_t)start, file_pages - start, prot, GLES_MAP_PRIVATE | MAP_FIXED_,
                                   object->file, (int64_t)(s->offset / PAGE * PAGE)))
            return "cannot be mapped";
        if (s->memsz == s->filesz) continue;
        if (s->filesz && prot & GLES_PROT_WRITE) memset((void *)(uintptr_t)file_end, 0, file_pages - file_end);
        if (!s->filesz) file_pages = start;
        if (end > file_pages && !sys_mmap((void *)(uintptr_t)file_pages, end - file_pages, prot,
                                          GLES_MAP_PRIVATE | GLES_MAP_ANONYMOUS | MAP_FIXED_, -1, 0))
            return "cannot be mapped";
    }
    return NULL;
}

// Variables that are about the x86-64 side's dynamic linker, whose libraries are not this one's.
static bool of_the_linker(const char *variable) { return variable[0] == 'L' && variable[1] == 'D' && variable[2] == '_'; }

static uint64_t push_text(uint64_t *top, const char *text) {
    size_t size = strlen(text) + 1;
    *top -= size;
    memcpy((void *)(uintptr_t)*top, text, size);
    return *top;
}

// argc, argv, envp and the auxiliary vector as Linux lays them out. Returns the stack pointer, or 0
// when the environment does not fit.
static uint64_t build_stack(uint64_t top, uint64_t bottom, const Object *object, const char *const *arguments, unsigned count) {
    uint64_t size = 0, variables = 0;
    for (char **variable = environ; variable && *variable; ++variable)
        if (!of_the_linker(*variable)) size += strlen(*variable) + 1 + sizeof(uint64_t), ++variables;
    if (size > (top - bottom) / 4) return 0;
    uint64_t text = top - 16; // Linux ends the stack with a null word
    uint64_t name = push_text(&text, arguments[0]);
    uint64_t platform = push_text(&text, "aarch64");
    uint64_t random = text = (text - 16) & ~(uint64_t)15;
    if (gles_sys6(X64_GETRANDOM, (long)random, 16, 0, 0, 0, 0) != 16) return 0;
    uint64_t argument_texts[4];
    for (unsigned i = 0; i < count; ++i) argument_texts[i] = push_text(&text, arguments[i]);
    const struct vmia_isa_info *info = &bridge.info;
    // AT_BASE 0: no interpreter was loaded for the program, for it is one or needs none. No
    // AT_SYSINFO_EHDR: there is no AArch64 vDSO.
    const uint64_t auxiliary[][2] = {
        {3 /* AT_PHDR */, object->base + object->header.phoff},
        {4 /* AT_PHENT */, sizeof(ElfSegment)},
        {5 /* AT_PHNUM */, object->header.phnum},
        {6 /* AT_PAGESZ */, info->page_size},
        {7 /* AT_BASE */, 0},
        {8 /* AT_FLAGS */, 0},
        {9 /* AT_ENTRY */, object->base + object->header.entry},
        {11 /* AT_UID */, (uint64_t)gles_sys6(102, 0, 0, 0, 0, 0, 0)},
        {12 /* AT_EUID */, (uint64_t)gles_sys6(107, 0, 0, 0, 0, 0, 0)},
        {13 /* AT_GID */, (uint64_t)gles_sys6(104, 0, 0, 0, 0, 0, 0)},
        {14 /* AT_EGID */, (uint64_t)gles_sys6(108, 0, 0, 0, 0, 0, 0)},
        {15 /* AT_PLATFORM */, platform},
        {16 /* AT_HWCAP */, info->hwcap},
        {17 /* AT_CLKTCK */, 100},
        {23 /* AT_SECURE */, 0},
        {25 /* AT_RANDOM */, random},
        {26 /* AT_HWCAP2 */, info->hwcap2},
        {31 /* AT_EXECFN */, name},
        {51 /* AT_MINSIGSTKSZ */, info->min_signal_stack},
        {0 /* AT_NULL */, 0},
    };
    uint64_t words = 1 + count + 1 + variables + 1 + sizeof(auxiliary) / sizeof(uint64_t);
    // The variables' texts go under the arguments', then the vectors.
    uint64_t sp = text;
    for (char **variable = environ; variable && *variable; ++variable)
        if (!of_the_linker(*variable)) sp -= strlen(*variable) + 1;
    sp = (sp - words * sizeof(uint64_t)) & ~(uint64_t)15;
    uint64_t *out = (uint64_t *)(uintptr_t)sp;
    *out++ = count;
    for (unsigned i = 0; i < count; ++i) *out++ = argument_texts[i];
    *out++ = 0;
    for (char **variable = environ; variable && *variable; ++variable)
        if (!of_the_linker(*variable)) *out++ = push_text(&text, *variable);
    *out++ = 0;
    memcpy(out, auxiliary, sizeof(auxiliary));
    return sp;
}

static bool fails(const char *path, const char *error) {
    if (error) bridge_log(BRIDGE_ERROR, "%s %s", path, error);
    return error != NULL;
}

bool arm_load(struct vmia_isa_run *run) {
    static const char program_name[] = "/vmia_bridge_arm", linker_name[] = "/linker64";
    char program[sizeof(bridge.directory) + sizeof(program_name)], linker[sizeof(bridge.directory) + sizeof(linker_name)];
    size_t length = strlen(bridge.directory);
    memcpy(program, bridge.directory, length);
    memcpy(program + length, program_name, sizeof(program_name));
    memcpy(linker, bridge.directory, length);
    memcpy(linker + length, linker_name, sizeof(linker_name));

    Object object;
    if (fails(program, open_object(&object, program))) return false;
    const char *arguments[] = {program, NULL};
    unsigned count = 1;
    for (unsigned i = 0; count == 1 && i < object.header.phnum; ++i) {
        if (object.segments[i].type != PT_INTERP) continue;
        // `linker64 PROGRAM`: the linker maps and links the program itself, and asks nothing of
        // /proc/self/exe, which is the x86-64 program's.
        sys_close(object.file);
        if (fails(linker, open_object(&object, linker))) return false;
        arguments[0] = linker;
        arguments[1] = program;
        count = 2;
    }
    const char *error = map_object(&object);
    sys_close(object.file);
    if (fails(arguments[0], error)) return false;

    unsigned char *stack = sys_mmap(NULL, ARM_STACK, GLES_PROT_READ | GLES_PROT_WRITE,
                                    GLES_MAP_PRIVATE | GLES_MAP_ANONYMOUS | MAP_NORESERVE_, -1, 0);
    if (fails(program, stack ? NULL : "finds no memory for a stack")) return false;
    gles_sys6(X64_MPROTECT, (long)stack, PAGE, 0, 0, 0, 0); // a guard
    uint64_t sp = build_stack((uintptr_t)stack + ARM_STACK, (uintptr_t)stack, &object, arguments, count);
    if (fails(program, sp ? NULL : "finds the environment too large for its stack")) return false;
    memset(run, 0, sizeof(*run));
    run->size = sizeof(*run);
    run->pc = object.base + object.header.entry;
    run->sp = sp;
    return true;
}
