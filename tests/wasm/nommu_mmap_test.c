#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    // 1. imagefs MAP_PRIVATE + MADV_DONTNEED reloads original image bytes.
    int ifd = open("/etc/alpine-release", O_RDONLY);
    if (ifd < 0) { perror("open /etc/alpine-release"); return 1; }
    char *ip = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, ifd, 0);
    if (ip == MAP_FAILED) { perror("mmap imagefs private"); return 2; }
    if (memcmp(ip, "3.21.", 5) != 0) {
        fprintf(stderr, "FAIL: unexpected alpine-release: %.8s\n", ip);
        return 3;
    }
    ip[0] = 'X';
    ip[1] = 'Y';
    if (madvise(ip, 4096, MADV_DONTNEED) != 0) { perror("madvise imagefs"); return 4; }
    if (memcmp(ip, "3.21.", 5) != 0) {
        fprintf(stderr, "FAIL: imagefs MADV_DONTNEED did not reload (got 0x%02x 0x%02x)\n",
                (unsigned char)ip[0], (unsigned char)ip[1]);
        return 5;
    }
    munmap(ip, 4096);

    // 2. imagefs MAP_SHARED | PROT_READ succeeds; PROT_WRITE fails with EACCES.
    char *is = mmap(NULL, 4096, PROT_READ, MAP_SHARED, ifd, 0);
    if (is == MAP_FAILED) { perror("mmap imagefs shared ro"); return 6; }
    if (memcmp(is, "3.21.", 5) != 0) {
        fprintf(stderr, "FAIL: imagefs shared ro mismatch\n");
        return 7;
    }
    munmap(is, 4096);
    errno = 0;
    void *iw = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ifd, 0);
    if (iw != MAP_FAILED || errno != EACCES) {
        fprintf(stderr, "FAIL: imagefs shared rw should fail EACCES (got errno=%d)\n", errno);
        return 8;
    }
    close(ifd);

    // 3. tmpfs MAP_PRIVATE + MADV_DONTNEED reloads live tmpfs bytes.
    int tfd = open("/tmp/madv_test.dat", O_CREAT | O_RDWR | O_TRUNC, 0600);
    if (tfd < 0) { perror("open /tmp/madv_test.dat"); return 9; }
    if (write(tfd, "TMPFS_ORIG_DATA", 15) != 15) { perror("write tmpfs"); return 10; }
    char *tp = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, tfd, 0);
    if (tp == MAP_FAILED) { perror("mmap tmpfs private"); return 11; }
    if (memcmp(tp, "TMPFS_ORIG_DATA", 15) != 0) {
        fprintf(stderr, "FAIL: tmpfs private initial read mismatch\n");
        return 12;
    }
    memset(tp, 'Z', 15);
    if (madvise(tp, 4096, MADV_DONTNEED) != 0) { perror("madvise tmpfs"); return 13; }
    if (memcmp(tp, "TMPFS_ORIG_DATA", 15) != 0) {
        fprintf(stderr, "FAIL: tmpfs MADV_DONTNEED did not reload (got %.15s)\n", tp);
        return 14;
    }
    munmap(tp, 4096);

    // 4. tmpfs MAP_SHARED coherency across two mappings.
    char *s1 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, tfd, 0);
    char *s2 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, tfd, 0);
    if (s1 == MAP_FAILED || s2 == MAP_FAILED) { perror("mmap tmpfs shared"); return 15; }
    memcpy(s1, "SHARED_COHERENT", 15);
    if (memcmp(s2, "SHARED_COHERENT", 15) != 0) {
        fprintf(stderr, "FAIL: tmpfs shared mapping not coherent\n");
        return 16;
    }
    munmap(s1, 4096);
    munmap(s2, 4096);
    close(tfd);

    printf("NOMMU_MMAP_ALL_OK\n");
    return 0;
}
