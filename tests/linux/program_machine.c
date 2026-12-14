// The guest machine a launcher reads before its instance starts (host/posix/program_machine.h,
// core/snapshot/snapshot.h kernel_snapshot_source_machine): what macOS on Apple Silicon chooses its
// AArch64 or its x86-64 (Rosetta) vmia by (refactor/06-hosts.md section 6.4.7). Run on Linux, where
// the same POSIX code and core/ build.
//
//   program_machine ROOT PROGRAM SNAPSHOT [PACK]
//
// ROOT holds PROGRAM, an x86-64 ELF executable; SNAPSHOT is an x86-64 guest's snapshot; PACK, a
// rootfs pack of ROOT. The rest it makes in a directory of its own: an AArch64 ELF header, a "#!"
// script that names it, a file that is no program, a program found through PATH, an upper layer.

#include "host/posix/program_machine.h"
#include "host/posix/snapshot_lazy.h"
#include "core/snapshot/snapshot.h"
#include "core/linux_errno.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

// The arguments are read in no set order: `error` is the call's, made first (CHECK).
static void check(const char *what, int error, GuestMachine machine, int want_error, GuestMachine want) {
    int ok = error == want_error && (error || machine == want);
    if (!ok) {
        fprintf(stderr, "program_machine: %s: error %d machine %d, expected error %d machine %d\n", what, error,
                error ? -1 : (int)machine, want_error, want_error ? -1 : (int)want);
        ++failures;
    } else {
        printf("program_machine: %s: ok\n", what);
    }
}

#define CHECK(what, call, want_error, want)                                                                      \
    do {                                                                                                         \
        int error_ = (call);                                                                                     \
        check(what, error_, machine, want_error, want);                                                          \
    } while (0)

static void write_file(const char *path, const void *bytes, size_t size) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || write(fd, bytes, size) != (ssize_t)size || close(fd)) {
        perror(path);
        exit(1);
    }
}

// The machine of `program` (and its arguments) in `root`, a directory or a pack.
static int machine_of(RunRootKind kind, const char *root, const char *upper, RunMount *mounts, size_t mount_count,
                      const char *path, const char *program, GuestMachine *machine) {
    const char *argv[] = {program, "an-argument"};
    const char *env[] = {"HOME=/root", path};
    RunSpec spec = {.root_kind = kind, .root = {.host = root, .guest = "/"}, .upper = upper, .mounts = mounts,
                    .mount_count = mount_count, .argv = {argv, 2}};
    const RunStrings environment = {env, path ? 2 : 1};
    return posix_program_machine(&spec, &environment, machine);
}

int main(int argc, char **argv) {
    if (argc != 4 && argc != 5) {
        fputs("usage: program_machine ROOT PROGRAM SNAPSHOT [PACK]\n", stderr);
        return 2;
    }
    const char *root = argv[1], *program = argv[2], *snapshot = argv[3], *pack = argc == 5 ? argv[4] : NULL;
    char dir[] = "/tmp/vmia-program-machine.XXXXXX";
    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    char path[4096];
    // An AArch64 ELF header (EM_AARCH64, 183), which is all the choice reads.
    unsigned char arm[64] = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    arm[16] = 2;   // ET_EXEC
    arm[18] = 183; // e_machine
    arm[20] = 1;   // e_version
    snprintf(path, sizeof(path), "%s/arm", dir);
    write_file(path, arm, sizeof(arm));
    snprintf(path, sizeof(path), "%s/script", dir);
    write_file(path, "#!/t/arm -x\necho\n", 17);
    snprintf(path, sizeof(path), "%s/text", dir);
    write_file(path, "not a program\n", 14);
    snprintf(path, sizeof(path), "%s/bin", dir);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/bin/found", dir);
    write_file(path, arm, sizeof(arm));
    // An upper layer with an AArch64 file where the root has PROGRAM.
    char upper[4096];
    snprintf(upper, sizeof(upper), "%s/upper", dir);
    mkdir(upper, 0755);
    snprintf(path, sizeof(path), "%s%s", upper, program);
    for (char *slash = strchr(path + strlen(upper) + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        mkdir(path, 0755);
        *slash = '/';
    }
    write_file(path, arm, sizeof(arm));

    RunMount volume = {.host = dir, .guest = "/t"};
    GuestMachine machine = 0;
    const RunRootKind kind = RUN_ROOT_DIRECTORY;
    CHECK("x86-64 program in a directory root", machine_of(kind, root, NULL, NULL, 0, NULL, program, &machine), 0,
          GUEST_X86_64);
    CHECK("AArch64 header in a -v directory", machine_of(kind, root, NULL, &volume, 1, NULL, "/t/arm", &machine), 0,
          GUEST_AARCH64);
    CHECK("#! script: its interpreter's machine",
          machine_of(kind, root, NULL, &volume, 1, NULL, "/t/script", &machine), 0, GUEST_AARCH64);
    CHECK("a name looked up in PATH",
          machine_of(kind, root, NULL, &volume, 1, "PATH=/nowhere:/t/bin", "found", &machine), 0, GUEST_AARCH64);
    CHECK("a file that is no program", machine_of(kind, root, NULL, &volume, 1, NULL, "/t/text", &machine),
          -LINUX_ENOEXEC, 0);
    CHECK("a program that is not there", machine_of(kind, root, NULL, &volume, 1, NULL, "/t/missing", &machine),
          -LINUX_ENOENT, 0);
    CHECK("the upper layer before the root", machine_of(kind, root, upper, NULL, 0, NULL, program, &machine), 0,
          GUEST_AARCH64);
    CHECK("a pack at a URL is not looked in",
          machine_of(RUN_ROOT_PACK, "https://example.invalid/root.pack", NULL, NULL, 0, NULL, program, &machine),
          -LINUX_ENOENT, 0);
    if (pack)
        CHECK("x86-64 program in a rootfs pack", machine_of(RUN_ROOT_PACK, pack, NULL, NULL, 0, NULL, program, &machine),
              0, GUEST_X86_64);

    int fd = open(snapshot, O_RDONLY | O_CLOEXEC);
    PosixSnapshotFileSource backing;
    SnapshotSource source;
    int error = fd < 0 ? -LINUX_ENOENT : posix_snapshot_source_file_init(&source, &backing, fd);
    if (!error) error = kernel_snapshot_source_machine(&source, &machine);
    check("an x86-64 guest's snapshot", error, machine, 0, GUEST_X86_64);
    if (fd >= 0) close(fd);
    snprintf(path, sizeof(path), "%s/text", dir);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    error = fd < 0 ? -LINUX_ENOENT : posix_snapshot_source_file_init(&source, &backing, fd);
    if (!error) error = kernel_snapshot_source_machine(&source, &machine);
    if (fd >= 0) close(fd);
    check("a file that is no snapshot", error < 0 ? -LINUX_EINVAL : 0, machine, -LINUX_EINVAL, 0);

    char command[4200];
    snprintf(command, sizeof(command), "rm -rf '%s'", dir);
    if (system(command)) fprintf(stderr, "program_machine: cannot remove %s\n", dir);
    if (failures) fprintf(stderr, "program_machine: %d failed\n", failures);
    return failures != 0;
}
