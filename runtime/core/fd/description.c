// Open file descriptions that more than one process holds (core/fd/description.h).

#include "description.h"
#include "../errno_map.h"
#include "../fs/tmpfs.h"
#include "../snapshot.h"
#include "files.h"

#include <string.h>

void kernel_descriptions_attach(KernelDescriptions *view, KernelDescriptionTable *table, KernelObjects *objects) {
    *view = (KernelDescriptions){.table = table, .objects = objects};
    kernel_mutex_init(&view->lock);
}

void kernel_descriptions_forked(KernelDescriptions *view) {
    if (view->table) kernel_mutex_init(&view->lock);
}

static KernelDescriptionRecord *record_at(KernelDescriptions *view, KernelObjectId id) {
    return &view->table->records[id.index];
}

static const KernelFileOps *ops_of(GuestFileDescription *file) {
    const GuestFdResource *resource = guest_file_resource(file);
    return resource && resource->ops && resource->ops->share ? resource->ops : NULL;
}

// Under view->lock.
static void link_file(KernelDescriptions *view, GuestFileDescription *file, KernelObjectId id) {
    GuestFileShare *share = guest_file_share(file);
    *share = (GuestFileShare){.id = id, .view = view, .next = view->shared};
    if (view->shared) guest_file_share(view->shared)->previous = file;
    view->shared = file;
}

int kernel_description_share(KernelDescriptions *view, GuestFileDescription *file) {
    const KernelFileOps *ops = ops_of(file);
    if (!view || !view->table || !ops) return -LINUX_EOPNOTSUPP;
    GuestFileShare *share = guest_file_share(file);
    kernel_mutex_lock(&view->lock);
    int error = 0;
    if (!share->view) {
        KernelObjectKey key = {.kind = KERNEL_OBJECT_DESCRIPTION};
        KernelObjectId id;
        error = kernel_object_get(view->objects, &key, &id);
        if (!error) {
            KernelDescriptionRecord *record = record_at(view, id);
            memset(record, 0, sizeof(*record));
            error = ops->share(guest_file_resource(file)->metadata, &record->state, 0, &record->underlying);
            if (error) kernel_object_put(view->objects, id);
            else link_file(view, file, id);
        }
    }
    kernel_mutex_unlock(&view->lock);
    return error;
}

KernelObjectId kernel_description_id(GuestFileDescription *file) {
    GuestFileShare *share = guest_file_share(file);
    return share->view ? share->id : (KernelObjectId){0, 0};
}

int kernel_descriptions_fork(KernelDescriptions *view, const GuestFdTable *table, int32_t child, int undo) {
    if (!view || !view->table) return 0;
    // A description in several descriptors comes up several times: a hold is once for each
    // process, so the child's second is no hold, and the undo of one lets go of it once.
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) {
        GuestFileDescription *file = guest_fd_file(table, fd);
        if (!ops_of(file)) continue;
        if (!undo) kernel_description_share(view, file); // one without a record stays a copy
        GuestFileShare *share = guest_file_share(file);
        if (!share->view) continue;
        int error = kernel_object_hold(view->objects, share->id, child, undo);
        if (error && !undo && error != -LINUX_ESTALE) {
            kernel_descriptions_fork(view, table, child, 1);
            return error;
        }
    }
    return 0;
}

void kernel_descriptions_share_all(KernelDescriptions *view, const GuestFdTable *table) {
    if (!view || !view->table) return;
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) {
        GuestFileDescription *file = guest_fd_file(table, fd);
        if (ops_of(file)) kernel_description_share(view, file);
    }
}

// Under view->lock: this process's file of `id`, with a new reference, or NULL.
static GuestFileDescription *find_locked(KernelDescriptions *view, KernelObjectId id) {
    for (GuestFileDescription *at = view->shared; at; at = guest_file_share(at)->next)
        if (kernel_object_same(guest_file_share(at)->id, id) && guest_file_retain_live(at)) return at;
    return NULL;
}

static int adopt_locked(KernelDescriptions *view, GuestFileDescription *file, KernelObjectId id) {
    const KernelFileOps *ops = ops_of(file);
    if (!ops) return -LINUX_EOPNOTSUPP;
    int error = kernel_object_hold(view->objects, id, view->objects->processes->self, 0);
    if (error) return error;
    error = ops->share(guest_file_resource(file)->metadata, &record_at(view, id)->state, 1, NULL);
    if (!error) {
        link_file(view, file, id);
        return 0;
    }
    // This process holds the record for no other file of it: the hold just taken is the only one.
    int other = 0;
    for (GuestFileDescription *at = view->shared; at && !other; at = guest_file_share(at)->next)
        other = kernel_object_same(guest_file_share(at)->id, id);
    if (!other) kernel_object_put(view->objects, id);
    return error;
}

int kernel_description_adopt(KernelDescriptions *view, GuestFileDescription *file, KernelObjectId id) {
    if (!view || !view->table || !kernel_object_valid(id)) return 0;
    kernel_mutex_lock(&view->lock);
    int error = adopt_locked(view, file, id);
    kernel_mutex_unlock(&view->lock);
    return error;
}

GuestFileDescription *kernel_description_receive(KernelDescriptions *view, GuestFdTable *table,
                                                 const KernelFiles *files, KernelObjectId id,
                                                 unsigned open_flags, int *error) {
    *error = -LINUX_ESTALE;
    if (!view || !view->table) return NULL;
    kernel_mutex_lock(&view->lock);
    GuestFileDescription *file = find_locked(view, id);
    if (file) {
        kernel_mutex_unlock(&view->lock);
        *error = 0;
        return file;
    }
    // The right pins the record: what it says stays until the right goes.
    KernelDescriptionRecord *record = record_at(view, id);
    KernelObjectKey key = record->underlying;
    int64_t offset = record->state.offset;
    kernel_mutex_unlock(&view->lock);
    GuestFdResource resource;
    uint64_t ino;
    KernelTmpFs *fs = key.kind == KERNEL_OBJECT_TMPFS_NODE && files
                          ? kernel_snapshot_tmpfs_identity(files, key.key[0], &ino) : NULL;
    if (!fs) {
        *error = -LINUX_ENOENT;
        return NULL;
    }
    if ((*error = kernel_tmpfs_open_node(fs, ino, open_flags, offset, &resource))) return NULL;
    file = guest_file_create(table, resource);
    if (!file) {
        *error = -LINUX_ENOMEM;
        return NULL;
    }
    // Another thread of this process may have received it meanwhile: the first file stays.
    kernel_mutex_lock(&view->lock);
    GuestFileDescription *found = find_locked(view, id);
    *error = found ? 0 : adopt_locked(view, file, id);
    kernel_mutex_unlock(&view->lock);
    if (found || *error) {
        guest_file_release(file);
        return found;
    }
    return file;
}

void kernel_description_forget(GuestFileDescription *file) {
    GuestFileShare *share = guest_file_share(file);
    KernelDescriptions *view = share->view;
    kernel_mutex_lock(&view->lock);
    if (share->previous) guest_file_share(share->previous)->next = share->next;
    else view->shared = share->next;
    if (share->next) guest_file_share(share->next)->previous = share->previous;
    int other = 0;
    for (GuestFileDescription *at = view->shared; at && !other; at = guest_file_share(at)->next)
        other = kernel_object_same(guest_file_share(at)->id, share->id);
    // Under the lock, so that an adopt of the same record does not count on this hold.
    if (!other) kernel_object_put(view->objects, share->id);
    kernel_mutex_unlock(&view->lock);
    *share = (GuestFileShare){0};
}
