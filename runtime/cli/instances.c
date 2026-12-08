#define _DARWIN_C_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <removefile.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cli.h"
#include "../display/wayland_posix.h"

static int pid_alive(pid_t pid) {
    return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
}

// Simple key=value metadata store (zero JSON dependency).
int meta_read(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[PATH_MAX + 64];
    size_t klen = strlen(key);
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            snprintf(out, cap, "%s", line + klen + 1);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

void resolve_guest_prog(const char *rootfs, const char *prog, char out[PATH_MAX]) {
    if (prog[0] == '/') {
        snprintf(out, PATH_MAX, "%s", prog);
        return;
    }
    static const char *const prefixes[] = {"/usr/local/bin", "/bin", "/usr/bin", "/sbin", "/usr/sbin"};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s%s/%s", rootfs, prefixes[i], prog);
        if (path_exists_or_symlink(cand)) {
            snprintf(out, PATH_MAX, "%s/%s", prefixes[i], prog);
            return;
        }
    }
    snprintf(out, PATH_MAX, "%s", prog);
}

enum { DISPLAY_NONE = 0, DISPLAY_GUI = 1, DISPLAY_XVFB = 2 };

static void build_guest_argv(const char *rootfs, int cmdc, char **cmdv,
                             const char *workdir, int envc, char **envv,
                             int interactive, int display_mode, const char *runtime_dir, char **out_argv,
                             char script_buf[16384], char prog_buf[PATH_MAX]) {
    char bash_path[PATH_MAX];
    snprintf(bash_path, sizeof(bash_path), "%s/bin/bash", rootfs);
    int has_bash = path_is_file(bash_path);
    char xw_path[PATH_MAX];
    snprintf(xw_path, sizeof(xw_path), "%s/usr/bin/Xwayland", rootfs);
    int has_xwayland = path_exists_or_symlink(xw_path);
    const char *no_xw = getenv("VMIA_NO_XWAYLAND");
    if (no_xw && strcmp(no_xw, "1") == 0) has_xwayland = 0;

    char *def_cmd[4];
    if (cmdc == 0) {
        if (has_bash) {
            def_cmd[0] = "/bin/bash";
            if (interactive) {
                def_cmd[1] = "--norc";
                def_cmd[2] = "--noprofile";
                cmdc = 3;
            } else {
                cmdc = 1;
            }
        } else {
            def_cmd[0] = "/bin/sh";
            cmdc = 1;
        }
        cmdv = def_cmd;
    }

    resolve_guest_prog(rootfs, cmdv[0], prog_buf);
    int is_shell = (strcmp(prog_buf, "/bin/bash") == 0 || strcmp(prog_buf, "/bin/sh") == 0);
    int needs_wrap = (workdir != NULL) || (envc > 0) || (interactive && is_shell) || (display_mode != DISPLAY_NONE);
    if (!needs_wrap) {
        out_argv[0] = prog_buf;
        for (int i = 1; i < cmdc && i < MAX_ARGS - 1; ++i) out_argv[i] = cmdv[i];
        out_argv[cmdc] = NULL;
        return;
    }

    script_buf[0] = '\0';
    int has_ps1 = 0;
    if (display_mode == DISPLAY_GUI) {
        append_str(script_buf, 16384, "export WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=");
        append_sh_quoted(script_buf, 16384, runtime_dir);
        append_str(script_buf, 16384,
                   " LIBGL_ALWAYS_SOFTWARE=1 "
                   "GDK_BACKEND=wayland,x11 QT_QPA_PLATFORM=wayland SDL_VIDEODRIVER=wayland; ");
    }
    for (int i = 0; i < envc; ++i) {
        const char *eq = strchr(envv[i], '=');
        if (strncmp(envv[i], "PS1=", 4) == 0) has_ps1 = 1;
        if (eq) {
            char key[256];
            size_t klen = (size_t)(eq - envv[i]);
            if (klen >= sizeof(key)) klen = sizeof(key) - 1;
            memcpy(key, envv[i], klen);
            key[klen] = '\0';
            append_str(script_buf, 16384, "export ");
            append_str(script_buf, 16384, key);
            append_str(script_buf, 16384, "=");
            append_sh_quoted(script_buf, 16384, eq + 1);
            append_str(script_buf, 16384, "; ");
        } else {
            const char *val = getenv(envv[i]);
            if (val) {
                append_str(script_buf, 16384, "export ");
                append_str(script_buf, 16384, envv[i]);
                append_str(script_buf, 16384, "=");
                append_sh_quoted(script_buf, 16384, val);
                append_str(script_buf, 16384, "; ");
            }
        }
    }
    if (interactive && !has_ps1)
        append_str(script_buf, 16384, "export PS1='root@vmia:\\w\\$ '; ");
    if (workdir) {
        append_str(script_buf, 16384, "cd ");
        append_sh_quoted(script_buf, 16384, workdir);
        append_str(script_buf, 16384, "; ");
    }
    int spawn_bg_x = 0;
    if (display_mode == DISPLAY_GUI && has_xwayland) {
        const char *geom = getenv("VMIA_GUI_GEOMETRY");
        if (!geom || !*geom) geom = "1024x768";
        append_str(script_buf, 16384,
                   "mkdir -p /tmp/.X11-unix; _xready=$(mktemp \"$XDG_RUNTIME_DIR/.xwayland-ready.XXXXXX\") || exit 1; "
                   "Xwayland -ac -noreset -geometry ");
        append_sh_quoted(script_buf, 16384, geom);
        append_str(script_buf, 16384,
                   " :0 -displayfd 3 3>\"$_xready\" >/tmp/.vmia-xwayland.log 2>&1 & _xpid=$!; "
                   "while [ ! -s \"$_xready\" ]; do "
                   "if ! kill -0 \"$_xpid\" 2>/dev/null; then "
                   "cat /tmp/.vmia-xwayland.log >&2; rm \"$_xready\"; exit 1; fi; sleep 0.1; done; "
                   "IFS= read -r _xdisplay <\"$_xready\"; rm \"$_xready\"; export DISPLAY=:\"$_xdisplay\"; ");
        spawn_bg_x = 1;
    } else if (display_mode == DISPLAY_XVFB) {
        const char *scr = getenv("VMIA_XVFB_SCREEN");
        if (!scr || !*scr) scr = "1024x768x24";
        append_str(script_buf, 16384, "mkdir -p /tmp/.X11-unix /dev/shm; Xvfb :0 -screen 0 ");
        append_sh_quoted(script_buf, 16384, scr);
        append_str(script_buf, 16384,
                   " -fbdir /dev/shm >/tmp/.vmia-xvfb.log 2>&1 & _xpid=$!; "
                   "for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do "
                   "[ -S /tmp/.X11-unix/X0 ] && break; sleep 0.1; done; "
                   "export DISPLAY=:0; ");
        spawn_bg_x = 1;
    }
    if (!spawn_bg_x) append_str(script_buf, 16384, "exec ");
    append_sh_quoted(script_buf, 16384, prog_buf);
    for (int i = 1; i < cmdc; ++i) {
        append_str(script_buf, 16384, " ");
        append_sh_quoted(script_buf, 16384, cmdv[i]);
    }
    if (spawn_bg_x) {
        append_str(script_buf, 16384, "; _rc=$?; kill $_xpid 2>/dev/null; exit $_rc");
    }

    out_argv[0] = (strcmp(prog_buf, "/bin/bash") == 0 && has_bash) ? "/bin/bash" : "/bin/sh";
    out_argv[1] = "-c";
    out_argv[2] = script_buf;
    out_argv[3] = NULL;
}

