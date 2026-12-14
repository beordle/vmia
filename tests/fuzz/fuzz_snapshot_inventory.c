// What `vmia restore FILE|https://...` reads of a snapshot before a worker restores it, all of it
// in core/snapshot/ (refactor/11-snapshot.md): the stream's sections and a session's envelope of
// members and objects (snapshot_session_read, snapshot_session_read_source and its metadata), the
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

    SnapshotSession *session = calloc(1, sizeof(*session));
    if (session) {
        int grouped = snapshot_session_read(copy, size, session);
        if (grouped == 1) {
            FUZZ_ASSERT(session->members <= SNAPSHOT_SESSION_LIMIT && session->objects <= SNAPSHOT_SESSION_OBJECT_LIMIT);
            for (unsigned i = 0; i < session->members; ++i) {
                const SnapshotReader *image = &session->member[i].image;
                FUZZ_ASSERT(image->data >= copy && image->size <= size &&
                            (size_t)(image->data - copy) <= size - image->size);
            }
        }
        free(session);
    }
    for (int metadata = 0; metadata < 2; ++metadata) {
        SnapshotSessionSource *spans = calloc(1, sizeof(*spans));
        if (!spans) break;
        int grouped = metadata ? snapshot_session_read_metadata(&source, spans) : snapshot_session_read_source(&source, spans);
        if (grouped == 1) {
            for (unsigned i = 0; i < spans->session.members && i < SNAPSHOT_SESSION_LIMIT; ++i)
                FUZZ_ASSERT(spans->member_span[i].offset <= size &&
                            spans->member_span[i].size <= size - spans->member_span[i].offset);
        }
        snapshot_session_source_release(spans);
        free(spans);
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
