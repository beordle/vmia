#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { FILES = 400, ENTRIES = FILES + 2 };
enum { NAME_OFFSET = 19 };

struct linux_dirent64 {
    uint64_t ino;
    int64_t offset;
    unsigned short length;
    unsigned char type;
    char name[];
};

static int fail(const char *operation) {
    fprintf(stderr, "directory cookies: %s\n", operation);
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 2) return fail("expected a directory");
    int fd = open(argv[1], O_RDONLY | O_DIRECTORY);
    int copy = fd < 0 ? -1 : dup(fd);
    if (copy < 0) return fail("open or dup");

    _Alignas(struct linux_dirent64) char buffer[128];
    int64_t offsets[ENTRIES];
    char names[ENTRIES][sizeof(buffer)];
    size_t count = 0;
    long bytes;
    while ((bytes = syscall(SYS_getdents64, count % 2 ? copy : fd, buffer, sizeof(buffer))) > 0) {
        for (long i = 0; i < bytes;) {
            const struct linux_dirent64 *entry = (const void *)(buffer + i);
            if (count == ENTRIES || entry->length < 24 || entry->length % 8 || i + entry->length > bytes ||
                !memchr(entry->name, '\0', entry->length - NAME_OFFSET))
                return fail("invalid record or too many entries");
            for (size_t j = 0; j < count; ++j)
                if (!strcmp(names[j], entry->name)) return fail("repeated entry");
            strcpy(names[count], entry->name);
            offsets[count++] = entry->offset;
            i += entry->length;
        }
        if (lseek(copy, 0, SEEK_CUR) != offsets[count - 1]) return fail("dup did not share d_off");
    }
    if (bytes < 0 || count != ENTRIES) return fail("incomplete listing");

    const size_t indices[] = {127, 254, 1, 382, 126, 255};
    for (size_t i = 0; i < sizeof(indices) / sizeof(*indices); ++i) {
        size_t index = indices[i];
        if (lseek(copy, offsets[index], SEEK_SET) != offsets[index]) return fail("seek to saved cookie");
        if (syscall(SYS_getdents64, fd, buffer, sizeof(buffer)) <= 0) return fail("read after seek");
        const struct linux_dirent64 *entry = (const void *)buffer;
        if (strcmp(entry->name, names[index + 1])) return fail("wrong entry after seek");
    }
    if (lseek(copy, offsets[ENTRIES - 1], SEEK_SET) != offsets[ENTRIES - 1] ||
        syscall(SYS_getdents64, fd, buffer, sizeof(buffer)) != 0) return fail("seek to end");
    if (lseek(fd, 0, SEEK_SET) != 0 ||
        syscall(SYS_getdents64, copy, buffer, sizeof(buffer)) <= 0) return fail("read after rewind");
    const struct linux_dirent64 *entry = (const void *)buffer;
    if (strcmp(entry->name, names[0])) return fail("wrong first entry after rewind");

    close(copy);
    close(fd);
    puts("getdents64 cookies, shared position and rewind OK");
    return 0;
}
