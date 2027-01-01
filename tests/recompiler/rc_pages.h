#ifndef VMIA_TESTS_RC_PAGES_H
#define VMIA_TESTS_RC_PAGES_H

// What a run writes of the guest's memory, by pages. From pages_begin on the guest's memory is
// write-protected; the first write to a page fails, and pages_fault keeps the page as it was and
// lets the write go on. So going back to where the run began, keeping what it left and comparing
// two runs each touch the pages some run wrote and no others, however much memory the guest has.
//
// Begun again before it is ended, the inner one starts from the memory of that moment; when it
// ends, what it wrote is the outer one's too.

#include <stddef.h>
#include <stdint.h>

#define PAGE_BYTES ((size_t)4096)

// The guest's writable memory, whole pages, apart. Called once. 0, or -1 without memory.
int pages_init(const uint64_t (*ranges)[2], size_t n);

void pages_begin(void);
void pages_end(void); // memory stays as it is
int pages_begun(void);

// For the SIGSEGV handler: 1 when the failed access was the first write to a page, which may now go on.
int pages_fault(const void *address);
// The same ahead of a write that does not fail by a signal: a system call's.
void pages_touch(uint64_t at, uint64_t bytes);

// The pages written since the innermost pages_begin, in the order of their first write.
size_t pages_written(void);
uint64_t pages_at(size_t i);
const unsigned char *pages_before(size_t i);
size_t pages_find(uint64_t address); // SIZE_MAX: not written

void pages_restore(void); // memory as it was at pages_begin

// The written pages as they are now: image + i * PAGE_BYTES is page i. malloc'ed; NULL without memory.
typedef struct PagesImage {
    size_t n;
    unsigned char *bytes;
} PagesImage;
int pages_keep(PagesImage *image);
// Pages first written since the image was kept were in it as they had been: added, so that it has
// all of pages_written(). 0, or -1 without memory.
int pages_complete(PagesImage *image);
void pages_put(const PagesImage *image); // memory as the (complete) image has it

#endif