void clone_container_rootfs(const char *src_rootfs, const char *dst_rootfs) {
    // Use macOS APFS Copy-on-Write (`cp -cR`) for instant zero-space container layer!
    // Falls back to `cp -a` if source and destination are on different filesystems.
    char *cargv[] = {"/bin/cp", "-cR", (char *)src_rootfs, (char *)dst_rootfs, NULL};
    if (run_wait(cargv, 1) != 0) {
        removefile(dst_rootfs, NULL, REMOVEFILE_RECURSIVE);
        char *fb[] = {"/bin/cp", "-a", (char *)src_rootfs, (char *)dst_rootfs, NULL};
        if (run_wait(fb, 0) != 0) die("failed to prepare writable container rootfs from %s", src_rootfs);
    }
    // Sync host DNS resolver so `apk`, `curl`, etc. work out of the box inside the container.
    char dst_resolv[PATH_MAX], dst_etc[PATH_MAX];
    snprintf(dst_etc, sizeof(dst_etc), "%s/etc", dst_rootfs);
    snprintf(dst_resolv, sizeof(dst_resolv), "%s/etc/resolv.conf", dst_rootfs);
    if (path_is_dir(dst_etc) && path_is_file("/etc/resolv.conf")) {
        char *rargv[] = {"/bin/cp", "-f", "/etc/resolv.conf", dst_resolv, NULL};
        run_wait(rargv, 1);
    }
    // Ensure /dev/shm and /run/user/0 exist for Xvfb, Wayland, and POSIX shm.
    char dst_shm[PATH_MAX], dst_run[PATH_MAX];
    snprintf(dst_shm, sizeof(dst_shm), "%s/dev/shm", dst_rootfs);
    mkdir_p(dst_shm);
    chmod(dst_shm, 01777);
    snprintf(dst_run, sizeof(dst_run), "%s/run/user/0", dst_rootfs);
    mkdir_p(dst_run);
    chmod(dst_run, 0700);
}

