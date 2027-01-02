// Write watches on guest code, shared by both shadow engines (watch.h).
#include "watch.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

struct ShadowWatchPage {
    uint64_t page;
    ShadowWatchPage *next;
    uint8_t protected_;  // read-only on the host; else released (a fault on it is retried)
    uint8_t shared;      // a page of a shared mapping
    uint8_t alias;       // a writable view of shared code (object, offset): writes drop that code
    uint8_t trusted;     // writable for good, its code dropped by the guest's word (watch.h, "Trust")
    uint8_t distrusted;  // was trusted, and its code changed without a word: never again
    uint8_t checked;     // writable for good, its code checks its bytes (watch.h, "Checked pages")
    uint32_t burst;      // faults in a row (watch.h)
    uint32_t releases;   // times it was released, toward SHADOW_WATCH_HOT
    uint32_t confirmations; // times every write the page took was then named by the guest
    uint64_t *pending;   // its lines written (and seen) since, not named yet: a bit per SHADOW_WATCH_LINE
    int64_t audited_ns;  // trusted: when its code was last checked
    int64_t last_fault_ns;
    int64_t hold_until_ns; // writes take the release until then
    KernelObjectId object;
    uint64_t object_offset;
};

// A page of code translated from a shared mapping: the object page it shows, at `code_page`.
struct ShadowSharedPage {
    KernelObjectId object;
    uint64_t offset;
    uint64_t code_page;
    ShadowSharedPage *next;
    // The object page's writable views are watched, as the memory is now (arm_shared). What could
    // make that untrue takes the record away with it: a change of a mapping of the object, or a new
    // mapping (shadow_watch_changed), a view released (fault, shadow_watch_release), every page
    // released (shadow_watch_release_all, a host write scope).
    uint8_t armed;
};

static void drop_object_page(ShadowWatch *w, KernelObjectId object, uint64_t offset, uint64_t in_page, uint64_t size,
                             int forget);

static uint64_t page_of(const ShadowWatch *w, uint64_t address) { return address & ~(w->page_size - 1); }

static size_t page_bucket(const ShadowWatch *w, uint64_t page) {
    uint64_t k = page / w->page_size;
    return (size_t)((k ^ (k >> 12) ^ (k >> 24)) & (SHADOW_WATCH_BUCKETS - 1));
}

static size_t object_bucket(const ShadowWatch *w, KernelObjectId object, uint64_t offset) {
    uint64_t k = offset / w->page_size * 0x9e3779b97f4a7c15u ^ ((uint64_t)object.index << 32 | object.generation);
    return (size_t)((k ^ (k >> 29)) & (SHADOW_WATCH_BUCKETS - 1));
}

static ShadowWatchPage **page_slot(ShadowWatch *w, uint64_t page) {
    ShadowWatchPage **slot = &w->pages[page_bucket(w, page)];
    while (*slot && (*slot)->page != page) slot = &(*slot)->next;
    return slot;
}

static ShadowWatchPage *find_page(const ShadowWatch *w, uint64_t page) {
    ShadowWatchPage *p = w->pages[page_bucket(w, page)];
    while (p && p->page != page) p = p->next;
    return p;
}

static void update_busy(ShadowWatch *w) {
    int shared_busy = w->shared_count || w->anonymous_shared_count || w->anonymous_armed;
    int busy = w->page_count || shared_busy;
    __atomic_store_n(&w->shared_busy, shared_busy, __ATOMIC_RELEASE);
    __atomic_store_n(&w->busy, busy, __ATOMIC_RELEASE);
}

static void free_page(ShadowWatchPage *p) {
    free(p->pending);
    free(p);
}

static int protect(ShadowWatch *w, ShadowWatchPage *p, int writable) {
    ++w->stats.protections;
    return w->ops->protect(w->engine, p->page, (size_t)w->page_size, writable, p->shared);
}

