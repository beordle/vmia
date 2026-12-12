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
    int left = !strcmp(argv[2], "left");
    int edge = !strcmp(argv[2], "edge");
    if (!left && !edge && strcmp(argv[2], "right")) return 1;
    // The default 1179x2556 screen starts at x=474. The SpringBoard
    // page swipe starts too far inside for a navigation edge gesture.
    int start = edge ? 477 : (left ? 745 : 537);
    int end = edge ? 733 : (left ? 537 : 745);
    int y = (edge ? 360 : 512) * 32767 / 720;
    for (int i = 0; i <= 16; ++i) {
        int x = start + (end - start) * i / 16;
        if (darwin_instance_pointer(control, x * 32767 / 1280, y, 1)) return 3;
        usleep(i == 0 || i == 16 ? 80000 : 20000);
    }
    int error = darwin_instance_pointer(control, end * 32767 / 1280, y, 0);
    close(control);
    usleep(100000);
    return error != 0;
}