static pid_t start_instance_daemon(const char *elfrun, const char *rootfs, const char *home, const char *sock,
                                   int detach, int writable_root, const char *wayland_sock) {
    // Check directory readability upfront so macOS TCC errors (e.g. ~/Documents) give a clear message.
    int probe = open(rootfs, O_RDONLY | O_DIRECTORY);
    if (probe < 0) {
        if (errno == EPERM || errno == EACCES)
            die("cannot open rootfs '%s': %s\n"
                "hint: on macOS, ~/Documents and ~/Desktop are TCC-protected.\n"
                "      Run 'vmia pull alpine' (stores in ~/.vmia/images/) or move your rootfs outside ~/Documents.",
                rootfs, strerror(errno));
        die("cannot open rootfs '%s': %s", rootfs, strerror(errno));
    }
    close(probe);

    pid_t pid = fork();
    if (pid < 0) die("fork failed: %s", strerror(errno));
    if (pid == 0) {
        if (detach) setsid();
        if (writable_root) setenv("ELFRUN_WRITABLE_ROOT", "1", 1);
        if (wayland_sock && *wayland_sock) setenv("ELFRUN_WAYLAND_SOCK", wayland_sock, 1);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            close(dn);
        }
        if (home) {
            execl(elfrun, elfrun, "instance", "--rootfs", rootfs, "--home", home, sock, (char *)NULL);
        } else {
            execl(elfrun, elfrun, "instance", "--rootfs", rootfs, sock, (char *)NULL);
        }
        _exit(127);
    }
    for (int i = 0; i < 150; ++i) {
        struct stat st;
        if (stat(sock, &st) == 0) return pid;
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == pid)
            die("container instance exited prematurely (status %d)", WIFEXITED(status) ? WEXITSTATUS(status) : 125);
        usleep(20000);
    }
    kill(pid, SIGTERM);
    die("timed out waiting for container instance socket");
}

void parse_volume(const char *vol, char host_out[PATH_MAX], char guest_out[PATH_MAX], int *ro_out) {
    char host[PATH_MAX];
    if (guest_out) snprintf(guest_out, PATH_MAX, "/root");
    if (ro_out) *ro_out = 0;
    const char *colon = strchr(vol, ':');
    if (colon) {
        size_t n = (size_t)(colon - vol);
        if (n >= sizeof(host)) n = sizeof(host) - 1;
        memcpy(host, vol, n);
        host[n] = '\0';
        const char *rest = colon + 1;
        const char *mode_colon = strchr(rest, ':');
        char guest[PATH_MAX];
        if (mode_colon) {
            size_t gn = (size_t)(mode_colon - rest);
            if (gn >= sizeof(guest)) gn = sizeof(guest) - 1;
            memcpy(guest, rest, gn);
            guest[gn] = '\0';
            if (ro_out && strcmp(mode_colon + 1, "ro") == 0) *ro_out = 1;
        } else {
            snprintf(guest, sizeof(guest), "%s", rest);
        }
        if (guest_out && guest[0]) snprintf(guest_out, PATH_MAX, "%s", guest);
        if (!guest_out && strncmp(guest, "/root", 5) != 0 && strncmp(guest, "/workspace", 10) != 0)
            fprintf(stderr, "[vmia] note: mapping host '%s' to writable /root (requested '%s')\n", host, guest);
    } else {
        snprintf(host, sizeof(host), "%s", vol);
    }
    if (!realpath(host, host_out) || !path_is_dir(host_out))
        die("volume host path is not an existing directory: %s", host);
}