void shadow_watch_init(ShadowWatch *w, const ShadowWatchOps *ops, void *engine, const GuestMemory *memory,
                       uint64_t page_size) {
    memset(w, 0, sizeof(*w));
    w->ops = ops;
    w->engine = engine;
    w->memory = memory;
    w->page_size = page_size;
}

// The region of guest memory that holds `address`, or NULL.
static const GuestRegion *region_at(const ShadowWatch *w, uint64_t address) {
    return guest_region_find(w->memory, address);
}

// The record of `page`, protected (or left released in a host write scope). NULL without memory, or
// when the host could not protect it.
static ShadowWatchPage *watch(ShadowWatch *w, uint64_t page, int shared, int *added) {
    ShadowWatchPage **slot = page_slot(w, page);
    ShadowWatchPage *p = *slot;
    *added = 0;
    if (!p) {
        p = calloc(1, sizeof(*p));
        if (!p) return NULL;
        p->page = page;
        p->shared = (uint8_t)shared;
        *slot = p;
        ++w->page_count;
        *added = 1;
    }
    p->shared |= (uint8_t)shared;
    if (!p->protected_ && !p->trusted && !p->checked && !w->host_writers) {
        if (protect(w, p, 0)) {
            if (*added) {
                *slot = p->next;
                free_page(p);
                --w->page_count;
            }
            return NULL;
        }
        p->protected_ = 1;
        *added = 1;
    }
    return p;
}

int shadow_watch_arm(ShadowWatch *w, uint64_t page) {
    int added;
    ShadowWatchPage *p = watch(w, page, 0, &added);
    update_busy(w);
    if (!p) return -1;
    p->burst = 0;
    return p->checked ? SHADOW_WATCH_CHECK : added;
}

int shadow_watch_release(ShadowWatch *w, uint64_t page) {
    ShadowWatchPage **slot = page_slot(w, page), *p = *slot;
    if (!p) {
        // Not watched: a record, released, so that a write that faults on it is retried.
        p = calloc(1, sizeof(*p));
        if (!p) return -1;
        p->page = page;
        *slot = p;
        ++w->page_count;
        update_busy(w);
        return 0;
    }
    if (!p->protected_) return 0;
    // A view of shared code no longer watched: the object page's code goes with its records, as a
    // write that releases it does (fault).
    if (p->alias) drop_object_page(w, p->object, p->object_offset, 0, w->page_size, 1);
    if (protect(w, p, 1)) return -1;
    p->protected_ = 0;
    return 0;
}

int shadow_watch_page_state(const ShadowWatch *w, uint64_t page) {
    const ShadowWatchPage *p = find_page(w, page);
    return !p ? 0 : p->trusted ? 3 : p->checked ? 4 : p->protected_ ? 1 : 2;
}

// ---- Trust -------------------------------------------------------------------------------------

static size_t line_words(const ShadowWatch *w) {
    return (size_t)((w->page_size / SHADOW_WATCH_LINE + 63) / 64);
}

// Sets (`set`) or clears the pending bits of the lines of [start, end), within p's page; clearing,
// whether any was set.
static int mark_lines(ShadowWatch *w, ShadowWatchPage *p, uint64_t start, uint64_t end, int set) {
    if (!p->pending) {
        if (!set) return 0;
        p->pending = calloc(line_words(w), sizeof(*p->pending));
        if (!p->pending) return 0; // not counted: the page is only trusted later, or never
    }
    int any = 0;
    for (uint64_t line = (start - p->page) / SHADOW_WATCH_LINE; line <= (end - 1 - p->page) / SHADOW_WATCH_LINE;
         ++line) {
        uint64_t bit = UINT64_C(1) << (line % 64);
        any |= (p->pending[line / 64] & bit) != 0;
        if (set) p->pending[line / 64] |= bit;
        else p->pending[line / 64] &= ~bit;
    }
    return any;
}

static int lines_pending(const ShadowWatch *w, const ShadowWatchPage *p) {
    for (size_t i = 0; p->pending && i < line_words(w); ++i)
        if (p->pending[i]) return 1;
    return 0;
}

