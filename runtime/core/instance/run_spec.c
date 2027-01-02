#include "run_spec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Makes room for one more item of `size` bytes in *items, which holds `count`. Capacities are the
// powers of two, so the count alone says when to grow.
static int grow(void **items, size_t count, size_t size) {
    if (count && (count & (count - 1))) return 0;
    size_t capacity = count ? count * 2 : 1;
    void *grown = realloc(*items, capacity * size);
    if (!grown) return -1;
    *items = grown;
    return 0;
}

int run_strings_add(RunStrings *strings, const char *item) {
    void *items = strings->items;
    if (grow(&items, strings->count, sizeof(*strings->items))) return -1;
    strings->items = items;
    strings->items[strings->count++] = item;
    return 0;
}

int run_spec_add_mount(RunSpec *spec, const RunMount *mount) {
    void *items = spec->mounts;
    if (grow(&items, spec->mount_count, sizeof(*spec->mounts))) return -1;
    spec->mounts = items;
    spec->mounts[spec->mount_count++] = *mount;
    return 0;
}

int run_spec_add_serial(RunSpec *spec, const RunSerial *serial) {
    void *items = spec->serials;
    if (grow(&items, spec->serial_count, sizeof(*spec->serials))) return -1;
    spec->serials = items;
    spec->serials[spec->serial_count++] = *serial;
    return 0;
}

const char run_image_scratch[] = "scratch";

bool run_spec_empty_root(const RunSpec *spec) {
    return spec->root_kind == RUN_ROOT_UNNAMED ||
           (spec->root_kind == RUN_ROOT_IMAGE && spec->image && !strcmp(spec->image, run_image_scratch));
}

static int refuse(char *message, size_t capacity, const char *setting, const char *why) {
    snprintf(message, capacity, "%s%s%s", setting, *setting ? ": " : "", why);
    return -1;
}

static int unavailable(char *message, size_t capacity, const char *setting) {
    return refuse(message, capacity, setting, "is not available on this host yet");
}

int run_gui_parse(const char *gui, RunGui *out, char *message, size_t capacity) {
    *out = (RunGui){.wayland = gui != NULL};
    if (!gui) return 0;
    const char *at = gui;
    while (*at) {
        size_t length = strcspn(at, ",");
        char item[64];
        if (length >= sizeof(item)) return refuse(message, capacity, "--gui", "a setting is too long");
        memcpy(item, at, length);
        item[length] = 0;
        at += length + (at[length] == ',');
        char *value = strchr(item, '=');
        if (!value) {
            if (!*item) continue;
            if (out->display[0] || length >= sizeof(out->display))
                return refuse(message, capacity, "--gui", "names more than one display");
            memcpy(out->display, item, length + 1);
            continue;
        }
        *value++ = 0;
        if (!strcmp(item, "screen")) {
            char *end;
            unsigned long width = strtoul(value, &end, 10), height = 0;
            if (end != value && *end == 'x') {
                const char *second = end + 1;
                height = strtoul(second, &end, 10);
                if (end == second) height = 0;
            }
            if (*end || !width || !height || width > 8192 || height > 8192)
                return refuse(message, capacity, "--gui=screen", "takes WIDTHxHEIGHT, each 1 to 8192");
            out->screen_width = (uint32_t)width;
            out->screen_height = (uint32_t)height;
        } else if (!strcmp(item, "wayland")) {
            if (strcmp(value, "on") && strcmp(value, "off"))
                return refuse(message, capacity, "--gui=wayland", "is on or off");
            out->wayland = !strcmp(value, "on");
        } else {
            snprintf(message, capacity, "--gui: unknown setting %s", item);
            return -1;
        }
    }
    if (!strcmp(out->display, "host")) out->wayland = false;
    return 0;
}

