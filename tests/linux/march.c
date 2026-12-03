// Guest program for tests/linux/run.sh, built with -march=x86-64-v3: the compiler encodes its
// floating-point code with VEX and vectorizes the loop with AVX2 and FMA, without asking the CPU
// first. A guest whose CPU is x86-64-v2 must die of SIGILL running it; on x86-64-v3 it prints
// its sum.

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int n = argc > 1 ? atoi(argv[1]) : 4096;
    float *a = malloc(n * sizeof(float)), *b = malloc(n * sizeof(float));
    if (!a || !b) return 1;
    for (int i = 0; i < n; ++i) {
        a[i] = (float)i;
        b[i] = (float)(2 * i);
    }
    float sum = 0;
    for (int i = 0; i < n; ++i) sum += a[i] * b[i];
    printf("sum %.0f\n", sum);
    return 0;
}
