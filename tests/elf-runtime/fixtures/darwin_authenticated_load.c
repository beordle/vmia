#include <stdint.h>
#include <stdio.h>
int main(void) {
    uint64_t words[] = {17, 29};
    uintptr_t address = (uintptr_t)words;
    uint64_t value = 0;
    __asm__ volatile("pacdza %0\nldraa %1, [%0, #8]!" : "+r"(address), "=r"(value) : : "memory");
    int valid = value == 29 && address == (uintptr_t)&words[1];
    printf("authenticated load and writeback=%d\n", valid);
    return !valid;
}
