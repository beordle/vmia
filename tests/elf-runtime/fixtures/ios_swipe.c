// Exercise the same 1280x720 viewer coordinates on a test client and SpringBoard.
#include "host/darwin/instance_control.h"
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc != 3) return 1;
    int control = darwin_instance_control_socket(argv[1], 0);
    if (control < 0) return 2;
    if (!strcmp(argv[2], "taps")) {
        // Do not wait for the 16 ms polling timer between down and up.
        for (int i = 0; i < 4; ++i) {
            int x = (i % 2 ? 506 : 626) * 32767 / 1280;
            int y = (i % 2 ? 40 : 233) * 32767 / 720;
            if (darwin_instance_pointer(control, x, y, 1) ||
                darwin_instance_pointer(control, x, y, 0)) return 3;
        }
        close(control);
        return 0;
    }
    if (strcmp(argv[2], "left") && strcmp(argv[2], "right")) return 1;
    int left = !strcmp(argv[2], "left");
    for (int i = 0; i <= 16; ++i) {
        int x = left ? 745 - i * 13 : 537 + i * 13;
        if (darwin_instance_pointer(control, x * 32767 / 1280, 512 * 32767 / 720, 1)) return 3;
        usleep(i == 0 || i == 16 ? 80000 : 20000);
    }
    int error = darwin_instance_pointer(control, (left ? 537 : 745) * 32767 / 1280, 512 * 32767 / 720, 0);
    close(control);
    usleep(100000);
    return error != 0;
}
