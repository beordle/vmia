// The inspector can only read the ranges of a SnapshotSource. No files, VFS or restore callbacks.
#include "check.h"
#include "core/snapshot/session_coord.h"
#include "core/snapshot/preflight.h"
#include "core/snapshot/format.h"
#include "core/snapshot/lazy.h"

#include <stdlib.h>
#include <string.h>

static void mount_entry(SnapshotWriter *w, const char *prefix) {
    snapshot_begin(w, SNAPSHOT_MOUNT, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
    snapshot_put_string(w, prefix);
    snapshot_put_u32(w, KERNEL_MOUNT_READ_ONLY);
    snapshot_put_string(w, "dir");
    snapshot_put_string(w, "source-only");
    snapshot_put_u8(w, 0);
    snapshot_put_u8(w, KERNEL_PACK_NONE);
    snapshot_end(w);
}

static SnapshotBuffer member(unsigned pid, int peer, const char *digest, KernelPackProof proof) {
    SnapshotBuffer bytes = {0};
    SnapshotWriter w;
    snapshot_writer_init(&w, snapshot_collect, &bytes);
    const unsigned char zeros[4096] = {0};
    snapshot_begin(&w, SNAPSHOT_HEADER, SNAPSHOT_REQUIRED);
    snapshot_put_u16(&w, GUEST_X86_64);
    snapshot_put_u32(&w, 4096);
    snapshot_put_bytes(&w, zeros, 8 + 6 * 8 + 1);
    snapshot_end(&w);
    if (peer) {
        // No open descriptor remains for this mapping.
        snapshot_begin(&w, SNAPSHOT_REGION, SNAPSHOT_REQUIRED);
        snapshot_put_u64(&w, 4096);
        snapshot_put_u64(&w, 4096);
        snapshot_put_u32(&w, 1);
        snapshot_put_u8(&w, 0);
        snapshot_put_u8(&w, REGION_PATH_FILE);
        snapshot_put_string(&w, "/work/foo");
        snapshot_put_u64(&w, 0);
        snapshot_put_u64(&w, 7);
        snapshot_put_u64(&w, 200);
        snapshot_put_u64(&w, 4096);
        snapshot_put_bytes(&w, zeros, 32);
        snapshot_end(&w);
    }
    snapshot_section(&w, SNAPSHOT_PAGES, SNAPSHOT_REQUIRED, zeros, sizeof(zeros));
    snapshot_begin(&w, SNAPSHOT_PROCESS, SNAPSHOT_REQUIRED);
    snapshot_put_u32(&w, pid);
    snapshot_put_bytes(&w, zeros, 8 + 64 * 32);
    snapshot_put_u32(&w, 1);
    snapshot_put_bytes(&w, zeros, 8 + 128 + 4);
    snapshot_put_string(&w, "/work/sub");
    snapshot_put_bytes(&w, zeros, 16);
    snapshot_put_string(&w, "test");
    snapshot_put_string(&w, "/workspace/bin/test");
    snapshot_put_u32(&w, 0);
    snapshot_put_u32(&w, 32);
    snapshot_end(&w);
    if (digest) {
        snapshot_begin(&w, SNAPSHOT_MOUNT, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
        snapshot_put_string(&w, "/");
        snapshot_put_u32(&w, KERNEL_MOUNT_READ_ONLY);
        snapshot_put_string(&w, "imagefs");
        snapshot_put_string(&w, digest);
        snapshot_put_u8(&w, 0);
        snapshot_put_u8(&w, (uint8_t)proof);
        snapshot_end(&w);
    } else {
        mount_entry(&w, "/");
        mount_entry(&w, "/work");
    }
    snapshot_begin(&w, SNAPSHOT_FILE, SNAPSHOT_REQUIRED);
    snapshot_put_u32(&w, 0);
    snapshot_put_u64(&w, digest ? pid : 42); // description shared across both processes
    snapshot_put_u32(&w, KERNEL_SNAPSHOT_FILE_PATH);
    snapshot_put_string(&w, "/work/Foo");
    snapshot_put_bytes(&w, zeros, 20);
    snapshot_put_u64(&w, 7);
    snapshot_put_u64(&w, digest && peer == 1 ? 101 : 100);
    snapshot_end(&w);
    if (!digest || peer == 3) {
        snapshot_begin(&w, SNAPSHOT_FILE_LOCK, SNAPSHOT_REQUIRED);
        snapshot_put_u32(&w, 0);
        snapshot_put_u32(&w, 1);
        snapshot_put_bytes(&w, zeros, 18);
        snapshot_end(&w);
    }
    for (int fd = 5; fd <= 6; ++fd) {
        snapshot_begin(&w, SNAPSHOT_DESCRIPTOR, SNAPSHOT_REQUIRED | SNAPSHOT_VERSION(1));
        snapshot_put_u32(&w, fd);
        snapshot_put_bytes(&w, zeros, 20);
        snapshot_end(&w);
    }
    CHECK_EQ(snapshot_writer_finish(&w), 0);
    snapshot_writer_release(&w);
    return bytes;
}

static int read_metadata(void *context, uint64_t offset, size_t size, void *data) {
    const SnapshotBuffer *bytes = context;
    // Fail the test if the inspector requests the page payload.
    CHECK(size < 4096);
    if (size >= 4096 || offset > bytes->size || size > bytes->size - offset) return -1;
    memcpy(data, bytes->data + offset, size);
    return 0;
}

static void handoff(void) {
    unsigned char data[32] = "ELFROOT3";
    SnapshotBuffer buf = {.data = data, .size = sizeof(data)};
    SnapshotSource pack = {.context = &buf, .size = buf.size, .read = read_metadata};
    char id[65];
    CHECK_EQ(snapshot_pack_digest(&pack, id), 0);
    for (int mode = 0; mode < 6; ++mode) {
        KernelPackProof proof = mode == 1 ? KERNEL_PACK_INDEX :
                                mode == 2 ? KERNEL_PACK_SHA256 : KERNEL_PACK_PINNED_SHA256;
        SnapshotBuffer a = member(42, 0, id, proof);
        SnapshotBuffer b = member(51, mode >= 4 ? mode - 2 : 1, mode == 3 ? "wrong" : id, proof);
        SnapshotMember members[] = {{.pid = 42, .image = {.data = a.data, .size = a.size}},
                                    {.pid = 51, .image = {.data = b.data, .size = b.size}}};
        SnapshotBuffer envelope = {0};
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, &envelope);
        CHECK_EQ(snapshot_session_write(&writer, members, 2), 0);
        snapshot_writer_release(&writer);
        SnapshotSource src = {.context = &envelope, .size = envelope.size, .read = read_metadata};
        CHECK_EQ(snapshot_handoff_check(&src, id, 1, NULL) == NULL, mode == 0);
        CHECK(snapshot_handoff_check(&src, id, 0, NULL));
        data[31] ^= 1;
        char changed[65];
        CHECK_EQ(snapshot_pack_digest(&pack, changed), 0);
        CHECK(snapshot_handoff_check(&src, changed, 1, NULL));
        data[31] ^= 1;
        free(a.data);
        free(b.data);
        free(envelope.data);
    }
}

int main(void) {
    KernelSnapshotCoord *coord = calloc(1, sizeof(*coord));
    if (!coord) return 1;
    CHECK_EQ(snapshot_coord_restore_peer_wait(coord, 0, NULL), -1);
    CHECK_EQ(snapshot_coord_restore_leader_go(coord), -1);
    CHECK_EQ(atomic_load(&coord->restore_go), 2);
    atomic_store(&coord->restore_go, 0);
    CHECK_EQ(snapshot_coord_restore_leader_go(coord), 0);
    CHECK_EQ(snapshot_coord_restore_peer_wait(coord, 0, NULL), 0);
    free(coord);
    handoff();
    SnapshotBuffer pieces[] = {member(42, 0, NULL, KERNEL_PACK_NONE), member(51, 1, NULL, KERNEL_PACK_NONE)};
    SnapshotSource src = {.context = &pieces[0], .size = pieces[0].size, .read = read_metadata};
    SnapshotInventory *inv = snapshot_inventory(&src);
    const SnapshotUse *a, *b;
    CHECK(inv);
    if (inv) {
        CHECK_EQ(inv->members, 1);
        CHECK_EQ(inv->count, 2);
        CHECK_EQ(snapshot_case_collision(&inv->mounts[1], &a, &b), 0);
        snapshot_inventory_free(inv);
    }
    --src.size;
    CHECK(!snapshot_inventory(&src));
    SnapshotMember members[2];
    for (unsigned i = 0; i < 2; ++i)
        members[i] = (SnapshotMember){.pid = i ? 51 : 42, .image = {.data = pieces[i].data, .size = pieces[i].size}};
    SnapshotBuffer envelope = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, &envelope);
    CHECK_EQ(snapshot_session_write(&writer, members, 2), 0);
    snapshot_writer_release(&writer);
    src = (SnapshotSource){.context = &envelope, .size = envelope.size, .read = read_metadata};
    inv = snapshot_inventory(&src);
    CHECK(inv);
    if (inv) {
        CHECK_EQ(inv->members, 2);
        CHECK_EQ(snapshot_case_collision(&inv->mounts[1], &a, &b), 1);
        unsigned fds = 0, cwd = 0, maps = 0;
        for (SnapshotUse *u = inv->mounts[1].uses; u; u = u->next) {
            if (u->fd != -1) {
                CHECK_EQ(u->locks, 1);
                CHECK_EQ(u->object, 1);
                ++fds;
            } else if (!strcmp(u->kind, "cwd")) ++cwd;
            else if (!strcmp(u->kind, "mmap") && u->pid == 51) {
                ++maps;
                u->ino = 100; // same object under both names is inconclusive
            }
        }
        CHECK_EQ(fds, 4);
        CHECK_EQ(cwd, 2);
        CHECK_EQ(maps, 1);
        CHECK_EQ(snapshot_case_collision(&inv->mounts[1], &a, &b), 0);
        CHECK(inv->mounts[0].uses && !strcmp(inv->mounts[0].uses->kind, "exe"));
        snapshot_inventory_free(inv);
    }
    // A damaged second member invalidates the whole report, even if the first is intact.
    envelope.data[envelope.size - 32] = SNAPSHOT_PROCESS;
    CHECK(!snapshot_inventory(&src));
    for (unsigned i = 0; i < 2; ++i) free(pieces[i].data);
    free(envelope.data);
    return check_result();
}