// Whether the page's writes count toward trust at all.
static int may_trust(const ShadowWatch *w, const ShadowWatchPage *p) {
    return w->ops->verify && !p->shared && !p->alias && !p->distrusted;
}

static void trust(ShadowWatch *w, ShadowWatchPage *p) {
    if (p->protected_ && !w->host_writers && protect(w, p, 1)) return;
    p->protected_ = 0;
    p->trusted = 1;
    p->audited_ns = w->ops->now_ns();
    free(p->pending);
    p->pending = NULL;
    ++w->stats.trusts;
}

// A trusted page's code changed without a word: it goes, and the page is watched again (released:
// the next translation from it protects it) and never trusted again.
static void distrust(ShadowWatch *w, ShadowWatchPage *p) {
    w->ops->drop_code(w->engine, p->page, w->page_size);
    p->trusted = 0;
    p->distrusted = 1;
    ++w->stats.distrusts;
}

// The guest named [start, end) of p's page, whose code is gone already.
static void synced_page(ShadowWatch *w, ShadowWatchPage *p, uint64_t start, uint64_t end) {
    if (p->trusted) {
        int64_t now = w->ops->now_ns();
        if (now - p->audited_ns < SHADOW_WATCH_AUDIT_NS) return;
        p->audited_ns = now;
        if (w->ops->verify(w->engine, p->page, w->page_size)) distrust(w, p);
        return;
    }
    if (!may_trust(w, p) || !mark_lines(w, p, start, end, 0) || lines_pending(w, p)) return;
    if (++p->confirmations >= SHADOW_WATCH_TRUST) trust(w, p);
}

void shadow_watch_synced(ShadowWatch *w, uint64_t start, uint64_t size) {
    if (!size || !w->ops->verify) return;
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    ++w->stats.syncs;
    w->ops->drop_code(w->engine, start, end - start);
    if (!w->page_count) return;
    uint64_t first = page_of(w, start), last = page_of(w, end - 1);
    if ((last - first) / w->page_size < SHADOW_WATCH_BUCKETS) {
        for (uint64_t page = first;; page += w->page_size) {
            ShadowWatchPage *p = find_page(w, page);
            if (p) synced_page(w, p, page > start ? page : start, end - page > w->page_size ? page + w->page_size : end);
            if (page == last) break;
        }
        return;
    }
    for (size_t b = 0; b < SHADOW_WATCH_BUCKETS; ++b)
        for (ShadowWatchPage *p = w->pages[b]; p; p = p->next)
            if (p->page >= first && p->page <= last)
                synced_page(w, p, p->page > start ? p->page : start,
                            end - p->page > w->page_size ? p->page + w->page_size : end);
}


// ---- Shared code ------------------------------------------------------------------------------

// Drops the code of every code page of (object, offset) in [address, address + size) of the object
// page (all of it with size 0 ... the whole page), and with `forget` the records too.
static void drop_object_page(ShadowWatch *w, KernelObjectId object, uint64_t offset, uint64_t in_page, uint64_t size,
                             int forget) {
    ShadowSharedPage **slot = &w->shared[object_bucket(w, object, offset)];
    while (*slot) {
        ShadowSharedPage *s = *slot;
        if (s->offset != offset || !kernel_object_same(s->object, object)) {
            slot = &s->next;
            continue;
        }
        w->ops->drop_code(w->engine, s->code_page + in_page, size);
        if (forget) {
            *slot = s->next;
            free(s);
            --w->shared_count;
        } else {
            slot = &s->next;
        }
    }
}

// Drops the code of shared mappings: of `object` only, or of every object when it is not valid.
static void drop_objects(ShadowWatch *w, KernelObjectId object) {
    int all = !kernel_object_valid(object);
    for (size_t b = 0; b < SHADOW_WATCH_BUCKETS && w->shared_count; ++b) {
        ShadowSharedPage **slot = &w->shared[b];
        while (*slot) {
            ShadowSharedPage *s = *slot;
            if (!all && !kernel_object_same(s->object, object)) {
                slot = &s->next;
                continue;
            }
            w->ops->drop_code(w->engine, s->code_page, w->page_size);
            *slot = s->next;
            free(s);
            --w->shared_count;
        }
    }
    if (all) ++w->stats.shared_drops;
    else ++w->stats.object_drops;
}

