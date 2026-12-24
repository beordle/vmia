// Where the dynamic linker enters vmia_bridge_arm (arm_host.c), as bionic's crtbegin does: the
// initial stack to __libc_init, which calls main and exits with what it returns. The program has no
// constructors or destructors of its own.

#include <stddef.h>

int main(void);

typedef struct {
    void (**preinit_array)(void), (**init_array)(void), (**fini_array)(void);
} structors_array_t;

_Noreturn void __libc_init(void *raw_args, void (*onexit)(void), int (*slingshot)(int, char **, char **),
                           const structors_array_t *structors);

static int run_main(int argc, char **argv, char **envp) {
    (void)argc, (void)argv, (void)envp;
    return main();
}

__attribute__((used, visibility("hidden"))) _Noreturn void bridge_start(void *raw_args) {
    static const structors_array_t none = {NULL, NULL, NULL};
    __libc_init(raw_args, NULL, run_main, &none);
}

__asm__(".text\n.balign 4\n.globl _start\n.type _start,%function\n_start:\n"
        "    mov x29, #0\n"
        "    mov x30, #0\n"
        "    mov x0, sp\n"
        "    b bridge_start\n");
