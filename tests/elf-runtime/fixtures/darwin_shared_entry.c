#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

// Mach imports and ordinary mmap share one region list even though only
// the former go through the Mach dispatcher.
static void *map_pages(void *context) {
    size_t page = *(size_t *)context;
    for (int i = 0; i < 256; ++i) {
        volatile unsigned char *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) return context;
        p[0] = 17;
        if (munmap((void *)p, page)) return context;
    }
    return NULL;
}

static int concurrent_maps(mach_port_t self, mach_port_t entry, size_t page) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, map_pages, &page)) return 1;
    int failed = 0;
    for (int i = 0; i < 64 && !failed; ++i) {
        mach_vm_address_t address = 0;
        thread_act_array_t threads;
        mach_msg_type_number_t count;
        // Exercise the second region-table update for non-inherited aliases, and
        // the private-to-shared replacement while another thread maps pages.
        vm_inherit_t inherit = i % 2 ? VM_INHERIT_NONE : VM_INHERIT_SHARE;
        if (mach_vm_map(self, &address, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                        VM_PROT_DEFAULT, VM_PROT_DEFAULT, inherit) ||
            *(volatile unsigned char *)(uintptr_t)address != 42 ||
            mach_vm_deallocate(self, address, page) || task_threads(self, &threads, &count)) {
            failed = 1;
            break;
        }
        if (i % 4 == 0) {
            unsigned char *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            memory_object_size_t length = page;
            mach_port_t live = MACH_PORT_NULL;
            if (p == MAP_FAILED) { failed = 1; break; }
            p[0] = 31;
            if (mach_make_memory_entry_64(self, &length, (uintptr_t)p, MAP_MEM_VM_SHARE | VM_PROT_DEFAULT,
                                          &live, MACH_PORT_NULL) || p[0] != 31 ||
                mach_port_deallocate(self, live) || munmap(p, page)) failed = 1;
        }
        for (unsigned j = 0; j < count; ++j)
            if (MACH_PORT_VALID(threads[j]) && mach_port_deallocate(self, threads[j])) failed = 1;
        if (vm_deallocate(self, (vm_address_t)threads, count * sizeof(*threads))) failed = 1;
    }
    void *error = NULL;
    return pthread_join(thread, &error) || error || failed;
}

int main(void) {
    size_t page = (size_t)getpagesize();
    volatile unsigned char *original = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE,
                                            MAP_PRIVATE | MAP_ANON, -1, 0);
    if (original == MAP_FAILED) return 1;
    original[0] = 7;
    original[page] = 23;
    original[2 * page] = 9;
    mach_port_t self = mach_task_self(), entry = MACH_PORT_NULL;
    memory_object_size_t size = page;
    kern_return_t make = mach_make_memory_entry_64(self, &size, (uintptr_t)(original + page),
                                                   MAP_MEM_VM_SHARE | VM_PROT_DEFAULT, &entry, MACH_PORT_NULL);
    if (make) {
        printf("make=%d\n", make);
        return 2;
    }
    mach_vm_address_t address = 0;
    kern_return_t map = mach_vm_map(self, &address, size, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                                   VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_SHARE);
    if (map) {
        printf("map=%d\n", map);
        return 3;
    }
    volatile unsigned char *alias = (volatile unsigned char *)(uintptr_t)address;
    int initialized = alias[0] == 23;
    original[page] = 42;
    int source_to_alias = alias[0] == 42;
    alias[1] = 51;
    int alias_to_source = original[page + 1] == 51;
    int adjacent_pages = original[0] == 7 && original[2 * page] == 9;
    printf("initialized=%d source_to_alias=%d alias_to_source=%d adjacent_pages=%d\n",
           initialized, source_to_alias, alias_to_source, adjacent_pages);
    if (concurrent_maps(self, entry, page)) return 5;
    if (mach_vm_deallocate(self, address, size) || mach_port_deallocate(self, entry) ||
        munmap((void *)original, 3 * page)) return 4;
    return !(initialized && source_to_alias && alias_to_source && adjacent_pages);
}
