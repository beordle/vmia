#include "personality/darwin/pasteboard.h"
#include "personality/darwin/windowserver.h"

#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "personality/darwin/xpc.h"
#include "personality/darwin/shared.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    PB_MAX_BOARDS = 8,
    PB_MAX_ENTRIES = 64,
    PB_MAX_ENTRY_DATA = 256 * 1024,
    PB_DEFAULT_DATAFLAGS = 0x20000000u,
};

typedef struct {
    int64_t identifier;
    uint64_t dataflags;
    uint8_t hidden;
    char flavor[128];
    unsigned char *data;
    size_t data_len;
} PbEntry;

typedef struct {
    char name[128];
    uint8_t uuid[16];
    uint64_t generation;
    uint64_t change;
    uint64_t synced_serial;
    PbEntry *entries;
    size_t entry_count;
    size_t entry_cap;
} PbBoard;

struct DarwinPasteboardState {
    KernelMutex lock;
    PbBoard boards[PB_MAX_BOARDS];
    size_t board_count;
};

static int pb_is_general(const char *name) {
    return !name || !name[0] || !strcmp(name, "Apple CFPasteboard general") ||
           !strcmp(name, "NSGeneralPboard");
}

static int pb_is_utf8_flavor(const char *flavor) {
    return flavor && (!strcmp(flavor, "public.utf8-plain-text") ||
                      !strcmp(flavor, "public.plain-text") ||
                      !strcmp(flavor, "NSStringPboardType"));
}

static void pb_make_uuid(const char *name, uint8_t out[16]) {
    uint64_t h1 = 0xcbf29ce484222325ULL;
    uint64_t h2 = 0x84222325cbf29ce4ULL;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        h1 ^= *p;
        h1 *= 0x100000001b3ULL;
        h2 ^= (uint64_t)(*p + 31u);
        h2 *= 0x100000001b3ULL;
    }
    memcpy(out, &h1, 8);
    memcpy(out + 8, &h2, 8);
    out[6] = (uint8_t)((out[6] & 0x0fu) | 0x40u); // RFC 4122 v4
    out[8] = (uint8_t)((out[8] & 0x3fu) | 0x80u);
}

static void pb_clear_entries(PbBoard *b) {
    for (size_t i = 0; i < b->entry_count; ++i) free(b->entries[i].data);
    b->entry_count = 0;
}

static int pb_put_entry(PbBoard *b, int64_t identifier, uint64_t dataflags, uint8_t hidden,
                        const char *flavor, const unsigned char *data, size_t data_len) {
    if (!b || !flavor || !flavor[0]) return 0;
    if (data_len > PB_MAX_ENTRY_DATA) data_len = PB_MAX_ENTRY_DATA;

    for (size_t i = 0; i < b->entry_count; ++i) {
        if (b->entries[i].identifier == identifier && !strcmp(b->entries[i].flavor, flavor)) {
            unsigned char *copy = NULL;
            if (data && data_len) {
                copy = malloc(data_len);
                if (!copy) return 0;
                memcpy(copy, data, data_len);
            }
            free(b->entries[i].data);
            b->entries[i].data = copy;
            b->entries[i].data_len = data ? data_len : 0;
            b->entries[i].dataflags = dataflags;
            b->entries[i].hidden = hidden;
            return 1;
        }
    }
    if (b->entry_count >= PB_MAX_ENTRIES) return 0;
    if (b->entry_count == b->entry_cap) {
        size_t ncap = b->entry_cap ? b->entry_cap * 2 : 8;
        if (ncap > PB_MAX_ENTRIES) ncap = PB_MAX_ENTRIES;
        PbEntry *p = realloc(b->entries, ncap * sizeof(*p));
        if (!p) return 0;
        b->entries = p;
        b->entry_cap = ncap;
    }
    unsigned char *copy = NULL;
    if (data && data_len) {
        copy = malloc(data_len);
        if (!copy) return 0;
        memcpy(copy, data, data_len);
    }
    PbEntry *e = &b->entries[b->entry_count++];
    memset(e, 0, sizeof(*e));
    e->identifier = identifier ? identifier : 1;
    e->dataflags = dataflags ? dataflags : PB_DEFAULT_DATAFLAGS;
    e->hidden = hidden;
    snprintf(e->flavor, sizeof(e->flavor), "%s", flavor);
    e->data = copy;
    e->data_len = data ? data_len : 0;
    return 1;
}

