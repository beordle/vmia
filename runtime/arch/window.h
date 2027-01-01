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
//                other with the same delta are next to each other on the host too; or
//       paged:   for a host that has no page faults (WebAssembly): [0, size) in chunks of 2^shift
//                bytes, each where the host put it (GuestWindow.slot), or nowhere; with each
//                4 KiB page's permissions (GuestWindow.pages), which nothing but this table
//                enforces, and two tables for translated code (below). The rules for translated
//                code below the first bullet are the other kinds' (they do not apply to it).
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

// A paged window's tables (core/mm/guest_paged.h keeps them):
//   - slot[c]: the host address of chunk c's first byte, 0 where the chunk holds no mapping. What
//     core reads (guest_window_host).
//   - load[c], store[c]: slot[c] where every page of the chunk may be read (read and written: what an
//     atomic read-modify-write needs too; and the chunk is the window's alone), else 0. What
//     translated code reads: an access of n bytes at g is at load[g >> shift] + (g & mask) when the
//     entry is not 0 and the access stays in the chunk; anything else (a chunk none of whose entries
//     allow it, a page boundary of a chunk whose pages differ, an address past `size`, an access that
//     runs into the next chunk) goes to guest_window_paged_access, which checks the pages, and past
//     it to the host, which decides the fault. So permissions cost the common access nothing: they
//     are which table it reads.
//   - pages[g >> GUEST_WINDOW_PAGE_SHIFT]: GUEST_WINDOW_PAGE_* of each page: MAPPED, READ and WRITE as
//     the guest's mappings have them, and COPY on each mapped page of a chunk that is not the
//     window's alone (copy on write: a chunk of zeroes every window shares, or one a fork shares
//     with the parent), which nothing may write until the window has a copy of its own
//     (core/mm/guest_paged.h). A chunk that is shared has no store entry. And APART on a page whose
//     bytes are not at its chunk's slot + its offset (shared memory in a chunk whose slot holds other
//     memory: core/mm/guest_paged_apart.h): GuestWindow.apart says where they are, and its chunk's
//     load and store entries are 0, so that only what reads by the pages meets it.
// Every table is zero where nothing is mapped: a window whose mappings are all gone has its tables
// as fresh memory has them, so that a host hands the same tables to the next window as they are.
#define GUEST_WINDOW_PAGE_SHIFT 12
enum {
    GUEST_WINDOW_PAGE_MAPPED = 1, GUEST_WINDOW_PAGE_READ = 2, GUEST_WINDOW_PAGE_WRITE = 4, GUEST_WINDOW_PAGE_COPY = 8,
    GUEST_WINDOW_PAGE_APART = 32, GUEST_WINDOW_PAGE_LAZY = 64,
};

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

typedef struct GuestWindow {
    uintptr_t base;         // linear: the base (0: no window, guest addresses are host addresses)
    uint64_t size;          // linear: the window's size; chunked: 2^GUEST_WINDOW_ADDRESS_BITS
    const int64_t *delta;   // chunked: the delta of each chunk (NULL: linear, or none)
    const int64_t *reverse; // chunked: guest - host of each host chunk; the tables start here
    // chunked: whether each page of the tables, from `reverse` on, is made (nonzero), and the pages'
    // size, 2^page_shift bytes
    const uint8_t *ready;
    unsigned page_shift;
    unsigned shift;         // chunked and paged: a chunk is 2^shift bytes
    // paged: the tables (above), of size >> shift chunks; `size` is the guest's address space
    const uintptr_t *slot, *load, *store;
    const uint8_t *pages;
    // paged: the host address of the bytes of page number `page` (guest >> GUEST_WINDOW_PAGE_SHIFT),
    // whose bits have GUEST_WINDOW_PAGE_APART
    uintptr_t (*apart)(const struct GuestWindow *window, uint64_t page);
    // paged: optional fallback for 47-bit high addresses >= `size` (e.g. core layout in WasmSpace).
    // Returns the sub-window covering `guest` and writes its guest base to *base, or NULL.
    const struct GuestWindow *(*high_window)(const struct GuestWindow *window, uint64_t guest, uint64_t *base);
    // Hardware-backed guest with 4 KiB pages inside larger host mappings. These entries
    // translate guest addresses for kernel accesses. The vCPU uses its own page tables.
    uintptr_t (*subpages)(const void *context, uint64_t guest);
    uint64_t (*subpage_piece)(const void *context, uint64_t guest, uint64_t size);
    const void *subpage_context;
} GuestWindow;