// "UID" or "UID:GID", decimal ids below 2^32 - 1 (what the worker's ELFRUN_USER takes).
static int user_is_valid(const char *text) {
    for (int part = 0; part < 2; ++part) {
        unsigned long long id = 0;
        const char *start = text;
        while (*text >= '0' && *text <= '9' && id < 0xffffffffull) id = id * 10 + (unsigned)(*text++ - '0');
        if (text == start || id >= 0xffffffffull) return 0;
        if (!*text) return 1;
        if (*text++ != ':' || part) return 0;
    }
    return 0;
}

typedef struct {
    CocoaDisplay *cocoa;
    WaylandSocket *wayland;
    pthread_t thread;
} RunDisplay;

static int start_display(RunDisplay *display, const char *socket_path) {
    CocoaDisplay *cocoa = cocoa_display_create();
    if (!cocoa) return -1;
    HostDisplayHal hal = cocoa_display_hal(cocoa);
    WaylandSocket *wayland = wayland_socket_create(socket_path, &hal);
    if (wayland) {
        HostDisplayCallbacks callbacks;
        wayland_compositor_callbacks(wayland_socket_compositor(wayland), &callbacks);
        cocoa_display_set_callbacks(cocoa, &callbacks);
        if (!pthread_create(&display->thread, NULL, wayland_thread_fn, wayland)) {
            display->cocoa = cocoa;
            display->wayland = wayland;
            return 0;
        }
        wayland_socket_destroy(wayland);
    }
    cocoa_display_destroy(cocoa);
    return -1;
}

static int run_display(RunDisplay *display, char **args, int use_pty, int scoped) {
    GuiRunnerArgs runner = {.run_argv = args, .use_pty = use_pty, .scoped = scoped, .disp = display->cocoa};
    pthread_t thread;
    if (pthread_create(&thread, NULL, gui_runner_thread_fn, &runner)) {
        fputs("vmia: failed to spawn guest runner thread\n", stderr);
        return 1;
    }
    cocoa_display_run(display->cocoa);
    pthread_join(thread, NULL);
    return runner.rc;
}

static void stop_display(RunDisplay *display) {
    wayland_socket_stop(display->wayland);
    pthread_join(display->thread, NULL);
    wayland_socket_destroy(display->wayland);
    cocoa_display_destroy(display->cocoa);
}

static int run_macos_x64(const char *rootfs, int cmdc, char **cmdv, int envc, char **envv,
                         const char *workdir, const char *vol, int interactive, int tty, int display_mode) {
    if (cmdc > MAX_ARGS - 18) die("too many arguments for native x86-64");
    char runner[PATH_MAX], host_dir[PATH_MAX], guest_dir[PATH_MAX];
    int read_only = 0;
    if (vol) parse_volume(vol, host_dir, guest_dir, &read_only);
    ensure_macos_rosetta(runner);

    char stage[] = "/private/tmp/vmia-r2.XXXXXX";
    if (!mkdtemp(stage)) die("cannot create a writable x86-64 layer: %s", strerror(errno));
    char layer[PATH_MAX];
    snprintf(layer, sizeof(layer), "%s/root", stage);
    clone_container_rootfs(rootfs, layer);

    RunDisplay display = {0};
    char display_dir[PATH_MAX], socket_path[PATH_MAX];
    const char *runtime_dir = NULL;
    if (display_mode == DISPLAY_GUI) {
        // The standalone worker resolves this socket through the writable layer. A fresh
        // directory keeps socket creation away from image-supplied paths and symlinks.
        snprintf(display_dir, sizeof(display_dir), "%s/root/.vmia-runtime.XXXXXX", stage);
        if (!mkdtemp(display_dir)) {
            fprintf(stderr, "vmia: cannot create a Wayland runtime directory: %s\n", strerror(errno));
            removefile(stage, NULL, REMOVEFILE_RECURSIVE);
            return 1;
        }
        runtime_dir = display_dir + strlen(layer);
        snprintf(socket_path, sizeof(socket_path), "%s/wayland-0", display_dir);
        if (start_display(&display, socket_path)) {
            fprintf(stderr, "vmia: failed to start macOS Wayland display at %s\n", socket_path);
            removefile(stage, NULL, REMOVEFILE_RECURSIVE);
            return 1;
        }
    }

    char *guest[MAX_ARGS], script[16384], program[PATH_MAX];
    build_guest_argv(layer, cmdc, cmdv, workdir, envc, envv, interactive, display_mode, runtime_dir,
                     guest, script, program);

    char *args[MAX_ARGS] = {"/usr/bin/env", "-i", "HOME=/root", "PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin",
                           "TMPDIR=/tmp", "TERM=xterm"};
    size_t count = 6;
    char user[64], setuid[32];
    const char *identity = getenv("ELFRUN_USER");
    if (identity && *identity) {
        snprintf(user, sizeof(user), "ELFRUN_USER=%s", identity);
        args[count++] = user;
    }
    if (getenv("ELFRUN_ALLOW_SETUID")) {
        strcpy(setuid, "ELFRUN_ALLOW_SETUID=1");
        args[count++] = setuid;
    }
    args[count++] = runner;
    args[count++] = "run";
    if (vol) {
        args[count++] = read_only ? "--bind-ro" : "--bind-rw";
        args[count++] = host_dir;
        args[count++] = guest_dir;
    }
    args[count++] = "--rootfs-rw";
    args[count++] = layer;
    for (size_t i = 0; guest[i]; ++i) args[count++] = guest[i];
    args[count] = NULL;
    int status;
    if (display_mode == DISPLAY_GUI) {
        status = run_display(&display, args, tty && isatty(STDIN_FILENO), !interactive);
        stop_display(&display);
    } else if (tty && isatty(STDIN_FILENO)) status = run_wait_pty(args);
    else if (interactive) status = run_wait(args, 0);
    else status = run_wait_scoped(args);
    removefile(stage, NULL, REMOVEFILE_RECURSIVE);
    return status;
}