static PbBoard *pb_find_or_create(DarwinPasteboardState *state, const char *name) {
    const char *canonical = (name && name[0]) ? name : "Apple CFPasteboard general";
    for (size_t i = 0; i < state->board_count; ++i) {
        if (!strcmp(state->boards[i].name, canonical)) return &state->boards[i];
    }
    PbBoard *b = NULL;
    if (state->board_count < PB_MAX_BOARDS) {
        b = &state->boards[state->board_count++];
        memset(b, 0, sizeof(*b));
    } else {
        // Evict the last non-general board if all slots are full.
        b = &state->boards[PB_MAX_BOARDS - 1];
        pb_clear_entries(b);
        free(b->entries);
        memset(b, 0, sizeof(*b));
    }
    snprintf(b->name, sizeof(b->name), "%s", canonical);
    pb_make_uuid(canonical, b->uuid);
    b->generation = 1;
    b->change = 1;
    return b;
}

static KernelDarwinClipboard *pb_shared_clipboard(KernelTask *task, KernelProcessTable **ptable_out) {
    if (!task || !task->process || !task->process->instance) return NULL;
    Instance *inst = task->process->instance;
    if (!kernel_darwin_shared(inst) || !inst->processes) return NULL;
    if (ptable_out) *ptable_out = inst->processes;
    return &kernel_darwin_shared(inst)->clipboard;
}

static void pb_sync_from_shared(PbBoard *b, KernelTask *task) {
    if (!b || !pb_is_general(b->name)) return;
    KernelProcessTable *ptable = NULL;
    KernelDarwinClipboard *cb = pb_shared_clipboard(task, &ptable);
    if (cb) {
        uint64_t serial = atomic_load(&cb->serial);
        if (serial && serial != b->synced_serial) {
            unsigned char *copy = NULL;
            uint32_t len = 0;
            kernel_ptable_lock_word(ptable, &cb->lock);
            serial = atomic_load(&cb->serial);
            if (serial && serial != b->synced_serial) {
                len = cb->length;
                if (len > KERNEL_DARWIN_CLIPBOARD_MAX) len = KERNEL_DARWIN_CLIPBOARD_MAX;
                if (len) {
                    copy = malloc(len);
                    if (copy) memcpy(copy, cb->text, len);
                }
            }
            kernel_ptable_unlock_word(&cb->lock);

            if (serial && serial != b->synced_serial) {
                pb_clear_entries(b);
                if (copy && len) {
                    pb_put_entry(b, 1, PB_DEFAULT_DATAFLAGS, 0, "public.utf8-plain-text", copy, len);
                }
                free(copy);
                b->synced_serial = serial;
                if (b->generation <= serial) b->generation = serial + 1;
                else ++b->generation;
                ++b->change;
                return;
            }
            free(copy);
        }
    }

    // Also pull from the attached cross-platform HostDisplayHal clipboard (X11/Cocoa/Win32/Wasm).
    size_t host_len = 0;
    char *host_text = kernel_darwin_windowserver_clipboard_get(&host_len);
    if (host_text) {
        if (host_len > KERNEL_DARWIN_CLIPBOARD_MAX) host_len = KERNEL_DARWIN_CLIPBOARD_MAX;
        const PbEntry *cur = NULL;
        for (size_t i = 0; i < b->entry_count; ++i) {
            if (!strcmp(b->entries[i].flavor, "public.utf8-plain-text")) {
                cur = &b->entries[i];
                break;
            }
        }
        int differs = (!cur && host_len > 0) ||
                      (cur && (cur->data_len != host_len ||
                               (host_len && memcmp(cur->data, host_text, host_len) != 0)));
        if (differs) {
            pb_clear_entries(b);
            if (host_len > 0) {
                pb_put_entry(b, 1, PB_DEFAULT_DATAFLAGS, 0, "public.utf8-plain-text",
                             (const unsigned char *)host_text, host_len);
            }
            ++b->generation;
            ++b->change;
        }
        free(host_text);
    }
}

