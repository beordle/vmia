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
//   - Faults are the guest instruction's: a fault anywhere in the code a translator emits for one
//     guest instruction is that instruction's, with the guest's registers as they were at its start
//     (and what a string instruction had done by then). The engine has one mechanism for it, the
//     fault fixups of the translation (x86-64: X86FaultFixup), which say where a guest register the
//     code set aside is. A translator meets the rule the cheapest way its architecture allows:
//       aarch64: the code works in the engine's own registers (x26..x28) and writes a base back
//                only after the access, so an ordinary access has nothing to record; where it
//                borrows a guest register all the same (setting SP from a value, LDR literal,
//                DC ZVA), an access or table load it makes meanwhile must be recorded as x86-64's;
//       x86-64:  no register is free, so the code borrows guest registers, and records a fixup
//                at each access it makes while one is borrowed. Probing an access first instead
//                would not do: a store cannot be probed without writing (and a write of the same
//                value races with other threads), nor a REP string instruction, which may fault
//                part of the way through.
//     tests/linux/window_fault.c checks it against the host kernel.
//
// A chunked window's tables, which translated code reads (x86-64: GS holds `delta`):
//   - delta[c] for chunk c, and after the 2^(GUEST_WINDOW_ADDRESS_BITS - shift) chunks a guard that
//     faults, to 2^32 entries: translated code may index the table with any 32 bits of an address
//     from bit `shift` up, and an address the guest cannot have faults there.
//   - reverse[h] right below delta, for the 2^(GUEST_WINDOW_HOST_BITS - shift) chunks of the host's
//     own address space: guest - host for a host chunk that holds a guest chunk, which translated
//     code takes the guest's RSP from.
//   - An entry of a chunk the host holds nothing for is GUEST_WINDOW_NO_CHUNK, 2^55: the host
//     address it gives a guest address (below 2^47) faults on every host CPU. On x86-64 it is not
//     canonical. On AArch64 bit 55 picks the kernel's half of the address space, also where the
//     CPU ignores an address's top byte (Linux's user space: TBI), which 2^63 would not (the host
//     would reach its own memory at the guest's address), and it is not canonical where the CPU
//     does not.
//   - The tables are made a page at a time, as they are first used (the host holds only the pages
//     of the chunks it has slots for, and of those translated code has read): a page not made yet
//     faults when translated code reads it, and the host makes it then, every entry
//     GUEST_WINDOW_NO_CHUNK, and has the access run again. C reads an entry with
//     guest_window_entry, which takes a page not made for one of GUEST_WINDOW_NO_CHUNK entries,
//     and never faults.

#include <stdint.h>

// The windows' alignment: a base has none of the bits a guest address of a window uses, and none of
// those a mask that aligns a stack clears (and rsp, -16).
#define GUEST_WINDOW_ALIGN (UINT64_C(1) << 32)
// The guest addresses a chunked window has (Linux's user space on x86-64 and AArch64), and the
// host addresses its reverse table covers: all of a 32-bit host's (wasm32), 47 bits of a 64-bit one's.
#define GUEST_WINDOW_ADDRESS_BITS 47
#if UINTPTR_MAX > UINT32_MAX
#define GUEST_WINDOW_HOST_BITS 47
#else
#define GUEST_WINDOW_HOST_BITS 32
#endif
// The entries of a chunked window's delta table with its guard (the table and its guard are this
// many 8-byte entries).
#define GUEST_WINDOW_DELTA_ENTRIES (UINT64_C(1) << 32)
// A table entry of a chunk the host holds nothing for.
#define GUEST_WINDOW_NO_CHUNK (INT64_C(1) << 55)

typedef struct {
    uintptr_t base;         // linear: the base (0: no window, guest addresses are host addresses)
    uint64_t size;          // linear: the window's size; chunked: 2^GUEST_WINDOW_ADDRESS_BITS
    const int64_t *delta;   // chunked: the delta of each chunk (NULL: linear, or none)
    const int64_t *reverse; // chunked: guest - host of each host chunk; the tables start here
    // chunked: whether each page of the tables, from `reverse` on, is made (nonzero), and the pages'
    // size, 2^page_shift bytes
    const uint8_t *ready;
    unsigned page_shift;
    unsigned shift;         // chunked: a chunk is 2^shift bytes
} GuestWindow;