int cmd_run(int argc, char **argv) {
    int interactive = 0, tty = 0, detach = 0, display_mode = DISPLAY_NONE;
    const char *user = "", *name = NULL, *workdir = NULL, *platform = "linux/arm64", *vol = NULL;
    char *envs[MAX_ENVS];
    int envc = 0;

    int i = 0;
    while (i < argc && argv[i][0] == '-') {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) { ++i; break; }
        if (strcmp(arg, "--rm") == 0) { ++i; continue; }
        if (strcmp(arg, "--user") == 0 && i + 1 < argc) { user = argv[i + 1]; i += 2; continue; }
        if (strcmp(arg, "--allow-setuid") == 0) { setenv("ELFRUN_ALLOW_SETUID", "1", 1); ++i; continue; }
        if (strcmp(arg, "--gdb") == 0 && i + 1 < argc) { setenv("ELFRUN_GDB", argv[i + 1], 1); i += 2; continue; }
        if (strcmp(arg, "--gui") == 0) { display_mode = DISPLAY_GUI; ++i; continue; }
        if (strcmp(arg, "--xvfb") == 0) { display_mode = DISPLAY_XVFB; ++i; continue; }
        if (strcmp(arg, "-d") == 0 || strcmp(arg, "--detach") == 0) { detach = 1; ++i; continue; }
        if (strcmp(arg, "-i") == 0 || strcmp(arg, "--interactive") == 0) { interactive = 1; ++i; continue; }
        if (strcmp(arg, "-t") == 0 || strcmp(arg, "--tty") == 0) { tty = 1; ++i; continue; }
        if (strcmp(arg, "-it") == 0 || strcmp(arg, "-ti") == 0) { interactive = tty = 1; ++i; continue; }
        if ((strcmp(arg, "--name") == 0) && i + 1 < argc) { name = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-w") == 0 || strcmp(arg, "--workdir") == 0) && i + 1 < argc) { workdir = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-v") == 0 || strcmp(arg, "--volume") == 0) && i + 1 < argc) { vol = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-e") == 0 || strcmp(arg, "--env") == 0) && i + 1 < argc) {
            if (envc < MAX_ENVS) envs[envc++] = argv[i + 1];
            i += 2;
            continue;
        }
        if (strcmp(arg, "--platform") == 0 && i + 1 < argc) { platform = argv[i + 1]; i += 2; continue; }
        die("unknown run option: %s", arg);
    }
    if (i >= argc) die("usage: vmia run [OPTIONS] IMAGE [COMMAND [ARG...]]");
    // The guest's identity (refactor/15-credentials.md): root unless --user gives one. Every
    // worker this command starts inherits it from the environment.
    if (*user && !user_is_valid(user)) die("--user takes UID or UID:GID, not '%s'", user);
    if (*user) setenv("ELFRUN_USER", user, 1);
    else unsetenv("ELFRUN_USER");
    const char *image = argv[i++];
    int cmdc = argc - i;
    char **cmdv = argv + i;

    char rootfs[PATH_MAX], plat[32];
    if (resolve_image(image, platform, rootfs, plat) != 0)
        die("unknown image or rootfs '%s'. Run './vmia images' or './vmia pull alpine'.", image);

    if (strcmp(plat, "linux/amd64") == 0) {
        if (detach) die("native linux/amd64 on macOS requires a foreground session");
        if (display_mode == DISPLAY_XVFB) die("--xvfb is not supported on native linux/amd64 on macOS");
        return run_macos_x64(rootfs, cmdc, cmdv, envc, envs, workdir, vol, interactive, tty, display_mode);
    }

    char elfrun[PATH_MAX];
    ensure_macos_elfrun(elfrun);

    char cname[128];
    if (name) snprintf(cname, sizeof(cname), "%s", name);
    else snprintf(cname, sizeof(cname), "vmia-%d-%ld", (int)getpid(), (long)(time(NULL) % 100000));

    char home_dir[PATH_MAX];
    int temp_home = 0;
    if (vol) {
        parse_volume(vol, home_dir, NULL, NULL);
    } else if (detach) {
        snprintf(home_dir, sizeof(home_dir), "%s/%s.home", g_containers_dir, cname);
        mkdir_p(home_dir);
    } else {
        snprintf(home_dir, sizeof(home_dir), "/private/tmp/vmia-home.XXXXXX");
        if (!mkdtemp(home_dir)) die("mkdtemp home failed");
        temp_home = 1;
    }

    char sock_dir[PATH_MAX];
    snprintf(sock_dir, sizeof(sock_dir), "/private/tmp/vmia.XXXXXX");
    if (!mkdtemp(sock_dir)) die("mkdtemp sock failed");
    char sock[PATH_MAX];
    snprintf(sock, sizeof(sock), "%s/c.sock", sock_dir);

    if (detach) {
        if (display_mode == DISPLAY_GUI)
            die("--gui cannot be combined with -d (native macOS windows require a foreground session)");
        char mp[PATH_MAX], old_pid[32];
        snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, cname);
        if (meta_read(mp, "pid", old_pid, sizeof(old_pid)) && pid_alive((pid_t)atoi(old_pid))) {
            removefile(sock_dir, NULL, REMOVEFILE_RECURSIVE);
            die("container '%s' is already running", cname);
        }
        char layer_dir[PATH_MAX];
        snprintf(layer_dir, sizeof(layer_dir), "%s/%s.rootfs", g_containers_dir, cname);
        if (!path_is_dir(layer_dir)) clone_container_rootfs(rootfs, layer_dir);
        pid_t pid = start_instance_daemon(elfrun, layer_dir, home_dir, sock, 1, 1, NULL);
        FILE *f = fopen(mp, "w");
        if (!f) die("cannot write container metadata");
        fprintf(f, "name=%s\nimage=%s\nrootfs=%s\nplatform=%s\nelfrun=%s\nhome=%s\nsock=%s\nsock_dir=%s\npid=%d\nuser=%s\n",
                cname, image, layer_dir, plat, elfrun, home_dir, sock, sock_dir, (int)pid, *user ? user : "0");
        fclose(f);
        printf("%s\n", cname);
        return 0;
    }

    // Create an ephemeral APFS CoW writable container layer so `apk add`, `/etc`, etc. work freely!
    char layer_parent[PATH_MAX], layer_dir[PATH_MAX];
    snprintf(layer_parent, sizeof(layer_parent), "/private/tmp/vmia-layer.XXXXXX");
    if (!mkdtemp(layer_parent)) die("mkdtemp layer failed");
    snprintf(layer_dir, sizeof(layer_dir), "%s/root", layer_parent);
    clone_container_rootfs(rootfs, layer_dir);

    int is_tty = interactive || tty || (cmdc == 0 && isatty(STDIN_FILENO));
    char *guest_argv[MAX_ARGS];
    char script_buf[16384];
    char prog_buf[PATH_MAX];
    build_guest_argv(layer_dir, cmdc, cmdv, workdir, envc, envs, is_tty, display_mode, "/tmp",
                     guest_argv, script_buf, prog_buf);

    char wl_sock[PATH_MAX] = "";
    RunDisplay display = {0};
    if (display_mode == DISPLAY_GUI) {
        snprintf(wl_sock, sizeof(wl_sock), "%s/wl-0.sock", sock_dir);
        if (start_display(&display, wl_sock)) die("failed to start macOS Wayland display at %s", wl_sock);
    }

    pid_t srv = start_instance_daemon(elfrun, layer_dir, home_dir, sock, 0, 1,
                                      display_mode == DISPLAY_GUI ? wl_sock : NULL);
    char *run_argv[MAX_ARGS + 4];
    run_argv[0] = elfrun;
    run_argv[1] = "run";
    run_argv[2] = "--instance";
    run_argv[3] = sock;
    int k = 4;
    for (int j = 0; guest_argv[j] && k < MAX_ARGS + 3; ++j) run_argv[k++] = guest_argv[j];
    run_argv[k] = NULL;

    int rc;
    if (display_mode == DISPLAY_GUI) {
        rc = run_display(&display, run_argv, is_tty && isatty(STDIN_FILENO), 0);
    } else {
        rc = (is_tty && isatty(STDIN_FILENO)) ? run_wait_pty(run_argv) : run_wait(run_argv, 0);
    }

    char *stop_argv[] = {elfrun, "instance-stop", sock, NULL};
    run_wait(stop_argv, 1);
    int st;
    waitpid(srv, &st, 0);
    if (display_mode == DISPLAY_GUI) stop_display(&display);
    removefile(sock_dir, NULL, REMOVEFILE_RECURSIVE);
    removefile(layer_parent, NULL, REMOVEFILE_RECURSIVE);
    if (temp_home) removefile(home_dir, NULL, REMOVEFILE_RECURSIVE);
    return rc;
}

