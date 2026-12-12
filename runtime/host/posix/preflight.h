#ifndef VMIA_POSIX_PREFLIGHT_H
#define VMIA_POSIX_PREFLIGHT_H

// On success caller owns the two read-only descriptors (-1 for an absent snapshot).
const char *posix_handoff_open(const char *root, const char *restore, int ro, const char *digest,
                               int *pack, int *image, char pack_hash[65]);

#endif
