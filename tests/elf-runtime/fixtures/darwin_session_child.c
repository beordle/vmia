#include <Security/AuthSession.h>
#include <bsm/audit.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <unistd.h>

static void *check_thread_session(void *argument) {
    const SecuritySessionId expected = *(const SecuritySessionId *)argument;
    SecuritySessionId session = 0;
    return !SessionGetInfo(callerSecuritySession, &session, NULL) && session == expected ? argument : NULL;
}

int main(void) {
    SecuritySessionId session = 0;
    SessionAttributeBits attributes = 0;
    if (SessionGetInfo(callerSecuritySession, &session, &attributes) || !session || session == callerSecuritySession)
        return 1;

    auditinfo_addr_t info;
    if (getaudit_addr(&info, sizeof(info)) || (SecuritySessionId)info.ai_asid != session || info.ai_flags != attributes)
        return 2;
    auditinfo_addr_t query = {.ai_asid = info.ai_asid};
    if (auditon(A_GETSINFO_ADDR, &query, sizeof(query)) || query.ai_asid != info.ai_asid || query.ai_auid != info.ai_auid)
        return 3;
    query.ai_asid = 0;
    if (auditon(A_GETSINFO_ADDR, &query, sizeof(query)) != -1 || errno != EINVAL) return 4;

    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count) != KERN_SUCCESS ||
        token.val[0] != info.ai_auid || token.val[5] != (uint32_t)getpid() || token.val[6] != session)
        return 5;
    pthread_t thread;
    void *joined = NULL;
    if (pthread_create(&thread, NULL, check_thread_session, &session) || pthread_join(thread, &joined) || joined != &session)
        return 6;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
