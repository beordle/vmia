#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// Grow a private arena twice. Each larger reservation keeps the old prefix
// alive at both addresses, including pages from an earlier remap.
static int grow_arena(mach_port_t self, size_t page) {
    vm_address_t bases[3];
    size_t size = page;
    for (int i = 0; i < 3; ++i, size *= 4) {
        unsigned char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) return 1;
        bases[i] = (vm_address_t)p;
        p[size - 1] = 71 + i;
        if (!i) continue;
        vm_prot_t current = 0, maximum = 0;
        vm_address_t target = bases[i];
        kern_return_t kr = vm_remap(self, &target, size / 4, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                    self, bases[i - 1], FALSE, &current, &maximum, VM_INHERIT_NONE);
        if (kr || target != bases[i] || (current & VM_PROT_DEFAULT) != VM_PROT_DEFAULT ||
            (maximum & VM_PROT_DEFAULT) != VM_PROT_DEFAULT) {
            fprintf(stderr, "vm_remap round %d failed: %d, protection %d/%d\n", i, kr, current, maximum);
            return 1;
        }
        if (p[size / 4 - 1] != 70 + i || p[size - 1] != 71 + i) return 1;
        volatile unsigned char *first = (volatile unsigned char *)bases[0];
        first[0] = 17 + i;
        if (p[0] != 17 + i) return 1;
        p[1] = 23 + i;
        if (first[1] != 23 + i) return 1;
    }
    // A child keeps the original page and the untouched tail of the last
    // reservation. Its non-inherited prefix must be absent.
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        int missing = vm_protect(mach_task_self(), bases[2], page, FALSE, VM_PROT_READ);
        _exit(missing != KERN_INVALID_ADDRESS || *(volatile unsigned char *)bases[0] != 19 ||
              *(volatile unsigned char *)(bases[2] + 16 * page - 1) != 73);
    }
    int status;
    if (waitpid(child, &status, 0) != child || status) return 1;
    if (munmap((void *)bases[0], page) || munmap((void *)bases[1], 4 * page)) return 1;
    return *(volatile unsigned char *)bases[2] != 19 || munmap((void *)bases[2], 16 * page);
}

// A hole in the second page must give an error before any page is replaced.
static int failed_overwrite(mach_port_t self, size_t page) {
    unsigned char *p = mmap(NULL, page * 5, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 1;
    p[0] = 31;
    p[3 * page] = 79;
    p[4 * page] = 97;
    if (munmap(p + page, page)) return 1;
    vm_address_t target = (vm_address_t)(p + 3 * page);
    vm_prot_t current, maximum;
    kern_return_t result = vm_remap(self, &target, 2 * page, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                    self, (vm_address_t)p, FALSE, &current, &maximum, VM_INHERIT_NONE);
    if (!result || p[3 * page] != 79 || p[4 * page] != 97) return 1;
    return munmap(p, page) || munmap(p + 2 * page, 3 * page);
}

int main(void) {
    size_t page = (size_t)getpagesize();
    if (grow_arena(mach_task_self(), page)) return 1;
    if (failed_overwrite(mach_task_self(), page)) return 2;
    puts("vm_remap: repeated growth, alias lifetime, inheritance and failed overwrite passed");
    return 0;
}
