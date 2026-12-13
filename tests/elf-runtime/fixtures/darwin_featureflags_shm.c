#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    int fd = shm_open("com.apple.featureflags.shm", O_RDONLY, 0);
    if (fd < 0) {
        printf("open errno=%d\n", errno);
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st)) return 2;
    printf("size=%lld mode=%o\n", (long long)st.st_size, st.st_mode & 0777);
    struct stat errst;
    int err_open = fstat(STDERR_FILENO, &errst) == 0;
    printf("stderr_open=%d same_file=%d\n", err_open,
           err_open && st.st_dev == errst.st_dev && st.st_ino == errst.st_ino);
    if (st.st_size < 32) return 3;
    const uint32_t *view = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (view == MAP_FAILED) {
        printf("mmap errno=%d\n", errno);
        return 4;
    }
    int magic_ok = !memcmp(view, "FEATFLAG", 8);
    printf("magic_ok=%d\n", magic_ok);
    munmap((void *)view, (size_t)st.st_size);
    close(fd);
    return magic_ok ? 0 : 5;
}
