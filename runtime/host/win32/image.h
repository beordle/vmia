#ifndef ELF_RUNTIME_WINDOWS_IMAGE_H
#define ELF_RUNTIME_WINDOWS_IMAGE_H

// A Windows worker's process image, whatever its guest architecture: the ELF files of its program
// and their interpreter (core/task/program.h), the libraries its dynamic loader maps whole, its vDSO
// and its anonymous and shared memory (host/win32/memory.h), all of it described by one GuestMemory;
// and the file mappings the guest asks for. What differs between workers is a WindowsLoader.
//
// Guest addresses are host addresses, except for the pages of a fixed-address image that the
// worker's WindowsLoader.place_fixed puts elsewhere, which GuestMemory.fixed_backing finds.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "worker.h"
#include "../../abi/guest_abi.h"
#include "../../abi/cpu_model.h"
#include "core/fd/files.h"
#include "../../core/guest.h"
#include "core/task/program.h"
#include "core/task/task.h"
#include "../../core/fs/builtin.h"

#include <stddef.h>
#include <stdint.h>

typedef struct WindowsAllocation WindowsAllocation;

// How a worker loads ELF files and builds the vDSO. Its engine translates all guest code
// (core/task/exec_hooks.h): guest pages are host data, writable or read-only, never host-executable.
// The hooks may be NULL.
typedef struct {
    // What the guest is shown of its CPU (abi/cpu_model.h), in its auxiliary vector. NULL: its
    // architecture's default baseline.
    const GuestCpuModel *cpu;
    // The instruction the vDSO enters the kernel with (core/task/vdso.h).
    uint32_t vdso_trap;
    // Reserves (MEM_RESERVE) `size` bytes for a fixed-address image (ET_EXEC) whose first page is
    // guest address `low`: returns where that page is on the host, or NULL when the image cannot
    // be placed. An address other than `low` lies inside a reservation the worker owns, which
    // GuestMemory.fixed_backing of `memory`, the image's, maps and which the image only decommits
    // when it goes. Without the hook a fixed image is reserved at its own address.
    unsigned char *(*place_fixed)(GuestMemory *memory, uint64_t low, size_t size);
    // Fills in a new vDSO page (core/task/vdso.h), such as its clock, before it gets its protection.
    void (*prepare_vdso)(void *page, size_t size);
    // The instance whose processes share program images (core/task/image.h); NULL: each process
    // copies its images.
    struct Instance *instance;
} WindowsLoader;

// An ELF image in the process.
typedef struct {
    unsigned char *base; // the guest address of its first page
    uint64_t low;        // the address of that page in the ELF file's own terms
    size_t size;
    unsigned char *placed; // where `base` is on the host when place_fixed put it elsewhere, else NULL
    int allocated;         // its memory is the image's allocations' (core loaded it), not its own
    // A library mapped whole: the open file it was mapped from, which identifies it, its plan, and
    // the segments (bit i: segment i) whose MAP_FIXED file and bss mappings were already asked for.
    const GuestFileDescription *file;
    ElfImage segments;
    uint64_t file_mapped, bss_mapped;
} WindowsMappedElf;

typedef struct {
    GuestMemory memory;
    GuestMachine machine; // its program's (windows_image_set_abi)
    WindowsMappedElf *mapped; // the program first, then its interpreter
    size_t mapped_count, mapped_capacity;
    WindowsAllocation *allocations; // what windows_mmap reserved
    GuestAddress vdso;
    uint64_t brk_start; // where the heap starts: the end of the program's image
    uint64_t brk;       // the heap's end (brk(2)), brk_start until the guest moves it
} WindowsImage;

// Reserve space for at least count images without publishing any new entries. A successful
// call can move the array. Returns 0 or a negative Linux errno.
int windows_image_reserve(WindowsImage *image, size_t count);

// `image` is to hold a program of `abi`: its machine and page size, before anything is mapped.
// NULL, or why this host cannot run them: its pages do not divide the guest's.
const char *windows_image_set_abi(WindowsImage *image, const GuestAbi *abi);

// The host protection of guest pages with permissions `permissions` (GUEST_*): data, writable or
// read-only, never host-executable (WindowsLoader).
DWORD windows_image_data_protection(unsigned permissions);

// Maps prepared `program` (its ELF file, its interpreter and a vDSO) into `image`, whose
// ABI (windows_image_set_abi) and memory.stack are set and which holds nothing else yet, and writes its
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

// Whether prepared `program` needs addresses that `current` holds: a fixed-address ELF file whose
// pages share an allocation granule (64 KiB) with current's memory, such as a static program
// linked at the address of the one that runs now. Linux's execve drops the old memory before it
// maps the new program; here such a program cannot be built beside `current`, only once current
// is gone (windows_image_exec_clear), past the point of no return. 0 for one that needs the
// stack's addresses, which stay.
int windows_image_exec_overlaps(const KernelProgram *program, const WindowsImage *current);

// Lets go of everything `image` maps but its stack, which stays its memory.stack: what is left is
// an image that windows_image_exec_build builds beside and windows_image_exec_commit replaces.
void windows_image_exec_clear(WindowsImage *image);

// execve's end (KernelExecHost.replace), after the engine dropped what it derived from `image`:
// `candidate` replaces `image`, and `next`, taken (left empty), replaces `program` (/proc/self shows
// it in `vfs`, unless NULL). What else execve does at its point of no return is core's
// (core/task/execve.c).
void windows_image_exec_commit(WindowsImage *image, WindowsImage *candidate, KernelProgram *program,
                               KernelProgram *next, KernelBuiltinMounts *vfs);

// Frees everything `image` maps and its region table.
void windows_image_release(WindowsImage *image);

// mmap, its arguments in `args`: anonymous mappings (host/win32/memory.h); shared file mappings of
// the descriptors in `files`, of host files and image files (host/win32/memory.h; ENODEV for the
// files of other file systems); and the private file mappings of ELF loaders: a library at once
// (mapped whole, as windows_image_build maps a program), then the MAP_FIXED segment and bss
// mappings that loader asks for in it, which are already there; any other private file mapping is
// a copy. The address or a negative Linux errno.
// A shared mapping of open file `file` (mmap's `args`, the descriptor unused): what a shared
// mmap of a descriptor maps, and what shmat maps (HostMem.map_file).
int64_t windows_image_map_shared(WindowsImage *image, const GuestFdResource *file, const uint64_t args[6]);
int64_t windows_image_mmap(const WindowsLoader *loader, WindowsImage *image, GuestFdTable *files,
                           const uint64_t args[6]);

// The program a worker starts with (WindowsWorkerOptions.argv, whose first word is its path in
// the guest, looked up in its PATH), opened in the working directory the options name: its file,
// whose ELF header says the guest's machine, not planned yet. Returns 0, -LINUX_ENOTDIR when the
// working directory is none of the guest's, or the errno of opening the program; the caller
// releases `program` either way.
int windows_image_find_program(const WindowsWorkerOptions *options, KernelFiles *files, KernelProgram *program);
// Why the first program could not start, for the user; `buffer` holds what has no words here.
const char *windows_image_open_failure(int error, char buffer[48]);

#endif
