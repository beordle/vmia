#ifndef VMIA_GUEST_DARWIN_MACHO_H
#define VMIA_GUEST_DARWIN_MACHO_H

#include "core/guest.h"

enum { DARWIN_MH_EXECUTE = 2, DARWIN_MH_DYLINKER = 7, DARWIN_CDHASH_BYTES = 20 };

typedef struct {
    uint8_t uuid[16];
    uint32_t build_platform; // LC_BUILD_VERSION, unrelated to the code-signing platform flag
    uint64_t slice_offset;
    uint8_t cdhash[DARWIN_CDHASH_BYTES];
    int has_cdhash;
    char identity[128];
    char team_id[32];
    size_t der_entitlements_offset;
    uint32_t der_entitlements_size;
    size_t xml_entitlements_offset;
    uint32_t xml_entitlements_size;
} DarwinExecutable;

// A top-level boolean in the modern DER code signing entitlement blob.
int darwin_der_entitlement_enabled(const uint8_t *bytes, size_t size, const char *name);

int darwin_macho_candidate(const unsigned char *bytes, size_t length);
// Locate the Seatbelt policy collection inside a Mach-O kernel fileset.
int darwin_macho_sandbox_collection(const unsigned char *bytes, size_t length,
                                    const unsigned char **collection, size_t *size);
// True when the file range lies in read-only text and in the contiguous code-signing
// coverage of an ARM64 dylib or bundle. The host authenticates the signature separately.
int darwin_macho_library_text(const unsigned char *bytes, size_t length, uint64_t offset, uint64_t size);
int darwin_macho_plan(const unsigned char *bytes, size_t length, unsigned type, ElfImage *plan,
                      DarwinExecutable *executable);
int darwin_macho_stack(GuestRegion stack, unsigned char *storage, uint64_t header, int dynamic,
                       const char *path, size_t argc, char *const argv[], size_t envc, char *const envp[],
                       size_t guard_size, const uint64_t random[4], const DarwinExecutable *executable,
                       const uint64_t boot_salt[2], GuestAddress *sp);

#endif
