// A DADisk can be constructed before diskarbitrationd knows the media.
// Check for actual descriptions separately from the IOKit registry tests.
#include <DiskArbitration/DiskArbitration.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>

static int check_disk(const char *source, DADiskRef disk, const char *expected) {
    if (!disk) {
        fprintf(stderr, "%s could not create a disk\n", source);
        return 1;
    }
    const char *bsd = DADiskGetBSDName(disk);
    CFDictionaryRef description = DADiskCopyDescription(disk);
    int failed = !bsd || strcmp(bsd, expected) || !description || !CFDictionaryGetCount(description);
    fprintf(stderr, "%s BSD name %s, description fields %ld\n", source, bsd ? bsd : "(missing)",
            description ? CFDictionaryGetCount(description) : 0L);
    if (description) CFRelease(description);
    CFRelease(disk);
    return failed;
}

int main(void) {
    struct statfs root;
    if (statfs("/", &root) || strncmp(root.f_mntfromname, "/dev/", 5)) return 2;
    const char *bsd = root.f_mntfromname + 5;
    DASessionRef session = DASessionCreate(NULL);
    if (!session) return 3;
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, CFSTR("/"), kCFURLPOSIXPathStyle, true);
    if (!url) return 4;
    int failed = check_disk("Path", DADiskCreateFromVolumePath(NULL, session, url), bsd);
    CFRelease(url);
    failed |= check_disk("BSD", DADiskCreateFromBSDName(NULL, session, bsd), bsd);
    io_service_t media = IOServiceGetMatchingService(kIOMainPortDefault,
                                                    IOBSDNameMatching(kIOMainPortDefault, 0, bsd));
    if (media) {
        failed |= check_disk("IOMedia", DADiskCreateFromIOMedia(NULL, session, media), bsd);
        IOObjectRelease(media);
    } else {
        fputs("No matching IOMedia\n", stderr);
        failed = 1;
    }
    CFRelease(session);
    return failed;
}
