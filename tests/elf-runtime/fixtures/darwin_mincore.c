// Darwin mincore includes both partial pages and reports holes in the vector.
#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    size_t page = (size_t)getpagesize();
    char *base = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (base == MAP_FAILED) return 1;
    volatile char *bytes = base;
    bytes[0] = bytes[page] = bytes[2 * page] = bytes[3 * page] = 1;
    char vec[5] = {0};
    if (mincore(base + 7, 8, vec) || !(vec[0] & MINCORE_INCORE) || vec[1]) return 2;
    if (mincore(base + page - 1, 2, vec) || !(vec[0] & MINCORE_INCORE) ||
        !(vec[1] & MINCORE_INCORE) || vec[2]) return 3;
    if (mincore(base + 1, 0, vec + 4) || vec[4]) return 4;
    if (mprotect(base + 3 * page, page, PROT_NONE) || munmap(base + page, page)) return 5;
    if (mincore(base, page * 4, vec) || !(vec[0] & MINCORE_INCORE) || (vec[1] & MINCORE_INCORE) ||
        !(vec[2] & MINCORE_INCORE) || !(vec[3] & MINCORE_INCORE) || vec[4]) return 6;
    if (mincore(base, 8, NULL) != -1 || errno != EFAULT) return 7;
    if (mincore((void *)(UINTPTR_MAX - 15), 64, vec) != -1 || errno != EINVAL) return 8;
    if (mincore(&page, sizeof(page), vec) || !(vec[0] & MINCORE_INCORE)) return 9;
    return munmap(base, page) || munmap(base + 2 * page, 2 * page);
}