static void protect_regions(ShadowWatch *w, const GuestRegion *list, size_t count, int writable) {
    for (size_t i = 0; i < count; ++i)
        if (list[i].permissions & GUEST_WRITE) {
            ++w->stats.protections;
            w->ops->protect(w->engine, list[i].start.value, (size_t)list[i].size, writable, 1);
        }
}

// Shared code of memory without objects: every writable shared mapping read-only (as it is now).
static int arm_anonymous(ShadowWatch *w) {
    if (w->anonymous_armed || w->host_writers) return 0;
    const GuestMemory *memory = w->memory;
    size_t count = 0;
    for (const GuestRegion *r = guest_region_next(memory, NULL); r; r = guest_region_next(memory, r))
        count += !!(r->permissions & GUEST_SHARED);
    GuestRegion *list = realloc(w->anonymous_shared, (count ? count : 1) * sizeof(*list));
    if (!list) return -1;
    w->anonymous_shared = list;
    w->anonymous_shared_count = 0;
    for (const GuestRegion *r = guest_region_next(memory, NULL); r; r = guest_region_next(memory, r))
        if (r->permissions & GUEST_SHARED) {
            assert(w->anonymous_shared_count < count); // the regions counted just above
            list[w->anonymous_shared_count++] = *r;
        }
    protect_regions(w, list, w->anonymous_shared_count, 0);
    w->anonymous_armed = 1;
    return 0;
}

// Makes the writable shared mappings of memory without objects writable again and drops all of
// their code. `keep`: the list stays, to retry writes that faulted meanwhile.
static void drop_anonymous(ShadowWatch *w, int keep) {
    if (w->anonymous_armed) {
        protect_regions(w, w->anonymous_shared, w->anonymous_shared_count, 1);
        for (size_t i = 0; i < w->anonymous_shared_count; ++i)
            if (w->anonymous_shared[i].permissions & GUEST_EXEC)
                w->ops->drop_code(w->engine, w->anonymous_shared[i].start.value, w->anonymous_shared[i].size);
        w->anonymous_armed = 0;
        ++w->stats.shared_drops;
    }
    if (!keep) w->anonymous_shared_count = 0;
}

static int in_anonymous_list(const ShadowWatch *w, uint64_t address) {
    for (size_t i = 0; i < w->anonymous_shared_count; ++i) {
        const GuestRegion *r = &w->anonymous_shared[i];
        if ((r->permissions & GUEST_WRITE) && address - r->start.value < r->size) return 1;
    }
    return 0;
}

static int arm_shared(ShadowWatch *w, uint64_t address);

int shadow_watch_arm_shared(ShadowWatch *w, uint64_t address) {
    int result = arm_shared(w, address);
    update_busy(w);
    return result;
}

static int arm_views(ShadowWatch *w, KernelObjectId object, uint64_t offset);

static int arm_shared(ShadowWatch *w, uint64_t address) {
    const GuestRegion *code = region_at(w, address);
    if (!code || !(code->permissions & GUEST_SHARED)) return 0;
    if (!kernel_object_valid(code->object)) return arm_anonymous(w);
    uint64_t page = page_of(w, address);
    uint64_t offset = code->offset + (page - code->start.value);
    // The record of this code page of the object page, once.
    ShadowSharedPage **slot = &w->shared[object_bucket(w, code->object, offset)];
    ShadowSharedPage *s = *slot;
    while (s && !(s->code_page == page && s->offset == offset && kernel_object_same(s->object, code->object)))
        s = s->next;
    // Each block of the page asks again; the walk below is done once (ShadowSharedPage.armed), not for
    // every block: ART's JIT code is such a page, and its process has thousands of mappings.
    if (s && s->armed) return 0;
    if (!s) {
        s = malloc(sizeof(*s));
        if (!s) return -1;
        *s = (ShadowSharedPage){.object = code->object, .offset = offset, .code_page = page, .next = *slot};
        *slot = s;
        ++w->shared_count;
    }
    if (arm_views(w, code->object, offset)) {
        // Not armed: the record goes, so that the next translation of the page tries again.
        drop_object_page(w, code->object, offset, 0, w->page_size, 1);
        return -1;
    }
    // In a host write scope nothing is protected (watch): armed only outside one.
    s->armed = !w->host_writers;
    return 0;
}

