#define _GNU_SOURCE
#include "checkpoint_abi.h"

#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct Node {
    uint64_t value;
    struct Node *next;
} Node;

static uint64_t page_value(size_t index) {
    return (index + 1) * UINT64_C(0x9e3779b97f4a7c15);
}

int main(int argc, char **argv) {
    assert(argc == 3);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    size_t bytes = strtoul(argv[1], NULL, 10) * 1024 * 1024;
    size_t hot = strtoul(argv[2], NULL, 10);
    size_t pages = bytes / page;
    assert(hot && pages / hot >= 2);
    size_t stride = pages / hot;
    unsigned char *heap = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(heap != MAP_FAILED);
    for (size_t i = 0; i < pages; ++i) {
        size_t index = i * page;
        // Populate every page with different data so the checkpoint represents
        // fully initialized memory, even though resume touches a sparse set.
        for (size_t j = 0; j < page; j += sizeof(uint64_t))
            *(uint64_t *)(heap + index + j) = page_value(i) ^ page_value(j);
        ((Node *)(heap + index))->value = page_value(i);
    }

    for (size_t i = 0; i < hot; ++i) {
        Node *node = (Node *)(heap + i * stride * page);
        node->next = i + 1 < hot ? (Node *)(heap + (i + 1) * stride * page) : NULL;
    }
    assert(syscall(VMIA_LINUX_CHECKPOINT_SYSCALL) == 0);

    uint64_t sum = 0;
    volatile Node *node = (Node *)heap;
    for (size_t i = 0; i < hot; ++i) {
        assert(node == (Node *)(heap + i * stride * page));
        assert(node->value == page_value(i * stride));
        sum ^= node->value;
        node = node->next;
    }
    assert(!node);
    printf("ready pid=%ld heap=%p pages=%zu hot=%zu sum=%" PRIx64 "\n",
           (long)getpid(), (void *)heap, pages, hot, sum);
    assert(fflush(stdout) == 0);

    // The parent measures residency before it lets us touch the cold tail.
    char input;
    assert(read(STDIN_FILENO, &input, 1) == 1 && input == 'x');
    volatile Node *tail = (Node *)(heap + (pages - 1) * page);
    assert(tail->value == page_value(pages - 1));
    tail->value ^= 1;
    assert(tail->value == (page_value(pages - 1) ^ 1));
    static const char reply[] = "ok\n";
    assert(write(STDOUT_FILENO, reply, sizeof(reply) - 1) == sizeof(reply) - 1);
    return 0;
}
