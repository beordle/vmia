// The proc file system as mount(2) makes it, and its options hidepid= and gid= (core/fs/kernfs.h;
// refactor/15-credentials.md, section 28).
//
// Every process has its own procfs (KernelProcFs), which shows that process's view of the instance;
// the /proc it starts with is that procfs. A proc mount(2) makes is the same procfs seen through
// a view of its own in each process (KernelProcFs.process), whose only state is the mount's options,
// which the mount's record keeps (KernelMountRecord.options) and the instance's mount namespace
// hands every process (kernel_files_sync, `reconfigure`). The /proc every process starts with has
// no record: its options are the instance's (Instance.proc_options).

#include "core/fs/kernfs.h"
#include "core/fs/mount_space.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Options ------------------------------------------------------------------------------------

static const char *const hidepid_names[] = {
    [KERNEL_PROC_HIDEPID_OFF] = "off",
    [KERNEL_PROC_HIDEPID_NO_ACCESS] = "noaccess",
    [KERNEL_PROC_HIDEPID_INVISIBLE] = "invisible",
    [KERNEL_PROC_HIDEPID_NOT_PTRACEABLE] = "ptraceable",
};

static int decimal(const char *text, uint32_t *out) {
    if (*text < '0' || *text > '9') return -LINUX_EINVAL;
    uint64_t value = 0;
    for (; *text >= '0' && *text <= '9'; ++text)
        if ((value = value * 10 + (uint64_t)(*text - '0')) > UINT32_MAX) return -LINUX_EINVAL;
    if (*text) return -LINUX_EINVAL;
    *out = (uint32_t)value;
    return 0;
}

// proc_parse_hidepid_param: a number that is a mode, or a mode's name.
static int parse_hidepid(const char *value, uint64_t *mode) {
    uint32_t number;
    if (!decimal(value, &number)) {
        if (number >= sizeof(hidepid_names) / sizeof(hidepid_names[0]) || !hidepid_names[number]) return -LINUX_EINVAL;
        *mode = number;
        return 0;
    }
    for (uint64_t i = 0; i < sizeof(hidepid_names) / sizeof(hidepid_names[0]); ++i)
        if (hidepid_names[i] && !strcmp(value, hidepid_names[i])) return *mode = i, 0;
    return -LINUX_EINVAL;
}

int kernel_proc_options_parse(const char *data, uint64_t *options) {
    uint64_t parsed = *options;
    char *copy = strdup(data ? data : "");
    if (!copy) return -LINUX_ENOMEM;
    int error = 0;
    for (char *state = NULL, *part = strtok_r(copy, ",", &state); part && !error;
         part = strtok_r(NULL, ",", &state)) {
        char *value = strchr(part, '=');
        if (!value) {
            error = -LINUX_EINVAL;
            break;
        }
        *value++ = 0;
        if (!strcmp(part, "hidepid")) {
            uint64_t mode;
            error = parse_hidepid(value, &mode);
            if (!error) parsed = (parsed & ~(uint64_t)KERNEL_PROC_HIDEPID_MASK) | mode;
        } else if (!strcmp(part, "gid")) {
            // make_kgid(current_user_ns(), ...): an id of the caller's user namespace.
            uint32_t gid;
            error = decimal(value, &gid);
            if (!error) gid = kernel_cred_canonical_id(kernel_current, KERNEL_GID_MAP, gid);
            if (!error && gid == UINT32_MAX) error = -LINUX_EINVAL;
            if (!error) parsed = (parsed & UINT32_MAX) | KERNEL_PROC_GID | (uint64_t)gid << 32;
        } else {
            // subset=pid, the one more option Linux has, is not done.
            error = -LINUX_EINVAL;
        }
    }
    free(copy);
    if (!error) *options = parsed;
    return error;
}

void kernel_proc_options_text(uint64_t options, char *out, size_t cap) {
    // proc_show_options: the gid when it is not root's, then hidepid when it is on.
    size_t used = 0;
    uint32_t gid = (uint32_t)(options >> 32);
    unsigned hidepid = (unsigned)(options & KERNEL_PROC_HIDEPID_MASK);
    out[0] = 0;
    if ((options & KERNEL_PROC_GID) && gid) {
        int length = snprintf(out, cap, ",gid=%u", gid);
        used = length > 0 && (size_t)length < cap ? (size_t)length : 0;
    }
    if (hidepid && hidepid < sizeof(hidepid_names) / sizeof(hidepid_names[0]) && hidepid_names[hidepid])
        snprintf(out + used, cap - used, ",hidepid=%s", hidepid_names[hidepid]);
}