// Watches the writable views of (object, offset), wherever they are mapped: none where no view of the
// object may be writable (core's count of its mappings, without a walk). 0, or -1 when one cannot be.
static int arm_views(ShadowWatch *w, KernelObjectId object, uint64_t offset) {
    const GuestMemory *memory = w->memory;
    if (!guest_object_refs(memory, object).writable) return 0;
    for (const GuestRegion *view = guest_region_next(memory, NULL); view; view = guest_region_next(memory, view)) {
        if ((view->permissions & (GUEST_SHARED | GUEST_WRITE)) != (GUEST_SHARED | GUEST_WRITE) ||
            !kernel_object_same(view->object, object) || offset < view->offset ||
            offset - view->offset >= view->size)
            continue;
        uint64_t alias = view->start.value + (offset - view->offset);
        int added;
        ShadowWatchPage *p = watch(w, alias, 1, &added);
        if (!p) return -1;
        p->alias = 1;
        p->object = object;
        p->object_offset = offset;
        p->burst = 0;
    }
    return 0;
}

// ---- Faults ------------------------------------------------------------------------------------

// Whether the page's writes take the release now; counts this one toward a burst.
static int takes_release(ShadowWatch *w, ShadowWatchPage *p, const ArchStore *store, uint64_t page) {
    if (!store || !w->ops->write_through || store->size == 0 || page_of(w, store->address) != page ||
        page_of(w, store->address + store->size - 1) != page)
        return 1;
    int64_t now = w->ops->now_ns();
    if (now < p->hold_until_ns) return 1;
    p->burst = now - p->last_fault_ns <= SHADOW_WATCH_BURST_GAP_NS ? p->burst + 1 : 1;
    p->last_fault_ns = now;
    if (p->burst > SHADOW_WATCH_BURST) {
        p->burst = 0;
        p->hold_until_ns = now + SHADOW_WATCH_HOLD_NS;
        ++w->stats.bursts;
        return 1;
    }
    return 0;
}

// What a write to [address, address + size) of the watched page `p` makes stale: the page's own
// code, and for a view of shared code the code of that object page.
static void drop_written(ShadowWatch *w, ShadowWatchPage *p, uint64_t address, uint64_t size, int forget) {
    if (p->alias) drop_object_page(w, p->object, p->object_offset, address - p->page, size, forget);
    w->ops->drop_code(w->engine, address, size);
}

static ShadowWatchResult fault(ShadowWatch *w, uint64_t address, const ArchStore *store);

// Whether the guest can write at `address`, and all of the store when it is known.
static int writable_at(const ShadowWatch *w, uint64_t address, const ArchStore *store) {
    const GuestRegion *r = region_at(w, address);
    if (!r || !(r->permissions & GUEST_WRITE)) return 0;
    if (!store) return 1;
    const GuestRegion *first = region_at(w, store->address), *last = region_at(w, store->address + store->size - 1);
    return first && last && (first->permissions & last->permissions & GUEST_WRITE);
}

ShadowWatchResult shadow_watch_fault(ShadowWatch *w, uint64_t address, const ArchStore *store) {
    ShadowWatchResult result = fault(w, address, store);
    update_busy(w);
    return result;
}

