#ifndef ELF_RUNTIME_CORE_INSTANCE_RUN_SPEC_H
#define ELF_RUNTIME_CORE_INSTANCE_RUN_SPEC_H

// What one instance is started with (refactor/31-cli.md): the result of the one command line
// (cli/command.h), the same on every host. A host starts an instance from it and reads nothing
// else: no environment variable, no second set of options.
//
// It holds the settings as the user wrote them where a part of the runtime owns their syntax
// (the egress setting, the DNS rules, the CPU baseline, the instruction policy, the identity):
// that part parses them when the instance starts, and reports what is wrong with them.
//
// The strings are not the specification's: they point into the command line, or wherever the
// one that filled it in keeps them. The arrays are its own (run_spec_free).

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

// What the guest's root file system is.
typedef enum {
    RUN_ROOT_UNNAMED,   // none named: a restore that leaves the root to its host
    RUN_ROOT_DIRECTORY, // a host directory (--root DIR)
    RUN_ROOT_PACK,      // a rootfs pack (--root FILE, core/fs/imagefs.h), which is never written
    RUN_ROOT_IMAGE,     // an image by name, or the one the executable carries when the name is NULL
} RunRootKind;

// What path resolution may keep of a host directory's names (core/fs/dcache.h).
typedef enum {
    RUN_CACHE_DEFAULT,    // the host's choice: trust for a directory the instance owns
    RUN_CACHE_TRUST,      // nothing outside the instance changes it while the instance runs
    RUN_CACHE_REVALIDATE, // each name the cache knows is checked against the host
    RUN_CACHE_NONE,
} RunCache;

// A host directory in the guest.
typedef struct {
    const char *host;
    const char *guest; // an absolute guest path; "/" for the root
    bool read_only;
    bool immutable; // nothing changes it while the instance runs, the instance included: read-only
    RunCache cache;
} RunMount;

typedef struct {
    const char *host;  // the host's name for the port, such as COM7 or /dev/cu.usbserial-1
    const char *guest; // the guest's device node, such as /dev/ttyUSB0
} RunSerial;

typedef struct {
    const char **items;
    size_t count;
} RunStrings;

#define RUN_GPU_CAPS_DEFAULT "virgl-es30-bc"
enum {
    RUN_GPU_AUTO = 0, // auto-detect host GPU (default)
    RUN_GPU_ON = 1,   // --gpu: require host GPU
    RUN_GPU_OFF = -1, // --no-gpu: disable GPU
};

