#include <stdio.h>
#include <unistd.h>
int main(void) {
    unsigned long observed;
    __asm__ volatile("mov x18, #12345" : : : "x18");
    usleep(1000);
    __asm__ volatile("mov %0, x18" : "=r"(observed));
    printf("x18 after usleep: %lu (initially 12345)\n", observed);
    return observed == 0 ? 0 : 1;
}