uint64_t kernel_procfs_options(const KernelProcFs *fs) {
    if (fs->process) return atomic_load_explicit(&fs->mount_options, memory_order_relaxed);
    return fs->instance && fs->instance->proc_options
               ? atomic_load_explicit(fs->instance->proc_options, memory_order_relaxed)
               : 0;
}

// A record keeps the options word at the start of its options.
static uint64_t record_options(const KernelMountRecord *record) {
    uint64_t options;
    memcpy(&options, record->options, sizeof(options));
    return options;
}

// ---- mount -t proc --------------------------------------------------------------------------------

static int proc_mount(struct Instance *instance, GuestFdTable *files, const char *source, const char *data,
                      KernelMountRecord *record) {
    (void)instance;
    (void)files;
    (void)source;
    uint64_t options = 0;
    int error = kernel_proc_options_parse(data, &options);
    if (!error) memcpy(record->options, &options, sizeof(options));
    return error;
}

static void proc_unmount(struct Instance *instance, const KernelMountRecord *record, int force) {
    (void)instance;
    (void)record;
    (void)force;
}

// The procfs the calling process starts with, which a mount's view shows.
static KernelProcFs *own_procfs(void) {
    KernelFiles *files = kernel_current ? kernel_task_files(kernel_current) : NULL;
    for (unsigned i = 0; files && files->fs && i < files->fs->mount_count; ++i) {
        const KernelMount *mount = &files->fs->mounts[i];
        if (mount->ops == &kernel_procfs_ops && !mount->runtime_id && !((const KernelProcFs *)mount->fs)->process)
            return mount->fs;
    }
    return NULL;
}

static int proc_attach(struct Instance *instance, const KernelMountRecord *record, void **fs, const KernelFsOps **ops,
                       KernelFsNode *root) {
    (void)instance;
    KernelProcFs *process = own_procfs();
    if (!process) return -LINUX_ENODEV;
    KernelProcFs *view = calloc(1, sizeof(*view));
    if (!view) return -LINUX_ENOMEM;
    view->process = process;
    view->instance = process->instance;
    atomic_store_explicit(&view->mount_options, record_options(record), memory_order_relaxed);
    *fs = view;
    *ops = &kernel_procfs_ops;
    *root = (KernelFsNode){0};
    return 0;
}

static void proc_detach(void *fs) { free(fs); }

static void proc_reconfigure(void *fs, const KernelMountRecord *record) {
    KernelProcFs *view = fs;
    atomic_store_explicit(&view->mount_options, record_options(record), memory_order_relaxed);
}

const KernelFsType kernel_proc_fs_type = {
    .name = "proc",
    .nodev = 1,
    .mount = proc_mount,
    .unmount = proc_unmount,
    .attach = proc_attach,
    .detach = proc_detach,
    .reconfigure = proc_reconfigure,
};

// ---- mount -o remount -------------------------------------------------------------------------------

int kernel_procfs_remount(struct Instance *instance, KernelFiles *files, const KernelMount *mount, const char *data,
                          unsigned flags) {
    const KernelProcFs *fs = mount->fs;
    if (!mount->runtime_id) {
        // The /proc every process starts with: its options are the instance's, its flags fixed.
        if (fs->process || !instance || !instance->proc_options) return -LINUX_EINVAL;
        uint64_t options = atomic_load(instance->proc_options);
        int error = kernel_proc_options_parse(data, &options);
        if (!error) atomic_store(instance->proc_options, options);
        return error;
    }
    if (!fs->process) return -LINUX_EINVAL;
    uint64_t options = kernel_procfs_options(fs);
    uint32_t type;
    int error = kernel_proc_options_parse(data, &options);
    if (!error && !kernel_fs_type_named("proc", &type)) error = -LINUX_ENODEV;
    if (!error) error = kernel_mount_space_remount(instance, mount->runtime_id, type, flags, &options, sizeof(options));
    if (!error) kernel_files_sync(files, instance);
    return error;
}
