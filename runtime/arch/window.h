#ifndef ELF_RUNTIME_ARCH_WINDOW_H
#define ELF_RUNTIME_ARCH_WINDOW_H

// Guest windows (refactor/22-single-process.md): how a guest process that is one of several in a
// host process sees its memory, the same for every guest architecture. Each translator has a mode
// that emits code for it (arch/x86_64/window.h, X86TranslateRequest.window; arch/aarch64 to come);
// the engines and the hosts convert between the two kinds of address with what is here.
//
// The contract:
//   - Guest address g is host address g + delta(g). A window is either
//       linear:  delta(g) is the window's base for every g in [0, size), the base aligned to
//                GUEST_WINDOW_ALIGN; or
//       chunked: the guest's whole address space ([0, 2^GUEST_WINDOW_ADDRESS_BITS)) in chunks of
//                2^shift bytes, each with a delta of its own (GuestWindow.delta), a multiple of
//                2^shift: the host places each chunk the guest uses where it has room, and every
//                chunk it does not at a reservation of the host's that faults. Chunks next to each
//                other with the same delta are next to each other on the host too.
//   - Every guest pointer the guest can see holds a guest address: in its registers, in its memory,
//     in what the kernel (core/) hands it. Translated code converts where it accesses memory.
//   - The stack pointer register is the exception: while translated code runs it holds the host
//     address of the guest's stack pointer, so that pushes, pops, calls, returns and the engines'
//     own slots below it, and every access based on it, go as they are. Where the guest reads it as
//     a value, it gets the guest address; where it sets it from one, the register gets the host
//     address. Outside translated code (a thread's saved state, GuestContext, a signal frame) it is
//     the guest's, like every other register: the engines convert as a thread leaves and enters.
//   - A translation made for a window is made for that mode only: what the translators emit
//     without it is the same, byte for byte (tests/arch/*/test_digest.c).
//
// A chunked window's tables, which translated code reads (x86-64: GS holds `delta`):
//   - delta[c] for chunk c, and after the 2^(GUEST_WINDOW_ADDRESS_BITS - shift) chunks a guard that
//     faults, to 2^32 entries: translated code may index the table with any 32 bits of an address
//     from bit `shift` up, and an address the guest cannot have faults there.
//   - reverse[h] right below delta, for the 2^(GUEST_WINDOW_HOST_BITS - shift) chunks of the host's
//     own address space: guest - host for a host chunk that holds a guest chunk, which translated
//     code takes the guest's RSP from (and GUEST_WINDOW_NO_CHUNK for any other).

#include <stdint.h>

// The windows' alignment: a base has none of the bits a guest address of a window uses, and none of
// those a mask that aligns a stack clears (and rsp, -16).
#define GUEST_WINDOW_ALIGN (UINT64_C(1) << 32)
// The guest addresses a chunked window has (Linux's user space on x86-64 and AArch64), and the
// host addresses its reverse table covers.
#define GUEST_WINDOW_ADDRESS_BITS 47
#define GUEST_WINDOW_HOST_BITS 47
// The entries of a chunked window's delta table with its guard (the table and its guard are this
// many 8-byte entries).
#define GUEST_WINDOW_DELTA_ENTRIES (UINT64_C(1) << 32)
// reverse[] of a host chunk that holds no guest chunk.
#define GUEST_WINDOW_NO_CHUNK INT64_MIN

typedef struct {
    uintptr_t base;         // linear: the base (0: no window, guest addresses are host addresses)
    uint64_t size;          // linear: the window's size; chunked: 2^GUEST_WINDOW_ADDRESS_BITS
    const int64_t *delta;   // chunked: the delta of each chunk (NULL: linear, or none)
    const int64_t *reverse; // chunked: guest - host of each host chunk
    unsigned shift;         // chunked: a chunk is 2^shift bytes
} GuestWindow;

static inline int guest_window_chunked(const GuestWindow *window) { return window->delta != 0; }
static inline int guest_window_active(const GuestWindow *window) { return window->base || window->delta; }

// The chunk a guest address is in, the table index; past the guest's addresses, an index of the
// delta table's guard.
static inline uint64_t guest_window_chunk(const GuestWindow *window, uint64_t guest) {
    uint64_t chunk = guest >> window->shift;
    uint64_t chunks = UINT64_C(1) << (GUEST_WINDOW_ADDRESS_BITS - window->shift);
    return chunk < chunks ? chunk : chunks;
}

static inline uintptr_t guest_window_host(const GuestWindow *window, uint64_t guest) {
    if (!window->delta) return window->base + guest;
    return (uintptr_t)(guest + (uint64_t)window->delta[guest_window_chunk(window, guest)]);
}

// The guest address of a host address of the window's (one that guest_window_host gives). A
// chunked window's address that is none of its chunks' stays as it is.
static inline uint64_t guest_window_guest(const GuestWindow *window, uintptr_t host) {
    if (!window->delta) return host - window->base;
    if (host >> GUEST_WINDOW_HOST_BITS) return host;
    int64_t reverse = window->reverse[host >> window->shift];
    return reverse == GUEST_WINDOW_NO_CHUNK ? host : host + (uint64_t)reverse;
}

// Whether host address `host` is in the window: one of its chunks', or the linear window's.
static inline int guest_window_holds(const GuestWindow *window, uintptr_t host) {
    if (!window->delta) return window->base && host - window->base < window->size;
    if (host >> GUEST_WINDOW_HOST_BITS) return 0;
    return window->reverse[host >> window->shift] != GUEST_WINDOW_NO_CHUNK;
}

#endif
