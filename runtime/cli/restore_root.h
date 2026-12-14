#ifndef VMIA_CLI_RESTORE_ROOT_H
#define VMIA_CLI_RESTORE_ROOT_H

// `vmia restore FILE` without --root (refactor/11-snapshot.md, "根从哪里来"): when the snapshot's
// root is a rootfs pack it names by its full SHA-256, the pack in $VMIA_HOME/packs/SHA256.pack, and
// when that is not there yet, the pack fetched once from the URL the snapshot recorded beside it
// (SNAPSHOT_ROOT_SOURCE, from --root-source or --root URL), checked against the digest before it
// is kept. --root names the root instead, as before.

#include "core/instance/run_spec.h"

// Gives `spec` (a restore that names no root) the root its snapshot needs, when it can be found:
// 0 with spec->root set, or a snapshot whose root is not a pack (spec left as it was). Otherwise
// INSTANCE_FAILED, with why and what to do on stderr. The strings it sets are static.
int restore_find_root(const char *state_dir, RunSpec *spec);

#endif
