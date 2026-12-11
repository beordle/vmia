// The host's side of a guest window, the same for every host (guest_window.h).

#include "guest_window.h"
#include "core/linux_errno.h"

static uint64_t chunk_bytes(const GuestWindowTables *window) { return UINT64_C(1) << window->view.shift; }
static uint64_t chunk_count(const GuestWindowTables *window) {
    return UINT64_C(1) << (GUEST_WINDOW_ADDRESS_BITS - window->view.shift);
}

static int take_kept(GuestWindowTables *window, const GuestWindowHost *host, unsigned shift, uint64_t size);

int guest_window_linear(GuestWindowTables *window, const GuestWindowHost *host, uint64_t size) {
    if (take_kept(window, host, 0, size)) return 0;
    uintptr_t base = host->reserve(size, GUEST_WINDOW_ALIGN);
    if (!base) return -LINUX_ENOMEM;
    *window = (GuestWindowTables){.view = {.base = base, .size = size}, .host = host};
    return 0;
}

// Makes page `page` of the tables, unless it is made: here, or on another thread, which this waits
// for. Async-signal-safe.
static void make_page(GuestWindowTables *window, uint64_t page) {
    uint8_t *ready = &window->ready[page], idle = 0;
    if (__atomic_load_n(ready, __ATOMIC_ACQUIRE) == 2) return;
    if (!__atomic_compare_exchange_n(ready, &idle, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(ready, __ATOMIC_ACQUIRE) != 2) window->host->yield();
        return;
    }
    size_t size = window->host->page_size;
    window->host->make_page((uintptr_t)window->reverse + page * size, size, GUEST_WINDOW_NO_CHUNK);
    __atomic_store_n(ready, 2, __ATOMIC_RELEASE);
}

static uint64_t page_of(const GuestWindowTables *window, const int64_t *entry) {
    return (uint64_t)((uintptr_t)entry - (uintptr_t)window->reverse) >> window->view.page_shift;
}

int guest_window_table_fault(GuestWindowTables *window, uintptr_t address) {
    if (!guest_window_chunked(&window->view)) return 0;
    uintptr_t tables = (uintptr_t)window->reverse;
    if (address - tables >= window->table_bytes) return 0;
    make_page(window, (address - tables) >> window->view.page_shift);
    return 1;
}

static int64_t delta_of(const GuestWindowTables *window, uint64_t chunk) {
    return guest_window_entry(&window->view, window->delta, chunk);
}

static int has_slot(const GuestWindowTables *window, uint64_t chunk) {
    return delta_of(window, chunk) != GUEST_WINDOW_NO_CHUNK;
}

// Only these host addresses have entries in the reverse table.
static const uint64_t host_limit = UINT64_C(1) << GUEST_WINDOW_HOST_BITS;

static int fits_host_window(uint64_t at, uint64_t size) {
    return at && at < host_limit && size <= host_limit - at;
}

static uintptr_t reserve_chunked(const GuestWindowHost *host, uint64_t size, uint64_t alignment) {
    if (size >= host_limit) return 0;
    uintptr_t at = host->reserve(size, alignment);
    if (!at || fits_host_window(at, size)) return at;
    host->release(at, size);

    // The host's default mmap range can be wider than the reverse table. Try aligned reservations
    // below its limit, without replacing any existing host mappings.
    uint64_t stride = (size + alignment - 1) & ~(alignment - 1);
    for (uint64_t candidate = alignment; fits_host_window(candidate, size); candidate += stride)
        if (!host->reserve_at((uintptr_t)candidate, size)) return (uintptr_t)candidate;
    return 0;
}

static void give_slot(GuestWindowTables *window, uint64_t chunk, uintptr_t host) {
    int64_t delta = (int64_t)host - (int64_t)(chunk << window->view.shift);
    int64_t *reverse = &window->reverse[host >> window->view.shift], *forward = &window->delta[chunk];
    make_page(window, page_of(window, reverse));
    make_page(window, page_of(window, forward));
    *reverse = -delta;
    __atomic_store_n(forward, delta, __ATOMIC_RELEASE); // translated code reads it unlocked
}