int run_spec_check(const RunSpec *spec, const RunHost *host, char *message, size_t capacity) {
    char text[160];
    if (spec->standby && (!spec->handoff || !spec->restore || spec->detach || spec->tty || spec->interactive))
        return refuse(message, capacity, "--standby", "requires a foreground --handoff restore with dedicated stdin");
    if (spec->handoff) {
        if (!host->snapshot || spec->root_kind != RUN_ROOT_PACK || !spec->root.host ||
            strstr(spec->root.host, "://") || (spec->restore && strstr(spec->restore, "://")))
            return refuse(message, capacity, "--handoff", "requires a local root pack and local snapshot files");
        if (spec->mount_count || spec->upper || spec->remap.count)
            return refuse(message, capacity, "--handoff", "cannot use -v, --upper or --remap");
    }
    if (spec->platform && strcmp(spec->platform, host->platform) &&
        !(host->handoff_platform && !strcmp(spec->platform, host->handoff_platform))) {
        snprintf(text, sizeof(text), "this vmia runs %s", host->platform);
        return refuse(message, capacity, "--platform", text);
    }
    if (spec->sandbox) {
        size_t used = 0;
        const char *const *known = host->sandboxes;
        for (; *known && strcmp(*known, spec->sandbox); ++known)
            if (used < sizeof(text))
                used += (size_t)snprintf(text + used, sizeof(text) - used, "%s%s", used ? ", " : "this host takes ", *known);
        if (!*known) return refuse(message, capacity, "--sandbox", text);
    }
    if (spec->restore && !host->snapshot) return unavailable(message, capacity, "vmia restore");
    if (spec->name && !host->names) return unavailable(message, capacity, "--name");
    if (spec->detach && !host->detach) return unavailable(message, capacity, "-d");
    if (spec->publish.count && !host->publish) return unavailable(message, capacity, "-p");
    if (spec->gui && !host->gui) return unavailable(message, capacity, "--gui");
    if (spec->gui && !strcmp(spec->gui, "host") && !host->gui_host)
        return refuse(message, capacity, "--gui=host", "host display bridge is only available on macOS");
    RunGui gui;
    if (run_gui_parse(spec->gui, &gui, message, capacity)) return -1;
    if (gui.screen_width && !host->gui_screen) return unavailable(message, capacity, "--gui=screen");
    if (spec->gpu && !host->gpu) return unavailable(message, capacity, "--gpu");
    if (spec->audio && !host->audio) return unavailable(message, capacity, "--audio");
    if (spec->serial_count && !host->serial) return unavailable(message, capacity, "--serial");
    if (spec->boot_darwin && !host->boot_darwin) return unavailable(message, capacity, "boot-darwin");
    if (spec->vp_key_fd && !spec->boot_darwin)
        return refuse(message, capacity, "--vp-key-fd", "requires --boot or boot-darwin");
    if (spec->isa && !host->isa_aarch64)
        return refuse(message, capacity, "--isa",
                      "this host runs no AArch64 code inside an x86-64 guest's processes (an x86-64 Linux host does)");
    if (spec->egress && (!strncmp(spec->egress, "ws://", 5) || !strncmp(spec->egress, "wss://", 6)) &&
        !host->relay_egress)
        return refuse(message, capacity, "--egress", "a Wisp relay is the WebAssembly host's way out; this host's is direct, socks5:// or http://");
    if (!host->cache_policy) {
        if (spec->root_kind == RUN_ROOT_DIRECTORY && spec->root.cache != RUN_CACHE_DEFAULT)
            return unavailable(message, capacity, "--root with cache=");
        for (size_t i = 0; i < spec->mount_count; ++i)
            if (spec->mounts[i].cache != RUN_CACHE_DEFAULT) return unavailable(message, capacity, "-v with cache=");
    }
    for (size_t i = 0; i < spec->mount_count; ++i) {
        const RunMount *mount = &spec->mounts[i];
        if (!mount->cloudfs) continue;
        if (!host->cloudfs) return unavailable(message, capacity, "-v with cloudfs=");
        if (mount->read_only || mount->cache != RUN_CACHE_DEFAULT)
            return refuse(message, capacity, "-v", "cloudfs= takes no other mode");
        // The volume's first contents are read from the snapshot before anything runs.
        if (spec->restore && strstr(spec->restore, "://"))
            return refuse(message, capacity, "-v", "cloudfs= goes with a snapshot in a local file");
    }
    // The root. No host carries an image yet but the empty one, where it has that, and the images
    // by name of a host that has them.
    bool pack = spec->root_kind == RUN_ROOT_PACK;
    if (pack && !host->pack_root) return unavailable(message, capacity, "--root with a rootfs pack");
    if (spec->root_kind != RUN_ROOT_DIRECTORY && !pack && !(host->empty_root && run_spec_empty_root(spec)) &&
        !(host->images && spec->image && !spec->restore)) {
        if (spec->restore)
            return refuse(message, capacity, "", "a restore needs the root the guest ran in: name it with --root");
        if (!spec->image)
            return refuse(message, capacity, "", "this vmia carries no default environment yet: name the guest's root with --root");
        return refuse(message, capacity, spec->image, "this vmia carries no images yet: name the guest's root with --root");
    }
    if (pack && spec->root.immutable)
        return refuse(message, capacity, "--root", "a rootfs pack never changes: :immutable is for a directory, :ro is the pack alone");
    if (pack && spec->root.cache != RUN_CACHE_DEFAULT)
        return refuse(message, capacity, "--root", "cache= is for a directory: a rootfs pack's names never change");
    if (spec->upper && spec->root_kind != RUN_ROOT_DIRECTORY && !pack)
        return refuse(message, capacity, "--upper", "it takes what the guest changes of the root --root names");
    // A snapshot has its program; boot-darwin defaults to /sbin/launchd.
    if (!spec->restore && !spec->boot_darwin && !spec->argv.count)
        return refuse(message, capacity, "", "name the program to run in the root");
    return 0;
}

