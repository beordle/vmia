#include <dispatch/dispatch.h>
#include <pthread.h>
#include <unistd.h>

static void on_worker(void *context) {
    if (pthread_main_np()) _exit(2);
    dispatch_semaphore_signal(context);
}

int main(void) {
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    if (!queue || !done) return 1;
    // Submit more jobs than the experimental pool can create threads for.
    for (unsigned i = 0; i < 12; ++i) {
        dispatch_async_f(queue, done, on_worker);
        if (dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER)) return 1;
    }
    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