typedef struct {
    // The name other commands find the instance by (vmia exec, snapshot, stop); NULL for an
    // instance that only its own caller can reach.
    const char *name;

    RunRootKind root_kind;
    // root_kind RUN_ROOT_DIRECTORY or RUN_ROOT_PACK: .host is the directory or the pack, .guest "/".
    // The command line names both with --root and tells them apart by what is at the path
    // (instance_path_kind) before it checks the specification.
    RunMount root;
    const char *image; // root_kind RUN_ROOT_IMAGE
    // Where the root's pack can be fetched again (--root-source URL, http:// or https://; by default
    // the URL --root names), or NULL: a snapshot records it beside the pack's digest, so that
    // `vmia restore` without --root finds the root (cli/restore_root.h, refactor/11-snapshot.md).
    const char *root_source;
    // A host directory that takes what the guest changes of the root, under an overlay
    // (core/fs/root.h), or NULL. Then the root itself is never written, :ro or not. A pack without
    // it keeps the changes in memory, unless :ro, which is the pack alone.
    const char *upper;
    RunMount *mounts;
    size_t mount_count;

    // The program and its arguments. Empty for a restore, and for the image's default command.
    RunStrings argv;
    const char *cwd; // the guest's working directory, or NULL for the default
    // "NAME=VALUE" sets a variable; "NAME" passes the caller's on, when it has one.
    RunStrings env;
    bool env_host;        // the guest starts with the caller's whole environment
    const char *user;     // UID[:GID], or NULL
    bool allow_setuid;    // execve honors set-ID bits
    const char *platform; // linux/amd64 or linux/arm64, or NULL for the host's

    // The CPU the guest is shown: a baseline's name, "host" for the host's own, or NULL for the
    // default, the best named baseline the host has whole (abi/cpu_model.h), which is one a
    // snapshot resumes on elsewhere.
    const char *cpu;
    const char *insn_policy;
    // Execution engine: "auto" (default), "hv" (Apple Hypervisor.framework on macOS arm64), or "shadow".
    const char *engine;
    // --isa: a second instruction set the instance's processes may run code of on their own threads,
    // through /dev/vmia-isa (core/fs/isa_dev.h, refactor/60-native-bridge.md): "aarch64", or NULL for
    // none, and then the device is not there.
    const char *isa;

    const char *egress; // where the guest's network traffic goes, or NULL for direct
    const char *dns;    // the DNS rules, or NULL for the egress setting's default
    RunStrings publish; // [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]

    bool interactive; // the guest reads the caller's standard input
    bool tty;         // the guest gets a terminal
    // The size of the terminal -t gives where the host makes it (the WebAssembly host's console),
    // or 0 for 80 x 24; where the guest's terminal is the caller's own, it keeps that one's size.
    unsigned tty_cols, tty_rows;
    bool detach;      // the command returns once the instance runs
    // -d: the file the guest's standard output and error go to (its standard input is empty). The
    // command line fills it in ($VMIA_HOME/logs/NAME.log), and the name, when -d has none.
    const char *log;
    bool remove;      // the instance's writable layer goes when it ends

    const char *gui; // NULL without a display; "" or the display's settings with one
    int gpu;         // RUN_GPU_AUTO / RUN_GPU_ON / RUN_GPU_OFF (refactor/41-gpu.md)
    // What virgl drivers are told the GPU can do: a baseline (core/gpu/virgl_caps.h), "host", or NULL for
    // RUN_GPU_CAPS_DEFAULT. A snapshot with GPU state goes on with what its programs were told.
    const char *gpu_caps;
    bool audio;
    RunSerial *serials;
    size_t serial_count;
    const char *sandbox; // the host's sandbox for the workers, or NULL for the host's default
    // --unsafe: opt-in high-performance mode (skip optional OS sandbox layers and enable native
    // hybrid execution on Linux x86-64). Default is false (safe by default).
    bool unsafe;

    // Full Darwin system boot (PID 1 /sbin/launchd + WindowServer): set by --boot,
    // `vmia boot-darwin`, or running `/sbin/launchd` in a root.
    bool boot_darwin;
    const char *control_socket; // explicit control socket path (--control SOCKET), or NULL
    int vp_key_fd;              // optional Volume Protection key fd (--vp-key-fd FD), 0 when unset

    const char *record;
    unsigned record_full, record_tid;
    const char *trace; // system call trace categories, or NULL; "" for all
    RunStrings debug;  // "KEY" or "KEY=VALUE" (core/util/debug_options.h)

    // A restore: the snapshot to go on from, in place of a program.
    const char *restore;
    const char *standby; // hold all guest threads until the controller grants execution
    bool handoff; // pin the local pack, and validate all snapshot members on restore
    bool saved_clock; // --clock saved: the guest's wall clock goes on from the snapshot's time, not the host's
    bool restore_lazy; // --lazy: restore memory pages on demand instead of eagerly
    RunStrings remap; // guest mount points taken from this specification whatever the snapshot recorded

    // Where the instances of this user keep their state ($VMIA_HOME): the endpoints of the ones
    // with a name, the translations kept between runs. The command line fills it in.
    const char *state_dir;
} RunSpec;

// Appends to an array of the specification. Return 0, or -1 when memory runs out.
int run_strings_add(RunStrings *strings, const char *item);
int run_spec_add_mount(RunSpec *spec, const RunMount *mount);
int run_spec_add_serial(RunSpec *spec, const RunSerial *serial);

