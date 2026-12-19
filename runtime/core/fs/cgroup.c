// Control groups: the cgroup, cgroup2 and cpuset file systems (core/fs/cgroup.h).

#include "core/fs/cgroup.h"

#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/fs/kernfs.h"
#include "core/fs/mount_space.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/cred.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- Controllers and their files ----------------------------------------------------------------

enum { C_CPUSET, C_CPU, C_CPUACCT, C_BLKIO, C_MEMORY, C_COUNT };
static const char *const controller_names[C_COUNT] = {"cpuset", "cpu", "cpuacct", "blkio", "memory"};
// Their names in v2, where cpuacct is cpu's and blkio is io; NULL: not a v2 controller.
static const char *const controller_v2_names[C_COUNT] = {"cpuset", "cpu", NULL, "io", "memory"};

enum { V1 = 1, V2 = 2 };
enum { ANY, ROOT, CHILD };
enum {
    K_PROCS, K_TASKS, K_THREADS,  // the members
    K_NOTIFY, K_CLONE,            // the node's flags
    K_RELEASE_AGENT,              // the hierarchy's
    K_TEXT,                       // a fixed text
    K_INT, K_SIZE, K_MAX, K_QUOTA, // a value of the node's, its slot `slot`
    K_CPUS, K_MEMS, K_ECPUS, K_EMEMS,
    K_CONTROLLERS, K_SUBTREE, K_EVENTS, K_TYPE, K_STAT,
    K_USAGE, K_PERCPU,
    K_NO_SHOW,       // a file no read shows (EINVAL): memory.pressure_level, only a control file
    K_OOM,           // memory.oom_control
    K_EVENT_CONTROL, // cgroup.event_control: memory's, without its prefix
};

typedef struct {
    const char *name; // without the controller's prefix
    int8_t controller; // -1: cgroup's own
    uint8_t versions, where, kind;
    uint16_t mode;
    int8_t slot;
    int64_t value, root_value, min, max;
    const char *text;
} CgroupFile;

#define PAGE_COUNTER_MAX INT64_C(9223372036854771712) // Linux's PAGE_COUNTER_MAX pages, in bytes
#define VALUE(n, c, w, s, v, r, lo, hi) {n, c, V1, w, K_INT, 0644, s, v, r, lo, hi, NULL}

static const CgroupFile files[] = {
    {"cgroup.procs", -1, V1 | V2, ANY, K_PROCS, 0644, -1, 0, 0, 0, 0, NULL},
    {"tasks", -1, V1, ANY, K_TASKS, 0644, -1, 0, 0, 0, 0, NULL},
    {"cgroup.threads", -1, V2, ANY, K_THREADS, 0644, -1, 0, 0, 0, 0, NULL},
    {"notify_on_release", -1, V1, ANY, K_NOTIFY, 0644, -1, 0, 0, 0, 0, NULL},
    {"cgroup.clone_children", -1, V1, ANY, K_CLONE, 0644, -1, 0, 0, 0, 0, NULL},
    {"release_agent", -1, V1, ROOT, K_RELEASE_AGENT, 0644, -1, 0, 0, 0, 0, NULL},
    {"cgroup.sane_behavior", -1, V1, ROOT, K_TEXT, 0444, -1, 0, 0, 0, 0, "0\n"},
    {"cgroup.controllers", -1, V2, ANY, K_CONTROLLERS, 0444, -1, 0, 0, 0, 0, NULL},
    {"cgroup.subtree_control", -1, V2, ANY, K_SUBTREE, 0644, -1, 0, 0, 0, 0, NULL},
    {"cgroup.events", -1, V2, CHILD, K_EVENTS, 0444, -1, 0, 0, 0, 0, NULL},
    {"cgroup.type", -1, V2, CHILD, K_TYPE, 0644, -1, 0, 0, 0, 0, NULL},
    {"cgroup.max.descendants", -1, V2, ANY, K_MAX, 0644, 0, INT64_MAX, INT64_MAX, 0, INT64_MAX, NULL},
    {"cgroup.max.depth", -1, V2, ANY, K_MAX, 0644, 1, INT64_MAX, INT64_MAX, 0, INT64_MAX, NULL},
    {"cgroup.stat", -1, V2, ANY, K_STAT, 0444, -1, 0, 0, 0, 0, NULL},

    {"cpus", C_CPUSET, V1, ANY, K_CPUS, 0644, -1, 0, 0, 0, 0, NULL},
    {"mems", C_CPUSET, V1, ANY, K_MEMS, 0644, -1, 0, 0, 0, 0, NULL},
    {"effective_cpus", C_CPUSET, V1, ANY, K_ECPUS, 0444, -1, 0, 0, 0, 0, NULL},
    {"effective_mems", C_CPUSET, V1, ANY, K_EMEMS, 0444, -1, 0, 0, 0, 0, NULL},
    VALUE("cpu_exclusive", C_CPUSET, ANY, 2, 0, 1, 0, 1),
    VALUE("mem_exclusive", C_CPUSET, ANY, 3, 0, 1, 0, 1),
    VALUE("mem_hardwall", C_CPUSET, ANY, 4, 0, 0, 0, 1),
    VALUE("memory_migrate", C_CPUSET, ANY, 5, 0, 0, 0, 1),
    {"memory_pressure", C_CPUSET, V1, ANY, K_TEXT, 0444, -1, 0, 0, 0, 0, "0\n"},
    VALUE("memory_spread_page", C_CPUSET, ANY, 6, 0, 0, 0, 1),
    VALUE("memory_spread_slab", C_CPUSET, ANY, 7, 0, 0, 0, 1),
    VALUE("sched_load_balance", C_CPUSET, ANY, 8, 1, 1, 0, 1),
    VALUE("sched_relax_domain_level", C_CPUSET, ANY, 9, -1, -1, -1, 5),
    VALUE("memory_pressure_enabled", C_CPUSET, ROOT, 10, 0, 0, 0, 1),

    VALUE("shares", C_CPU, ANY, 11, 1024, 1024, 2, 262144),
    VALUE("cfs_period_us", C_CPU, ANY, 12, 100000, 100000, 1000, 1000000),
    {"cfs_quota_us", C_CPU, V1, ANY, K_QUOTA, 0644, 13, -1, -1, 1000, INT64_MAX / 1000, NULL},
    VALUE("rt_period_us", C_CPU, ANY, 14, 1000000, 1000000, 1, INT32_MAX),
    VALUE("rt_runtime_us", C_CPU, ANY, 15, 0, 950000, -1, INT32_MAX),
    {"stat", C_CPU, V1, ANY, K_TEXT, 0444, -1, 0, 0, 0, 0, "nr_periods 0\nnr_throttled 0\nthrottled_time 0\n"},

    {"usage", C_CPUACCT, V1, ANY, K_USAGE, 0644, -1, 0, 0, 0, 0, NULL},
    {"usage_percpu", C_CPUACCT, V1, ANY, K_PERCPU, 0444, -1, 0, 0, 0, 0, NULL},
    {"stat", C_CPUACCT, V1, ANY, K_TEXT, 0444, -1, 0, 0, 0, 0, "user 0\nsystem 0\n"},

    VALUE("weight", C_BLKIO, ANY, 16, 500, 500, 10, 1000),
    VALUE("leaf_weight", C_BLKIO, ANY, 17, 500, 500, 10, 1000),

    {"limit_in_bytes", C_MEMORY, V1, ANY, K_SIZE, 0644, 18, PAGE_COUNTER_MAX, PAGE_COUNTER_MAX, 0, 0, NULL},
    {"soft_limit_in_bytes", C_MEMORY, V1, ANY, K_SIZE, 0644, 19, PAGE_COUNTER_MAX, PAGE_COUNTER_MAX, 0, 0, NULL},
    {"memsw.limit_in_bytes", C_MEMORY, V1, ANY, K_SIZE, 0644, 20, PAGE_COUNTER_MAX, PAGE_COUNTER_MAX, 0, 0, NULL},
    {"usage_in_bytes", C_MEMORY, V1, ANY, K_TEXT, 0444, -1, 0, 0, 0, 0, "0\n"},
    {"max_usage_in_bytes", C_MEMORY, V1, ANY, K_TEXT, 0444, -1, 0, 0, 0, 0, "0\n"},
    {"memsw.usage_in_bytes", C_MEMORY, V1, ANY, K_TEXT, 0444, -1, 0, 0, 0, 0, "0\n"},
    VALUE("swappiness", C_MEMORY, ANY, 21, 60, 60, 0, 100),
    VALUE("move_charge_at_immigrate", C_MEMORY, ANY, 22, 0, 0, 0, 3),
    VALUE("use_hierarchy", C_MEMORY, ANY, 23, 1, 1, 0, 1),
    {"pressure_level", C_MEMORY, V1, ANY, K_NO_SHOW, 0444, -1, 0, 0, 0, 0, NULL},
    {"oom_control", C_MEMORY, V1, ANY, K_OOM, 0644, 24, 0, 0, 0, 1, NULL},
    {"cgroup.event_control", C_MEMORY, V1, ANY, K_EVENT_CONTROL, 0200, -1, 0, 0, 0, 0, NULL},
};
enum { FILE_COUNT = sizeof(files) / sizeof(files[0]) };
_Static_assert(FILE_COUNT < 255, "a cgroup's files have inode numbers below its next one's");