int guest_window_chunked_init(GuestWindowTables *window, const GuestWindowHost *host, unsigned shift,
                              uint64_t arena) {
    size_t page = host->page_size;
    if (shift < 21 || shift > 40 || !page || (page & (page - 1))) return -LINUX_EINVAL;
    uint64_t chunk = UINT64_C(1) << shift, chunks = UINT64_C(1) << (GUEST_WINDOW_ADDRESS_BITS - shift);
    uint64_t guest_limit = UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS;
    if (arena > guest_limit - chunk) return -LINUX_EINVAL;
    arena = (arena + chunk - 1) & ~(chunk - 1);
    if (take_kept(window, host, shift, arena)) return 0;
    uint64_t reverse_bytes = UINT64_C(8) << (GUEST_WINDOW_HOST_BITS - shift);
    uint64_t table_bytes = (reverse_bytes + (chunks + 1) * 8 + page - 1) & ~(uint64_t)(page - 1);
    uint64_t table_reservation = reverse_bytes + GUEST_WINDOW_DELTA_ENTRIES * 8;
    // Every page of the tables, and the delta table's guard, not made: they fault until they are.
    uintptr_t tables = host->reserve(table_reservation, page);
    if (!tables) return -LINUX_ENOMEM;
    uintptr_t arena_host = reserve_chunked(host, arena + chunk, chunk);
    if (!arena_host) {
        host->release(tables, table_reservation);
        return -LINUX_ENOMEM;
    }
    uint8_t *ready = host->zeroed(table_bytes / page);
    if (!ready) {
        host->release(arena_host, arena + chunk);
        host->release(tables, table_reservation);
        return -LINUX_ENOMEM;
    }
    *window = (GuestWindowTables){
        .view = {.size = guest_limit, .delta = (const int64_t *)(tables + reverse_bytes),
                 .reverse = (const int64_t *)tables, .ready = ready,
                 .page_shift = (unsigned)__builtin_ctzll(page), .shift = shift},
        .host = host,
        .delta = (int64_t *)(tables + reverse_bytes),
        .reverse = (int64_t *)tables,
        .ready = ready,
        .table_bytes = table_bytes,
        .arena_end = arena,
    };
    // The arena, and the chunk after it, in one piece.
    for (uint64_t c = 0; c <= arena / chunk; ++c) give_slot(window, c, arena_host + c * chunk);
    return 0;
}

int guest_window_give_slots(GuestWindowTables *window, uint64_t start, uint64_t size) {
    if (!guest_window_chunked(&window->view) || !size) return 0;
    if (start >= window->view.size || size > window->view.size - start) return -LINUX_ENOMEM;
    uint64_t last = (start + size - 1) >> window->view.shift, chunks = chunk_count(window);
    uint64_t chunk = chunk_bytes(window);
    uint64_t group = window->host->group_bytes > chunk ? window->host->group_bytes >> window->view.shift : 1;
    for (uint64_t c = start >> window->view.shift; c <= last; ++c) {
        if (has_slot(window, c)) continue;
        // The chunks of c's group without a slot around it, and those of the range past the group.
        uint64_t first = c, end = c;
        while (first > (c & ~(group - 1)) && !has_slot(window, first - 1)) --first;
        while (end < chunks && !has_slot(window, end) && (end < ((c | (group - 1)) + 1) || end <= last)) ++end;
        uint64_t count = end - first + (end < chunks && !has_slot(window, end) ? 1 : 0);
        uint64_t bytes = count * chunk;
        uintptr_t host = 0;
        if (first && has_slot(window, first - 1)) { // after the chunk before them, at its delta
            uint64_t want = (uint64_t)(delta_of(window, first - 1) + (int64_t)(first << window->view.shift));
            if (fits_host_window(want, bytes) && !window->host->reserve_at((uintptr_t)want, bytes)) host = (uintptr_t)want;
        }
        if (!host && !(host = reserve_chunked(window->host, bytes, chunk))) return -LINUX_ENOMEM;
        for (uint64_t i = 0; i < count; ++i) give_slot(window, first + i, host + i * chunk);
        c = end - 1;
    }
    return 0;
}

int guest_window_each_piece(const GuestWindow *window, uint64_t start, uint64_t size, GuestWindowPiece each,
                            void *context) {
    while (size) {
        uint64_t piece = guest_window_piece(window, start, size);
        // Where no chunk has a slot the host has nothing: nothing to do.
        int error = guest_window_has_slot(window, start) ? each((void *)guest_window_host(window, start), start, piece, context) : 0;
        if (error) return error;
        start += piece;
        size -= piece;
    }
    return 0;
}

