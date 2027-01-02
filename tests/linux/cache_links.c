// Much code whose blocks all run in one instance and whose branches do not (tests/linux/run.sh,
// shadow-cache-linked): what another instance adds to kept translations is links alone.
//
//   cache_links ARG...   each ARG a digit: one pass through every function with it
//
// Each function is `if (arg) leaf(); return sum + 1`. With 1 a pass runs every block of it, and the
// block after the call is reached by the call's return; with 0 the branch goes there directly.
#include <stdio.h>
#include <stdlib.h>

#define FUNCTIONS 8000
#define TEXT_(x) #x
#define TEXT(x) TEXT_(x)

// Each function is 32 bytes.
__asm__(".text\n"
        ".p2align 5\n"
        "leaf: ret\n"
        ".p2align 5\n"
        "functions:\n"
        ".rept " TEXT(FUNCTIONS) "\n"
        "  .p2align 5\n"
        "  testl %edi, %edi\n"
        "  jz 1f\n"
        "  call leaf\n"
        "1: leal 1(%rsi), %eax\n"
        "  ret\n"
        ".endr\n");
extern const char functions[] __attribute__((visibility("hidden")));

int main(int argc, char **argv) {
    int sum = 0;
    for (int pass = 1; pass < argc; ++pass)
        for (int i = 0; i < FUNCTIONS; ++i)
            sum = ((int (*)(int, int))(functions + 32 * (size_t)i))(atoi(argv[pass]), sum);
    printf("ran %d\n", sum);
    return 0;
}