static void pb_publish_to_shared(PbBoard *b, KernelTask *task, const unsigned char *utf8, size_t len) {
    if (!b || !pb_is_general(b->name)) return;
    if (len > KERNEL_DARWIN_CLIPBOARD_MAX) len = KERNEL_DARWIN_CLIPBOARD_MAX;
    // Push guest pasteboard updates to the cross-platform HostDisplayHal clipboard if attached.
    kernel_darwin_windowserver_clipboard_set(utf8 ? (const char *)utf8 : "", len);
    KernelProcessTable *ptable = NULL;
    KernelDarwinClipboard *cb = pb_shared_clipboard(task, &ptable);
    if (!cb) return;

    kernel_ptable_lock_word(ptable, &cb->lock);
    if (len && utf8) memcpy(cb->text, utf8, len);
    cb->length = (uint32_t)len;
    cb->origin = 2; // guest
    uint64_t serial = atomic_load(&cb->serial) + 1;
    atomic_store(&cb->serial, serial);
    kernel_ptable_unlock_word(&cb->lock);
    b->synced_serial = serial;
}

static void pb_write_entry_dict(DarwinXpcWriter *w, const PbEntry *e, int include_data) {
    int has_data = include_data && e->data && e->data_len > 0;
    uint32_t count = has_data ? 5u : 4u;
    size_t off = darwin_xpc_begin_container(w, DARWIN_XPC_DICTIONARY, count);
    darwin_xpc_write_kv_bool(w, "hidden", e->hidden ? 1 : 0);
    darwin_xpc_write_kv_i64(w, "identifier", e->identifier);
    darwin_xpc_write_kv_u64(w, "dataflags", e->dataflags);
    if (has_data) darwin_xpc_write_kv_data(w, "data", e->data, e->data_len);
    darwin_xpc_write_kv_str(w, "flavorName", e->flavor);
    darwin_xpc_end_container(w, off, count);
}

static int pb_read_entry_dict(const unsigned char *data, size_t len, size_t *pos,
                              int64_t *id_out, uint64_t *flags_out, uint8_t *hidden_out,
                              char *flavor_out, size_t flavor_cap,
                              const unsigned char **bytes_out, size_t *bytes_len_out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!darwin_xpc_begin_read_container(data, len, pos, DARWIN_XPC_DICTIONARY, &count, &end))
        return 0;
    *id_out = 1;
    *flags_out = PB_DEFAULT_DATAFLAGS;
    *hidden_out = 0;
    if (flavor_cap) flavor_out[0] = '\0';
    *bytes_out = NULL;
    *bytes_len_out = 0;
    for (uint32_t i = 0; i < count && *pos < end; ++i) {
        const char *k = darwin_xpc_read_key(data, end, pos);
        if (!k) return 0;
        if (!strcmp(k, "identifier")) {
            uint64_t v = 0;
            if (!darwin_xpc_read_u64(data, end, pos, &v)) return 0;
            *id_out = (int64_t)v;
        } else if (!strcmp(k, "dataflags")) {
            if (!darwin_xpc_read_u64(data, end, pos, flags_out)) return 0;
        } else if (!strcmp(k, "hidden")) {
            int b = 0;
            if (!darwin_xpc_read_bool(data, end, pos, &b)) return 0;
            *hidden_out = (uint8_t)(b ? 1 : 0);
        } else if (!strcmp(k, "flavorName")) {
            if (!darwin_xpc_read_string(data, end, pos, flavor_out, flavor_cap)) return 0;
        } else if (!strcmp(k, "data")) {
            if (!darwin_xpc_read_data(data, end, pos, bytes_out, bytes_len_out)) return 0;
        } else {
            if (!darwin_xpc_skip_value(data, end, pos, 1)) return 0;
        }
    }
    *pos = end;
    return 1;
}

