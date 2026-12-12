#ifndef ELF_RUNTIME_CORE_NAMECODEC_H
#define ELF_RUNTIME_CORE_NAMECODEC_H

#include <stddef.h>

// Byte-exact cross-filesystem filename codec (Playbook §4.2).
// - Safe lowercase ASCII names pass through verbatim (zero overhead, human-readable).
// - Uppercase, Windows-forbidden characters, trailing dot/space, Windows reserved
//   device names (CON/PRN/AUX/NUL/COM1..9/LPT1..9), non-UTF-8 bytes, or ".vx~"
//   prefixes are reversibly encoded using ".vx~" + hex (or compact CJK 14-bit for long names).
// Returns encoded/decoded length on success, or negative Linux errno (-ENAMETOOLONG / -EINVAL).
int namecodec_encode(const char *guest_name, size_t guest_len, char *host_out, size_t host_cap);
// Force the reversible representation even for lowercase names on a case collision.
int namecodec_escape(const char *guest_name, size_t guest_len, char *host_out, size_t host_cap);
int namecodec_windows_device(const char *name, size_t len);
int namecodec_decode(const char *host_name, size_t host_len, char *guest_out, size_t guest_cap);

// The host names that are no guest's: ".vu~" and what follows, the staging names of unnamed files
// (core/host_unnamed.h). No guest name encodes to one (a guest name that starts so is encoded), and
// decoding one fails with -ENOENT, so that no listing or lookup of the guest finds it.
#define NAMECODEC_UNNAMED ".vu~"
int namecodec_is_unnamed(const char *host_name, size_t host_len);

#endif
