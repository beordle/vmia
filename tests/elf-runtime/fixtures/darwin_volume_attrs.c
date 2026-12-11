#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <unistd.h>

typedef struct {
    uint32_t size;
    vol_capabilities_attr_t capabilities;
    unsigned char uuid[16];
    vol_attributes_attr_t attributes;
} VolumeReply;

int main(void) {
    struct attrlist request = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES | ATTR_VOL_UUID | ATTR_VOL_ATTRIBUTES,
    };
    int fd = open("/", O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        perror("open /");
        return 1;
    }

    VolumeReply path = {0}, descriptor = {0};
    if (getattrlist("/", &request, &path, sizeof(path), FSOPT_ATTR_CMN_EXTENDED) ||
        fgetattrlist(fd, &request, &descriptor, sizeof(descriptor), 0)) {
        perror("volume attributes");
        close(fd);
        return 2;
    }
    if (path.size != sizeof(path) || descriptor.size != sizeof(descriptor) ||
        memcmp(&path, &descriptor, sizeof(path)) ||
        !(path.capabilities.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_ATTRLIST) ||
        !(path.attributes.validattr.volattr & ATTR_VOL_UUID)) {
        fputs("Unexpected volume attribute layout or capabilities\n", stderr);
        close(fd);
        return 3;
    }

    request.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
    unsigned char uuid[sizeof(uint32_t) + sizeof(path.uuid)];
    uint32_t full_size = 0;
    if (getattrlist("/", &request, uuid, sizeof(uuid), 0) ||
        fgetattrlist(fd, &request, &full_size, sizeof(full_size), FSOPT_REPORT_FULLSIZE)) {
        perror("volume UUID");
        close(fd);
        return 4;
    }
    if (full_size != sizeof(uuid) || memcmp(uuid + sizeof(uint32_t), path.uuid, sizeof(path.uuid))) {
        fputs("Inconsistent volume UUID or truncated length\n", stderr);
        close(fd);
        return 5;
    }
    return close(fd) ? 6 : 0;
}
