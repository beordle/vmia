// The browser page's example program (refactor/39-terminals.md, section 6.6): tools/build_web.sh
// builds it static against musl for x86-64 and for AArch64 (examples/hello-ARCH in the page's
// directory), and the page runs it when the visitor picks it, as it runs an ELF file dropped on it.
// An ordinary Linux program: the same file runs on a Linux machine of its architecture.
#include <stdio.h>
#include <sys/utsname.h>
#include <unistd.h>

int main(void) {
    struct utsname name;
    if (uname(&name)) return 1;
    printf("Hello from a static %s Linux program, pid %d, on %s %s.\n", name.machine, (int)getpid(),
           name.sysname, name.release);
    printf("The same file runs as it is on any %s Linux machine: nothing was rebuilt for the browser.\n", name.machine);
    return 0;
}
