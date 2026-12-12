// A DADisk can be constructed before diskarbitrationd knows the media.
// Check for actual descriptions separately from the IOKit registry tests.
#include <DiskArbitration/DiskArbitration.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>

static int check_disk(const char *source, DADiskRef disk, const char *expected, CFURLRef root) {
    if (!disk) {
        fprintf(stderr, "%s could not create a disk\n", source);
        return 1;
    }
    const char *bsd = DADiskGetBSDName(disk);
    CFDictionaryRef description = DADiskCopyDescription(disk);
    CFStringRef name = description ? CFDictionaryGetValue(description, kDADiskDescriptionMediaBSDNameKey) : NULL;
    char device[256];
    int failed = !bsd || strcmp(bsd, expected) || !name || CFGetTypeID(name) != CFStringGetTypeID() ||
                 !CFStringGetCString(name, device, sizeof(device), kCFStringEncodingUTF8) || strcmp(device, expected);
    fprintf(stderr, "%s BSD name %s, description fields %ld\n", source, bsd ? bsd : "(missing)",
            description ? CFDictionaryGetCount(description) : 0L);
    if (root && description) {
        CFURLRef path = CFDictionaryGetValue(description, kDADiskDescriptionVolumePathKey);
        CFStringRef kind = CFDictionaryGetValue(description, kDADiskDescriptionVolumeKindKey);
        CFUUIDRef uuid = CFDictionaryGetValue(description, kDADiskDescriptionVolumeUUIDKey);
        int at_root = path && CFGetTypeID(path) == CFURLGetTypeID() && CFEqual(path, root);
        int has_kind = kind && CFGetTypeID(kind) == CFStringGetTypeID() && CFStringGetLength(kind);
        int has_uuid = uuid && CFGetTypeID(uuid) == CFUUIDGetTypeID();
        fprintf(stderr, "%s volume at root %d, kind present %d, UUID present %d\n",
                source, at_root, has_kind, has_uuid);
        if (!at_root || !has_kind || !has_uuid) failed = 1;
    }
    if (description) CFRelease(description);
    CFRelease(disk);
    return failed;
}

int main(int argc, char **argv) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "--volume"))) return 2;
    struct statfs root;
    if (statfs("/", &root) || strncmp(root.f_mntfromname, "/dev/", 5)) return 2;
    const char *bsd = root.f_mntfromname + 5;
    DASessionRef session = DASessionCreate(NULL);
    if (!session) return 3;
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, CFSTR("/"), kCFURLPOSIXPathStyle, true);
    if (!url) return 4;
    CFURLRef root_url = argc == 2 ? url : NULL;
    int failed = check_disk("Path", DADiskCreateFromVolumePath(NULL, session, url), bsd, root_url);
    failed |= check_disk("BSD", DADiskCreateFromBSDName(NULL, session, bsd), bsd, root_url);
    io_service_t media = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOBSDNameMatching(kIOMainPortDefault, 0, bsd));
    if (media) {
        failed |= check_disk("IOMedia", DADiskCreateFromIOMedia(NULL, session, media), bsd, root_url);
        IOObjectRelease(media);
    } else {
        fputs("No matching IOMedia\n", stderr);
        failed = 1;
    }
    CFRelease(url);
    CFRelease(session);
    return failed;
}