// Gives back the slots of the host chunks that hold a guest chunk, but those of the arena's chunks
// and the chunk after it when `keep_arena`, found from the reverse table's pages that are made, runs of
// host chunks next to each other at once. With `forget` their entries in both tables are
// GUEST_WINDOW_NO_CHUNK again.
static void release_slots(GuestWindowTables *window, int keep_arena, int forget) {
    const GuestWindowHost *host = window->host;
    size_t page = host->page_size;
    uint64_t per_page = page / 8, chunk = chunk_bytes(window), arena_last = window->arena_end >> window->view.shift;
    uint64_t host_chunks = UINT64_C(1) << (GUEST_WINDOW_HOST_BITS - window->view.shift);
    uint64_t run = 0, run_end = 0;
    for (uint64_t first = 0; first < host_chunks; first += per_page) {
        if (__atomic_load_n(&window->ready[page_of(window, &window->reverse[first])], __ATOMIC_ACQUIRE) != 2)
            continue;
        for (uint64_t h = first; h < first + per_page && h < host_chunks; ++h) {
            int64_t reverse = window->reverse[h];
            if (reverse == GUEST_WINDOW_NO_CHUNK) continue;
            uint64_t guest_chunk = (h * chunk + (uint64_t)reverse) >> window->view.shift;
            if (keep_arena && guest_chunk <= arena_last) continue;
            if (forget) {
                window->reverse[h] = GUEST_WINDOW_NO_CHUNK;
                __atomic_store_n(&window->delta[guest_chunk], GUEST_WINDOW_NO_CHUNK, __ATOMIC_RELEASE);
            }
            if (h != run_end) {
                if (run_end > run) host->release((uintptr_t)(run * chunk), (run_end - run) * chunk);
                run = h;
            }
            run_end = h + 1;
        }
    }
    if (run_end > run) host->release((uintptr_t)(run * chunk), (run_end - run) * chunk);
}

void guest_window_destroy(GuestWindowTables *window) {
    const GuestWindowHost *host = window->host;
    if (!host) return;
    if (!guest_window_chunked(&window->view)) {
        if (window->view.base) host->release(window->view.base, window->view.size);
    } else {
        size_t page = host->page_size;
        release_slots(window, 0, 0);
        uint64_t reverse_bytes = UINT64_C(8) << (GUEST_WINDOW_HOST_BITS - window->view.shift);
        host->release((uintptr_t)window->reverse, reverse_bytes + GUEST_WINDOW_DELTA_ENTRIES * 8);
        host->release((uintptr_t)window->ready, window->table_bytes / page);
    }
    *window = (GuestWindowTables){0};
}

// ---- Closed windows kept for the next guest process ------------------------------------------------

// The windows this host process keeps, under a spin lock: threads of different guest processes close
// and take them.
static struct {
    int lock;
    unsigned count;
    GuestWindowTables windows[GUEST_WINDOW_KEPT];
} kept;

static void kept_lock(const GuestWindowHost *host) {
    while (__atomic_exchange_n(&kept.lock, 1, __ATOMIC_ACQUIRE))
        if (host) host->yield();
}

static void kept_unlock(void) { __atomic_store_n(&kept.lock, 0, __ATOMIC_RELEASE); }

// Whether `window` is what guest_window_linear (`shift` 0, `size` bytes) or guest_window_chunked_init
// (chunks of 2^shift bytes, an arena of `size`, a whole number of chunks) of `host` makes.
static int same_kind(const GuestWindowTables *window, const GuestWindowHost *host, unsigned shift, uint64_t size) {
    if (window->host != host) return 0;
    if (!shift) return !guest_window_chunked(&window->view) && window->view.size == size;
    return guest_window_chunked(&window->view) && window->view.shift == shift && window->arena_end == size;
}

// A kept window of that kind into *window: 1, or 0 when there is none.
static int take_kept(GuestWindowTables *window, const GuestWindowHost *host, unsigned shift, uint64_t size) {
    int found = 0;
    kept_lock(host);
    for (unsigned i = kept.count; i-- > 0;) {
        if (!same_kind(&kept.windows[i], host, shift, size)) continue;
        *window = kept.windows[i];
        kept.windows[i] = kept.windows[--kept.count];
        found = 1;
        break;
    }
    kept_unlock();
    return found;
}

void guest_window_close(GuestWindowTables *window) {
    const GuestWindowHost *host = window->host;
    if (!host) return;
    // A chunked window as a new one is: slots for the arena's chunks and the chunk after it, no other.
    if (guest_window_chunked(&window->view)) release_slots(window, 1, 1);
    kept_lock(host);
    int keep = kept.count < GUEST_WINDOW_KEPT;
    if (keep) kept.windows[kept.count++] = *window;
    kept_unlock();
    if (keep) *window = (GuestWindowTables){0};
    else guest_window_destroy(window);
}

unsigned guest_window_kept(void) {
    kept_lock(NULL);
    unsigned count = kept.count;
    kept_unlock();
    return count;
}

void guest_window_drop_kept(void) {
    for (;;) {
        GuestWindowTables window = {0};
        kept_lock(NULL);
        int any = kept.count > 0;
        if (any) window = kept.windows[--kept.count];
        kept_unlock();
        if (!any) return;
        guest_window_destroy(&window);
    }
}