const char *run_spec_trace(const RunSpec *spec) {
    return !spec->trace ? NULL : *spec->trace ? spec->trace : "all";
}

const char *run_spec_sandbox(const RunSpec *spec, const RunHost *host) {
    return spec->sandbox ? spec->sandbox : host->sandboxes[0];
}

int run_spec_remap(const RunSpec *spec, char **out) { return run_strings_remap(&spec->remap, out); }

int run_strings_remap(const RunStrings *remap, char **out) {
    *out = NULL;
    if (!remap->count) return 0;
    size_t size = 1;
    for (size_t i = 0; i < remap->count; ++i) size += strlen(remap->items[i]) + 1;
    char *list = calloc(1, size);
    if (!list) return -1;
    for (size_t i = 0; i < remap->count; ++i) {
        if (i) strcat(list, ",");
        strcat(list, remap->items[i]);
    }
    *out = list;
    return 0;
}

// The entry of `environment` that sets the name `setting` starts with (up to its "=" or its end).
static const char *lookup(char *const *environment, const char *setting) {
    size_t length = strcspn(setting, "=");
    for (; environment && *environment; ++environment)
        if (!strncmp(*environment, setting, length) && (*environment)[length] == '=') return *environment;
    return NULL;
}

// Sets one variable in `out`, in place of an earlier setting of the same name.
static int set(RunStrings *out, const char *setting) {
    size_t length = strcspn(setting, "=");
    for (size_t i = 0; i < out->count; ++i)
        if (!strncmp(out->items[i], setting, length) && out->items[i][length] == '=') {
            out->items[i] = setting;
            return 0;
        }
    return run_strings_add(out, setting);
}

int run_spec_environment(const RunSpec *spec, char *const *caller, RunStrings *out) {
    static const char *const own[] = {"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", "HOME=/root",
                                      "LANG=C.UTF-8"};
    *out = (RunStrings){0};
    int failed = 0;
    if (spec->env_host) {
        for (char *const *entry = caller; entry && *entry && !failed; ++entry) failed = set(out, *entry);
    } else {
        for (size_t i = 0; i < sizeof(own) / sizeof(*own) && !failed; ++i) failed = set(out, own[i]);
        const char *term = lookup(caller, "TERM");
        if (term && !failed) failed = set(out, term);
    }
    RunGui gui;
    char ignored[8];
    if (spec->gui && !run_gui_parse(spec->gui, &gui, ignored, sizeof(ignored)) && gui.wayland && !failed) {
        failed = set(out, "XDG_RUNTIME_DIR=" RUN_DISPLAY_RUNTIME_DIR);
        if (!failed) failed = set(out, "WAYLAND_DISPLAY=" RUN_DISPLAY_WAYLAND);
        if (!failed) failed = set(out, "DISPLAY=:0");
    }
    if (spec->gpu && !failed) failed = set(out, "LD_LIBRARY_PATH=/usr/lib/vmia");
    for (size_t i = 0; i < spec->env.count && !failed; ++i) {
        const char *setting = spec->env.items[i];
        // A bare name passes the caller's value on, and is nothing when the caller has none.
        if (!strchr(setting, '=')) setting = lookup(caller, setting);
        if (setting) failed = set(out, setting);
    }
    if (failed) {
        free(out->items);
        *out = (RunStrings){0};
    }
    return failed;
}

void run_spec_free(RunSpec *spec) {
    free(spec->mounts);
    free(spec->serials);
    free(spec->argv.items);
    free(spec->env.items);
    free(spec->publish.items);
    free(spec->debug.items);
    free(spec->remap.items);
    *spec = (RunSpec){0};
}
