#ifndef VMIA_ABI_DARWIN_CODESIGN_H
#define VMIA_ABI_DARWIN_CODESIGN_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int require_apple_anchor;        // Require CMS signature chaining to Apple Root CA (G1/G2/G3)
    int require_platform;            // Require CodeDirectory platform != 0 (Apple platform binary)
    const char *require_identifier;  // Optional: CodeDirectory identifier must match exactly
    const char *require_entitlement; // Optional: XML entitlements must declare this key (and not <false/>)
} DarwinCodesignPolicy;

typedef struct {
    int valid;
    int apple_platform;
    uint8_t cdhash[32];
    // SHA-256 of the leaf certificate that authenticated the selected CodeDirectory.
    uint8_t signer[32];
    char identifier[128];
} DarwinCodesignResult;

// Optional callback to load external bundle files (e.g. "Info.plist", "_CodeSignature/CodeResources")
// when referenced by non-zero special slots -1 or -3. The caller frees *out_data via free().
// Return 0 on success, non-zero on failure.
typedef int (*DarwinCodesignReadFile)(void *ctx, const char *rel_path,
                                      uint8_t **out_data, size_t *out_size);

// Verifies a thin or universal (fat) Mach-O binary in memory using pure C + Mbed TLS.
// Returns 1 if the binary's code signature is cryptographically valid and satisfies `policy`, 0 otherwise.
int darwin_codesign_verify(const uint8_t *image, size_t size,
                           const DarwinCodesignPolicy *policy,
                           DarwinCodesignReadFile read_bundle_file, void *ctx,
                           DarwinCodesignResult *out);

// Validate the ARM64 slice at the file offset used by Darwin's library-validation request.
int darwin_codesign_verify_arm64_at(const uint8_t *image, size_t size, uint64_t offset,
                                    DarwinCodesignResult *out);
int darwin_codesign_verify_arm64_at_policy(const uint8_t *image, size_t size, uint64_t offset,
                                           const DarwinCodesignPolicy *policy,
                                           DarwinCodesignResult *out);

#endif
