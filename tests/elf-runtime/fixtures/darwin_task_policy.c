// Exercise the SDK's variable-length task policy messages on macOS and Shadow.
#include <mach/mach.h>
#include <mach/task_policy.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "task policy line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int check_role(int role, boolean_t defaults, unsigned capacity) {
    integer_t info[17] = {0};
    unsigned expected = capacity > 16 ? 16 : capacity;
    info[expected] = 42;
    mach_msg_type_number_t count = capacity;
    boolean_t get_default = defaults;
    CHECK(task_policy_get(mach_task_self(), TASK_CATEGORY_POLICY, info, &count, &get_default) == KERN_SUCCESS);
    CHECK(count == expected && info[0] == role && get_default == defaults);
    CHECK(info[expected] == 42);
    return 0;
}

static int check_suppression(void) {
    // The SDK exposes the flavor but not the private 16-word payload.
    integer_t info[16] = {1, 1, LATENCY_QOS_TIER_2, 1, 0, 0, THROUGHPUT_QOS_TIER_3, 1, 1};
    integer_t out[16] = {0};
    mach_port_t self = mach_task_self();
    CHECK(!task_policy_set(self, TASK_SUPPRESSION_POLICY, info, 16));
    CHECK(task_policy_set(self, TASK_SUPPRESSION_POLICY, info, 15) == KERN_INVALID_ARGUMENT);
    info[2] = 1;
    CHECK(task_policy_set(self, TASK_SUPPRESSION_POLICY, info, 16) == KERN_INVALID_ARGUMENT);
    info[2] = LATENCY_QOS_TIER_2;
    for (int i = 0; i < 2; ++i) {
        boolean_t defaults = i;
        mach_msg_type_number_t count = 16;
        CHECK(!task_policy_get(self, TASK_SUPPRESSION_POLICY, out, &count, &defaults));
        CHECK(count == 16 && defaults == i);
        for (int j = 0; j < 16; ++j) CHECK(out[j] == (i ? 0 : info[j]));
    }
    CHECK(!task_policy_set(self, TASK_SUPPRESSION_POLICY, out, 16));
    return 0;
}

static int check_name(pid_t child) {
    mach_port_t name;
    CHECK(!task_name_for_pid(mach_task_self(), child, &name));
    integer_t info[16] = {TASK_BACKGROUND_APPLICATION};
    int flavors[] = {TASK_CATEGORY_POLICY, TASK_SUPPRESSION_POLICY};
    for (int i = 0; i < 2; ++i) {
        boolean_t defaults = FALSE;
        mach_msg_type_number_t count = i ? 16 : 1;
        CHECK(task_policy_set(name, flavors[i], info, count) == KERN_INVALID_ARGUMENT);
        CHECK(task_policy_get(name, flavors[i], info, &count, &defaults) == KERN_INVALID_ARGUMENT);
    }
    CHECK(!mach_port_deallocate(mach_task_self(), name));
    return 0;
}

int main(void) {
    mach_port_t self = mach_task_self();
    integer_t roles[] = {TASK_FOREGROUND_APPLICATION, TASK_BACKGROUND_APPLICATION, TASK_DEFAULT_APPLICATION};
    for (unsigned i = 0; i < sizeof(roles) / sizeof(roles[0]); ++i) {
        CHECK(task_policy_set(self, TASK_CATEGORY_POLICY, &roles[i], TASK_CATEGORY_POLICY_COUNT) == KERN_SUCCESS);
        CHECK(!check_role(roles[i], FALSE, 1));
        CHECK(!check_role(TASK_UNSPECIFIED, TRUE, 1));
    }
    integer_t invalid = TASK_UNSPECIFIED;
    CHECK(task_policy_set(self, TASK_CATEGORY_POLICY, &invalid, 1) == KERN_INVALID_ARGUMENT);
    CHECK(task_policy_set(self, TASK_CATEGORY_POLICY, roles, 0) == KERN_INVALID_ARGUMENT);
    boolean_t defaults = FALSE;
    mach_msg_type_number_t count = 0;
    CHECK(task_policy_get(self, TASK_CATEGORY_POLICY, roles, &count, &defaults) == KERN_INVALID_ARGUMENT);
    CHECK(!check_role(TASK_DEFAULT_APPLICATION, FALSE, 2));
    CHECK(!check_role(TASK_DEFAULT_APPLICATION, FALSE, 17));

    struct task_qos_policy qos = {LATENCY_QOS_TIER_2, THROUGHPUT_QOS_TIER_3}, out = {0};
    CHECK(!task_policy_set(self, TASK_BASE_QOS_POLICY, (task_policy_t)&qos, TASK_QOS_POLICY_COUNT));
    CHECK(!task_policy_set(self, TASK_CATEGORY_POLICY, roles, 1));
    count = TASK_QOS_POLICY_COUNT;
    CHECK(!task_policy_get(self, TASK_BASE_QOS_POLICY, (task_policy_t)&out, &count, &defaults));
    CHECK(count == TASK_QOS_POLICY_COUNT && out.task_latency_qos_tier == qos.task_latency_qos_tier &&
          out.task_throughput_qos_tier == qos.task_throughput_qos_tier);
    CHECK(!check_suppression());
    int gate[2];
    CHECK(!pipe(gate));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char byte;
        close(gate[1]);
        if (read(gate[0], &byte, 1) != 0) _exit(1);
        _exit(check_role(TASK_UNSPECIFIED, FALSE, 1));
    }
    close(gate[0]);
    int failed = check_name(child);
    close(gate[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!failed);
    CHECK(!check_role(TASK_FOREGROUND_APPLICATION, FALSE, 1));
    return 0;
}
