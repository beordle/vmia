// Declaration stubs of <CFNetwork/CFNetwork.h> (README.md): what the runtime uses, with the macOS
// SDK's prototypes.
#ifndef VMIA_STUB_CFNETWORK_H
#define VMIA_STUB_CFNETWORK_H

#include <CoreFoundation/CoreFoundation.h>

extern const CFStringRef kCFProxyTypeKey;
extern const CFStringRef kCFProxyHostNameKey;
extern const CFStringRef kCFProxyPortNumberKey;
extern const CFStringRef kCFProxyTypeNone;
extern const CFStringRef kCFProxyTypeHTTP;
extern const CFStringRef kCFProxyTypeHTTPS;

CFDictionaryRef CFNetworkCopySystemProxySettings(void);
CFArrayRef CFNetworkCopyProxiesForURL(CFURLRef url, CFDictionaryRef proxySettings);

#endif