int cmd_exec(int argc, char **argv) {
    int interactive = 0, tty = 0;
    const char *workdir = NULL;
    char *envs[MAX_ENVS];
    int envc = 0;

    int i = 0;
    while (i < argc && argv[i][0] == '-') {
        const char *arg = argv[i];
        if (strcmp(arg, "-i") == 0 || strcmp(arg, "--interactive") == 0) { interactive = 1; ++i; continue; }
        if (strcmp(arg, "-t") == 0 || strcmp(arg, "--tty") == 0) { tty = 1; ++i; continue; }
        if (strcmp(arg, "-it") == 0 || strcmp(arg, "-ti") == 0) { interactive = tty = 1; ++i; continue; }
        if ((strcmp(arg, "-w") == 0 || strcmp(arg, "--workdir") == 0) && i + 1 < argc) { workdir = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-e") == 0 || strcmp(arg, "--env") == 0) && i + 1 < argc) {
            if (envc < MAX_ENVS) envs[envc++] = argv[i + 1];
            i += 2;
            continue;
        }
        die("unknown exec option: %s", arg);
    }
    if (i >= argc) die("usage: vmia exec [OPTIONS] CONTAINER COMMAND [ARG...]");
    const char *cname = argv[i++];
    int cmdc = argc - i;
    char **cmdv = argv + i;

    char mp[PATH_MAX], rootfs[PATH_MAX], elfrun[PATH_MAX], sock[PATH_MAX], pid_s[32];
    snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, cname);
    if (!meta_read(mp, "rootfs", rootfs, sizeof(rootfs)) ||
        !meta_read(mp, "elfrun", elfrun, sizeof(elfrun)) ||
        !meta_read(mp, "sock", sock, sizeof(sock)) ||
        !meta_read(mp, "pid", pid_s, sizeof(pid_s)))
        die("no such container: '%s'", cname);
    if (!pid_alive((pid_t)atoi(pid_s)) || !path_exists_or_symlink(sock))
        die("container '%s' is not running", cname);

    char *guest_argv[MAX_ARGS];
    char script_buf[16384];
    char prog_buf[PATH_MAX];
    build_guest_argv(rootfs, cmdc, cmdv, workdir, envc, envs, interactive || tty, DISPLAY_NONE, NULL,
                     guest_argv, script_buf, prog_buf);

    char *run_argv[MAX_ARGS + 4];
    run_argv[0] = elfrun;
    run_argv[1] = "run";
    run_argv[2] = "--instance";
    run_argv[3] = sock;
    int k = 4;
    for (int j = 0; guest_argv[j] && k < MAX_ARGS + 3; ++j) run_argv[k++] = guest_argv[j];
    run_argv[k] = NULL;
    return ((interactive || tty) && isatty(STDIN_FILENO)) ? run_wait_pty(run_argv) : run_wait(run_argv, 0);
}