// A chunked window's table entry, GUEST_WINDOW_NO_CHUNK where its page is not made yet. (core/guest.h
// has the same for GuestMemory, which core reads.)
static inline int64_t guest_window_entry(const GuestWindow *window, const int64_t *table, uint64_t index) {
    uintptr_t page = ((uintptr_t)&table[index] - (uintptr_t)window->reverse) >> window->page_shift;
    if (!__atomic_load_n(&window->ready[page], __ATOMIC_ACQUIRE)) return GUEST_WINDOW_NO_CHUNK;
    return __atomic_load_n(&table[index], __ATOMIC_RELAXED);
}

static inline int guest_window_chunked(const GuestWindow *window) { return window->delta != 0; }
static inline int guest_window_paged(const GuestWindow *window) { return window->slot != 0; }
static inline int guest_window_active(const GuestWindow *window) {
    return window->base || window->delta || window->slot || window->subpages;
}

// A paged window's host address of guest address `guest`, 0 where its chunk holds nothing.
static inline uintptr_t guest_window_paged_host(const GuestWindow *window, uint64_t guest) {
    if (guest >= window->size) {
        if (!window->high_window) return 0;
        uint64_t base = 0;
        const GuestWindow *sub = window->high_window(window, guest, &base);
        return sub ? guest_window_paged_host(sub, guest - base) : 0;
    }
    uintptr_t slot = window->slot[guest >> window->shift];
    if (!slot) return 0;
    uint64_t page = guest >> GUEST_WINDOW_PAGE_SHIFT;
    if (window->pages[page] & GUEST_WINDOW_PAGE_APART)
        return window->apart(window, page) + (uintptr_t)(guest & ((UINT64_C(1) << GUEST_WINDOW_PAGE_SHIFT) - 1));
    return slot + (uintptr_t)(guest & ((UINT64_C(1) << window->shift) - 1));
}

// A paged window's host address of an access of `size` bytes (at most a page) at `guest` that the
// permissions of its pages allow (`need`, GUEST_WINDOW_PAGE_*) and that lies in one chunk (in one
// page, where a page of it is apart); else 0: the access is the host's to make or to fault. A write to a chunk that is not the window's alone
// (GUEST_WINDOW_PAGE_COPY) is the host's too: it copies the chunk first. What translated code goes to
// when its table says no (above).
static inline uintptr_t guest_window_paged_access(const GuestWindow *window, uint64_t guest, unsigned size,
                                                   unsigned need) {
    if (guest >= window->size) {
        if (!window->high_window) return 0;
        uint64_t base = 0;
        const GuestWindow *sub = window->high_window(window, guest, &base);
        return sub ? guest_window_paged_access(sub, guest - base, size, need) : 0;
    }
    uint64_t mask = (UINT64_C(1) << window->shift) - 1;
    unsigned test = need | GUEST_WINDOW_PAGE_LAZY | (need & GUEST_WINDOW_PAGE_WRITE ? GUEST_WINDOW_PAGE_COPY : 0);
    if (guest >= window->size || window->size - guest < size || (guest & mask) + size - 1 > mask) return 0;
    uint64_t first = guest >> GUEST_WINDOW_PAGE_SHIFT, last = (guest + size - 1) >> GUEST_WINDOW_PAGE_SHIFT;
    if ((window->pages[first] & test) != need || (window->pages[last] & test) != need) return 0;
    if ((window->pages[first] | window->pages[last]) & GUEST_WINDOW_PAGE_APART) // where it is, if in one page
        return first == last ? guest_window_paged_host(window, guest) : 0;
    return window->slot[guest >> window->shift] + (uintptr_t)(guest & mask);
}

// The paged window that has guest address *address: `window`, or the one it goes on in past its size,
// and *address is then the address there. NULL: none has it.
static inline const GuestWindow *guest_window_paged_of(const GuestWindow *window, uint64_t *address) {
    if (*address < window->size) return window;
    uint64_t base = 0;
    const GuestWindow *high = window->high_window ? window->high_window(window, *address, &base) : 0;
    *address -= base;
    return high;
}

// Whether another thread, which changes no mapping, may move chunk `chunk` of a paged window: its first
// write of it, or the loading of a page that is still LAZY, makes the chunk the window's own
// (guest_paged_own). A host address of such a chunk is good for one access; of any other, as long as
// the mappings stay.
static inline int guest_window_paged_moves(const GuestWindow *window, uint64_t chunk) {
    if (window->store[chunk]) return 0;
    uint64_t per = UINT64_C(1) << (window->shift - GUEST_WINDOW_PAGE_SHIFT);
    unsigned any = 0;
    for (uint64_t i = chunk * per; i < (chunk + 1) * per; ++i) any |= __atomic_load_n(&window->pages[i], __ATOMIC_ACQUIRE);
    return (any & GUEST_WINDOW_PAGE_COPY) && (any & (GUEST_WINDOW_PAGE_WRITE | GUEST_WINDOW_PAGE_LAZY));
}