// ---- The shared state ---------------------------------------------------------------------------

typedef struct {
    Instance *instance;
    KernelCgroups *cg;
    unsigned slot; // the hierarchy
} View;

static void lock(Instance *instance) { kernel_ptable_lock_word(instance->processes, &instance->cgroups->lock); }
static void unlock(Instance *instance) { kernel_ptable_unlock_word(&instance->cgroups->lock); }

static KernelCgroupHierarchy *hierarchy_of(KernelCgroups *cg, unsigned slot) { return &cg->hierarchies[slot]; }

static int is_root(const KernelCgroupNode *node) { return !node->parent; }

static uint64_t all_cpus(void) {
    int cpus = kernel_online_cpus();
    return cpus >= 64 ? UINT64_MAX : (UINT64_C(1) << cpus) - 1;
}

// A new node of hierarchy `slot` below `parent` (-1 for a root): its index, or -LINUX_ENOSPC.
static int make_node(KernelCgroups *cg, unsigned slot, int parent, const char *name, uint32_t uid, uint32_t gid,
                     uint32_t mode) {
    int index = 0;
    while (index < KERNEL_CGROUP_NODES && cg->nodes[index].hierarchy) ++index;
    if (index == KERNEL_CGROUP_NODES) return -LINUX_ENOSPC;
    KernelCgroupNode *node = &cg->nodes[index];
    *node = (KernelCgroupNode){.hierarchy = (uint16_t)(slot + 1), .parent = (uint16_t)(parent + 1),
                               .generation = ++cg->last_generation, .uid = uid, .gid = gid, .mode = mode,
                               .file_uid = uid, .file_gid = gid};
    snprintf(node->name, sizeof(node->name), "%s", name);
    for (unsigned f = 0; f < FILE_COUNT; ++f)
        if (files[f].slot >= 0) node->values[files[f].slot] = parent < 0 ? files[f].root_value : files[f].value;
    if (parent < 0) {
        node->cpus = all_cpus();
        node->mems = 1; // node 0, the only one
        node->clone_children = hierarchy_of(cg, slot)->clone_children;
    } else if (cg->nodes[parent].clone_children) { // cpuset_css_online
        node->cpus = cg->nodes[parent].cpus;
        node->mems = cg->nodes[parent].mems;
    }
    // Owners of a node's files that are gone with an earlier node of this index.
    for (unsigned i = 0; i < KERNEL_CGROUP_OWNERS; ++i)
        if (cg->owners[i].node == index + 1) cg->owners[i].node = 0;
    return index;
}

// Whether file `f` is in cgroup `node` of hierarchy `h`.
static int present(const KernelCgroupHierarchy *h, const KernelCgroupNode *node, unsigned f) {
    const CgroupFile *file = &files[f];
    if (!(file->versions & (h->version == 2 ? V2 : V1))) return 0;
    if ((file->where == ROOT && !is_root(node)) || (file->where == CHILD && is_root(node))) return 0;
    return file->controller < 0 || (h->version == 1 && (h->controllers & (1u << file->controller)));
}

static void file_name(const KernelCgroupHierarchy *h, unsigned f, char *out, size_t cap) {
    if (files[f].controller < 0 || h->noprefix || files[f].kind == K_EVENT_CONTROL) snprintf(out, cap, "%s", files[f].name);
    else snprintf(out, cap, "%s.%s", controller_names[files[f].controller], files[f].name);
}

static int file_named(const KernelCgroupHierarchy *h, const KernelCgroupNode *node, const char *name) {
    char full[96];
    for (unsigned f = 0; f < FILE_COUNT; ++f) {
        if (!present(h, node, f)) continue;
        file_name(h, f, full, sizeof(full));
        if (!strcmp(full, name)) return (int)f;
    }
    return -1;
}

static int child_named(KernelCgroups *cg, int parent, const char *name, size_t length) {
    for (int i = 0; i < KERNEL_CGROUP_NODES; ++i) {
        const KernelCgroupNode *node = &cg->nodes[i];
        if (node->hierarchy && node->parent == parent + 1 && strlen(node->name) == length &&
            !memcmp(node->name, name, length))
            return i;
    }
    return -1;
}

// Under the lock: the cgroup a node handle names (its index + 1; 0 the hierarchy's root), or -1.
static int node_at(const View *view, KernelFsNode dir) {
    if (!dir.handle) return hierarchy_of(view->cg, view->slot)->root;
    int index = (int)dir.handle - 1;
    if (index < 0 || index >= KERNEL_CGROUP_NODES) return -1;
    const KernelCgroupNode *node = &view->cg->nodes[index];
    return node->hierarchy == view->slot + 1 && node->generation == dir.aux ? index : -1;
}

// Under the lock: what `path` below `dir` names: a cgroup (*file -1) or a file of one.
static int resolve(const View *view, KernelFsNode dir, const char *path, int *node, int *file) {
    int at = node_at(view, dir);
    if (at < 0) return -LINUX_ENOENT;
    *file = -1;
    while (*path) {
        const char *slash = strchr(path, '/');
        size_t length = slash ? (size_t)(slash - path) : strlen(path);
        if (*file >= 0) return -LINUX_ENOTDIR;
        int child = child_named(view->cg, at, path, length);
        if (child >= 0) {
            at = child;
        } else {
            char name[KERNEL_CGROUP_NAME + 32];
            if (length >= sizeof(name)) return -LINUX_ENOENT;
            memcpy(name, path, length);
            name[length] = 0;
            *file = file_named(hierarchy_of(view->cg, view->slot), &view->cg->nodes[at], name);
            if (*file < 0) return -LINUX_ENOENT;
        }
        path += length;
        if (*path == '/') ++path;
    }
    *node = at;
    return 0;
}

static uint64_t inode_of(const KernelCgroups *cg, int node, int file) {
    return ((uint64_t)cg->nodes[node].generation << 16 | (uint64_t)(node + 1)) << 8 | (uint64_t)(file + 1);
}

static const KernelCgroupOwner *owner_of(const KernelCgroups *cg, int node, int file) {
    for (unsigned i = 0; i < KERNEL_CGROUP_OWNERS; ++i) {
        const KernelCgroupOwner *owner = &cg->owners[i];
        if (owner->node == node + 1 && owner->file == file && owner->generation == cg->nodes[node].generation)
            return owner;
    }
    return NULL;
}

static void stat_of(const View *view, int node, int file, KernelStat *out) {
    const KernelCgroupNode *n = &view->cg->nodes[node];
    *out = (KernelStat){.ino = inode_of(view->cg, node, file), .blksize = 4096};
    if (file < 0) {
        out->mode = 0040000 | n->mode;
        out->uid = n->uid;
        out->gid = n->gid;
        out->nlink = 2;
        return;
    }
    const KernelCgroupOwner *owner = owner_of(view->cg, node, file);
    out->mode = 0100000 | (owner ? owner->mode : files[file].mode);
    out->uid = owner ? owner->uid : n->file_uid;
    out->gid = owner ? owner->gid : n->file_gid;
    out->nlink = 1;
}

// ---- What the files show ------------------------------------------------------------------------

typedef struct {
    char *text;
    size_t length, capacity;
    int failed;
} Text;