int cmd_ps(int argc, char **argv) {
    int show_all = (argc > 0 && (strcmp(argv[0], "-a") == 0 || strcmp(argv[0], "--all") == 0));
    printf("%-18s %-14s %-12s %-8s %-8s %s\n", "NAME", "IMAGE", "PLATFORM", "STATUS", "PID", "HOME (/root)");
    DIR *d = opendir(g_containers_dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n < 6 || strcmp(de->d_name + n - 5, ".meta") != 0) continue;
        char mp[PATH_MAX];
        snprintf(mp, sizeof(mp), "%s/%s", g_containers_dir, de->d_name);
        char name[128] = "", img[128] = "", plat[32] = "linux/arm64", pid_s[32] = "0", sock[PATH_MAX] = "", home[PATH_MAX] = "-";
        meta_read(mp, "name", name, sizeof(name));
        meta_read(mp, "image", img, sizeof(img));
        meta_read(mp, "platform", plat, sizeof(plat));
        meta_read(mp, "pid", pid_s, sizeof(pid_s));
        meta_read(mp, "sock", sock, sizeof(sock));
        meta_read(mp, "home", home, sizeof(home));
        int alive = pid_alive((pid_t)atoi(pid_s)) && path_exists_or_symlink(sock);
        if (!alive && !show_all) continue;
        printf("%-18s %-14s %-12s %-8s %-8s %s\n", name, img, plat, alive ? "Up" : "Exited", pid_s, home);
    }
    closedir(d);
    return 0;
}

