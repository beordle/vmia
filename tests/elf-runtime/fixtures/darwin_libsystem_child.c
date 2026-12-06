#include <unistd.h>

int main(void) {
    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 1;
}
