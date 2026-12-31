// What `vmia restore FILE|https://...` reads of a snapshot before a worker restores it, all of it
// in core/snapshot/ (refactor/11-snapshot.md): the stream's sections and a session's envelope of
// members and objects (snapshot_session_read, snapshot_session_read_source and its metadata) with
// the memory its members share (core/snapshot/pool.h), the processes' numbers (snapshot_pids), the
// guest machine that chooses the worker (kernel_snapshot_source_machine), the inventory of mounts
// and the files that use them (snapshot_inventory, snapshot_root_pack, snapshot_case_collision),
// and the check of a handoff's pinned pack (snapshot_handoff_check). A shared link's snapshot is
// a stranger's upload: all of this runs on it before anything asks whether it is wanted.
//
// The input is the snapshot file. It is read through a SnapshotSource that holds exactly its bytes,
// as a file or a range-read URL is, and once whole from memory (snapshot_session_read).

#include "fuzz.h"
#include "core/snapshot/format.h"
#include "core/snapshot/lazy.h"
#include "core/snapshot/pool.h"
#include "core/snapshot/preflight.h"
#include "core/snapshot/snapshot.h"

#include <string.h>

typedef struct {
    const uint8_t *data;
    size_t size;
} Exact;

static int exact_read(void *context, uint64_t offset, size_t length, void *out) {
    const Exact *exact = context;
    if (offset > exact->size || length > exact->size - offset) return -22; // -EINVAL, as a file's end
    memcpy(out, exact->data + offset, length);
    return 0;
}

// The memory of a session, as far as its index says it goes: at most 16 MiB of it, in pieces that no group's size
// divides.
static void read_pool(const SnapshotPoolReader *pool) {
    enum { PIECE = 100000 };
    const SnapshotSource *source = snapshot_pool_source(pool);
    uint8_t *bytes = malloc(PIECE);
    for (uint64_t at = 0; bytes && at < source->size && at < 16u << 20; at += PIECE)
        (void)source->read(source->context, at, source->size - at < PIECE ? (size_t)(source->size - at) : PIECE, bytes);
    free(bytes);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    uint8_t *copy = malloc(size ? size : 1);
    if (!copy) return 0;
    memcpy(copy, data, size);
    Exact exact = {copy, size};
    SnapshotSource source = {.size = size, .read = exact_read, .context = &exact};

    GuestMachine machine;
    if (!kernel_snapshot_source_machine(&source, &machine))
        FUZZ_ASSERT(machine == GUEST_X86_64 || machine == GUEST_AARCH64);
    (void)kernel_snapshot_machine(copy, size, &machine);

    uint32_t *pids = malloc(SNAPSHOT_SESSION_LIMIT * sizeof(*pids));
    if (pids) {
        int count = snapshot_pids(&source, pids);
        FUZZ_ASSERT(count && count <= SNAPSHOT_SESSION_LIMIT);
        for (int i = 0; i < count; ++i) FUZZ_ASSERT(pids[i] && pids[i] <= INT32_MAX);
        free(pids);
    }

    // From memory, through a source, and only the names in it.
    for (int how = 0; how < 3; ++how) {
        SnapshotSessionSource *session = calloc(1, sizeof(*session));
        if (!session) break;
        int grouped = how == 0   ? snapshot_session_read(copy, size, session)
                      : how == 1 ? snapshot_session_read_source(&source, session)
                                 : snapshot_session_read_metadata(&source, session);
        if (grouped == 1) {
            FUZZ_ASSERT(session->session.members && session->session.members <= SNAPSHOT_SESSION_LIMIT &&
                        session->session.objects <= SNAPSHOT_SESSION_OBJECT_LIMIT);
            for (unsigned i = 0; i < session->session.members; ++i) {
                const SnapshotSessionMemberSpan *span = &session->member_span[i];
                FUZZ_ASSERT(span->offset <= size && span->size <= size - span->offset);
                const SnapshotReader *image = &session->session.member[i].image;
                if (!how) FUZZ_ASSERT(image->data == copy + span->offset && image->size == span->size);
            }
            FUZZ_ASSERT(how < 2 || !session->session.pool);
            if (how == 1 && session->session.pool) read_pool(session->session.pool);
            snapshot_session_source_release(session);
        } else {
            // What is no session holds nothing that needs a release.
            FUZZ_ASSERT(!session->session.pool);
        }
        free(session);
    }

    SnapshotInventory *inventory = snapshot_inventory(&source);
    if (inventory) {
        FUZZ_ASSERT(inventory->count <= KERNEL_MOUNT_MAX);
        FUZZ_ASSERT(memchr(inventory->root_source, 0, sizeof(inventory->root_source)));
        char digest[65];
        int read_only;
        if (snapshot_root_pack(inventory, digest, &read_only)) FUZZ_ASSERT(strlen(digest) == 64);
        for (unsigned i = 0; i < inventory->count && i < KERNEL_MOUNT_MAX; ++i) {
            const SnapshotMount *mount = &inventory->mounts[i];
            FUZZ_ASSERT(memchr(mount->prefix, 0, sizeof(mount->prefix)));
            for (const SnapshotUse *use = mount->uses; use; use = use->next) (void)strlen(use->path);
            const SnapshotUse *a, *b;
            (void)snapshot_case_collision(mount, &a, &b);
        }
        snapshot_inventory_free(inventory);
    }
    static const char pack[65] = "0000000000000000000000000000000000000000000000000000000000000000";
    const char *why = snapshot_handoff_check(&source, pack, 1, NULL);
    if (why) (void)strlen(why);
    free(copy);
    return 0;
}