// Pages of a paged window that follow each other on the host as they do for the guest: `bytes` bytes
// from guest address `low` on, at `host`.
typedef struct GuestWindowExtent {
    uint64_t low;
    uint64_t bytes;
    uintptr_t host;
} GuestWindowExtent;

// The host address of page number `page`, whose bytes are in its chunk's slot and which allows `need`
// as it is; else 0. What the page allows is read before the slot: a thread that makes the chunk the
// window's own (guest_paged_own) sets the slot, then lets the page be written.
static inline uintptr_t guest_window_paged_page(const GuestWindow *window, uint64_t page, unsigned need) {
    unsigned test = need | GUEST_WINDOW_PAGE_LAZY | GUEST_WINDOW_PAGE_APART |
                    (need & GUEST_WINDOW_PAGE_WRITE ? GUEST_WINDOW_PAGE_COPY : 0);
    unsigned shift = window->shift - GUEST_WINDOW_PAGE_SHIFT;
    if ((__atomic_load_n(&window->pages[page], __ATOMIC_ACQUIRE) & test) != need) return 0;
    uintptr_t slot = window->slot[page >> shift];
    if (!slot) return 0;
    return slot + ((uintptr_t)(page & ((UINT64_C(1) << shift) - 1)) << GUEST_WINDOW_PAGE_SHIFT);
}

// The extent of pages allowing `need` that [guest, guest + bytes) lies in, and as much of it on each
// side as begins within `reach` bytes. 0: there is none, not even of that. Unlike an access's, it
// may go on from chunk to chunk.
static inline int guest_window_paged_extent(const GuestWindow *window, uint64_t guest, uint32_t bytes, unsigned need,
                                            uint32_t reach, GuestWindowExtent *out) {
    if (guest >= window->size) {
        if (!window->high_window) return 0;
        uint64_t base = 0;
        const GuestWindow *sub = window->high_window(window, guest, &base);
        if (!sub || !guest_window_paged_extent(sub, guest - base, bytes, need, reach, out)) return 0;
        out->low += base;
        return 1;
    }
    if (!bytes || window->size - guest < bytes) return 0;
    enum { PAGE = 1 << GUEST_WINDOW_PAGE_SHIFT };
    uint64_t low = guest >> GUEST_WINDOW_PAGE_SHIFT, last = (guest + bytes - 1) >> GUEST_WINDOW_PAGE_SHIFT;
    uint64_t end = low, pages = window->size >> GUEST_WINDOW_PAGE_SHIFT;
    uintptr_t host = guest_window_paged_page(window, low, need);
    if (!host) return 0;
    // A chunk with an entry in its table allows it in all of its pages: one step.
    const uintptr_t *whole = need & GUEST_WINDOW_PAGE_WRITE ? window->store : window->load;
    unsigned shift = window->shift - GUEST_WINDOW_PAGE_SHIFT;
    uint64_t chunk = UINT64_C(1) << shift;
    ++end;
    while (end < pages && (end <= last || (end << GUEST_WINDOW_PAGE_SHIFT) - guest < reach)) {
        uintptr_t next = host + (uintptr_t)(end - low) * PAGE;
        if (!(end & (chunk - 1)) && whole[end >> shift] == next) end += chunk;
        else if (guest_window_paged_page(window, end, need) == next) ++end;
        else break;
    }
    if (end <= last) return 0;
    while (low && guest - (low << GUEST_WINDOW_PAGE_SHIFT) < reach && host > PAGE) {
        if (!(low & (chunk - 1)) && host > chunk * PAGE && whole[(low - 1) >> shift] == host - chunk * PAGE)
            low -= chunk, host -= chunk * PAGE;
        else if (guest_window_paged_page(window, low - 1, need) == host - PAGE) --low, host -= PAGE;
        else break;
    }
    *out = (GuestWindowExtent){low << GUEST_WINDOW_PAGE_SHIFT, (end - low) << GUEST_WINDOW_PAGE_SHIFT, host};
    return 1;
}