static const PbEntry *pb_find_entry(const PbBoard *b, int64_t identifier, const char *flavor) {
    if (!b || !flavor || !flavor[0]) return NULL;
    for (size_t i = 0; i < b->entry_count; ++i) {
        if (b->entries[i].identifier == identifier && !strcmp(b->entries[i].flavor, flavor))
            return &b->entries[i];
    }
    for (size_t i = 0; i < b->entry_count; ++i) {
        if (!strcmp(b->entries[i].flavor, flavor)) return &b->entries[i];
    }
    if (pb_is_utf8_flavor(flavor)) {
        for (size_t i = 0; i < b->entry_count; ++i) {
            if (pb_is_utf8_flavor(b->entries[i].flavor)) return &b->entries[i];
        }
    }
    return NULL;
}

DarwinPasteboardState *darwin_pasteboard_create(void) {
    DarwinPasteboardState *s = calloc(1, sizeof(*s));
    if (s) kernel_mutex_init_fair(&s->lock);
    return s;
}

void darwin_pasteboard_destroy(DarwinPasteboardState *state) {
    if (!state) return;
    for (size_t i = 0; i < state->board_count; ++i) {
        pb_clear_entries(&state->boards[i]);
        free(state->boards[i].entries);
    }
    kernel_mutex_destroy(&state->lock);
    free(state);
}

