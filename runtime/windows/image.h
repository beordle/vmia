#ifndef ELF_RUNTIME_WINDOWS_IMAGE_H
#define ELF_RUNTIME_WINDOWS_IMAGE_H

// A Windows worker's process image, whatever its guest architecture: the ELF files of its program
// and their interpreter (core/program.h), the libraries its dynamic loader maps whole, its vDSO
// and its anonymous and shared memory (windows/memory.h), all of it described by one GuestMemory;
// and the file mappings the guest asks for. What differs between workers is a WindowsLoader.
//
// Guest addresses are host addresses, except for the pages of a fixed-address image that the
// worker's WindowsLoader.place_fixed puts elsewhere, which GuestMemory.fixed_backing finds.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "worker.h"
#include "../abi/guest_abi.h"
#include "../abi/cpu_model.h"
#include "../core/fs.h"
#include "../core/guest.h"
#include "../core/program.h"
#include "../core/task.h"
#include "../core/vfs.h"

#include <stddef.h>
#include <stdint.h>

typedef struct WindowsAllocation WindowsAllocation;

// How a worker loads ELF files and builds the vDSO. The hooks may be NULL, unless stated.
typedef struct {
    GuestMachine machine;
    // What the guest is shown of its CPU (abi/cpu_model.h), in its auxiliary vector. NULL: its
    // architecture's default baseline.
    const GuestCpuModel *cpu;
    // The host protection of pages with guest permissions `permissions` (GUEST_*). Required.
    DWORD (*protection)(unsigned permissions);
    // The instruction the vDSO enters the kernel with (core/vdso.h), and its page's protection.
    uint32_t vdso_trap;
    DWORD vdso_protection;
    // Whether the worker runs an ELF file: what it keeps about it (WindowsMappedElf.accepted), or
    // NULL to refuse it, which makes the program ENOEXEC and a library a plain file mapping.
    // `interpreter` is set for a program's PT_INTERP. Without the hook every file is accepted,
    // with NULL kept.
    const void *(*accept)(const unsigned char *data, size_t size, int interpreter);
    // Changes an accepted image's contents once they are copied, before its pages get their
    // protection: guest address `low` of `plan` is at `contents` on the host. 0, or nonzero to
    // fail the load.
    int (*rewrite)(const void *accepted, const ElfImage *plan, unsigned char *contents, uint64_t low);
    // Reserves (MEM_RESERVE) `size` bytes for a fixed-address image (ET_EXEC) whose first page is
    // guest address `low`: returns where that page is on the host, or NULL when the image cannot
    // be placed. An address other than `low` lies inside a reservation the worker owns, which
    // GuestMemory.fixed_backing maps and which the image only decommits when it goes. Without the
    // hook a fixed image is reserved at its own address.
    unsigned char *(*place_fixed)(uint64_t low, size_t size);
    // Fills in a new vDSO page (core/vdso.h), such as its clock, before it gets its protection.
    void (*prepare_vdso)(void *page, size_t size);
} WindowsLoader;

// An ELF image in the process.
typedef struct {
    unsigned char *base; // the guest address of its first page
    uint64_t low;        // the address of that page in the ELF file's own terms
    size_t size;
    unsigned char *placed; // where `base` is on the host when place_fixed put it elsewhere, else NULL
    const void *accepted;  // what WindowsLoader.accept returned for its file
    // A library mapped whole: the open file it was mapped from, which identifies it, its plan, and
    // the segments (bit i: segment i) whose MAP_FIXED file and bss mappings were already asked for.
    const GuestFileDescription *file;
    ElfImage segments;
    uint64_t file_mapped, bss_mapped;
} WindowsMappedElf;

enum { WINDOWS_IMAGE_ELF_LIMIT = 128 };

typedef struct {
    GuestMemory memory;
    WindowsMappedElf mapped[WINDOWS_IMAGE_ELF_LIMIT]; // the program first, then its interpreter
    size_t mapped_count;
    WindowsAllocation *allocations; // what windows_mmap reserved
    GuestAddress vdso;
    uint64_t brk_start; // where the heap starts: the end of the program's image
    uint64_t brk;       // the heap's end (brk(2)), brk_start until the guest moves it
} WindowsImage;

// Gives `image` the page size of `abi`'s guests (GuestAbi.page_size), before anything is mapped.
// NULL, or why this host cannot run them: its pages do not divide the guest's.
const char *windows_image_set_page_size(WindowsImage *image, const GuestAbi *abi);

// WindowsLoader.protection of an engine that translates all guest code (core/exec_hooks.h,
// translates_all): guest pages are host data, writable or read-only, never host-executable.
DWORD windows_image_data_protection(unsigned permissions);

// Maps prepared `program` (its ELF file, its interpreter and a vDSO) into `image`, whose
// memory.page_size and memory.stack are set and which holds nothing else yet, and writes its
// initial stack into `stack` (memory.stack.size bytes, which the caller puts in place). The
// program starts at *entry with *sp. 0 or a negative Linux errno; on failure `image` holds what
// was mapped, for windows_image_release.
int windows_image_build(const WindowsLoader *loader, KernelProgram *program, WindowsImage *image,
                        unsigned char *stack, GuestAddress *entry, GuestAddress *sp);

// execve's last step that can fail: builds prepared `program` in a new image `candidate` beside
// `current`, with current's stack. On success the stack holds the new program's initial stack, so
// the caller must go on with windows_image_exec_commit; on failure nothing changed.
int windows_image_exec_build(const WindowsLoader *loader, KernelProgram *program, const WindowsImage *current,
                             WindowsImage *candidate, GuestAddress *entry, GuestAddress *sp);

// execve's end, after the engine dropped what it derived from `image`: `candidate` replaces
// `image`, `next` replaces `program` (/proc/self shows it in `vfs`), the descriptors marked
// close-on-exec close, and the signal dispositions of `task`'s process reset.
void windows_image_exec_commit(WindowsImage *image, WindowsImage *candidate, KernelProgram *program,
                               KernelProgram *next, KernelVfs *vfs, GuestFdTable *files, KernelTask *task);

// Frees everything `image` maps and its region table.
void windows_image_release(WindowsImage *image);

// mmap, its arguments in `args`: anonymous mappings (windows/memory.h); shared file mappings of
// the descriptors in `files`, of host files and image files (windows/memory.h; ENODEV for the
// files of other file systems); and the private file mappings of ELF loaders: a library at once
// (mapped whole, as windows_image_build maps a program), then the MAP_FIXED segment and bss
// mappings that loader asks for in it, which are already there; any other private file mapping is
// a copy. The address or a negative Linux errno.
int64_t windows_image_mmap(const WindowsLoader *loader, WindowsImage *image, GuestFdTable *files,
                           const uint64_t args[6]);

// The program a worker was handed open (WindowsWorkerOptions.program), which it runs as
// execveat(fd, "") runs one, with the options' arguments and environment: read, prepared for
// `loader->machine` through `files`, and shown in /proc/self. Takes the handle. 0 or a negative
// Linux errno; the caller releases `program` either way.
int windows_image_open_program(const WindowsLoader *loader, const WindowsWorkerOptions *options, KernelFiles *files,
                               KernelVfs *vfs, KernelProgram *program);

#endif
