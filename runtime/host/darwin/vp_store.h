#ifndef VMIA_DARWIN_VP_STORE_H
#define VMIA_DARWIN_VP_STORE_H

#include <stddef.h>
#include <stdint.h>
#include <uuid/uuid.h>

// Supervisor-only persistence for opaque records already sealed by a provider.
// The upper is untrusted. Its UUID and revisions are not authentication data.
enum DarwinVPDomain { DARWIN_VP_KEYSTORE, DARWIN_VP_CREDENTIAL_MANAGER, DARWIN_VP_DOMAIN_COUNT };
enum { DARWIN_VP_MAX_SEALED = 16384 };
typedef struct {
    int upper; // borrowed from the supervisor's root mount
    uuid_t platform;
} DarwinVPStore;

// Returns host errno. Never creates an account record during boot.
int darwin_vp_store_init(DarwinVPStore *store, int upper, const uuid_t candidate);
// Absent and tombstoned records have size zero. A tombstone retains its revision.
int darwin_vp_store_read(const DarwinVPStore *store, enum DarwinVPDomain domain,
                         uint64_t *revision, void *sealed, size_t *size);
// Use revision zero for first creation. A stale writer gets EAGAIN.
int darwin_vp_store_commit(const DarwinVPStore *store, enum DarwinVPDomain domain,
                           uint64_t expected, const void *sealed, size_t size);

#endif
