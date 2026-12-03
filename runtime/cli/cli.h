// Declarations shared by the files of the vmia command. Internal to cli/.
#ifndef VMIA_CLI_H
#define VMIA_CLI_H

#include <limits.h>
#include <stddef.h>
#include <sys/types.h>

#include "../display/display_cocoa.h"

enum { MAX_ARGS = 512, MAX_ENVS = 128 };

// vmia.c: common helpers
void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
int path_is_dir(const char *p);
int path_is_file(const char *p);
int path_exists_or_symlink(const char *p);
int mkdir_p(const char *dir);
int run_wait(char *const argv[], int quiet);
void append_sh_quoted(char *dst, size_t cap, const char *s);
void append_str(char *dst, size_t cap, const char *s);

// runtime_locate.c: state directories, the macOS runtime, the x86-64 path
extern char g_repo_root[PATH_MAX];
extern char g_state_dir[PATH_MAX];
extern char g_images_dir[PATH_MAX];
extern char g_runtimes_dir[PATH_MAX];
extern char g_containers_dir[PATH_MAX];
void init_paths(void);
void ensure_macos_elfrun(char out[PATH_MAX]);
int run_x64_crossover(const char *rootfs, int cmdc, char **cmdv, int envc, char **envv,
                      const char *workdir, const char *vol, int fakeroot);

// images.c
int resolve_image(const char *spec, const char *req_platform, char rootfs_out[PATH_MAX], char plat_out[32]);
int pack_rootfs_c(const char *root_dir, const char *archive_path);
int cmd_images(void);
int cmd_import(int argc, char **argv);
int cmd_pull(int argc, char **argv);
int cmd_commit(int argc, char **argv);

// instances.c
int meta_read(const char *path, const char *key, char *out, size_t cap);
void resolve_guest_prog(const char *rootfs, const char *prog, char out[PATH_MAX]);
void clone_container_rootfs(const char *src_rootfs, const char *dst_rootfs);
void parse_volume(const char *vol, char host_out[PATH_MAX], char guest_out[PATH_MAX], int *ro_out);
int cmd_run(int argc, char **argv);
int cmd_exec(int argc, char **argv);
int cmd_ps(int argc, char **argv);
int cmd_stop(int argc, char **argv);
int cmd_rm(int argc, char **argv);

// gui.c
typedef struct {
    char **run_argv;
    int use_pty;
    CocoaDisplay *disp;
    int rc;
} GuiRunnerArgs;

int run_wait_pty(char *const argv[]);
void *wayland_thread_fn(void *arg);
void *gui_runner_thread_fn(void *arg);
int cmd_screenshot(int argc, char **argv);

#endif
