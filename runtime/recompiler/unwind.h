#ifndef ELF_RUNTIME_RECOMPILER_UNWIND_H
#define ELF_RUNTIME_RECOMPILER_UNWIND_H

// Where a program's functions begin and end, as its own unwind tables say: the .eh_frame that
// compilers write for whoever walks the stack, which a stripped file still has. It is read as
// bytes somebody else wrote: whatever it holds, nothing outside `bytes` is read.

#include "func.h"

// `bytes`: `size` bytes of the program that lie at `address` as it is loaded and hold the tables;
// `header`: the address of the .eh_frame_hdr in them (an ELF file's PT_GNU_EH_FRAME). The extents
// at *out (malloc'ed), sorted, each start once; *n of them: those before the first entry that
// cannot be read. 0, or -1 without memory.
int rc_unwind_extents(const unsigned char *bytes, size_t size, uint64_t address, uint64_t header, RcRange **out, size_t *n);

#endif
