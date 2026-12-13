#ifndef ELF_RUNTIME_DARWIN_GUI_QOS_H
#define ELF_RUNTIME_DARWIN_GUI_QOS_H

#include <TargetConditionals.h>
#if TARGET_OS_OSX
#include <mach/mach.h>
#include <mach/task_policy.h>
#include <pthread.h>
#include <sched.h>
#endif

// A GUI launched from the CLI can have no application role. In that case
// macOS may schedule even user-initiated threads at the default priority.
// Request the ordinary application role for this task only. Never replace
// a role assigned by the host, or presume that the window is foreground.
static inline void darwin_gui_application_role(void) {
#if TARGET_OS_OSX
    task_category_policy_data_t policy;
    mach_msg_type_number_t count = TASK_CATEGORY_POLICY_COUNT;
    boolean_t defaults = FALSE;
    if (task_policy_get(mach_task_self(), TASK_CATEGORY_POLICY, (task_policy_t)&policy, &count, &defaults) ==
            KERN_SUCCESS && count == TASK_CATEGORY_POLICY_COUNT && policy.role == TASK_UNSPECIFIED) {
        policy.role = TASK_DEFAULT_APPLICATION;
        (void)task_policy_set(mach_task_self(), TASK_CATEGORY_POLICY, (task_policy_t)&policy, count);
    }
#endif
}

// Only the caller survives fork. Its pthread QoS can still report the
// parent's class even though the new thread runs at Darwin's default
// timeshare priority. Match the user-initiated file servers on that thread
// only. Preserve any non-default scheduling policy or explicit priority.
static inline void darwin_gui_fork_main(void) {
#if TARGET_OS_OSX
    enum { DEFAULT_TIMESHARE = 31, USER_INITIATED_TIMESHARE = 37 };
    int policy;
    struct sched_param param;
    pthread_t thread = pthread_self();
    if (!pthread_getschedparam(thread, &policy, &param) && policy == SCHED_OTHER &&
        (param.sched_priority == DEFAULT_TIMESHARE || param.sched_priority == USER_INITIATED_TIMESHARE)) {
        // On a nested fork libpthread remembers 37 but the kernel starts
        // the new thread at 31 again. Reapply the same request in that case.
        param.sched_priority = USER_INITIATED_TIMESHARE;
        (void)pthread_setschedparam(thread, policy, &param);
    }
#endif
}

#endif
