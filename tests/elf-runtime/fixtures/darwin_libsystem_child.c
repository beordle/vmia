#include <errno.h>
#include <mach/mach.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern int posix_spawnattr_set_importancewatch_port_np(posix_spawnattr_t *attr, int count, mach_port_t *ports);

static int waited(pid_t child, int code) {
    int status;
    return waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == code;
}

static int reusable_pages(void) {
    size_t page = (size_t)getpagesize();
    char *memory = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (memory == MAP_FAILED) return 0;
    if (madvise(memory + 1, page - 1, MADV_CAN_REUSE) ||
        madvise(memory, page, MADV_FREE_REUSABLE) ||
        madvise(memory, page, MADV_FREE_REUSE)) return 0;
    memory[0] = 'r';
    if (memory[0] != 'r' || mprotect(memory + page, page, PROT_READ)) return 0;
    if (madvise(memory + page, page, MADV_FREE_REUSABLE) != -1 || errno != EPERM) return 0;
    if (munmap(memory + page, page)) return 0;
    if (madvise(memory, 3 * page, MADV_FREE_REUSE) != -1 || errno != EINVAL) return 0;
    return !munmap(memory, page) && !munmap(memory + 2 * page, page);
}

int main(void) {
    pid_t child = fork();
    if (child < 0) return 2;
    if (!child) {
        execl("/usr/bin/false", "false", (char *)NULL);
        _exit(126);
    }
    if (!waited(child, 1)) return 3;

    char *const args[] = {"true", NULL};
    char *const env[] = {NULL};
    if (posix_spawn(&child, "/usr/bin/true", NULL, NULL, args, env) || !waited(child, 0)) return 4;

    mach_port_options_t options = {.flags = MPO_INSERT_SEND_RIGHT};
    mach_port_t watchport;
    if (mach_port_construct(mach_task_self(), &options, 0, &watchport)) return 5;
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr) || posix_spawnattr_set_importancewatch_port_np(&attr, 1, &watchport)) return 6;
    if (posix_spawn(&child, "/usr/bin/true", NULL, &attr, args, env) || !waited(child, 0)) return 7;
    mach_port_type_t type;
    if (mach_port_type(mach_task_self(), watchport, &type) || !(type & MACH_PORT_TYPE_SEND) ||
        mach_port_destruct(mach_task_self(), watchport, -1, 0)) return 8;
    if (posix_spawn(&child, "/usr/bin/true", NULL, &attr, args, env) != EINVAL) return 9;
    posix_spawnattr_destroy(&attr);
    if (!reusable_pages()) return 10;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 1;
}