// The host address of guest address `guest`; in a chunked window, one of a chunk the host holds
// nothing for is not canonical; in a paged one, it is 0.
static inline uintptr_t guest_window_host(const GuestWindow *window, uint64_t guest) {
    if (window->subpages) return window->subpages(window->subpage_context, guest);
    if (window->slot) return guest_window_paged_host(window, guest);
    if (!window->delta) return window->base + guest;
    int64_t delta = guest >> GUEST_WINDOW_ADDRESS_BITS ? GUEST_WINDOW_NO_CHUNK
                                                         : guest_window_entry(window, window->delta, guest >> window->shift);
    return (uintptr_t)(guest + (uint64_t)delta);
}

// The guest address of a host address of the window's (one that guest_window_host gives). A
// chunked window's address that is none of its chunks' stays as it is.
// (Not of a paged window, whose host addresses translated code never holds: the host address as it is.)
static inline uint64_t guest_window_guest(const GuestWindow *window, uintptr_t host) {
    if (window->slot || window->subpages) return host;
    if (!window->delta) return host - window->base;
    if ((uint64_t)host >> GUEST_WINDOW_HOST_BITS) return host;
    int64_t reverse = guest_window_entry(window, window->reverse, host >> window->shift);
    return reverse == GUEST_WINDOW_NO_CHUNK ? host : host + (uint64_t)reverse;
}

// Whether host address `host` is in the window: one of its chunks', or the linear window's.
static inline int guest_window_holds(const GuestWindow *window, uintptr_t host) {
    if (window->slot || window->subpages) return 0; // (as guest_window_guest)
    if (!window->delta) return window->base && host - window->base < window->size;
    if ((uint64_t)host >> GUEST_WINDOW_HOST_BITS) return 0;
    return guest_window_entry(window, window->reverse, host >> window->shift) != GUEST_WINDOW_NO_CHUNK;
}

// A paged window's end of what lies on the host in one piece from `guest` within its chunk: the
// chunk's end, or the page's where a page of the chunk is apart.
static inline uint64_t guest_window_paged_run(const GuestWindow *window, uint64_t guest) {
    uint64_t chunk = UINT64_C(1) << window->shift, low = guest & ~(chunk - 1);
    if (window->slot[guest >> window->shift]) {
        const uint8_t *pages = &window->pages[low >> GUEST_WINDOW_PAGE_SHIFT];
        for (uint64_t i = 0; i < chunk >> GUEST_WINDOW_PAGE_SHIFT; ++i)
            if (pages[i] & GUEST_WINDOW_PAGE_APART) return (guest | ((UINT64_C(1) << GUEST_WINDOW_PAGE_SHIFT) - 1)) + 1;
    }
    return low + chunk;
}

// How much of [guest, guest + size) lies on the host in one piece from `guest` on: in a chunked
// window, up to the first chunk whose delta differs (chunks next to each other with the same delta are
// next to each other on the host); all of it in a linear one.
// (Chunks with no slot, whose entries are all GUEST_WINDOW_NO_CHUNK, make one piece too: the host has
// nothing there.)
static inline uint64_t guest_window_piece(const GuestWindow *window, uint64_t guest, uint64_t size) {
    if (window->subpages) return window->subpage_piece(window->subpage_context, guest, size);
    if (window->slot && size) { // chunks whose slots follow each other, or that have none; pages, where apart
        if (guest >= window->size) {
            if (!window->high_window) return 0;
            uint64_t base = 0;
            const GuestWindow *sub = window->high_window(window, guest, &base);
            if (!sub) return 0;
            uint64_t in_band = base + sub->size - guest;
            uint64_t ask = size < in_band ? size : in_band;
            return guest_window_piece(sub, guest - base, ask);
        }
        uintptr_t at = guest_window_paged_host(window, guest);
        uint64_t end = guest_window_paged_run(window, guest);
        while (end - guest < size && end < window->size) {
            uintptr_t next = guest_window_paged_host(window, end);
            if (at ? next != at + (uintptr_t)(end - guest) : next != 0) break;
            end = guest_window_paged_run(window, end);
        }
        return end - guest < size ? end - guest : size;
    }
    if (!window->delta || !size) return size;
    if (guest >> GUEST_WINDOW_ADDRESS_BITS) return 0;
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
    if (window->subpages) return guest_window_host(window, guest) != 0;
    if (window->slot) return guest_window_paged_host(window, guest) != 0;
    if (!window->delta) return 1;
    return !(guest >> GUEST_WINDOW_ADDRESS_BITS) &&
           guest_window_entry(window, window->delta, guest >> window->shift) != GUEST_WINDOW_NO_CHUNK;
}

#endif