static void add(Text *text, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void add(Text *text, const char *format, ...) {
    va_list args;
    for (;;) {
        va_start(args, format);
        int n = vsnprintf(text->text ? text->text + text->length : NULL,
                          text->text ? text->capacity - text->length : 0, format, args);
        va_end(args);
        if (n < 0) {
            text->failed = 1;
            return;
        }
        if (text->text && text->length + (size_t)n < text->capacity) {
            text->length += (size_t)n;
            return;
        }
        size_t capacity = (text->capacity ? text->capacity * 2 : 256) + (size_t)n;
        char *grown = realloc(text->text, capacity);
        if (!grown) {
            text->failed = 1;
            return;
        }
        text->text = grown;
        text->capacity = capacity;
    }
}

// cpumask's "%*pbl": ranges, as "0-3,5".
static void add_list(Text *text, uint64_t mask) {
    int first = 1;
    for (int bit = 0; bit < 64; ++bit) {
        if (!(mask >> bit & 1)) continue;
        int end = bit;
        while (end < 63 && (mask >> (end + 1) & 1)) ++end;
        if (end == bit) add(text, "%s%d", first ? "" : ",", bit);
        else add(text, "%s%d-%d", first ? "" : ",", bit, end);
        first = 0;
        bit = end;
    }
    add(text, "\n");
}

static uint32_t v2_available(const KernelCgroups *cg) {
    uint32_t taken = 0, mask = 0;
    for (unsigned s = 0; s < KERNEL_CGROUP_HIERARCHIES; ++s)
        if (cg->hierarchies[s].used && cg->hierarchies[s].version == 1) taken |= cg->hierarchies[s].controllers;
    if (taken & (1u << C_CPUACCT)) taken |= 1u << C_CPU; // one v2 controller
    for (int c = 0; c < C_COUNT; ++c)
        if (controller_v2_names[c] && !(taken & (1u << c))) mask |= 1u << c;
    return mask;
}

// Under the lock: the controllers cgroup `node` of the v2 hierarchy may enable (cgroup.controllers).
static uint32_t v2_controllers(const KernelCgroups *cg, int node) {
    const KernelCgroupNode *n = &cg->nodes[node];
    return is_root(n) ? v2_available(cg) : cg->nodes[n->parent - 1].subtree_control;
}

static void add_controllers(Text *text, uint32_t mask) {
    int first = 1;
    for (int c = 0; c < C_COUNT; ++c) {
        if (!(mask & (1u << c))) continue;
        add(text, "%s%s", first ? "" : " ", controller_v2_names[c]);
        first = 0;
    }
    add(text, "\n");
}

// The live threads in each node of the view's hierarchy: counts[node + 1], counts[0] for its root.
static uint32_t *member_counts(const View *view) {
    uint32_t *counts = calloc(KERNEL_CGROUP_NODES + 1, sizeof(*counts));
    if (counts && view->instance->processes)
        kernel_ptable_cgroup_count(view->instance->processes, view->slot, counts, KERNEL_CGROUP_NODES + 1);
    return counts;
}

// A thread's membership value for node `node` of the view: 0 for the hierarchy's root.
static uint16_t member_value(const View *view, int node) {
    return (uint16_t)(node == (int)hierarchy_of(view->cg, view->slot)->root ? 0 : node + 1);
}

static uint32_t threads_in(const View *view, const uint32_t *counts, int node) {
    return counts ? counts[member_value(view, node)] : 0;
}

// Under the lock: whether `node` or a cgroup below it has a live thread.
static int populated(const View *view, const uint32_t *counts, int node) {
    if (threads_in(view, counts, node)) return 1;
    for (int i = 0; i < KERNEL_CGROUP_NODES; ++i)
        if (view->cg->nodes[i].hierarchy && view->cg->nodes[i].parent == node + 1 && populated(view, counts, i))
            return 1;
    return 0;
}

static int descendants(const KernelCgroups *cg, int node) {
    int count = 0;
    for (int i = 0; i < KERNEL_CGROUP_NODES; ++i)
        if (cg->nodes[i].hierarchy && cg->nodes[i].parent == node + 1) count += 1 + descendants(cg, i);
    return count;
}

// Under the lock: the text of file `f` of `node`. NULL without memory.
static char *show(const View *view, int node, unsigned f, size_t *length) {
    const CgroupFile *file = &files[f];
    const KernelCgroupNode *n = &view->cg->nodes[node];
    const KernelCgroupHierarchy *h = hierarchy_of(view->cg, view->slot);
    Text text = {0};
    switch (file->kind) {
    case K_PROCS:
    case K_TASKS:
    case K_THREADS: {
        int32_t *ids = malloc(KERNEL_PID_SLOTS * sizeof(*ids));
        if (!ids) return NULL;
        int count = 0;
        KernelTask *task = kernel_current;
        if (view->instance->processes && task)
            count = kernel_ptable_cgroup_list(view->instance->processes, task->process->pid, view->slot,
                                              member_value(view, node), file->kind == K_PROCS, ids, KERNEL_PID_SLOTS);
        add(&text, "%s", "");
        for (int i = 0; i < count; ++i) add(&text, "%d\n", ids[i]);
        free(ids);
        break;
    }
    case K_NOTIFY: add(&text, "%d\n", n->notify_on_release); break;
    case K_CLONE: add(&text, "%d\n", n->clone_children); break;
    case K_RELEASE_AGENT: add(&text, "%s\n", h->release_agent); break;
    case K_TEXT: add(&text, "%s", file->text); break;
    case K_INT:
    case K_SIZE:
    case K_QUOTA: add(&text, "%lld\n", (long long)n->values[file->slot]); break;
    case K_MAX:
        if (n->values[file->slot] == INT64_MAX) add(&text, "max\n");
        else add(&text, "%lld\n", (long long)n->values[file->slot]);
        break;
    case K_CPUS:
    case K_ECPUS: add_list(&text, n->cpus); break;
    case K_MEMS:
    case K_EMEMS: add_list(&text, n->mems); break;
    case K_CONTROLLERS: add_controllers(&text, v2_controllers(view->cg, node)); break;
    case K_SUBTREE: add_controllers(&text, n->subtree_control); break;
    case K_EVENTS: {
        uint32_t *counts = member_counts(view);
        add(&text, "populated %d\nfrozen 0\n", populated(view, counts, node));
        free(counts);
        break;
    }
    case K_TYPE: add(&text, "domain\n"); break;
    case K_STAT: add(&text, "nr_descendants %d\nnr_dying_descendants 0\n", descendants(view->cg, node)); break;
    case K_USAGE: add(&text, "0\n"); break;
    case K_OOM: add(&text, "oom_kill_disable %d\nunder_oom 0\noom_kill 0\n", (int)n->values[file->slot]); break;
    case K_NO_SHOW:
        free(text.text);
        return NULL;
    case K_PERCPU:
        for (int cpu = 0, cpus = kernel_online_cpus(); cpu < cpus; ++cpu) add(&text, "0 ");
        add(&text, "\n");
        break;
    default: break;
    }
    if (text.failed) {
        free(text.text);
        return NULL;
    }
    *length = text.length;
    return text.text ? text.text : calloc(1, 1);
}

// ---- What writes do -----------------------------------------------------------------------------

// kstrtoll after the trailing whitespace a write's text may end with: 0 or -LINUX_EINVAL.
static int parse_integer(const char *text, int64_t *out) {
    errno = 0;
    char *end;
    long long value = strtoll(text, &end, 0);
    if (end == text || *end || errno) return -LINUX_EINVAL;
    *out = value;
    return 0;
}

// memparse: a size with an optional K, M, G, T, P or E (powers of 1024), and -1 for no limit.
static int parse_size(const char *text, int64_t *out) {
    if (!strcmp(text, "-1")) {
        *out = PAGE_COUNTER_MAX;
        return 0;
    }
    errno = 0;
    char *end;
    unsigned long long value = strtoull(text, &end, 0);
    if (end == text || errno || *text == '-') return -LINUX_EINVAL;
    static const char units[] = "kmgtpe";
    const char *unit = *end ? strchr(units, tolower((unsigned char)*end)) : NULL;
    if (*end && (!unit || end[1])) return -LINUX_EINVAL;
    for (int shift = unit ? (int)(unit - units + 1) * 10 : 0; shift > 0; shift -= 10) {
        if (value > ULLONG_MAX >> 10) return -LINUX_EINVAL;
        value <<= 10;
    }
    value &= ~UINT64_C(4095); // whole pages
    *out = value > (unsigned long long)PAGE_COUNTER_MAX ? PAGE_COUNTER_MAX : (int64_t)value;
    return 0;
}

// bitmap_parselist: "0-3,5" ("" is none): 0, -LINUX_EINVAL, or -LINUX_ERANGE for a bit at `limit` or
// above (the possible CPUs, which are the online ones here; 64 nodes).
static int parse_list(const char *text, unsigned limit, uint64_t *out) {
    uint64_t mask = 0;
    while (*text) {
        char *end;
        unsigned long first = strtoul(text, &end, 10), last = first;
        if (end == text) return -LINUX_EINVAL;
        if (*end == '-') {
            const char *from = end + 1;
            last = strtoul(from, &end, 10);
            if (end == from || last < first) return -LINUX_EINVAL;
        }
        if (last >= limit) return -LINUX_ERANGE;
        for (unsigned long bit = first; bit <= last; ++bit) mask |= UINT64_C(1) << bit;
        if (*end == ',') ++end;
        else if (*end) return -LINUX_EINVAL;
        text = end;
    }
    *out = mask;
    return 0;
}

// update_cpumask, update_nodemask and cpuset's validate_change for a new mask of `node`: within the
// top cpuset's (EINVAL), its children's within it (EBUSY), within its parent's (EACCES: v1), and not
// emptied while it has members (ENOSPC).
static int cpuset_change(const View *view, int node, int cpus, uint64_t mask) {
    const KernelCgroupNode *n = &view->cg->nodes[node];
    if (is_root(n)) return -LINUX_EACCES; // the top cpuset's are the system's
    const KernelCgroupNode *top = &view->cg->nodes[hierarchy_of(view->cg, view->slot)->root];
    if (mask & ~(cpus ? top->cpus : top->mems)) return -LINUX_EINVAL;
    for (int i = 0; i < KERNEL_CGROUP_NODES; ++i) {
        const KernelCgroupNode *child = &view->cg->nodes[i];
        if (child->hierarchy && child->parent == node + 1 && ((cpus ? child->cpus : child->mems) & ~mask))
            return -LINUX_EBUSY;
    }
    const KernelCgroupNode *parent = &view->cg->nodes[n->parent - 1];
    if (mask & ~(cpus ? parent->cpus : parent->mems)) return -LINUX_EACCES;
    if (!mask && (cpus ? n->cpus : n->mems)) {
        uint32_t *counts = member_counts(view);
        int busy = populated(view, counts, node);
        free(counts);
        if (busy) return -LINUX_ENOSPC;
    }
    return 0;
}

static int controller_v2_named(const char *name, size_t length) {
    for (int c = 0; c < C_COUNT; ++c)
        if (controller_v2_names[c] && strlen(controller_v2_names[c]) == length &&
            !memcmp(controller_v2_names[c], name, length))
            return c;
    return -1;
}

// cgroup_subtree_control_write: "+name" and "-name" words.
static int subtree_write(const View *view, int node, const char *text) {
    KernelCgroupNode *n = &view->cg->nodes[node];
    uint32_t enable = 0, disable = 0;
    while (*text) {
        while (isspace((unsigned char)*text)) ++text;
        if (!*text) break;
        size_t length = strcspn(text, " \t\n");
        int c = controller_v2_named(text + 1, length - 1);
        if (c < 0 || (*text != '+' && *text != '-')) return -LINUX_EINVAL;
        if (*text == '+') enable |= 1u << c, disable &= ~(1u << c);
        else disable |= 1u << c, enable &= ~(1u << c);
        text += length;
    }
    if (enable & ~v2_controllers(view->cg, node)) return -LINUX_ENOENT;
    enable &= ~n->subtree_control;
    disable &= n->subtree_control;
    for (int i = 0; i < KERNEL_CGROUP_NODES; ++i) {
        const KernelCgroupNode *child = &view->cg->nodes[i];
        if (child->hierarchy && child->parent == node + 1 && (child->subtree_control & disable)) return -LINUX_EBUSY;
    }
    // No internal processes: a non-root cgroup with threads gives none of its controllers away.
    if (enable && !is_root(n)) {
        uint32_t *counts = member_counts(view);
        uint32_t threads = threads_in(view, counts, node);
        free(counts);
        if (threads) return -LINUX_EBUSY;
    }
    n->subtree_control = (n->subtree_control | enable) & ~disable;
    return 0;
}

static int capable(int capability) { return kernel_cred_capable(kernel_cred_current(), capability); }

// Under the lock: a write of `text` (its trailing whitespace off) to file `f` of `node`.
static int store(const View *view, int node, unsigned f, const char *text) {
    const CgroupFile *file = &files[f];
    KernelCgroupNode *n = &view->cg->nodes[node];
    KernelCgroupHierarchy *h = hierarchy_of(view->cg, view->slot);
    int64_t value;
    int error;
    switch (file->kind) {
    case K_PROCS:
    case K_TASKS:
    case K_THREADS: {
        if ((error = parse_integer(text, &value))) return error;
        if (value < 0 || value > INT32_MAX) return -LINUX_EINVAL;
        KernelTask *task = kernel_current;
        KernelProcessTable *table = view->instance->processes;
        if (!task || !table) return -LINUX_ESRCH;
        uint16_t to = member_value(view, node);
        if (file->kind == K_THREADS) { // a domain cgroup's threads move with their process
            int32_t tid = value ? (int32_t)value : task->tid;
            int32_t *ids = malloc(KERNEL_PID_SLOTS * sizeof(*ids));
            if (!ids) return -LINUX_ENOMEM;
            int count = kernel_ptable_cgroup_list(table, task->process->pid, view->slot, to, 0, ids, KERNEL_PID_SLOTS);
            int here = 0;
            for (int i = 0; i < count; ++i) here |= ids[i] == tid;
            free(ids);
            return here ? 0 : -LINUX_EOPNOTSUPP;
        }
        if (h->version == 1 && (h->controllers & (1u << C_CPUSET)) && !is_root(n) && (!n->cpus || !n->mems))
            return -LINUX_ENOSPC; // cpuset_can_attach
        if (h->version == 2 && !is_root(n) && n->subtree_control) return -LINUX_EBUSY;
        return kernel_ptable_cgroup_attach(table, task->tid, (int32_t)value, file->kind == K_PROCS, h->version == 1,
                                           view->slot, to);
    }
    case K_NOTIFY:
    case K_CLONE: {
        uint64_t flag;
        errno = 0;
        char *end;
        flag = strtoull(text, &end, 0);
        if (end == text || *end || errno || *text == '-') return -LINUX_EINVAL;
        if (file->kind == K_NOTIFY) n->notify_on_release = flag != 0;
        else n->clone_children = flag != 0;
        return 0;
    }
    case K_RELEASE_AGENT: {
        if (!capable(KERNEL_CAP_SYS_ADMIN)) return -LINUX_EPERM;
        size_t length = strlen(text);
        if (length >= sizeof(h->release_agent)) return -LINUX_EINVAL;
        memcpy(h->release_agent, text, length + 1);
        return 0;
    }
    case K_INT:
        if ((error = parse_integer(text, &value))) return error;
        if (value < file->min || value > file->max) return -LINUX_EINVAL;
        if (!strcmp(file->name, "rt_runtime_us") && value > n->values[files[f - 1].slot]) return -LINUX_EINVAL;
        n->values[file->slot] = value;
        return 0;
    case K_QUOTA: // tg_set_cfs_quota: negative is none (-1), else at least 1 ms
        if ((error = parse_integer(text, &value))) return error;
        if (value >= 0 && (value < file->min || value > file->max)) return -LINUX_EINVAL;
        n->values[file->slot] = value < 0 ? -1 : value;
        return 0;
    case K_SIZE:
        if ((error = parse_size(text, &value))) return error;
        n->values[file->slot] = value;
        return 0;
    case K_MAX:
        if (!strcmp(text, "max")) value = INT64_MAX;
        else if (parse_integer(text, &value) || value < 0) return -LINUX_EINVAL;
        n->values[file->slot] = value;
        return 0;
    case K_CPUS:
    case K_MEMS: {
        uint64_t mask;
        int cpus = file->kind == K_CPUS;
        if ((error = parse_list(text, cpus ? (unsigned)kernel_online_cpus() : 64, &mask))) return error;
        if ((error = cpuset_change(view, node, cpus, mask))) return error;
        if (cpus) n->cpus = mask;
        else n->mems = mask;
        return 0;
    }
    case K_SUBTREE: return subtree_write(view, node, text);
    case K_TYPE: return -LINUX_EOPNOTSUPP; // threaded cgroups are not done
    case K_OOM: // mem_cgroup_oom_control_write
        if ((error = parse_integer(text, &value))) return error;
        if (is_root(n) || (value != 0 && value != 1)) return -LINUX_EINVAL;
        n->values[file->slot] = value;
        return 0;
    case K_USAGE: // cpuacct_usage_write: only a reset
        if ((error = parse_integer(text, &value))) return error;
        return value ? -LINUX_EINVAL : 0;
    default: return -LINUX_EINVAL;
    }
}

// ---- Open files ---------------------------------------------------------------------------------

typedef struct {
    View view;
    int node, file; // file -1: the cgroup's directory
    uint32_t generation;
    unsigned flags;
    int64_t offset;
    char *text; // what a read from offset 0 generated
    size_t length;
} CgroupOpen;

// Under the lock: whether the file's cgroup is still the one it opened.
static int still_there(const CgroupOpen *open) {
    const KernelCgroupNode *node = &open->view.cg->nodes[open->node];
    return node->hierarchy == open->view.slot + 1 && node->generation == open->generation;
}

static int64_t cg_pread(void *object, void *buffer, size_t length, int64_t offset) {
    CgroupOpen *open = object;
    if (open->file < 0) return -LINUX_EISDIR;
    // cgroup_seqfile_show: a file without a show, as cgroup_file_write is EINVAL for one that takes nothing.
    if (offset < 0 || files[open->file].kind == K_NO_SHOW || files[open->file].kind == K_EVENT_CONTROL)
        return -LINUX_EINVAL;
    if (!offset || !open->text) { // seq_file: a read from the start generates the text anew
        lock(open->view.instance);
        int there = still_there(open);
        char *text = there ? show(&open->view, open->node, (unsigned)open->file, &open->length) : NULL;
        unlock(open->view.instance);
        if (!there) return -LINUX_ENODEV;
        if (!text) return -LINUX_ENOMEM;
        free(open->text);
        open->text = text;
    }
    if ((size_t)offset >= open->length) return 0;
    if (length > open->length - (size_t)offset) length = open->length - (size_t)offset;
    memcpy(buffer, open->text + offset, length);
    return (int64_t)length;
}

static int64_t cg_read(void *object, void *buffer, size_t length, unsigned flags) {
    (void)flags;
    CgroupOpen *open = object;
    if ((open->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    int64_t n = cg_pread(object, buffer, length, open->offset);
    if (n > 0) open->offset += n;
    return n;
}

static const KernelFileOps cgroup_file_ops;

// vmpressure_register_event's "level[,mode]".
static int pressure_arguments(const char *text) {
    static const char *const levels[] = {"low", "medium", "critical"}, *const modes[] = {"default", "hierarchy", "local"};
    const char *comma = strchr(text, ',');
    size_t length = comma ? (size_t)(comma - text) : strlen(text);
    int known = 0;
    for (unsigned i = 0; i < 3; ++i) known |= strlen(levels[i]) == length && !memcmp(levels[i], text, length);
    if (!known) return -LINUX_EINVAL;
    if (!comma) return 0;
    for (unsigned i = 0; i < 3; ++i)
        if (!strcmp(modes[i], comma + 1)) return 0;
    return -LINUX_EINVAL;
}

// memcg_write_event_control: "<event_fd> <control_fd> <args>" asks for the eventfd to be signalled on an
// event of the control file of this cgroup: memory.usage_in_bytes or memory.memsw.usage_in_bytes
// crossing the threshold in args, memory.oom_control's out-of-memory state, memory.pressure_level's
// pressure at the level in args. The instance has no memory pressure, no out-of-memory state and no
// usage: none of these happens, so a registration is checked as Linux checks it and kept by nothing
// (refactor/43-android-devices.md, "cgroup").
static int event_control(CgroupOpen *open, const char *text) {
    char *end;
    unsigned long event = strtoul(text, &end, 10);
    if (*end != ' ') return -LINUX_EINVAL;
    unsigned long control = strtoul(end + 1, &end, 10);
    if (*end != ' ' && *end) return -LINUX_EINVAL;
    const char *arguments = *end ? end + 1 : end;
    KernelTask *task = kernel_current;
    KernelFiles *fds = task ? kernel_task_files(task) : NULL;
    if (!fds || event >= GUEST_FD_LIMIT || control >= GUEST_FD_LIMIT) return -LINUX_EBADF;
    GuestFileDescription *event_file = guest_fd_acquire(fds->table, (int)event);
    if (!event_file) return -LINUX_EBADF;
    const GuestFdResource *eventfd = guest_file_resource(event_file);
    char name[64] = "";
    int error = eventfd->ops && eventfd->ops->describe ? eventfd->ops->describe(eventfd->metadata, name, sizeof(name))
                                                       : -LINUX_EINVAL;
    guest_file_release(event_file);
    if (error || strcmp(name, "anon_inode:[eventfd]")) return -LINUX_EINVAL; // eventfd_ctx_fileget
    GuestFileDescription *control_file = guest_fd_acquire(fds->table, (int)control);
    if (!control_file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(control_file);
    error = -LINUX_EINVAL; // not a control file, or not of this cgroup
    if (resource->ops == &cgroup_file_ops) {
        const CgroupOpen *target = resource->metadata;
        int kind = target->file >= 0 ? files[target->file].kind : -1;
        const char *base = target->file >= 0 ? files[target->file].name : "";
        if (target->file < 0 || target->view.cg != open->view.cg || target->view.slot != open->view.slot ||
            target->node != open->node || target->generation != open->generation ||
            files[target->file].controller != C_MEMORY)
            error = -LINUX_EINVAL;
        else if ((target->flags & KOPEN_PATH))
            error = -LINUX_EBADF;
        else if (kind == K_NO_SHOW) // memory.pressure_level
            error = pressure_arguments(arguments);
        else if (kind == K_OOM)
            error = 0;
        else if (!strcmp(base, "usage_in_bytes") || !strcmp(base, "memsw.usage_in_bytes")) {
            int64_t threshold;
            error = parse_size(arguments, &threshold);
        }
    }
    guest_file_release(control_file);
    if (error) return error;
    lock(open->view.instance);
    error = still_there(open) ? 0 : -LINUX_ENODEV;
    unlock(open->view.instance);
    return error;
}

// kernfs: each write is one operation, whatever the offset.
static int64_t cg_write(void *object, const void *bytes, size_t length, unsigned flags) {
    (void)flags;
    CgroupOpen *open = object;
    if (open->file < 0) return -LINUX_EISDIR;
    if (!(open->flags & KOPEN_ACCMODE)) return -LINUX_EBADF;
    if (!length) return 0; // vfs_write: nothing to do
    if (length > 4096) return -LINUX_E2BIG; // larger than a page
    char text[4097];
    memcpy(text, bytes, length);
    text[length] = 0;
    for (size_t end = length; end && isspace((unsigned char)text[end - 1]);) text[--end] = 0; // strstrip
    const char *start = text;
    while (isspace((unsigned char)*start)) ++start;
    int error;
    if (files[open->file].kind == K_EVENT_CONTROL) {
        error = event_control(open, start);
    } else {
        lock(open->view.instance);
        error = still_there(open) ? store(&open->view, open->node, (unsigned)open->file, start) : -LINUX_ENODEV;
        unlock(open->view.instance);
    }
    return error ? error : (int64_t)length;
}

static int64_t cg_lseek(void *object, int64_t offset, int whence) {
    CgroupOpen *open = object;
    int64_t base = whence == 0 ? 0 : whence == 1 ? open->offset : -1;
    if (base < 0 || offset < -base) return -LINUX_EINVAL;
    open->offset = base + offset;
    return open->offset;
}

static int64_t cg_getdents(void *object, void *buffer, size_t capacity) {
    CgroupOpen *open = object;
    if (open->file >= 0) return -LINUX_ENOTDIR;
    lock(open->view.instance);
    if (!still_there(open)) {
        unlock(open->view.instance);
        return -LINUX_ENOENT;
    }
    const KernelCgroups *cg = open->view.cg;
    const KernelCgroupHierarchy *h = hierarchy_of(open->view.cg, open->view.slot);
    const KernelCgroupNode *node = &cg->nodes[open->node];
    size_t written = 0;
    // Entries in order: ".", "..", the files, the children; an entry's offset is its place + 1.
    for (int64_t entry = 0;; ++entry) {
        char name[KERNEL_CGROUP_NAME + 32];
        uint64_t ino;
        uint8_t type;
        if (entry == 0 || entry == 1) {
            snprintf(name, sizeof(name), entry ? ".." : ".");
            ino = inode_of(cg, entry && node->parent ? node->parent - 1 : open->node, -1);
            type = KERNEL_DT_DIR;
        } else if (entry - 2 < FILE_COUNT) {
            unsigned f = (unsigned)(entry - 2);
            if (!present(h, node, f)) continue;
            file_name(h, f, name, sizeof(name));
            ino = inode_of(cg, open->node, (int)f);
            type = KERNEL_DT_REG;
        } else if (entry - 2 - FILE_COUNT < KERNEL_CGROUP_NODES) {
            int child = (int)(entry - 2 - FILE_COUNT);
            if (!cg->nodes[child].hierarchy || cg->nodes[child].parent != open->node + 1) continue;
            snprintf(name, sizeof(name), "%s", cg->nodes[child].name);
            ino = inode_of(cg, child, -1);
            type = KERNEL_DT_DIR;
        } else {
            break;
        }
        if (entry < open->offset) continue;
        size_t n = kernel_dirent64((unsigned char *)buffer + written, capacity - written, ino, entry + 1, type, name);
        if (!n) {
            unlock(open->view.instance);
            return written ? (int64_t)written : -LINUX_EINVAL;
        }
        written += n;
        open->offset = entry + 1;
    }
    unlock(open->view.instance);
    return (int64_t)written;
}

static int cg_fstat(void *object, KernelStat *out) {
    CgroupOpen *open = object;
    lock(open->view.instance);
    stat_of(&open->view, open->node, open->file, out);
    unlock(open->view.instance);
    return 0;
}

static int cg_statfs_of(int version, KernelStatfs *out) {
    *out = (KernelStatfs){.f_type = version == 2 ? 0x63677270 : 0x27e0eb, .f_bsize = 4096, .f_frsize = 4096,
                          .f_namelen = 255};
    return 0;
}

static int cg_fstatfs(void *object, KernelStatfs *out) {
    CgroupOpen *open = object;
    return cg_statfs_of(hierarchy_of(open->view.cg, open->view.slot)->version, out);
}

static uint32_t cg_poll(void *object) {
    (void)object;
    return GUEST_EVENT_DEFAULT_POLL;
}

static int cg_flags(void *object) { return (int)((CgroupOpen *)object)->flags; }

static void cg_close(void *object) {
    CgroupOpen *open = object;
    free(open->text);
    free(open);
}

static int change(const View *view, int node, int file, uint32_t uid, uint32_t gid, uint32_t mode, int change_owner);

// fchmod, fchown, and chmod or chown through /proc/self/fd/N (bionic's fchmodat(AT_SYMLINK_NOFOLLOW)).
static int open_change(CgroupOpen *open, uint32_t uid, uint32_t gid, uint32_t mode, int change_owner) {
    lock(open->view.instance);
    int error = still_there(open) ? change(&open->view, open->node, open->file, uid, gid, mode, change_owner)
                                  : -LINUX_ENOENT;
    unlock(open->view.instance);
    return error;
}

static int cg_fchmod(void *object, uint32_t mode) { return open_change(object, 0, 0, mode, 0); }

static int cg_fchown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    return open_change(object, uid, gid, mode, 1);
}

static const KernelFileOps cgroup_file_ops = {
    .scope = KSCOPE_PROCESS, .get_flags = cg_flags, .read = cg_read, .write = cg_write, .pread = cg_pread,
    .lseek = cg_lseek, .getdents = cg_getdents, .stat = cg_fstat, .statfs = cg_fstatfs, .poll_mask = cg_poll,
    .chmod = cg_fchmod, .chown = cg_fchown, .close = cg_close,
};

// ---- The file system ----------------------------------------------------------------------------

static int cg_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                   const KernelNewOwner *owner, KernelOpened *out) {
    (void)mode, (void)owner;
    View *view = fs;
    int node, file;
    lock(view->instance);
    int error = resolve(view, dir, path, &node, &file);
    uint32_t generation = error ? 0 : view->cg->nodes[node].generation;
    unlock(view->instance);
    if (error) return error == -LINUX_ENOENT && (flags & KOPEN_CREAT) ? -LINUX_EACCES : error;
    unsigned access = (unsigned)(flags & KOPEN_ACCMODE);
    if (file < 0 && access) return -LINUX_EISDIR;
    if (file >= 0 && (flags & KOPEN_DIRECTORY)) return -LINUX_ENOTDIR;
    CgroupOpen *open = calloc(1, sizeof(*open));
    if (!open) return -LINUX_ENOMEM;
    *open = (CgroupOpen){.view = *view, .node = node, .file = file, .generation = generation, .flags = (unsigned)flags};
    *out = (KernelOpened){.resource = {.kind = GUEST_FILE_KERNEL, .ops = &cgroup_file_ops, .metadata = open}};
    return 0;
}

static int cg_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    (void)nofollow;
    View *view = fs;
    int node, file;
    lock(view->instance);
    int error = resolve(view, dir, path, &node, &file);
    if (!error) stat_of(view, node, file, out);
    unlock(view->instance);
    return error;
}

static int cg_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    (void)dir, (void)path;
    View *view = fs;
    return cg_statfs_of(hierarchy_of(view->cg, view->slot)->version, out);
}

