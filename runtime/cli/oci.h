#ifndef VMIA_CLI_OCI_H
#define VMIA_CLI_OCI_H

// Native OCI Distribution v2 image puller, in-memory whiteout layer merger, ELFROOT3 packer,
// and VMIAHTML1 single-file HTML5 bundler (linked only into native CLI targets via [cli-main],
// never into vmia.wasm or esp32).

#include "core/instance/run_spec.h"

#include <stddef.h>

// Pulls an OCI image reference (e.g., "alpine:3.21", "ghcr.io/org/app:tag") into an ELFROOT3
// pack file at `out_pack_path`.
// `arch` is "auto" (prefers arm64, falls back to amd64), "arm64", or "amd64".
// `mirror` and `bearer_token` may be NULL. Returns 0 on success, INSTANCE_FAILED on error.
int oci_pull_to_pack(const char *state_dir, const char *image_ref, const char *arch,
                     const char *mirror, const char *bearer_token, int strip_bloat,
                     const char *out_pack_path, char *chosen_arch_out, size_t chosen_cap);

// Implements `vmia oci2html IMAGE [-o OUT] [--arch auto|arm64|amd64] [--mirror HOST]
// [--token TOK] [--template VMIAHTML1] [--no-strip] [--pack-only]`.
int oci_cmd_oci2html(const char *state_dir, const RunStrings *words);

// Whether `word` looks like an OCI image reference (contains ':' or '/', not http(s)://).
int oci_looks_like_ref(const char *word);

// Default local image name derived from an OCI ref (e.g., "alpine:3.21" -> "alpine-3.21").
void oci_default_image_name(const char *ref, char *out, size_t cap);

#endif