static ShadowWatchResult fault(ShadowWatch *w, uint64_t address, const ArchStore *store) {
    uint64_t page = page_of(w, address);
    ShadowWatchPage *p = find_page(w, page);
    if (!p) {
        // Memory without objects: a write to any writable shared mapping drops all shared code.
        if (w->anonymous_shared_count && in_anonymous_list(w, address)) {
            drop_anonymous(w, 1);
            return SHADOW_WATCH_RETRY;
        }
        return SHADOW_WATCH_GUEST;
    }
    // A host page larger than the guest's holds guest pages the guest cannot write, which the
    // host page's protection does not tell apart: a write to one is the guest's fault.
    if (w->memory->page_size && w->page_size > w->memory->page_size && !writable_at(w, address, store))
        return SHADOW_WATCH_GUEST;
    if (!p->protected_) return SHADOW_WATCH_RETRY; // released meanwhile: the write goes through now
    ++w->stats.faults;
    if (p->alias) ++w->stats.alias_faults;
    if (!takes_release(w, p, store, page)) {
        // The code of the bytes goes before they change, as the page's does before it is writable
        // (below): an engine keeps a dropped translation's bytes as they were (to tell where in it
        // a thread still running it faults), which it reads now. When the write cannot go through,
        // the release drops the page's code anyway.
        drop_written(w, p, store->address, store->size, 0);
        if (!w->ops->write_through(w->engine, store->address, store->bytes, store->size)) {
            ++w->stats.replays;
            if (may_trust(w, p)) mark_lines(w, p, store->address, store->address + store->size, 1);
            return SHADOW_WATCH_REPLAYED;
        }
    }
    // The code goes before the page is writable: a thread that wrote it then, and told another,
    // must not have the other run the old code.
    if (p->alias) {
        // The object page's code goes with its records: its next translation watches the views again.
        drop_object_page(w, p->object, p->object_offset, 0, w->page_size, 1);
    }
    w->ops->drop_code(w->engine, page, w->page_size);
    if (protect(w, p, 1)) return SHADOW_WATCH_GUEST; // the page cannot be written: the guest's fault, not a retry forever
    p->protected_ = 0;
    ++w->stats.releases;
    if (++p->releases >= SHADOW_WATCH_HOT && w->ops->check && !w->ops->verify && !p->shared && !p->alias &&
        !w->no_check) {
        // Hot: checked from now on (its code, which does not check its bytes, is gone already).
        p->checked = 1;
        ++w->stats.checked;
    }
    return SHADOW_WATCH_RETRY;
}

void shadow_watch_no_check(ShadowWatch *w) {
    if (w->no_check) return;
    w->no_check = 1;
    for (size_t i = 0; i < SHADOW_WATCH_BUCKETS; ++i)
        for (ShadowWatchPage *p = w->pages[i]; p; p = p->next) {
            if (!p->checked) continue;
            p->checked = 0;
            p->releases = 0;
            w->ops->drop_code(w->engine, p->page, w->page_size);
        }
}

// ---- Changes of guest memory -------------------------------------------------------------------

static void remove_page(ShadowWatch *w, ShadowWatchPage **slot, int restore) {
    ShadowWatchPage *p = *slot;
    if (restore && p->protected_) protect(w, p, 1);
    *slot = p->next;
    free_page(p);
    --w->page_count;
}

// Takes the watches of [start, end) out (O(their number) for a large range).
static void remove_pages(ShadowWatch *w, uint64_t start, uint64_t end, int restore) {
    if (!w->page_count || end <= start) return;
    uint64_t first = page_of(w, start), last = page_of(w, end - 1);
    if ((last - first) / w->page_size < SHADOW_WATCH_BUCKETS) {
        for (uint64_t page = first;; page += w->page_size) {
            ShadowWatchPage **slot = page_slot(w, page);
            if (*slot) remove_page(w, slot, restore);
            if (page == last) break;
        }
        return;
    }
    for (size_t b = 0; b < SHADOW_WATCH_BUCKETS; ++b) {
        ShadowWatchPage **slot = &w->pages[b];
        while (*slot)
            if ((*slot)->page >= first && (*slot)->page <= last) remove_page(w, slot, restore);
            else slot = &(*slot)->next;
    }
}