// Under the lock: the directory and the last name of `path`.
static int split(const View *view, KernelFsNode dir, const char *path, int *parent, const char **name) {
    const char *slash = strrchr(path, '/');
    *name = slash ? slash + 1 : path;
    if (!**name) return -LINUX_EEXIST; // the mount's root
    int file = -1;
    if (!slash) {
        *parent = node_at(view, dir);
        return *parent < 0 ? -LINUX_ENOENT : 0;
    }
    char prefix[KERNEL_PATH_MAX];
    size_t length = (size_t)(slash - path);
    if (length >= sizeof(prefix)) return -LINUX_ENAMETOOLONG;
    memcpy(prefix, path, length);
    prefix[length] = 0;
    int error = resolve(view, dir, prefix, parent, &file);
    return error ? error : file >= 0 ? -LINUX_ENOTDIR : 0;
}

static int depth_of(const KernelCgroups *cg, int node) {
    int depth = 0;
    for (const KernelCgroupNode *n = &cg->nodes[node]; n->parent; n = &cg->nodes[n->parent - 1]) ++depth;
    return depth;
}

static int cg_mkdir(void *fs, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    View *view = fs;
    lock(view->instance);
    int parent;
    const char *name;
    int error = split(view, dir, path, &parent, &name);
    KernelCgroups *cg = view->cg;
    const KernelCgroupHierarchy *h = hierarchy_of(cg, view->slot);
    if (!error && (child_named(cg, parent, name, strlen(name)) >= 0 || file_named(h, &cg->nodes[parent], name) >= 0))
        error = -LINUX_EEXIST;
    if (!error && strchr(name, '\n')) error = -LINUX_EINVAL;
    if (!error && strlen(name) >= KERNEL_CGROUP_NAME) error = -LINUX_ENAMETOOLONG;
    if (!error && h->version == 2) { // cgroup_check_hierarchy_limits
        int depth = depth_of(cg, parent) + 1;
        for (int at = parent; at >= 0 && !error; at = cg->nodes[at].parent - 1) {
            const KernelCgroupNode *n = &cg->nodes[at];
            if (descendants(cg, at) >= n->values[0] || depth - depth_of(cg, at) > n->values[1]) error = -LINUX_EAGAIN;
        }
    }
    if (!error) {
        uint32_t uid = owner ? owner->uid : 0, gid = owner ? owner->gid : 0;
        int made = make_node(cg, view->slot, parent, name, uid, gid, mode & 07777);
        if (made < 0) error = made;
    }
    unlock(view->instance);
    return error;
}

