// Verify the out-of-line send rights for both the initial thread and a live pthread.
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static mach_port_t other;
static int done;

static void *run(void *unused) {
    (void)unused;
    pthread_mutex_lock(&lock);
    other = mach_thread_self();
    pthread_cond_signal(&changed);
    while (!done) pthread_cond_wait(&changed, &lock);
    pthread_mutex_unlock(&lock);
    mach_port_deallocate(mach_task_self(), other);
    return NULL;
}

static int check(mach_port_t self) {
    thread_act_array_t threads;
    mach_msg_type_number_t count;
    kern_return_t kr = task_threads(mach_task_self(), &threads, &count);
    if (kr) {
        fprintf(stderr, "task_threads returned %#x\n", kr);
        return 2;
    }
    unsigned main_count = 0, other_count = 0;
    for (unsigned i = 0; i < count; ++i) {
        mach_port_type_t type;
        if (mach_port_type(mach_task_self(), threads[i], &type) || !(type & MACH_PORT_TYPE_SEND)) return 3;
        main_count += threads[i] == self;
        other_count += threads[i] == other;
        if (mach_port_deallocate(mach_task_self(), threads[i])) return 4;
    }
    if (vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(*threads))) return 5;
    return main_count != 1 || other_count != 1 ? 6 : 0;
}

int main(void) {
    mach_port_t self = mach_thread_self();
    pthread_t child;
    if (pthread_create(&child, NULL, run, NULL)) return 1;
    pthread_mutex_lock(&lock);
    while (!other) pthread_cond_wait(&changed, &lock);
    int result = check(self);
    if (!result) result = check(self);
    done = 1;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&lock);
    if (pthread_join(child, NULL) || mach_port_deallocate(mach_task_self(), self)) return 7;
    return result;
}
