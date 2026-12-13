#ifndef VMIA_CLI_ENVIRONMENT_H
#define VMIA_CLI_ENVIRONMENT_H

// The default environment, what `vmia shell` (and `vmia` alone) runs in (refactor/31-cli.md,
// section 2.1): an image in the state directory with a persistent home and a persistent layer for
// everything else, such as installed packages. It is `vmia run` with settings of its own, not
// another way to start an instance: this file turns the one into the other, and knows no host.

#include "core/fetch/fetch.h"
#include "core/instance/run_spec.h"

enum { ENVIRONMENT_PATH_MAX = 4096 };

// Where the default environment lives in a state directory ($VMIA_HOME).
typedef struct {
    char image[ENVIRONMENT_PATH_MAX];  // images/default: what `vmia import` fills
    char root[ENVIRONMENT_PATH_MAX];   // images/default/rootfs: the guest's /, never written
    char home[ENVIRONMENT_PATH_MAX];   // home: the guest's /root
    char layer[ENVIRONMENT_PATH_MAX];  // packages: what the guest changes of / outside /root
    char downloads[ENVIRONMENT_PATH_MAX]; // cache/downloads: the archive while it is installed
} DefaultEnvironment;

// Fills *environment for `state_dir`. Returns 0, or -1 when a path does not fit.
int default_environment_paths(const char *state_dir, DefaultEnvironment *environment);

// The archive the default environment's image comes from when there is none, for a host whose
// guests are `platform` (linux/amd64, linux/arm64): Alpine's minirootfs at a fixed release, and the
// SHA-256 it must have. NULL for a platform there is none for.
typedef struct {
    const char *name; // the file's name
    const char *url;
    const char *sha256; // in hexadecimal
} DefaultArchive;
const DefaultArchive *default_environment_archive(const char *platform);

// Makes `spec`, as `vmia shell` parsed it, the run it stands for: the root is the image, read
// only, with the layer over it; home is at /root, where the guest starts unless -w says otherwise;
// with no command the program is a login shell, on the caller's terminal when its standard input
// is one (`input_terminal`, instance_input_terminal), as ssh gives a terminal only then: a shell
// fed by a pipe reads its commands and ends at their end. `host` says whether home can be
// revalidated (RunHost.cache_policy): it can change from the host while the guest runs.
// The spec's strings then point into *environment, which must outlive it. Returns 0, or -1 when
// memory runs out.
int default_environment_spec(RunSpec *spec, const DefaultEnvironment *environment, const RunHost *host,
                             bool input_terminal);

// cli/install.c, which asks the host (core/instance/launch.h). Each returns 0, INSTANCE_FAILED with
// why on stderr, or (import) 2 for words it does not understand.
//
// Makes home and the layer if they are missing, and the image too, from default_environment_archive
// of `platform`: fetched, checked against its digest, unpacked.
int environment_prepare(const DefaultEnvironment *environment, const char *platform);
// `vmia import ARCHIVE [NAME]`: installs a tar archive or ELFROOT pack under images/NAME/rootfs
// (default NAME = "default"); refused when already installed.
int environment_import(const char *state_dir, const RunStrings *words);
// `vmia images`: lists installed images under $VMIA_HOME/images/ (NAME<tab>dir|pack).
int environment_images(const char *state_dir);
// `vmia rm NAME...`: removes installed images under $VMIA_HOME/images/.
int environment_rm(const char *state_dir, const RunStrings *names);
// `vmia pull [default|alpine]` or `vmia pull URL NAME`: downloads and installs an image.
int environment_pull(const DefaultEnvironment *environment, const char *state_dir, const char *platform,
                     const RunStrings *words);
// Resolves `$VMIA_HOME/images/<name>/rootfs` into `root_out` for `vmia run <image>`.
int environment_resolve_image(const char *state_dir, const char *name, char *root_out, size_t cap);

// Populates FetchSettings from standard proxy/CA environment variables.
void environment_fetch_settings(FetchSettings *out, uint64_t max_bytes);

#endif
