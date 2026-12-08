// Declaration stubs of <Security/Security.h> (README.md): what the runtime uses, with the macOS
// SDK's prototypes and constant values.
#ifndef VMIA_STUB_SECURITY_H
#define VMIA_STUB_SECURITY_H

#include <CoreFoundation/CoreFoundation.h>

typedef struct __SecCertificate *SecCertificateRef;
typedef struct __SecPolicy *SecPolicyRef;
typedef struct __SecTrust *SecTrustRef;

enum { errSecSuccess = 0 };

SecCertificateRef SecCertificateCreateWithData(CFAllocatorRef allocator, CFDataRef data);
SecPolicyRef SecPolicyCreateSSL(Boolean server, CFStringRef hostname);
OSStatus SecTrustCreateWithCertificates(CFTypeRef certificates, CFTypeRef policies, SecTrustRef *trust);
bool SecTrustEvaluateWithError(SecTrustRef trust, CFErrorRef *error);

#endif