// A chunked window's table entry, GUEST_WINDOW_NO_CHUNK where its page is not made yet. (core/guest.h
// has the same for GuestMemory, which core reads.)
static inline int64_t guest_window_entry(const GuestWindow *window, const int64_t *table, uint64_t index) {
    uintptr_t page = ((uintptr_t)&table[index] - (uintptr_t)window->reverse) >> window->page_shift;
    if (!__atomic_load_n(&window->ready[page], __ATOMIC_ACQUIRE)) return GUEST_WINDOW_NO_CHUNK;
    return __atomic_load_n(&table[index], __ATOMIC_RELAXED);
}

static inline int guest_window_chunked(const GuestWindow *window) { return window->delta != 0; }
static inline int guest_window_active(const GuestWindow *window) { return window->base || window->delta; }

// The host address of guest address `guest`; in a chunked window, one of a chunk the host holds
// nothing for is not canonical.
static inline uintptr_t guest_window_host(const GuestWindow *window, uint64_t guest) {
    if (!window->delta) return window->base + guest;
    int64_t delta = guest >> GUEST_WINDOW_ADDRESS_BITS ? GUEST_WINDOW_NO_CHUNK
                                                         : guest_window_entry(window, window->delta, guest >> window->shift);
    return (uintptr_t)(guest + (uint64_t)delta);
}

// The guest address of a host address of the window's (one that guest_window_host gives). A
// chunked window's address that is none of its chunks' stays as it is.
static inline uint64_t guest_window_guest(const GuestWindow *window, uintptr_t host) {
    if (!window->delta) return host - window->base;
    if ((uint64_t)host >> GUEST_WINDOW_HOST_BITS) return host;
    int64_t reverse = guest_window_entry(window, window->reverse, host >> window->shift);
    return reverse == GUEST_WINDOW_NO_CHUNK ? host : host + (uint64_t)reverse;
}

// Whether host address `host` is in the window: one of its chunks', or the linear window's.
static inline int guest_window_holds(const GuestWindow *window, uintptr_t host) {
    if (!window->delta) return window->base && host - window->base < window->size;
    if ((uint64_t)host >> GUEST_WINDOW_HOST_BITS) return 0;
    return guest_window_entry(window, window->reverse, host >> window->shift) != GUEST_WINDOW_NO_CHUNK;
}

// How much of [guest, guest + size) lies on the host in one piece from `guest` on: in a chunked
// window, up to the first chunk whose delta differs (chunks next to each other with the same delta are
// next to each other on the host); all of it in a linear one.
// (Chunks with no slot, whose entries are all GUEST_WINDOW_NO_CHUNK, make one piece too: the host has
// nothing there.)
static inline uint64_t guest_window_piece(const GuestWindow *window, uint64_t guest, uint64_t size) {
    if (!window->delta || !size) return size;
    uint64_t chunk = UINT64_C(1) << window->shift, end = (guest | (chunk - 1)) + 1;
    uint64_t per_page = (UINT64_C(1) << window->page_shift) / 8; // entries a page of the table holds
    int64_t delta = guest_window_entry(window, window->delta, guest >> window->shift);
    while (end - guest < size && !(end >> GUEST_WINDOW_ADDRESS_BITS)) {
        uint64_t index = end >> window->shift;
        int64_t next = guest_window_entry(window, window->delta, index);
        if (next != delta) break;
        uint64_t at = (uint64_t)(&window->delta[index] - window->reverse); // entries from the tables' start
        if (delta == GUEST_WINDOW_NO_CHUNK && !__atomic_load_n(&window->ready[at / per_page], __ATOMIC_ACQUIRE)) {
            // A page not made: none of its chunks has a slot. On to the next page's first.
            end = (index + per_page - at % per_page) << window->shift;
        } else {
            end += chunk;
        }
    }
    return end - guest < size ? end - guest : size;
}

// Whether `guest` is in a chunk the host holds a slot for (always, in a linear window).
static inline int guest_window_has_slot(const GuestWindow *window, uint64_t guest) {
    if (!window->delta) return 1;
    return !(guest >> GUEST_WINDOW_ADDRESS_BITS) &&
           guest_window_entry(window, window->delta, guest >> window->shift) != GUEST_WINDOW_NO_CHUNK;
}

#endif