static int cg_unlink(void *fs, KernelFsNode dir, const char *path, int remove_directory) {
    View *view = fs;
    lock(view->instance);
    int node, file;
    int error = resolve(view, dir, path, &node, &file);
    KernelCgroups *cg = view->cg;
    if (!error && file >= 0) error = remove_directory ? -LINUX_ENOTDIR : -LINUX_EPERM;
    else if (!error && !remove_directory) error = -LINUX_EISDIR;
    else if (!error && is_root(&cg->nodes[node])) error = -LINUX_EBUSY;
    if (!error) {
        uint32_t *counts = member_counts(view);
        if (threads_in(view, counts, node) || descendants(cg, node)) error = -LINUX_EBUSY;
        free(counts);
    }
    if (!error) cg->nodes[node].hierarchy = 0;
    unlock(view->instance);
    return error;
}

// Under the lock: chmod (`change_owner` 0) or chown of `node`'s directory (`file` -1) or file.
static int change(const View *view, int node, int file, uint32_t uid, uint32_t gid, uint32_t mode, int change_owner) {
    KernelCgroups *cg = view->cg;
    if (file < 0) {
        KernelCgroupNode *n = &cg->nodes[node];
        if (change_owner) n->uid = uid, n->gid = gid;
        n->mode = mode & 07777;
        return 0;
    }
    KernelCgroupOwner *owner = (KernelCgroupOwner *)owner_of(cg, node, file);
    for (unsigned i = 0; i < KERNEL_CGROUP_OWNERS && !owner; ++i) {
        KernelCgroupOwner *entry = &cg->owners[i];
        if (entry->node && entry->generation == cg->nodes[entry->node - 1].generation &&
            cg->nodes[entry->node - 1].hierarchy)
            continue; // still a file's
        owner = entry;
        *owner = (KernelCgroupOwner){.node = (uint16_t)(node + 1), .file = (uint16_t)file,
                                     .generation = cg->nodes[node].generation, .uid = cg->nodes[node].file_uid,
                                     .gid = cg->nodes[node].file_gid, .mode = files[file].mode};
    }
    if (!owner) return -LINUX_ENOSPC;
    if (change_owner) owner->uid = uid, owner->gid = gid;
    owner->mode = mode & 07777;
    return 0;
}

