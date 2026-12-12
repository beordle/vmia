#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

// Foundation uses a chdir action even for a task with no redirected streams.
static int foundation(void) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/pwd"];
    task.currentDirectoryURL = [NSURL fileURLWithPath:@"/usr/bin" isDirectory:YES];
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    NSError *error = nil;
    if (![task launchAndReturnError:&error]) {
        fprintf(stderr, "NSTask launch: %s\n", error.localizedDescription.UTF8String);
        return 1;
    }
    [task waitUntilExit];
    NSData *output = [pipe.fileHandleForReading readDataToEndOfFile];
    return task.terminationStatus || ![output isEqualToData:[@"/usr/bin\n" dataUsingEncoding:NSUTF8StringEncoding]];
}

static int actions(int directory, const char *relative, int expected) {
    posix_spawn_file_actions_t a;
    if (posix_spawn_file_actions_init(&a)) return 1;
    int err = posix_spawn_file_actions_addfchdir_np(&a, directory);
    if (!err) err = posix_spawn_file_actions_addclose(&a, directory);
    if (!err) err = posix_spawn_file_actions_addchdir_np(&a, relative);
    if (!err) err = posix_spawn_file_actions_addopen(&a, 7, "true", O_RDONLY, 0);
    pid_t pid;
    char *const args[] = {"true", NULL}, *const env[] = {NULL};
    if (!err) err = posix_spawn(&pid, "/usr/bin/true", &a, NULL, args, env);
    posix_spawn_file_actions_destroy(&a);
    if (err) return err != expected;
    int status;
    return waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) || expected;
}

// A later action fails after a successful directory change. SETEXEC must
// leave the original process in its previous directory on that error.
static int rollback(void) {
    posix_spawn_file_actions_t a;
    posix_spawnattr_t attr;
    char *const args[] = {"false", NULL}, *const env[] = {NULL};
    if (posix_spawnattr_init(&attr) || posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETEXEC) ||
        posix_spawn_file_actions_init(&a) || posix_spawn_file_actions_addchdir_np(&a, "/usr") ||
        posix_spawn_file_actions_addopen(&a, 7, "vmia-missing-exec-file", O_RDONLY, 0)) return 1;
    int err = posix_spawn(NULL, "/usr/bin/false", &a, &attr, args, env);
    posix_spawn_file_actions_destroy(&a);
    posix_spawnattr_destroy(&attr);
    return err != ENOENT;
}

int main(void) {
    @autoreleasepool {
        char before[PATH_MAX], after[PATH_MAX];
        if (!getcwd(before, sizeof(before))) return 1;
        // SETEXEC is supported before NSTask creates its helper threads.
        if (rollback() || !getcwd(after, sizeof(after)) || strcmp(before, after)) return 6;
        if (foundation()) return 2;
        int directory = open("/usr", O_RDONLY | O_DIRECTORY);
        if (directory < 0 || actions(directory, "bin", 0)) return 3;
        if (actions(directory, "vmia-missing-subdir", ENOENT)) return 4;
        if (close(directory) || !getcwd(after, sizeof(after)) || strcmp(before, after)) return 5;
        puts("NSTask and ordered spawn directory actions passed");
    }
    return 0;
}