// What the instances of one host can be started with: the settings of a specification that not
// every host has, and the defaults that are a host's. Each host states it once
// (core/instance/launch.h's instance_host); what follows from it is decided here, for every host
// alike, so that a host holds no rule of the command line.
typedef struct {
    const char *platform;         // the guest platform its workers run, as --platform names it
    // The platform of the other part of this vmia that this one hands such a guest to (macOS's
    // universal vmia, arm64 slice: linux/amd64, its x86_64 slice; refactor/06-hosts.md section 6.4.7),
    // or NULL.
    const char *handoff_platform;
    const char *const *sandboxes; // the values of --sandbox, the default first, ended by NULL
    // An empty root in memory: the image `scratch`, and a restore that names no root.
    bool empty_root;
    bool pack_root;    // --root FILE, a rootfs pack
    // Images by name (`vmia run IMAGE ...`): the host finds the image the name gives, and says when
    // it has none of that name. The WebAssembly host's are what its embedder hands it.
    bool images;
    bool cache_policy; // --root and -v take cache=
    bool publish;      // -p
    bool detach;       // -d
    bool names;        // --name: other commands reach the instance (vmia snapshot, stop, exec)
    bool exec;         // vmia exec: one more process in a running instance (instance_exec)
    bool snapshot;     // vmia snapshot of its instances, and vmia restore
    // --egress ws:// and wss://: connections as streams of a Wisp relay, which the host opens
    // (KernelHostNet.connect_relay; refactor/40-wisp.md).
    bool relay_egress;
    bool gui, gui_host, gpu, gpu_caps, audio, serial, boot_darwin;
    bool isa_aarch64; // --isa aarch64: the worker has a second executor for AArch64 code
    bool gui_screen; // --gui=screen=WxH: a framebuffer and its touchscreen (core/instance/screen.h)
} RunHost;

// The name of the image that is an empty root.
extern const char run_image_scratch[];

// Whether `host` can start the instance `spec` describes. Returns 0, or -1 with one line in
// `message` that names the setting it cannot take, and why. What only the host can tell (whether
// a path is there, whether a baseline is one of its architecture's) is the host's to report.
int run_spec_check(const RunSpec *spec, const RunHost *host, char *message, size_t capacity);

// The system call trace's categories (core/trace.h): NULL without --trace, "all" for all of them.
const char *run_spec_trace(const RunSpec *spec);
// The sandbox that holds: spec->sandbox, or the host's default.
const char *run_spec_sandbox(const RunSpec *spec, const RunHost *host);
// Whether the root is the empty one (RunHost.empty_root).
bool run_spec_empty_root(const RunSpec *spec);
// The mounts that stand for a snapshot's whatever they are (--remap), as a restore takes them
// (KernelSnapshotRestore.remap): one list with commas between, in *out, which the caller frees;
// NULL for none. Returns 0, or -1 when memory runs out.
int run_spec_remap(const RunSpec *spec, char **out);
// The same of any such list (a start record's, core/instance/worker_start.h).
int run_strings_remap(const RunStrings *remap, char **out);

// Where a guest with a display finds it, where the instance makes it (a host whose guests' sockets
// are the instance's: refactor/40-display.md): the Wayland socket $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY,
// which run_spec_environment names in the guest's environment.
#define RUN_DISPLAY_RUNTIME_DIR "/run/vmia"
#define RUN_DISPLAY_WAYLAND "wayland-0"

// --gui's settings, comma-separated: a word names the host's display (headless, headless-once, host,
// framebuffer; none: the host's own window system), and KEY=VALUE pairs set the rest:
//   screen=WxH    the instance has a screen of W x H pixels: /dev/fb0 and the touchscreen
//                 /dev/input/event0 over it (core/instance/screen.h), shown in a window of the display
//   wayland=off   no Wayland display (/run/vmia/wayland-0, its environment): a guest that drives its
//                 screen itself, such as Android, has none, and its root no /run to put it in
typedef struct {
    char display[24];    // the word, or "" for the host's window system
    uint32_t screen_width, screen_height; // 0 without a screen
    bool wayland;        // the Wayland display is served (the default)
} RunGui;
// Parses `gui` (RunSpec.gui; NULL is no display). Returns 0, or -1 with one line in `message`.
int run_gui_parse(const char *gui, RunGui *out, char *message, size_t capacity);

// The environment the guest's first program starts with, as "NAME=VALUE" strings in *out, which
// the caller frees (the array, not the strings): the caller's whole environment with --env-host,
// otherwise PATH, HOME and LANG of the guest's own and the caller's TERM; then what -e sets or
// passes on, each name once, the last setting of it. `caller` is the caller's environment, ended
// by NULL. With a Wayland display (--gui but --gui=host and wayland=off), XDG_RUNTIME_DIR and WAYLAND_DISPLAY
// name it, before -e. Returns 0, or -1 when memory runs out.
int run_spec_environment(const RunSpec *spec, char *const *caller, RunStrings *out);

// Releases the specification's arrays, and leaves it empty.
void run_spec_free(RunSpec *spec);

#endif