static int set_owner(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                     int change_owner) {
    View *view = fs;
    lock(view->instance);
    int node, file;
    int error = resolve(view, dir, path, &node, &file);
    if (!error) error = change(view, node, file, uid, gid, mode, change_owner);
    unlock(view->instance);
    return error;
}

static int cg_chown(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode,
                    int nofollow) {
    (void)nofollow;
    return set_owner(fs, dir, path, uid, gid, mode, 1);
}

static int cg_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    (void)nofollow;
    return set_owner(fs, dir, path, 0, 0, mode, 0);
}

static int cg_owns(void *fs, const GuestFdResource *file) {
    const View *view = fs;
    if (!file || file->ops != &cgroup_file_ops) return 0;
    const CgroupOpen *open = file->metadata;
    return open->view.cg == view->cg && open->view.slot == view->slot;
}

// Under the lock: the path of `node` from its hierarchy's root, "/" for the root.
static int path_of(const KernelCgroups *cg, int node, char *out, size_t cap) {
    char path[KERNEL_PATH_MAX] = "";
    for (const KernelCgroupNode *n = &cg->nodes[node]; n->parent; n = &cg->nodes[n->parent - 1]) {
        char step[KERNEL_PATH_MAX];
        int length = snprintf(step, sizeof(step), "/%s%s", n->name, path);
        if (length < 0 || (size_t)length >= sizeof(step)) return -LINUX_ENAMETOOLONG;
        memcpy(path, step, (size_t)length + 1);
    }
    int length = snprintf(out, cap, "%s", *path ? path : "/");
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// ---- /proc ---------------------------------------------------------------------------------------

static int nodes_of(const KernelCgroups *cg, unsigned slot) {
    int count = 0;
    for (unsigned n = 0; n < KERNEL_CGROUP_NODES; ++n) count += cg->nodes[n].hierarchy == slot + 1;
    return count;
}

char *kernel_cgroup_proc_show(Instance *instance, const uint16_t cgroup[KERNEL_CGROUP_HIERARCHIES], size_t *length) {
    Text text = {0};
    KernelCgroups *cg = instance ? instance->cgroups : NULL;
    if (cg) lock(instance);
    int v2 = -1;
    for (unsigned s = KERNEL_CGROUP_HIERARCHIES; cg && s-- > 0;) {
        const KernelCgroupHierarchy *h = hierarchy_of(cg, s);
        if (!h->used) continue;
        if (h->version == V2) {
            v2 = (int)s;
            continue;
        }
        add(&text, "%u:", s + 1);
        int first = 1;
        for (int c = 0; c < C_COUNT; ++c) {
            if (!(h->controllers & (1u << c))) continue;
            add(&text, "%s%s", first ? "" : ",", controller_names[c]);
            first = 0;
        }
        if (h->name[0]) add(&text, "%sname=%s", first ? "" : ",", h->name);
        char where[KERNEL_PATH_MAX];
        if (path_of(cg, cgroup[s] ? cgroup[s] - 1 : h->root, where, sizeof(where))) snprintf(where, sizeof(where), "/");
        add(&text, ":%s\n", where);
    }
    if (v2 >= 0) {
        char where[KERNEL_PATH_MAX];
        unsigned s = (unsigned)v2;
        if (path_of(cg, cgroup[s] ? cgroup[s] - 1 : hierarchy_of(cg, s)->root, where, sizeof(where)))
            snprintf(where, sizeof(where), "/");
        add(&text, "0::%s\n", where);
    }
    if (cg) unlock(instance);
    if (!text.text) add(&text, "%s", "");
    if (text.failed) {
        free(text.text);
        return NULL;
    }
    *length = text.length;
    return text.text;
}

char *kernel_cgroup_proc_list(Instance *instance, size_t *length) {
    Text text = {0};
    KernelCgroups *cg = instance ? instance->cgroups : NULL;
    add(&text, "#subsys_name\thierarchy\tnum_cgroups\tenabled\n");
    if (cg) lock(instance);
    int v2 = -1;
    for (unsigned s = 0; cg && s < KERNEL_CGROUP_HIERARCHIES; ++s)
        if (hierarchy_of(cg, s)->used && hierarchy_of(cg, s)->version == V2) v2 = (int)s;
    for (int c = 0; c < C_COUNT; ++c) {
        int slot = -1;
        for (unsigned s = 0; cg && s < KERNEL_CGROUP_HIERARCHIES; ++s) {
            const KernelCgroupHierarchy *h = hierarchy_of(cg, s);
            if (h->used && h->version == V1 && (h->controllers & (1u << c))) slot = (int)s;
        }
        int count = slot >= 0 ? nodes_of(cg, (unsigned)slot) : v2 >= 0 ? nodes_of(cg, (unsigned)v2) : 1;
        add(&text, "%s\t%d\t%d\t1\n", controller_names[c], slot + 1, count);
    }
    if (cg) unlock(instance);
    if (text.failed) {
        free(text.text);
        return NULL;
    }
    *length = text.length;
    return text.text;
}

uint64_t kernel_cgroup_cpus_allowed(Instance *instance, int32_t tid) {
    uint64_t cpus = all_cpus();
    KernelCgroups *cg = instance ? instance->cgroups : NULL;
    if (!cg || !instance->processes) return cpus;
    lock(instance);
    for (unsigned s = 0; s < KERNEL_CGROUP_HIERARCHIES; ++s) {
        const KernelCgroupHierarchy *h = hierarchy_of(cg, s);
        if (!h->used || h->version != V1 || !(h->controllers & (1u << C_CPUSET))) continue;
        uint16_t member = kernel_ptable_cgroup_of(instance->processes, tid, s);
        int node = member ? member - 1 : h->root;
        if (node < KERNEL_CGROUP_NODES && cg->nodes[node].hierarchy == s + 1) cpus = cg->nodes[node].cpus;
        break;
    }
    unlock(instance);
    return cpus;
}

static int cg_describe_file(void *fs, const GuestFdResource *file, char *out, size_t cap) {
    if (!cg_owns(fs, file)) return -LINUX_ENOENT;
    const CgroupOpen *open = file->metadata;
    View *view = fs;
    lock(view->instance);
    int error = path_of(view->cg, open->node, out, cap);
    if (!error && open->file >= 0) {
        char name[96];
        file_name(hierarchy_of(view->cg, view->slot), (unsigned)open->file, name, sizeof(name));
        size_t used = strlen(out);
        int length = snprintf(out + used, cap - used, "%s%s", used > 1 ? "/" : "", name);
        if (length < 0 || (size_t)length >= cap - used) error = -LINUX_ENAMETOOLONG;
    }
    unlock(view->instance);
    return error;
}

static int cg_describe(void *fs, KernelFsNode node, char *out, size_t cap) {
    View *view = fs;
    lock(view->instance);
    int at = node_at(view, node);
    int error = at < 0 ? -LINUX_ENOENT : path_of(view->cg, at, out, cap);
    unlock(view->instance);
    return error;
}

static int cg_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    if (!cg_owns(fs, file)) return -LINUX_ENOTDIR;
    const CgroupOpen *open = file->metadata;
    if (open->file >= 0) return -LINUX_ENOTDIR;
    *out = (KernelFsNode){.handle = (uint64_t)open->node + 1, .aux = open->generation};
    return 0;
}