size_t darwin_pasteboard_handle_xpc(DarwinPasteboardState *state, KernelTask *task,
                                    const void *xpc_in, size_t xpc_len,
                                    void *out_buf, size_t out_cap) {
    if (!state || !xpc_in || !out_buf || out_cap < 64) return 0;

    const unsigned char *data = xpc_in;
    uint32_t root_count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &root_count, &pos, &end))
        return 0;

    char msg[128] = {0};
    char pboard_name[128] = {0};
    int include_data = 0;
    size_t entry_pos = 0, entries_pos = 0;
    int has_entry = 0, has_entries = 0;

    for (uint32_t i = 0; i < root_count && pos < end; ++i) {
        const char *k = darwin_xpc_read_key(data, end, &pos);
        if (!k) return 0;
        if (!strcmp(k, "com.apple.pboard.message")) {
            if (!darwin_xpc_read_string(data, end, &pos, msg, sizeof(msg))) return 0;
        } else if (!strcmp(k, "com.apple.pboard.pboardName")) {
            if (!darwin_xpc_read_string(data, end, &pos, pboard_name, sizeof(pboard_name))) return 0;
        } else if (!strcmp(k, "com.apple.pboard.includeAvailableData")) {
            if (!darwin_xpc_read_bool(data, end, &pos, &include_data)) return 0;
        } else if (!strcmp(k, "com.apple.pboard.entry")) {
            entry_pos = pos;
            if (!darwin_xpc_skip_value(data, end, &pos, 1)) return 0;
            has_entry = 1;
        } else if (!strcmp(k, "com.apple.pboard.entry-array")) {
            entries_pos = pos;
            if (!darwin_xpc_skip_value(data, end, &pos, 1)) return 0;
            has_entries = 1;
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 1)) return 0;
        }
    }

    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap};
    darwin_xpc_write_header(&w);

    kernel_mutex_lock(&state->lock);
    PbBoard *b = pb_find_or_create(state, pboard_name);

    if (!strcmp(msg, "com.apple.pboard.create")) {
        pb_sync_from_shared(b, task);
        size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 4u);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.change", b->change);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.generation", b->generation);
        darwin_xpc_write_kv_bool(&w, "com.apple.pboard.isOwner", 0);
        darwin_xpc_write_kv_uuid(&w, "com.apple.pboard.uuid", b->uuid);
        darwin_xpc_end_container(&w, roff, 4u);
    } else if (!strcmp(msg, "com.apple.pboard.get-counts")) {
        pb_sync_from_shared(b, task);
        size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.change", b->change);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.generation", b->generation);
        darwin_xpc_end_container(&w, roff, 2u);
    } else if (!strcmp(msg, "com.apple.pboard.refresh-cache")) {
        pb_sync_from_shared(b, task);
        size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.change", b->change);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.generation", b->generation);
        darwin_xpc_write_key(&w, "com.apple.pboard.entry-array");
        size_t aoff = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, (uint32_t)b->entry_count);
        for (size_t i = 0; i < b->entry_count && !w.overflow; ++i)
            pb_write_entry_dict(&w, &b->entries[i], include_data);
        darwin_xpc_end_container(&w, aoff, (uint32_t)b->entry_count);
        darwin_xpc_end_container(&w, roff, 3u);
    } else if (!strcmp(msg, "com.apple.pboard.request-data")) {
        pb_sync_from_shared(b, task);
        int64_t req_id = 1;
        uint64_t req_flags = PB_DEFAULT_DATAFLAGS;
        uint8_t req_hidden = 0;
        char req_flavor[128] = {0};
        const unsigned char *unused_bytes = NULL;
        size_t unused_len = 0;
        if (has_entry) {
            size_t ep = entry_pos;
            pb_read_entry_dict(data, end, &ep, &req_id, &req_flags, &req_hidden,
                               req_flavor, sizeof(req_flavor), &unused_bytes, &unused_len);
        }
        const PbEntry *found = pb_find_entry(b, req_id, req_flavor);
        if (found) {
            PbEntry reply_entry = *found;
            if (req_flavor[0]) snprintf(reply_entry.flavor, sizeof(reply_entry.flavor), "%s", req_flavor);
            if (req_id) reply_entry.identifier = req_id;
            size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
            darwin_xpc_write_key(&w, "com.apple.pboard.entry");
            pb_write_entry_dict(&w, &reply_entry, 1);
            darwin_xpc_end_container(&w, roff, 1u);
        } else {
            size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 0u);
            darwin_xpc_end_container(&w, roff, 0u);
        }
    } else if (!strcmp(msg, "com.apple.pboard.begin-generation")) {
        pb_clear_entries(b);
        ++b->generation;
        ++b->change;
        size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.change", b->change);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.generation", b->generation);
        darwin_xpc_end_container(&w, roff, 2u);
    } else if (!strcmp(msg, "com.apple.pboard.register-entries")) {
        const unsigned char *utf8_data = NULL;
        size_t utf8_len = 0;
        int utf8_exact = 0;
        if (has_entries) {
            size_t ap = entries_pos;
            uint32_t acnt = 0;
            size_t aend = 0;
            if (darwin_xpc_begin_read_container(data, end, &ap, DARWIN_XPC_ARRAY, &acnt, &aend)) {
                for (uint32_t i = 0; i < acnt && ap < aend; ++i) {
                    int64_t id = 1;
                    uint64_t flags = PB_DEFAULT_DATAFLAGS;
                    uint8_t hidden = 0;
                    char flavor[128] = {0};
                    const unsigned char *bytes = NULL;
                    size_t blen = 0;
                    if (!pb_read_entry_dict(data, aend, &ap, &id, &flags, &hidden,
                                            flavor, sizeof(flavor), &bytes, &blen))
                        break;
                    pb_put_entry(b, id, flags, hidden, flavor, bytes, blen);
                    if (bytes && blen) {
                        if (!strcmp(flavor, "public.utf8-plain-text")) {
                            utf8_data = bytes;
                            utf8_len = blen;
                            utf8_exact = 1;
                        } else if (!utf8_exact && pb_is_utf8_flavor(flavor)) {
                            utf8_data = bytes;
                            utf8_len = blen;
                        }
                    }
                }
            }
        }
        ++b->change;
        if (utf8_data && utf8_len) pb_publish_to_shared(b, task, utf8_data, utf8_len);
        size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.change", b->change);
        darwin_xpc_write_kv_u64(&w, "com.apple.pboard.generation", b->generation);
        darwin_xpc_end_container(&w, roff, 2u);
    } else {
        // Barrier / release / unknown message: reply with empty @XPC dictionary.
        size_t roff = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 0u);
        darwin_xpc_end_container(&w, roff, 0u);
    }

    kernel_mutex_unlock(&state->lock);
    return w.overflow ? 0 : w.pos;
}
