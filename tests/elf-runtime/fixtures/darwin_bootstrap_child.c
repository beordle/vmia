#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <unistd.h>

int main(void) {
    mach_port_t missing = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, "org.example.vmia.unregistered", &missing) != BOOTSTRAP_UNKNOWN_SERVICE)
        return 1;
    mach_port_t service = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, "com.apple.windowserver.active", &service) != KERN_SUCCESS ||
        !MACH_PORT_VALID(service)) return 2;
    mach_port_t service_again = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, "com.apple.windowserver.active", &service_again) != KERN_SUCCESS ||
        service_again != service) return 3;
    if (mach_port_deallocate(mach_task_self(), service) != KERN_SUCCESS) return 4;
    mach_port_type_t type = 0;
    if (mach_port_type(mach_task_self(), service, &type) != KERN_SUCCESS || type != MACH_PORT_TYPE_SEND) return 5;
    if (mach_port_deallocate(mach_task_self(), service_again) != KERN_SUCCESS ||
        mach_port_type(mach_task_self(), service, &type) != KERN_INVALID_NAME) return 6;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 7;
}
