// /proc/filesystems describes the guest's registered filesystem types.
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    DIR *proc = opendir("/proc");
    if (!proc) return 1;
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(proc)))
        if (!strcmp(entry->d_name, "filesystems")) found = 1;
    closedir(proc);
    if (!found) return 2;

    int fd = open("/proc/filesystems", O_RDONLY);
    if (fd < 0) return 3;
    char content[512] = {0};
    size_t length = 0;
    for (;;) {
        ssize_t count = read(fd, content + length, sizeof(content) - 1 - length);
        if (count < 0) return 4;
        if (!count) break;
        length += (size_t)count;
        if (length == sizeof(content) - 1) return 4;
    }
    close(fd);
    if (strcmp(content, "nodev\tfuse\nnodev\tbinfmt_misc\nnodev\ttmpfs\nnodev\tdebugfs\nnodev\tcgroup\nnodev\tcgroup2\nnodev\tcpuset\n")) return 5;
    printf("%s", content);
    return 0;
}