static void stop_one(const char *cname) {
    char mp[PATH_MAX], elfrun[PATH_MAX], sock[PATH_MAX], sock_dir[PATH_MAX], pid_s[32];
    snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, cname);
    if (!meta_read(mp, "pid", pid_s, sizeof(pid_s))) {
        fprintf(stderr, "vmia: no such container '%s'\n", cname);
        return;
    }
    if (meta_read(mp, "elfrun", elfrun, sizeof(elfrun)) && meta_read(mp, "sock", sock, sizeof(sock)) &&
        path_exists_or_symlink(sock)) {
        char *sargv[] = {elfrun, "instance-stop", sock, NULL};
        run_wait(sargv, 1);
    }
    pid_t pid = (pid_t)atoi(pid_s);
    if (pid_alive(pid)) kill(pid, SIGTERM);
    if (meta_read(mp, "sock_dir", sock_dir, sizeof(sock_dir)) && *sock_dir)
        removefile(sock_dir, NULL, REMOVEFILE_RECURSIVE);
    printf("%s\n", cname);
}

int cmd_stop(int argc, char **argv) {
    if (argc < 1) die("usage: vmia stop CONTAINER [CONTAINER...]");
    for (int i = 0; i < argc; ++i) stop_one(argv[i]);
    return 0;
}

int cmd_rm(int argc, char **argv) {
    int force = 0, i = 0;
    if (argc > 0 && (strcmp(argv[0], "-f") == 0 || strcmp(argv[0], "--force") == 0)) { force = 1; i = 1; }
    if (i >= argc) die("usage: vmia rm [-f] CONTAINER [CONTAINER...]");
    for (; i < argc; ++i) {
        char mp[PATH_MAX], pid_s[32], home[PATH_MAX];
        snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, argv[i]);
        if (!meta_read(mp, "pid", pid_s, sizeof(pid_s))) {
            fprintf(stderr, "vmia: no such container '%s'\n", argv[i]);
            continue;
        }
        if (pid_alive((pid_t)atoi(pid_s))) {
            if (!force) die("container '%s' is running; stop it first or pass -f", argv[i]);
            stop_one(argv[i]);
        }
        char layer[PATH_MAX];
        if (meta_read(mp, "rootfs", layer, sizeof(layer)) && strncmp(layer, g_containers_dir, strlen(g_containers_dir)) == 0)
            removefile(layer, NULL, REMOVEFILE_RECURSIVE);
        if (meta_read(mp, "home", home, sizeof(home)) && strncmp(home, g_containers_dir, strlen(g_containers_dir)) == 0)
            removefile(home, NULL, REMOVEFILE_RECURSIVE);
        unlink(mp);
        printf("%s\n", argv[i]);
    }
    return 0;
}
