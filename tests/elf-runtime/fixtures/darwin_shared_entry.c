#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

// Mach imports and ordinary mmap share one region list even though only
// the former go through the Mach dispatcher.
static void *map_pages(void *context) {
    size_t page = *(size_t *)context;
    for (int i = 0; i < 1024; ++i) {
        volatile unsigned char *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) return context;
        p[0] = 17;
        if (munmap((void *)p, page)) return context;
    }
    return NULL;
}

static int check_alias(mach_port_t self, mach_port_t entry, size_t page, vm_inherit_t inherit) {
    mach_vm_address_t address = 0;
    if (mach_vm_map(self, &address, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                    VM_PROT_DEFAULT, VM_PROT_DEFAULT, inherit)) return 1;
    volatile unsigned char *alias = (volatile unsigned char *)(uintptr_t)address;
    int failed = alias[0] != 42;
    if (inherit == VM_INHERIT_SHARE) {
        mach_vm_address_t target = 0;
        vm_prot_t current, maximum;
        if (mach_vm_remap(self, &target, page, 0, VM_FLAGS_ANYWHERE, self, address, FALSE,
                          &current, &maximum, VM_INHERIT_SHARE)) {
            failed = 1;
        } else {
            alias[1]++;
            if (*(volatile unsigned char *)(uintptr_t)(target + 1) != alias[1]) failed = 1;
            if (mach_vm_deallocate(self, target, page)) failed = 1;
        }
    }
    return mach_vm_deallocate(self, address, page) || failed;
}

// Creating an entry replaces the backing of the original private mapping.
// Import it without inheritance to exercise the second region update too.
static int check_new_entry(mach_port_t self, size_t page) {
    volatile unsigned char *source = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (source == MAP_FAILED) return 1;
    source[0] = 23;
    memory_object_size_t size = page;
    mach_port_t entry = MACH_PORT_NULL;
    int failed = mach_make_memory_entry_64(self, &size, (uintptr_t)source, MAP_MEM_VM_SHARE | VM_PROT_DEFAULT,
                                           &entry, MACH_PORT_NULL);
    if (!failed) {
        source[0] = 42;
        failed = check_alias(self, entry, page, VM_INHERIT_NONE);
        if (mach_port_deallocate(self, entry)) failed = 1;
    }
    return munmap((void *)source, page) || failed;
}

static int concurrent_maps(mach_port_t self, mach_port_t entry, size_t page) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, map_pages, &page)) return 1;
    int failed = 0;
    for (int i = 0; i < 128 && !failed; ++i) {
        thread_act_array_t threads;
        mach_msg_type_number_t count;
        if (check_new_entry(self, page) || check_alias(self, entry, page, VM_INHERIT_SHARE) ||
            task_threads(self, &threads, &count)) {
            failed = 1;
            break;
        }
        for (unsigned j = 0; j < count; ++j)
            if (MACH_PORT_VALID(threads[j]) && mach_port_deallocate(self, threads[j])) failed = 1;
        if (vm_deallocate(self, (vm_address_t)threads, count * sizeof(*threads))) failed = 1;
    }
    void *error = NULL;
    return pthread_join(thread, &error) || error || failed;
}

// A compositor can send many distinct surface rights in one Mach message.
// Drop the original mappings before receiving so only the message owns them.
static int entry_batch(mach_port_t self, size_t page) {
    enum { COUNT = 24 };
    typedef struct {
        mach_msg_header_t header;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t ports[COUNT];
        mach_msg_trailer_t trailer;
    } Batch;
    mach_port_t port;
    if (mach_port_allocate(self, MACH_PORT_RIGHT_RECEIVE, &port)) return 1;
    Batch batch = {
        .header = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
                   .msgh_size = offsetof(Batch, trailer), .msgh_remote_port = port, .msgh_id = 123},
        .body = {.msgh_descriptor_count = COUNT},
    };
    for (int i = 0; i < COUNT; ++i) {
        unsigned char *p = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p == MAP_FAILED) return 1;
        p[0] = (unsigned char)(i + 1);
        memory_object_size_t size = page;
        mach_port_t entry;
        if (mach_make_memory_entry_64(self, &size, (uintptr_t)p, MAP_MEM_VM_SHARE | VM_PROT_DEFAULT,
                                      &entry, MACH_PORT_NULL) || munmap(p, page)) return 1;
        batch.ports[i] = (mach_msg_port_descriptor_t){
            .name = entry, .disposition = MACH_MSG_TYPE_MOVE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR,
        };
    }
    mach_msg_return_t result = mach_msg_send(&batch.header);
    if (result) {
        fprintf(stderr, "memory entry batch send failed: %#x\n", result);
        return 1;
    }
    Batch received = {0};
    if (mach_msg(&received.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(received), port, 5000,
                 MACH_PORT_NULL) || received.header.msgh_id != 123 || received.body.msgh_descriptor_count != COUNT)
        return 1;
    for (int i = 0; i < COUNT; ++i) {
        mach_vm_address_t alias = 0;
        mach_port_t entry = received.ports[i].name;
        if (received.ports[i].disposition != MACH_MSG_TYPE_MOVE_SEND ||
            mach_vm_map(self, &alias, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                        VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_SHARE) ||
            *(volatile unsigned char *)(uintptr_t)alias != i + 1 ||
            mach_vm_deallocate(self, alias, page) || mach_port_deallocate(self, entry)) return 1;
    }
    return mach_port_mod_refs(self, port, MACH_PORT_RIGHT_RECEIVE, -1);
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
    if (entry_batch(self, page)) return 6;
    if (concurrent_maps(self, entry, page)) return 5;
    if (mach_vm_deallocate(self, address, size) || mach_port_deallocate(self, entry) ||
        munmap((void *)original, 3 * page)) return 4;
    return !(initialized && source_to_alias && alias_to_source && adjacent_pages);
}
