// Whom Darwin trusts, for fetching (core/fetch/fetch_host.h, host/posix/fetch.h; refactor/34-fetch.md,
// section 3), the same on macOS and iOS: the system's verifier (SecTrust, which knows the
// keychains' roots, those a profile installs, and fetches missing intermediates), and the proxy
// the system's settings give for a URL (CFNetwork). Darwin keeps no file of roots of its own.

#include "host/posix/fetch.h"

#include "core/fetch/fetch_host.h"

#include <CFNetwork/CFNetwork.h>
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>

#include <stdio.h>
#include <string.h>

enum { CHAIN_MAX = 16 };

const char *const posix_fetch_root_files[] = {NULL};
const char *const posix_fetch_root_directory = NULL;
const int posix_fetch_host_verifies = 1;

// `text` as UTF-8 into `out`; "" when it is not a string or does not fit.
static void copy_string(CFTypeRef text, char *out, size_t capacity) {
    if (!capacity) return;
    *out = 0;
    if (!text || CFGetTypeID(text) != CFStringGetTypeID() ||
        !CFStringGetCString((CFStringRef)text, out, (CFIndex)capacity, kCFStringEncodingUTF8))
        *out = 0;
}

int fetch_trust_verify(const FetchCertificate *chain, size_t count, const char *host, char *message, size_t capacity) {
    if (!count) {
        snprintf(message, capacity, "the server sent no certificate");
        return -1;
    }
    if (count > CHAIN_MAX) count = CHAIN_MAX;
    const void *certificates[CHAIN_MAX];
    size_t made = 0;
    int result = -1;
    CFArrayRef array = NULL;
    CFStringRef name = NULL;
    SecPolicyRef policy = NULL;
    SecTrustRef trust = NULL;
    CFErrorRef error = NULL;
    for (; made < count; ++made) {
        CFDataRef data = CFDataCreate(kCFAllocatorDefault, chain[made].der, (CFIndex)chain[made].size);
        certificates[made] = data ? SecCertificateCreateWithData(kCFAllocatorDefault, data) : NULL;
        if (data) CFRelease(data);
        if (!certificates[made]) break;
    }
    if (made != count) {
        snprintf(message, capacity, "certificate %zu of the server's chain cannot be read", made + 1);
        goto done;
    }
    array = CFArrayCreate(kCFAllocatorDefault, certificates, (CFIndex)count, &kCFTypeArrayCallBacks);
    name = CFStringCreateWithCString(kCFAllocatorDefault, host, kCFStringEncodingUTF8);
    policy = name ? SecPolicyCreateSSL(true, name) : NULL;
    if (!array || !policy) {
        snprintf(message, capacity, "out of memory");
        goto done;
    }
    OSStatus status = SecTrustCreateWithCertificates(array, policy, &trust);
    if (status != errSecSuccess || !trust) {
        snprintf(message, capacity, "the chain cannot be checked (OSStatus %d)", (int)status);
        goto done;
    }
    if (!SecTrustEvaluateWithError(trust, &error)) {
        CFStringRef words = error ? CFErrorCopyDescription(error) : NULL;
        char text[256];
        copy_string(words, text, sizeof(text));
        if (words) CFRelease(words);
        snprintf(message, capacity, "%s", *text ? text : "the system does not trust it");
        goto done;
    }
    result = 0;
done:
    for (size_t i = 0; i < made; ++i) CFRelease(certificates[i]);
    if (error) CFRelease(error);
    if (trust) CFRelease(trust);
    if (policy) CFRelease(policy);
    if (name) CFRelease(name);
    if (array) CFRelease(array);
    return result;
}

int fetch_system_proxy(const char *host, char *proxy, size_t capacity) {
    if (!capacity) return -1;
    *proxy = 0;
    char text[300];
    int length = snprintf(text, sizeof(text), strchr(host, ':') ? "https://[%s]/" : "https://%s/", host);
    if (length < 0 || (size_t)length >= sizeof(text)) return 0;
    CFDictionaryRef settings = CFNetworkCopySystemProxySettings();
    if (!settings) return 0;
    CFURLRef url = CFURLCreateWithBytes(kCFAllocatorDefault, (const UInt8 *)text, length, kCFStringEncodingUTF8, NULL);
    CFArrayRef proxies = url ? CFNetworkCopyProxiesForURL(url, settings) : NULL;
    int result = 0;
    // The first that is direct or an HTTP proxy; a script (PAC) or SOCKS is passed over.
    for (CFIndex i = 0, n = proxies ? CFArrayGetCount(proxies) : 0; i < n; ++i) {
        CFDictionaryRef entry = CFArrayGetValueAtIndex(proxies, i);
        CFTypeRef type = CFDictionaryGetValue(entry, kCFProxyTypeKey);
        if (!type || CFEqual(type, kCFProxyTypeNone)) break;
        if (!CFEqual(type, kCFProxyTypeHTTP) && !CFEqual(type, kCFProxyTypeHTTPS)) continue;
        char name[256];
        copy_string(CFDictionaryGetValue(entry, kCFProxyHostNameKey), name, sizeof(name));
        CFTypeRef number = CFDictionaryGetValue(entry, kCFProxyPortNumberKey);
        int port = 0;
        if (number && CFGetTypeID(number) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)number, kCFNumberIntType, &port);
        if (!*name || port <= 0 || port > 65535) continue;
        int written = snprintf(proxy, capacity, strchr(name, ':') ? "http://[%s]:%d" : "http://%s:%d", name, port);
        if (written < 0 || (size_t)written >= capacity) *proxy = 0, result = -1;
        break;
    }
    if (proxies) CFRelease(proxies);
    if (url) CFRelease(url);
    CFRelease(settings);
    return result;
}
