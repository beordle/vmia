#include <CoreGraphics/CoreGraphics.h>
#include <unistd.h>

int main(void) {
    CGDirectDisplayID displays[16];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(16, displays, &count) != kCGErrorSuccess ||
        !count || !displays[0]) return 1;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 1;
}
