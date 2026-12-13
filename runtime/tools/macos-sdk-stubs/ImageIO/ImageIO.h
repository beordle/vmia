// Declaration stubs of <ImageIO/ImageIO.h> (README.md): what the runtime uses, with the macOS
// SDK's prototypes.
#ifndef VMIA_STUB_IMAGEIO_H
#define VMIA_STUB_IMAGEIO_H

#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>

typedef struct CGImageDestination *CGImageDestinationRef;

CGImageDestinationRef CGImageDestinationCreateWithURL(CFURLRef url, CFStringRef type, size_t count,
                                                      CFDictionaryRef options);
void CGImageDestinationAddImage(CGImageDestinationRef idst, CGImageRef image, CFDictionaryRef properties);
bool CGImageDestinationFinalize(CGImageDestinationRef idst);

#endif