static void cg_node_release(void *fs, KernelFsNode node) { (void)fs, (void)node; }

static int cg_snapshot(void *fs, KernelFsSnapshot *out) {
    (void)fs;
    snprintf(out->identity, sizeof(out->identity), "cgroup hierarchies are not recorded");
    return -LINUX_ENOTSUP;
}

static const KernelFsOps cgroup_fs_ops = {
    .open = cg_open, .stat = cg_stat, .statfs = cg_statfs, .mkdir = cg_mkdir, .unlink = cg_unlink,
    .chmod = cg_chmod, .chown = cg_chown, .describe = cg_describe, .node_of = cg_node_of,
    .node_release = cg_node_release, .owns = cg_owns, .describe_file = cg_describe_file, .snapshot = cg_snapshot,
};

// ---- Mounting -----------------------------------------------------------------------------------

typedef struct {
    int version;
    uint32_t controllers;
    int none, all, noprefix, clone_children;
    char name[32];
    char release_agent[128];
} Options;

static int controller_named(const char *name) {
    for (int c = 0; c < C_COUNT; ++c)
        if (!strcmp(controller_names[c], name)) return c;
    return -1;
}

// cgroup1_parse_param and cgroup2_parse_param, over mount(2)'s options string.
static int parse_options(const char *data, Options *options) {
    static const char *const sb_flags[] = {"ro", "rw", "sync", "async", "dirsync", "silent", "lazytime", "nolazytime"};
    char copy[512];
    if (data && strlen(data) >= sizeof(copy)) return -LINUX_EINVAL;
    snprintf(copy, sizeof(copy), "%s", data ? data : "");
    for (char *save = NULL, *word = strtok_r(copy, ",", &save); word; word = strtok_r(NULL, ",", &save)) {
        int flag = 0;
        for (size_t i = 0; i < sizeof(sb_flags) / sizeof(sb_flags[0]); ++i) flag |= !strcmp(word, sb_flags[i]);
        if (flag) continue;
        if (options->version == 2) {
            static const char *const v2[] = {"nsdelegate", "favordynmods", "memory_localevents",
                                             "memory_recursiveprot", "memory_hugetlb_accounting", "pids_localevents"};
            int known = 0;
            for (size_t i = 0; i < sizeof(v2) / sizeof(v2[0]); ++i) known |= !strcmp(word, v2[i]);
            if (!known) return -LINUX_EINVAL;
            continue;
        }
        int c = controller_named(word);
        if (c >= 0) options->controllers |= 1u << c;
        else if (!strcmp(word, "none")) options->none = 1;
        else if (!strcmp(word, "all")) options->all = 1;
        else if (!strcmp(word, "noprefix")) options->noprefix = 1;
        else if (!strcmp(word, "clone_children")) options->clone_children = 1;
        else if (!strcmp(word, "xattr") || !strcmp(word, "cpuset_v2_mode")) continue;
        else if (!strncmp(word, "name=", 5)) {
            const char *name = word + 5;
            if (!*name || strlen(name) >= sizeof(options->name) || strspn(name, "abcdefghijklmnopqrstuvwxyz"
                                                                                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                                                                   "0123456789._-") != strlen(name))
                return -LINUX_EINVAL;
            snprintf(options->name, sizeof(options->name), "%s", name);
        } else if (!strncmp(word, "release_agent=", 14)) {
            if (strlen(word + 14) >= sizeof(options->release_agent)) return -LINUX_EINVAL;
            snprintf(options->release_agent, sizeof(options->release_agent), "%s", word + 14);
        } else {
            return -LINUX_EINVAL; // "Unknown subsys name"
        }
    }
    if (options->version == 2) return 0;
    // cgroup1_validate_fs_context.
    if (options->all && (options->none || options->controllers)) return -LINUX_EINVAL;
    if (!options->controllers && !options->none && !options->name[0]) options->all = 1;
    if (options->all) options->controllers = (1u << C_COUNT) - 1;
    if (options->noprefix && (options->controllers & ~(1u << C_CPUSET))) return -LINUX_EINVAL;
    if (options->controllers && options->none) return -LINUX_EINVAL;
    if (!options->controllers && !options->name[0]) return -LINUX_EINVAL; // none without a name
    return 0;
}

