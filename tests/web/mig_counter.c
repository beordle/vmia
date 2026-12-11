/*
 * Stateful Alpine Linux counter with a 2 MiB dirty heap buffer for verifying
 * WebRTC DataChannel Post-Copy Live Migration (VMIAPC01).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum { HEAP_WORDS = (2u * 1024u * 1024u) / 4u };

int main(void) {
    uint32_t *buf = malloc(HEAP_WORDS * sizeof(uint32_t));
    if (!buf) return 1;
    uint32_t expected = 0;
    for (uint32_t i = 0; i < HEAP_WORDS; ++i) {
        uint32_t v = (i * 2654435761u) ^ 0xA5A5A5A5u;
        buf[i] = v;
        expected ^= v;
    }
    printf("INIT_CHECKSUM=%08x HEAP_BYTES=%u\n", expected, HEAP_WORDS * 4u);
    fflush(stdout);

    struct timespec ts = { .tv_sec = 0, .tv_nsec = 250000000L };
    for (uint32_t tick = 1; tick <= 60; ++tick) {
        // Walk across the entire 2 MiB heap every tick so post-copy demand paging
        // fetches every cold 64 KiB chunk over WebRTC RTCDataChannel and proves integrity.
        uint32_t sum = 0;
        for (uint32_t i = 0; i < HEAP_WORDS; ++i) sum ^= buf[i];
        printf("TICK=%u CHECKSUM=%08x OK=%d\n", tick, sum, sum == expected ? 1 : 0);
        fflush(stdout);
        nanosleep(&ts, NULL);
    }
    free(buf);
    return 0;
}