void shadow_watch_changed(ShadowWatch *w, uint64_t start, uint64_t size, int restore) {
    if (!size) return;
    uint64_t end = start + size < start ? UINT64_MAX : start + size;
    // Shared code. Memory without objects: any change may map another view, so all of it goes.
    if (w->anonymous_armed || w->anonymous_shared_count) drop_anonymous(w, 0);
    if (w->shared_count) {
        // The objects the change touches lose their code (a view of one may become writable);
        // where it maps something new, whose object it does not say, all objects do.
        const GuestMemory *memory = w->memory;
        uint64_t covered = 0;
        int all = 0;
        for (const GuestRegion *r = guest_region_overlapping(memory, start, end, NULL); r && !all;
             r = guest_region_overlapping(memory, start, end, r)) {
            uint64_t r_end = r->start.value + r->size;
            uint64_t lo = r->start.value > start ? r->start.value : start, hi = r_end < end ? r_end : end;
            covered += hi - lo;
            if (r->permissions & GUEST_SHARED) {
                if (kernel_object_valid(r->object)) drop_objects(w, r->object);
                else all = 1;
            }
        }
        if (all || covered < end - start) drop_objects(w, (KernelObjectId){0, 0});
        // Code pages in the range: their records go (the engine drops their code).
        for (size_t b = 0; b < SHADOW_WATCH_BUCKETS && w->shared_count; ++b) {
            ShadowSharedPage **slot = &w->shared[b];
            while (*slot) {
                ShadowSharedPage *s = *slot;
                if (s->code_page >= start && s->code_page < end) {
                    *slot = s->next;
                    free(s);
                    --w->shared_count;
                } else {
                    slot = &s->next;
                }
            }
        }
    }
    remove_pages(w, start, end, restore);
    update_busy(w);
}

void shadow_watch_reset(ShadowWatch *w) {
    for (size_t b = 0; b < SHADOW_WATCH_BUCKETS; ++b) {
        while (w->pages[b]) {
            ShadowWatchPage *p = w->pages[b];
            w->pages[b] = p->next;
            free_page(p);
        }
        while (w->shared[b]) {
            ShadowSharedPage *s = w->shared[b];
            w->shared[b] = s->next;
            free(s);
        }
    }
    w->page_count = w->shared_count = 0;
    free(w->anonymous_shared);
    w->anonymous_shared = NULL;
    w->anonymous_shared_count = 0;
    w->anonymous_armed = 0;
    update_busy(w);
}

void shadow_watch_forked(ShadowWatch *w) {
    if (w->anonymous_armed) protect_regions(w, w->anonymous_shared, w->anonymous_shared_count, 1);
    w->anonymous_armed = 0;
    for (size_t b = 0; b < SHADOW_WATCH_BUCKETS; ++b)
        for (ShadowWatchPage *p = w->pages[b]; p; p = p->next)
            if (p->shared && p->protected_) protect(w, p, 1);
    shadow_watch_reset(w);
}

void shadow_watch_release_all(ShadowWatch *w) {
    drop_anonymous(w, 1);
    if (w->shared_count) drop_objects(w, (KernelObjectId){0, 0});
    for (size_t b = 0; b < SHADOW_WATCH_BUCKETS; ++b)
        for (ShadowWatchPage *p = w->pages[b]; p; p = p->next) {
            // A trusted page is writable already: its code goes all the same.
            if (p->trusted) w->ops->drop_code(w->engine, p->page, w->page_size);
            if (!p->protected_) continue;
            w->ops->drop_code(w->engine, p->page, w->page_size);
            if (!protect(w, p, 1)) p->protected_ = 0;
        }
    update_busy(w);
}

void shadow_watch_host_enter(ShadowWatch *w) {
    ++w->host_writers;
    shadow_watch_release_all(w);
}

void shadow_watch_host_leave(ShadowWatch *w) {
    if (w->host_writers) --w->host_writers;
}