// Under the lock: the hierarchy for `options` (cgroup1_root_to_use, cgroup_get_tree), made when
// there is none: its slot, or a negative Linux errno.
static int hierarchy_for(KernelCgroups *cg, const Options *options) {
    if (options->version == 2) {
        for (unsigned s = 0; s < KERNEL_CGROUP_HIERARCHIES; ++s)
            if (cg->hierarchies[s].used && cg->hierarchies[s].version == 2) return (int)s;
    } else {
        for (unsigned s = 0; s < KERNEL_CGROUP_HIERARCHIES; ++s) {
            const KernelCgroupHierarchy *h = &cg->hierarchies[s];
            if (!h->used || h->version != 1) continue;
            int name_match = 0;
            if (options->name[0]) {
                if (strcmp(options->name, h->name)) continue;
                name_match = 1;
            }
            if ((options->controllers || options->none) && options->controllers != h->controllers) {
                if (!name_match) continue;
                return -LINUX_EBUSY;
            }
            return (int)s;
        }
        // A new one: its controllers in no other v1 hierarchy, nor enabled in v2's.
        for (unsigned s = 0; s < KERNEL_CGROUP_HIERARCHIES; ++s) {
            const KernelCgroupHierarchy *h = &cg->hierarchies[s];
            if (h->used && h->version == 1 && (h->controllers & options->controllers)) return -LINUX_EBUSY;
        }
        for (int i = 0; i < KERNEL_CGROUP_NODES; ++i) {
            const KernelCgroupNode *n = &cg->nodes[i];
            uint32_t v2 = options->controllers & ~(1u << C_CPUACCT);
            if (options->controllers & (1u << C_CPUACCT)) v2 |= 1u << C_CPU;
            if (n->hierarchy && cg->hierarchies[n->hierarchy - 1].version == 2 && (n->subtree_control & v2))
                return -LINUX_EBUSY;
        }
    }
    unsigned slot = 0;
    while (slot < KERNEL_CGROUP_HIERARCHIES && cg->hierarchies[slot].used) ++slot;
    if (slot == KERNEL_CGROUP_HIERARCHIES) return -LINUX_ENOSPC;
    KernelCgroupHierarchy *h = &cg->hierarchies[slot];
    *h = (KernelCgroupHierarchy){.used = 1, .version = (uint8_t)options->version, .noprefix = (uint8_t)options->noprefix,
                                 .clone_children = (uint8_t)options->clone_children,
                                 .controllers = options->version == 1 ? options->controllers : 0};
    snprintf(h->name, sizeof(h->name), "%s", options->name);
    snprintf(h->release_agent, sizeof(h->release_agent), "%s", options->release_agent);
    int root = make_node(cg, slot, -1, "", 0, 0, 0755);
    if (root < 0) {
        h->used = 0;
        return root;
    }
    h->root = (uint16_t)root;
    return (int)slot;
}

static int mount_version(struct Instance *instance, const char *data, KernelMountRecord *record, int version,
                         int cpuset) {
    if (!instance || !instance->cgroups || !instance->processes) return -LINUX_ENODEV;
    Options options = {.version = version};
    if (cpuset) { // cpuset_init_fs_context
        options.controllers = 1u << C_CPUSET;
        options.noprefix = 1;
        snprintf(options.release_agent, sizeof(options.release_agent), "/sbin/cpuset_release_agent");
    }
    int error = parse_options(data, &options);
    if (error) return error;
    lock(instance);
    int slot = hierarchy_for(instance->cgroups, &options);
    unlock(instance);
    if (slot < 0) return slot;
    record->key = (uint32_t)slot;
    return 0;
}

static int cgroup1_mount(struct Instance *instance, GuestFdTable *files_table, const char *source, const char *data,
                         KernelMountRecord *record) {
    (void)files_table, (void)source;
    return mount_version(instance, data, record, 1, 0);
}

static int cgroup2_mount(struct Instance *instance, GuestFdTable *files_table, const char *source, const char *data,
                         KernelMountRecord *record) {
    (void)files_table, (void)source;
    return mount_version(instance, data, record, 2, 0);
}

static int cpuset_mount(struct Instance *instance, GuestFdTable *files_table, const char *source, const char *data,
                        KernelMountRecord *record) {
    (void)files_table, (void)source;
    return mount_version(instance, data, record, 1, 1);
}

// A hierarchy outlives its mounts (refactor/43-android-devices.md, "cgroup").
static void cg_unmount(struct Instance *instance, const KernelMountRecord *record, int force) {
    (void)instance, (void)record, (void)force;
}

static int cg_attach(struct Instance *instance, const KernelMountRecord *record, void **fs, const KernelFsOps **ops,
                     KernelFsNode *root, const struct KernelFiles *files) {
    (void)files;
    if (!instance || !instance->cgroups || record->key >= KERNEL_CGROUP_HIERARCHIES ||
        !instance->cgroups->hierarchies[record->key].used)
        return -LINUX_ENODEV;
    View *view = malloc(sizeof(*view));
    if (!view) return -LINUX_ENOMEM;
    *view = (View){.instance = instance, .cg = instance->cgroups, .slot = record->key};
    *fs = view;
    *ops = &cgroup_fs_ops;
    *root = (KernelFsNode){0};
    return 0;
}

static void cg_detach(void *fs) { free(fs); }

const KernelFsType kernel_cgroup_fs_type = {
    .name = "cgroup", .nodev = 1, .mount = cgroup1_mount, .unmount = cg_unmount, .attach = cg_attach,
    .detach = cg_detach,
};
const KernelFsType kernel_cgroup2_fs_type = {
    .name = "cgroup2", .nodev = 1, .mount = cgroup2_mount, .unmount = cg_unmount, .attach = cg_attach,
    .detach = cg_detach,
};
const KernelFsType kernel_cpuset_fs_type = {
    .name = "cpuset", .nodev = 1, .mount = cpuset_mount, .unmount = cg_unmount, .attach = cg_attach,
    .detach = cg_detach,
};
