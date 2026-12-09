/* Monotonic counter guest for live snapshot/restore migration checks (hv <-> shadow). */
#include <stdio.h>
#include <unistd.h>

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    for (int i = 1; i <= 12; ++i) {
        printf("tick %d\n", i);
        usleep(250000);
    }
    printf("DONE\n");
    return 0;
}
