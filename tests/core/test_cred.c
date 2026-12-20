// Credentials (core/task/cred.c): the id transitions, capabilities, prctl, execve of set-ID files, the
// permission rules, the owner record (core/fd/owner.c) and --user's parsing. The expected values are
// Linux's (kernel/sys.c, security/commoncap.c, fs/namei.c, fs/attr.c).

#include "check.h"
#include "core/task/cred.h"
#include "core/task/group_lists.h"
#include "linux_errno.h"
#include "core/fd/owner.h"

#include <string.h>

static const uint32_t KEEP = (uint32_t)KERNEL_ID_KEEP;

static KernelCredentials root(void) { return kernel_cred_make(0, 0); }
static KernelCredentials user(uint32_t uid) { return kernel_cred_make(uid, uid); }
static KernelStat file(uint32_t mode, uint32_t uid, uint32_t gid) {
    KernelStat status;
    memset(&status, 0, sizeof(status));
    status.mode = mode;
    status.uid = uid;
    status.gid = gid;
    return status;
}

static void test_identity(void) {
    KernelIdentity identity;
    CHECK_EQ(kernel_identity_parse("1000", &identity), 0);
    CHECK_EQ(identity.uid, 1000);
    CHECK_EQ(identity.gid, 1000); // the gid defaults to the uid
    CHECK_EQ(kernel_identity_parse("1000:50", &identity), 0);
    CHECK_EQ(identity.uid, 1000);
    CHECK_EQ(identity.gid, 50);
    CHECK_EQ(kernel_identity_parse("0", &identity), 0);
    CHECK_EQ(identity.uid, 0);
    CHECK_EQ(kernel_identity_parse("alice", &identity), -LINUX_EINVAL);
    CHECK_EQ(kernel_identity_parse("1000:", &identity), -LINUX_EINVAL);
    CHECK_EQ(kernel_identity_parse("", &identity), -LINUX_EINVAL);
    CHECK_EQ(kernel_identity_parse("4294967295", &identity), -LINUX_EINVAL); // (uid_t)-1 is no id

    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
    CHECK_EQ(kernel_identity()->uid, 0);
    CHECK_EQ(kernel_identity()->allow_setuid, 0);
    CHECK_EQ(kernel_cred_initial()->cap_effective, KERNEL_CAP_FULL);
    CHECK_EQ(kernel_identity_setup("1000:100", "1"), 0);
    CHECK_EQ(kernel_identity()->uid, 1000);
    CHECK_EQ(kernel_identity()->gid, 100);
    CHECK_EQ(kernel_identity()->allow_setuid, 1);
    CHECK_EQ(kernel_cred_initial()->euid, 1000);
    CHECK_EQ(kernel_cred_initial()->egid, 100);
    CHECK_EQ(kernel_cred_initial()->cap_effective, 0);
    CHECK_EQ(kernel_cred_initial()->cap_bounding, KERNEL_CAP_FULL);
    CHECK_EQ(kernel_identity_setup("x", NULL), -LINUX_EINVAL);
    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
}

static void test_setuid(void) {
    // root's setuid sets every uid and, without keepcaps, clears the capabilities.
    KernelCredentials cred = root();
    CHECK_EQ(kernel_cred_setuid(&cred, 1000, 0), 0);
    CHECK_EQ(cred.uid, 1000);
    CHECK_EQ(cred.euid, 1000);
    CHECK_EQ(cred.suid, 1000);
    CHECK_EQ(cred.fsuid, 1000);
    CHECK_EQ(cred.cap_permitted, 0);
    CHECK_EQ(cred.cap_effective, 0);
    CHECK_EQ(cred.cap_bounding, KERNEL_CAP_FULL);
    // There is no way back.
    CHECK_EQ(kernel_cred_setuid(&cred, 0, 0), -LINUX_EPERM);
    CHECK_EQ(cred.uid, 1000);

    // A user may set the effective uid to its real or saved uid only.
    cred = user(1000);
    CHECK_EQ(kernel_cred_setresuid(&cred, KEEP, KEEP, 2000, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_setuid(&cred, 2000, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_setuid(&cred, 1000, 0), 0);

    // setresuid keeping a saved uid of 0: the permitted set stays, the effective one goes, and
    // setting the effective uid back to 0 restores it.
    cred = root();
    CHECK_EQ(kernel_cred_setresuid(&cred, 1000, 1000, 0, 0), 0);
    CHECK_EQ(cred.suid, 0);
    CHECK_EQ(cred.cap_effective, 0);
    CHECK_EQ(cred.cap_permitted, KERNEL_CAP_FULL);
    CHECK_EQ(kernel_cred_setresuid(&cred, KEEP, 0, KEEP, 0), 0);
    CHECK_EQ(cred.euid, 0);
    CHECK_EQ(cred.cap_effective, KERNEL_CAP_FULL);

    // setreuid: changing the real uid (or the effective one to other than the real) sets the saved
    // uid to the new effective one.
    cred = root();
    CHECK_EQ(kernel_cred_setreuid(&cred, 1000, 2000, 0), 0);
    CHECK_EQ(cred.uid, 1000);
    CHECK_EQ(cred.euid, 2000);
    CHECK_EQ(cred.suid, 2000);
    // An unprivileged swap of real and effective uids.
    CHECK_EQ(kernel_cred_setreuid(&cred, 2000, 1000, 0), 0);
    CHECK_EQ(cred.uid, 2000);
    CHECK_EQ(cred.euid, 1000);
    CHECK_EQ(kernel_cred_setreuid(&cred, 3000, KEEP, 0), -LINUX_EPERM);

    // PR_SET_KEEPCAPS keeps the permitted set through setuid; the effective set still goes.
    cred = root();
    uint64_t args[6] = {8, 1}; // PR_SET_KEEPCAPS
    int changed = 0;
    CHECK_EQ(kernel_cred_prctl(&cred, 8, args, &changed), 0);
    CHECK(changed);
    uint64_t get[6] = {7}; // PR_GET_KEEPCAPS
    CHECK_EQ(kernel_cred_prctl(&cred, 7, get, &changed), 1);
    CHECK_EQ(kernel_cred_setresuid(&cred, 1000, 1000, 1000, 0), 0);
    CHECK_EQ(cred.cap_permitted, KERNEL_CAP_FULL);
    CHECK_EQ(cred.cap_effective, 0);
    CHECK_EQ(kernel_cred_capset(&cred, KERNEL_CAP_BIT(KERNEL_CAP_SETUID), KERNEL_CAP_FULL, 0), 0);
    CHECK(kernel_cred_capable(&cred, KERNEL_CAP_SETUID));
    CHECK(!kernel_cred_capable(&cred, KERNEL_CAP_CHOWN));
}

static void test_setgid_groups(void) {
    KernelCredentials cred = root();
    uint32_t groups[] = {30, 10, 20};
    CHECK_EQ(kernel_cred_setgroups(&cred, groups, 3), 0);
    CHECK_EQ(cred.ngroups, 3);
    CHECK_EQ(cred.groups[0], 10); // sorted
    CHECK_EQ(cred.groups[2], 30);
    CHECK(kernel_cred_in_group(&cred, 20));
    CHECK(!kernel_cred_in_group(&cred, 40));
    uint32_t many[KERNEL_CRED_GROUPS_INLINE + 1] = {0};
    CHECK_EQ(kernel_cred_setgroups(&cred, many, KERNEL_CRED_GROUPS_INLINE + 1), -LINUX_ENOMEM); // a list's
    CHECK_EQ(kernel_cred_setgroups(&cred, many, KERNEL_NGROUPS_MAX + 1), -LINUX_EINVAL);
    CHECK_EQ(kernel_cred_setgid(&cred, 100), 0);
    CHECK_EQ(cred.gid, 100);
    CHECK_EQ(cred.egid, 100);
    CHECK_EQ(cred.sgid, 100);
    CHECK_EQ(cred.fsgid, 100);

    cred = user(1000);
    CHECK_EQ(kernel_cred_setgroups(&cred, groups, 1), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_setgid(&cred, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_setresgid(&cred, 1000, 1000, 1000), 0);
    CHECK_EQ(kernel_cred_setregid(&cred, KEEP, 5), -LINUX_EPERM);
}

// More groups than the credentials keep: a list of the instance's (core/task/group_lists.h).
static void test_group_lists(void) {
    static KernelGroupLists lists;
    memset(&lists, 0, sizeof(lists));
    kernel_cred_group_lists_attach(&lists);
    enum { COUNT = 1000 };
    static uint32_t groups[COUNT];
    for (uint32_t i = 0; i < COUNT; ++i) groups[i] = 100000 + 7 * (COUNT - 1 - i);
    kernel_cred_sort_groups(groups, COUNT);
    CHECK_EQ(groups[0], 100000);
    uint32_t handle = 0, again = 0, other = 0;
    CHECK_EQ(kernel_group_lists_add(&lists, groups, COUNT, &handle), 0);
    CHECK_EQ(kernel_group_lists_add(&lists, groups, COUNT, &again), 0); // the same list, shared
    CHECK_EQ(again, handle);
    CHECK_EQ(lists.lists[handle - 1].references, 2);
    KernelCredentials cred = root();
    CHECK_EQ(kernel_cred_set_group_list(&cred, handle, COUNT), 0);
    CHECK_EQ(cred.ngroups, COUNT);
    const uint32_t *seen;
    CHECK_EQ(kernel_cred_groups(&cred, &seen), COUNT);
    CHECK_EQ(seen[COUNT - 1], 100000 + 7 * (COUNT - 1));
    CHECK(kernel_cred_in_group(&cred, 100000 + 7 * 500));
    CHECK(!kernel_cred_in_group(&cred, 100000 + 7 * 500 + 1));
    KernelCredentials plain = cred; // a user's, reading by the group
    plain.uid = plain.euid = plain.suid = plain.fsuid = 1000;
    plain.cap_effective = plain.cap_permitted = 0;
    CHECK_EQ(kernel_cred_permission(&plain, 0040, 5, 100000 + 7 * 999, KERNEL_MAY_READ), 0);
    CHECK_EQ(kernel_cred_permission(&plain, 0040, 5, 100001, KERNEL_MAY_READ), -LINUX_EACCES);
    // A second list goes after the first; freeing the first leaves a gap the next fills.
    groups[0] = 1;
    CHECK_EQ(kernel_group_lists_add(&lists, groups, COUNT, &other), 0);
    CHECK(other != handle);
    CHECK_EQ(lists.lists[other - 1].offset, COUNT);
    kernel_group_lists_release(&lists, handle);
    kernel_group_lists_release(&lists, handle);
    CHECK_EQ(lists.lists[handle - 1].count, 0);
    CHECK_EQ(kernel_cred_groups(&cred, &seen), 0); // a list that is gone reads as none
    groups[0] = 2;
    CHECK_EQ(kernel_group_lists_add(&lists, groups, COUNT, &again), 0);
    CHECK_EQ(lists.lists[again - 1].offset, 0);
    kernel_group_lists_release(&lists, again);
    kernel_group_lists_release(&lists, other);
    CHECK_EQ(lists.first, 0);
    // Too long for the words left: ENOMEM, as Linux's groups_alloc.
    CHECK_EQ(kernel_group_lists_add(&lists, groups, KERNEL_GROUP_WORDS + 1, &again), -LINUX_ENOMEM);
    CHECK_EQ(kernel_cred_set_group_list(&cred, 1, KERNEL_CRED_GROUPS_INLINE), -LINUX_EINVAL);
    cred = user(1000);
    CHECK_EQ(kernel_cred_set_group_list(&cred, 1, COUNT), -LINUX_EPERM);
    kernel_cred_group_lists_attach(NULL);
}

static void test_fsuid(void) {
    // setfsuid returns the old id; root's fsuid leaving 0 drops the file-system capabilities.
    KernelCredentials cred = root();
    CHECK_EQ(kernel_cred_setfsuid(&cred, 1000, 0), 0);
    CHECK_EQ(cred.fsuid, 1000);
    CHECK(!kernel_cred_capable(&cred, KERNEL_CAP_DAC_OVERRIDE));
    CHECK(!kernel_cred_capable(&cred, KERNEL_CAP_CHOWN));
    CHECK(kernel_cred_capable(&cred, KERNEL_CAP_SETUID));
    CHECK_EQ(kernel_cred_setfsuid(&cred, 0, 0), 1000);
    CHECK(kernel_cred_capable(&cred, KERNEL_CAP_DAC_OVERRIDE));
    // A user may not take another's fsuid; the call still reports its own.
    cred = user(1000);
    CHECK_EQ(kernel_cred_setfsuid(&cred, 0, 0), 1000);
    CHECK_EQ(cred.fsuid, 1000);
    CHECK_EQ(kernel_cred_setfsgid(&cred, 1000), 1000);
}

static void test_capabilities(void) {
    KernelCredentials cred = root();
    // capset may lower, not raise beyond the permitted set, and effective must be within it.
    CHECK_EQ(kernel_cred_capset(&cred, 0, KERNEL_CAP_BIT(KERNEL_CAP_CHOWN), 0), 0);
    CHECK_EQ(cred.cap_permitted, KERNEL_CAP_BIT(KERNEL_CAP_CHOWN));
    CHECK_EQ(kernel_cred_capset(&cred, 0, KERNEL_CAP_FULL, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_capset(&cred, KERNEL_CAP_BIT(KERNEL_CAP_KILL), KERNEL_CAP_BIT(KERNEL_CAP_CHOWN), 0),
             -LINUX_EPERM);

    // The bounding set: PR_CAPBSET_READ, then a drop needs CAP_SETPCAP.
    cred = root();
    int changed = 0;
    uint64_t read[6] = {23, KERNEL_CAP_CHOWN}; // PR_CAPBSET_READ
    CHECK_EQ(kernel_cred_prctl(&cred, 23, read, &changed), 1);
    uint64_t drop[6] = {24, KERNEL_CAP_CHOWN}; // PR_CAPBSET_DROP
    CHECK_EQ(kernel_cred_prctl(&cred, 24, drop, &changed), 0);
    CHECK(changed);
    CHECK_EQ(kernel_cred_prctl(&cred, 23, read, &changed), 0);
    uint64_t bad[6] = {23, 63};
    CHECK_EQ(kernel_cred_prctl(&cred, 23, bad, &changed), -LINUX_EINVAL);
    KernelCredentials plain = user(1000);
    CHECK_EQ(kernel_cred_prctl(&plain, 24, drop, &changed), -LINUX_EPERM);

    // no_new_privs: set once, never cleared.
    uint64_t set[6] = {38, 1}; // PR_SET_NO_NEW_PRIVS
    uint64_t get[6] = {39};    // PR_GET_NO_NEW_PRIVS
    CHECK_EQ(kernel_cred_prctl(&plain, 39, get, &changed), 0);
    CHECK_EQ(kernel_cred_prctl(&plain, 38, set, &changed), 0);
    CHECK_EQ(kernel_cred_prctl(&plain, 39, get, &changed), 1);
    uint64_t clear[6] = {38, 0};
    CHECK_EQ(kernel_cred_prctl(&plain, 38, clear, &changed), -LINUX_EINVAL);
    uint64_t other[6] = {15}; // PR_SET_NAME is not a credential's
    CHECK_EQ(kernel_cred_prctl(&plain, 15, other, &changed), -LINUX_ENOSYS);
}

static void test_exec(void) {
    KernelStat program = file(0104755, 0, 0); // set-user-ID root
    int secure = -1;

    // Set-ID bits count only with --allow-setuid.
    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
    KernelCredentials cred = user(1000);
    kernel_cred_exec(&cred, &program, NULL, 0, 0, &secure);
    CHECK_EQ(cred.euid, 1000);
    CHECK_EQ(secure, 0);

    CHECK_EQ(kernel_identity_setup(NULL, "1"), 0);
    cred = user(1000);
    kernel_cred_exec(&cred, &program, NULL, 0, 0, &secure);
    CHECK_EQ(cred.uid, 1000);
    CHECK_EQ(cred.euid, 0);
    CHECK_EQ(cred.suid, 0);
    CHECK_EQ(cred.cap_effective, KERNEL_CAP_FULL); // root's euid brings every capability
    CHECK_EQ(secure, 1);

    // Not on a nosuid mount, nor with no_new_privs.
    cred = user(1000);
    kernel_cred_exec(&cred, &program, NULL, 0, 1, &secure);
    CHECK_EQ(cred.euid, 1000);
    CHECK_EQ(secure, 0);
    cred = user(1000);
    cred.no_new_privs = 1;
    kernel_cred_exec(&cred, &program, NULL, 0, 0, &secure);
    CHECK_EQ(cred.euid, 1000);

    // Set-group-ID needs the group execute bit.
    KernelStat sgid = file(0102755, 0, 50);
    cred = user(1000);
    kernel_cred_exec(&cred, &sgid, NULL, 0, 0, &secure);
    CHECK_EQ(cred.egid, 50);
    CHECK_EQ(cred.sgid, 50);
    CHECK_EQ(secure, 1);

    // root running an ordinary file keeps its capabilities; the saved ids follow the effective.
    cred = root();
    KernelStat plain = file(0100755, 1000, 1000);
    kernel_cred_exec(&cred, &plain, NULL, 0, 0, &secure);
    CHECK_EQ(cred.cap_effective, KERNEL_CAP_FULL);
    CHECK_EQ(secure, 0);
    // A user's ambient-less exec leaves no capabilities.
    cred = user(1000);
    kernel_cred_exec(&cred, &plain, NULL, 0, 0, &secure);
    CHECK_EQ(cred.cap_permitted, 0);
    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
}

// File capabilities (security/commoncap.c): the attribute's revisions as execve reads them, and
// execve's arithmetic.
static void test_file_caps_exec(void) {
    const uint64_t nice = KERNEL_CAP_BIT(KERNEL_CAP_SYS_NICE), raw = KERNEL_CAP_BIT(KERNEL_CAP_NET_RAW),
                   high = KERNEL_CAP_BIT(KERNEL_CAP_SYSLOG);
    KernelFileCaps caps;
    unsigned char value[KERNEL_FCAPS_MAX];
    // Revision 2: both words of each set, the effective bit.
    caps = (KernelFileCaps){.effective = 1, .permitted = nice | high, .inheritable = raw};
    CHECK_EQ(kernel_fcaps_encode(&caps, 1, 0, value), 20);
    CHECK_EQ(value[0], 1); // VFS_CAP_FLAGS_EFFECTIVE
    CHECK_EQ(value[3], 2);
    KernelFileCaps back;
    CHECK_EQ(kernel_fcaps_read(value, 20, &back), 0);
    CHECK_EQ(back.permitted, nice | high);
    CHECK_EQ(back.inheritable, raw);
    CHECK_EQ(back.effective, 1);
    CHECK_EQ(back.rootid, 0);
    CHECK_EQ(kernel_fcaps_read(value, 24, &back), -LINUX_EINVAL); // a revision of the wrong size
    CHECK_EQ(kernel_fcaps_read(value, 3, &back), -LINUX_EINVAL);
    // Revision 3 carries its root.
    CHECK_EQ(kernel_fcaps_encode(&caps, 0, 100000, value), 24);
    CHECK_EQ(kernel_fcaps_read(value, 24, &back), 0);
    CHECK_EQ(back.rootid, 100000);
    // Revision 1 has one word: execve still reads it, setxattr no longer takes it.
    uint32_t v1[3] = {KERNEL_FCAPS_REVISION_1 | KERNEL_FCAPS_EFFECTIVE, (uint32_t)(nice | high), (uint32_t)raw};
    memcpy(value, v1, sizeof(v1));
    CHECK_EQ(kernel_fcaps_decode(value, 12, &back), -LINUX_EINVAL);
    CHECK_EQ(kernel_fcaps_read(value, 12, &back), 0);
    CHECK_EQ(back.permitted, nice); // the high word is not there
    value[3] = 4; // no such revision
    CHECK_EQ(kernel_fcaps_read(value, 12, &back), -LINUX_EINVAL);

    KernelStat program = file(0100755, 0, 0);
    KernelFileCaps granted = {.effective = 1, .permitted = nice | raw};
    int secure = -1;
    // Ignored where set-ID bits are: without --allow-setuid, and on a nosuid mount.
    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
    KernelCredentials cred = user(1000);
    CHECK_EQ(kernel_cred_exec(&cred, &program, &granted, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_permitted, 0);
    CHECK_EQ(secure, 0);
    CHECK_EQ(kernel_identity_setup(NULL, "1"), 0);
    cred = user(1000);
    CHECK_EQ(kernel_cred_exec(&cred, &program, &granted, 0, 1, &secure), 0);
    CHECK_EQ(cred.cap_permitted, 0);
    // pP' = (X & fP) | (pI & fI), pE' = pP' with the effective bit, and AT_SECURE.
    cred = user(1000);
    CHECK_EQ(kernel_cred_exec(&cred, &program, &granted, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_permitted, nice | raw);
    CHECK_EQ(cred.cap_effective, nice | raw);
    CHECK_EQ(cred.euid, 1000);
    CHECK_EQ(secure, 1);
    // Without the effective bit the effective set is the ambient one.
    KernelFileCaps quiet = granted;
    quiet.effective = 0;
    cred = user(1000);
    CHECK_EQ(kernel_cred_exec(&cred, &program, &quiet, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_permitted, nice | raw);
    CHECK_EQ(cred.cap_effective, 0);
    CHECK_EQ(secure, 1);
    // The inheritable set passes only what the file's inheritable set names.
    KernelFileCaps inherits = {.inheritable = raw};
    cred = user(1000);
    cred.cap_inheritable = raw | nice;
    CHECK_EQ(kernel_cred_exec(&cred, &program, &inherits, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_permitted, raw);
    CHECK_EQ(cred.cap_effective, 0);
    // File capabilities cancel the ambient set.
    cred = user(1000);
    cred.cap_inheritable = cred.cap_permitted = cred.cap_ambient = high;
    CHECK_EQ(kernel_cred_exec(&cred, &program, &quiet, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_ambient, 0);
    CHECK_EQ(cred.cap_permitted, nice | raw);
    // The bounding set withholds one the effective bit relies on: execve fails, nothing changed.
    cred = user(1000);
    cred.cap_bounding &= ~nice;
    KernelCredentials before = cred;
    CHECK_EQ(kernel_cred_exec(&cred, &program, &granted, 0, 0, &secure), -LINUX_EPERM);
    CHECK(!memcmp(&cred, &before, sizeof(cred)));
    // ...but only then: without the bit, the file runs with what is left.
    CHECK_EQ(kernel_cred_exec(&cred, &program, &quiet, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_permitted, raw);
    // no_new_privs: nothing gained, a secure exec all the same.
    cred = user(1000);
    cred.no_new_privs = 1;
    CHECK_EQ(kernel_cred_exec(&cred, &program, &granted, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_permitted, 0);
    CHECK_EQ(cred.cap_effective, 0);
    CHECK_EQ(secure, 1);
    // Root gets everything whatever the file says; a set-user-ID-root file with capabilities, run
    // by another user, only what the capabilities give.
    cred = root();
    CHECK_EQ(kernel_cred_exec(&cred, &program, &quiet, 0, 0, &secure), 0);
    CHECK_EQ(cred.cap_effective, KERNEL_CAP_FULL);
    CHECK_EQ(secure, 0);
    KernelStat setuid_root = file(0104755, 0, 0);
    cred = user(1000);
    CHECK_EQ(kernel_cred_exec(&cred, &setuid_root, &quiet, 0, 0, &secure), 0);
    CHECK_EQ(cred.euid, 0);
    CHECK_EQ(cred.cap_permitted, nice | raw);
    CHECK_EQ(cred.cap_effective, 0);
    CHECK_EQ(secure, 1);
}

// File capabilities: the value's revisions, and what execve gives (gVisor exec_test's FileCaps*).
static void test_file_caps(void) {
    enum { NET_BIND = 10, CHOWN = 0 };
    const uint64_t bind = UINT64_C(1) << NET_BIND, chown_cap = UINT64_C(1) << CHOWN;
    unsigned char bytes[KERNEL_FCAPS_MAX];
    KernelFileCaps caps = {.permitted = bind, .effective = 1}, back;
    size_t size = kernel_fcaps_encode(&caps, 1, 0, bytes);
    CHECK_EQ(size, KERNEL_FCAPS_SIZE_V2);
    CHECK_EQ(kernel_fcaps_decode(bytes, size, &back), 0);
    CHECK_EQ(back.permitted, bind);
    CHECK_EQ(back.effective, 1);
    CHECK_EQ(kernel_fcaps_decode(bytes, KERNEL_FCAPS_SIZE_V3, &back), -LINUX_EINVAL); // revision 2, 24 bytes
    CHECK_EQ(kernel_fcaps_decode(bytes, 12, &back), -LINUX_EINVAL);                    // revision 1
    size = kernel_fcaps_encode(&caps, 0, 1000, bytes);
    CHECK_EQ(size, KERNEL_FCAPS_SIZE_V3);
    CHECK_EQ(kernel_fcaps_decode(bytes, size, &back), 0);
    CHECK_EQ(back.rootid, 1000);

    KernelStat plain = file(0100755, 0, 0);
    int secure = -1;
    // Without --allow-setuid an exec gains none, as on a nosuid mount.
    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
    KernelCredentials cred = user(1000);
    kernel_cred_exec(&cred, &plain, &caps, 0, 0, &secure);
    CHECK_EQ(cred.cap_permitted, 0);
    CHECK_EQ(secure, 0);
    CHECK_EQ(kernel_identity_setup(NULL, "1"), 0);
    // A user gains the file's permitted set, effective with the file's bit, in secure mode.
    cred = user(1000);
    kernel_cred_exec(&cred, &plain, &caps, 0, 0, &secure);
    CHECK_EQ(cred.cap_permitted, bind);
    CHECK_EQ(cred.cap_effective, bind);
    CHECK_EQ(secure, 1);
    // Not on a nosuid mount.
    cred = user(1000);
    kernel_cred_exec(&cred, &plain, &caps, 0, 1, &secure);
    CHECK_EQ(cred.cap_permitted, 0);
    // no_new_privs: not gained (FileCapsNotGainedWithNoNewPrivs), but what is held stays
    // (FileCapsAlreadyHeldKeptWithNoNewPrivs).
    cred = user(1000);
    cred.no_new_privs = 1;
    kernel_cred_exec(&cred, &plain, &caps, 0, 0, &secure);
    CHECK_EQ(cred.cap_permitted, 0);
    cred = user(1000);
    cred.no_new_privs = 1;
    cred.cap_permitted = cred.cap_effective = bind;
    kernel_cred_exec(&cred, &plain, &caps, 0, 0, &secure);
    CHECK_EQ(cred.cap_permitted, bind);
    CHECK_EQ(cred.cap_effective, bind);
    // A file with capabilities clears the ambient set (FileCapsClearAmbient).
    cred = user(1000);
    cred.cap_permitted = cred.cap_inheritable = cred.cap_ambient = chown_cap;
    kernel_cred_exec(&cred, &plain, &caps, 0, 0, &secure);
    CHECK_EQ(cred.cap_ambient, 0);
    CHECK_EQ(cred.cap_permitted, bind);
    // The inheritable sets meet: fI & pI.
    KernelFileCaps inherit = {.inheritable = chown_cap};
    cred = user(1000);
    cred.cap_inheritable = chown_cap;
    kernel_cred_exec(&cred, &plain, &inherit, 0, 0, &secure);
    CHECK_EQ(cred.cap_permitted, chown_cap);
    CHECK_EQ(cred.cap_effective, 0);
    // The bounding set limits fP.
    cred = user(1000);
    cred.cap_bounding &= ~bind;
    kernel_cred_exec(&cred, &plain, &caps, 0, 0, &secure);
    CHECK_EQ(cred.cap_permitted, 0);
    // root keeps everything whatever the file says.
    cred = root();
    kernel_cred_exec(&cred, &plain, &inherit, 0, 0, &secure);
    CHECK_EQ(cred.cap_effective, KERNEL_CAP_FULL);
    CHECK_EQ(secure, 0);
    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
}

static void test_permission(void) {
    KernelCredentials alice = user(1000), bob = user(2000), admin = root();
    uint32_t groups[] = {50};
    CHECK_EQ(kernel_cred_setgroups(&admin, groups, 1), 0);
    KernelCredentials member = user(3000);
    member.groups[0] = 50;
    member.ngroups = 1;

    // Owner, group, other: the first class that matches decides, even when it grants less.
    CHECK_EQ(kernel_cred_permission(&alice, 0640, 1000, 50, KERNEL_MAY_READ), 0);
    CHECK_EQ(kernel_cred_permission(&alice, 0640, 1000, 50, KERNEL_MAY_EXECUTE), -LINUX_EACCES);
    CHECK_EQ(kernel_cred_permission(&member, 0640, 1000, 50, KERNEL_MAY_READ), 0);
    CHECK_EQ(kernel_cred_permission(&member, 0640, 1000, 50, KERNEL_MAY_WRITE), -LINUX_EACCES);
    CHECK_EQ(kernel_cred_permission(&bob, 0640, 1000, 50, KERNEL_MAY_READ), -LINUX_EACCES);
    CHECK_EQ(kernel_cred_permission(&alice, 0074, 1000, 1000, KERNEL_MAY_READ), -LINUX_EACCES);

    // CAP_DAC_OVERRIDE grants read and write, execute only when someone may execute.
    CHECK_EQ(kernel_cred_permission(&admin, 0100000, 1000, 1000, KERNEL_MAY_READ | KERNEL_MAY_WRITE), 0);
    CHECK_EQ(kernel_cred_permission(&admin, 0100600, 1000, 1000, KERNEL_MAY_EXECUTE), -LINUX_EACCES);
    CHECK_EQ(kernel_cred_permission(&admin, 0100601, 1000, 1000, KERNEL_MAY_EXECUTE), 0);
    CHECK_EQ(kernel_cred_permission(&admin, 0040000, 1000, 1000, KERNEL_MAY_EXECUTE), 0); // directories
    CHECK(kernel_cred_overrides(&admin));
    CHECK(!kernel_cred_overrides(&alice));

    // Creating and deleting: write and search on the directory; the sticky bit.
    KernelStat tmp = file(0041777, 0, 0), own = file(0100644, 1000, 1000), theirs = file(0100644, 2000, 2000);
    CHECK_EQ(kernel_cred_may_create(&alice, &tmp), 0);
    CHECK_EQ(kernel_cred_may_delete(&alice, &tmp, &own), 0);
    CHECK_EQ(kernel_cred_may_delete(&alice, &tmp, &theirs), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_may_delete(&admin, &tmp, &theirs), 0);
    KernelStat home = file(0040755, 2000, 2000);
    CHECK_EQ(kernel_cred_may_create(&alice, &home), -LINUX_EACCES);
    CHECK_EQ(kernel_cred_may_delete(&alice, &home, &own), -LINUX_EACCES);
    KernelStat alices = file(0041777, 1000, 1000);
    CHECK_EQ(kernel_cred_may_delete(&alice, &alices, &theirs), 0); // the directory's owner may

    // chmod: the owner or CAP_FOWNER; a set-group-ID bit for a group the caller is not in goes.
    uint32_t mode = 02755;
    CHECK_EQ(kernel_cred_may_chmod(&alice, &theirs, &mode), -LINUX_EPERM);
    KernelStat other_group = file(0100644, 1000, 50);
    mode = 02755;
    CHECK_EQ(kernel_cred_may_chmod(&alice, &other_group, &mode), 0);
    CHECK_EQ(mode, 0755);
    mode = 02755;
    CHECK_EQ(kernel_cred_may_chmod(&admin, &other_group, &mode), 0);
    CHECK_EQ(mode, 02755);

    // chown: only CAP_CHOWN changes the owner; the owner may change the group to one of its own.
    uint32_t uid = 2000, gid = KEEP;
    CHECK_EQ(kernel_cred_may_chown(&alice, &own, &uid, &gid, &mode), -LINUX_EPERM);
    uid = KEEP, gid = 50;
    CHECK_EQ(kernel_cred_may_chown(&alice, &own, &uid, &gid, &mode), -LINUX_EPERM);
    uid = KEEP, gid = 1000;
    CHECK_EQ(kernel_cred_may_chown(&alice, &own, &uid, &gid, &mode), 0);
    CHECK_EQ(uid, 1000);
    // Set-ID bits go on a chown of an executable, CAP_FSETID or not.
    KernelStat setuid_program = file(0104755, 1000, 1000);
    uid = 2000, gid = 2000;
    CHECK_EQ(kernel_cred_may_chown(&admin, &setuid_program, &uid, &gid, &mode), 0);
    CHECK_EQ(uid, 2000);
    CHECK_EQ(gid, 2000);
    CHECK_EQ(mode & 07000, 0);

    // utimes: explicit times need the owner; "now" needs write permission.
    KernelStat shared = file(0100666, 2000, 2000);
    CHECK_EQ(kernel_cred_may_utimes(&alice, &shared, 1, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_may_utimes(&alice, &shared, 0, 1), 0);
    CHECK_EQ(kernel_cred_may_utimes(&alice, &theirs, 0, 1), -LINUX_EACCES);
    CHECK_EQ(kernel_cred_may_utimes(&alice, &own, 1, 0), 0);

    // New files: the caller's fsuid and fsgid, or a set-group-ID directory's group, which a new
    // directory inherits.
    KernelStat shared_dir = file(0042775, 0, 50);
    uint32_t new_mode = 0040755, new_uid = 0, new_gid = 0;
    kernel_cred_new_owner(&alice, &shared_dir, &new_mode, &new_uid, &new_gid);
    CHECK_EQ(new_uid, 1000);
    CHECK_EQ(new_gid, 50);
    CHECK_EQ(new_mode & 02000, 02000);
    new_mode = 0100644;
    kernel_cred_new_owner(&alice, &tmp, &new_mode, &new_uid, &new_gid);
    CHECK_EQ(new_gid, 1000);
    CHECK_EQ(new_mode, 0100644);

    // kill: the sender's real or effective uid is the target's real or saved uid, or CAP_KILL.
    CHECK_EQ(kernel_cred_may_signal(&alice, 1000, 1000, 15, 0), 0);
    CHECK_EQ(kernel_cred_may_signal(&alice, 2000, 1000, 15, 0), 0);
    CHECK_EQ(kernel_cred_may_signal(&alice, 2000, 2000, 15, 0), -LINUX_EPERM);
    CHECK_EQ(kernel_cred_may_signal(&alice, 2000, 2000, 18, 1), 0); // SIGCONT in the session
    CHECK_EQ(kernel_cred_may_signal(&admin, 2000, 2000, 9, 0), 0);
}

static void test_owner_record(void) {
    CHECK_EQ(kernel_identity_setup("1000", NULL), 0);
    KernelOwner owner;
    // The standard user and group with plain bits need no record.
    CHECK_EQ(kernel_owner_record(1000, 1000, 0644, 0, &owner), 0);
    CHECK_EQ(kernel_owner_record(0, 0, 0644, 0, &owner), 1);
    CHECK_EQ(owner.uid, 0);
    CHECK_EQ(kernel_owner_record(1000, 1000, 04755, 0, &owner), 1);
    CHECK_EQ(owner.mode, 04000);
    CHECK_EQ(owner.flags, 0);
    CHECK_EQ(kernel_owner_record(1000, 1000, 0640, 1, &owner), 1);
    CHECK_EQ(owner.mode, 0640);
    CHECK_EQ(owner.flags, KERNEL_OWNER_FULL_MODE);

    // The encoding round-trips; a wrong size or version is no record.
    owner = (KernelOwner){.uid = 70000, .gid = 42, .mode = 06000, .flags = 0};
    unsigned char bytes[KERNEL_OWNER_MAX];
    CHECK_EQ(kernel_owner_encode(&owner, bytes), KERNEL_OWNER_SIZE);
    CHECK_EQ(bytes[0], KERNEL_OWNER_VERSION);
    KernelOwner decoded;
    CHECK_EQ(kernel_owner_decode(bytes, sizeof(bytes), &decoded), 0);
    CHECK_EQ(decoded.uid, 70000);
    CHECK_EQ(decoded.gid, 42);
    CHECK_EQ(decoded.mode, 06000);
    CHECK_EQ(kernel_owner_decode(bytes, 8, &decoded), -LINUX_EINVAL);
    bytes[0] = 9;
    CHECK_EQ(kernel_owner_decode(bytes, sizeof(bytes), &decoded), -LINUX_EINVAL);

    // Version 2: a marker's type and a directory's flags; only records that have them use it.
    KernelOwner marker = {.uid = 70, .gid = 70, .type = KERNEL_S_IFSOCK, .dir_flags = KERNEL_OWNER_DIR_NONLITERAL};
    CHECK_EQ(kernel_owner_encode(&marker, bytes), KERNEL_OWNER_SIZE_V2);
    CHECK_EQ(bytes[0], KERNEL_OWNER_VERSION_V2);
    CHECK_EQ(kernel_owner_decode(bytes, KERNEL_OWNER_SIZE_V2, &decoded), 0);
    CHECK_EQ(decoded.type, KERNEL_S_IFSOCK);
    CHECK_EQ(decoded.dir_flags, KERNEL_OWNER_DIR_NONLITERAL);
    CHECK_EQ(decoded.uid, 70);
    CHECK_EQ(kernel_owner_decode(bytes, KERNEL_OWNER_SIZE, &decoded), -LINUX_EINVAL); // cut short
    marker.type = KERNEL_S_IFDIR; // not a marker's type: none
    marker.dir_flags = 0;
    CHECK_EQ(kernel_owner_encode(&marker, bytes), KERNEL_OWNER_SIZE);
    // A marker file shows its guest type; a host file of another type keeps its own.
    KernelOwner fifo = {.uid = 1000, .gid = 1000, .type = KERNEL_S_IFIFO};
    KernelStat plain = file(0100644, 0, 0);
    kernel_owner_apply(&plain, &fifo);
    CHECK_EQ(plain.mode, 0010644);
    CHECK_EQ(plain.uid, 1000);
    KernelStat directory = file(0040755, 0, 0);
    kernel_owner_apply(&directory, &fifo);
    CHECK_EQ(directory.mode, 0040755);
    // chown and chmod keep what the file is, and such a file always keeps its record.
    KernelOwner changed;
    CHECK_EQ(kernel_owner_update(&fifo, 1000, 1000, 0600, 0, &changed), 1);
    CHECK_EQ(changed.type, KERNEL_S_IFIFO);
    CHECK_EQ(kernel_owner_update(NULL, 1000, 1000, 0600, 0, &changed), 0);
    CHECK_EQ(changed.type, 0);
    // chmod: a file without a record (the standard user's) gains one for a set-ID bit, keeps its
    // owner, and needs none once the bit goes; a host without the bits on its file keeps them there.
    CHECK_EQ(kernel_owner_chmod(NULL, 04755, 0, &changed), 1);
    CHECK_EQ(changed.uid, 1000);
    CHECK_EQ(changed.gid, 1000);
    CHECK_EQ(changed.mode, 04000);
    CHECK_EQ(kernel_owner_chmod(&changed, 0755, 0, &changed), 0);
    KernelOwner others = {.uid = 5, .gid = 6, .mode = 02000};
    CHECK_EQ(kernel_owner_chmod(&others, 0700, 0, &changed), 1);
    CHECK_EQ(changed.uid, 5);
    CHECK_EQ(changed.mode, 0);
    CHECK_EQ(kernel_owner_chmod(NULL, 0644, 1, &changed), 1);
    CHECK_EQ(changed.mode, 0644);
    // A file made before the record held its set-ID bits: the host's show while it has no record.
    KernelStat legacy = file(0104755, 0, 0);
    kernel_owner_apply(&legacy, NULL);
    CHECK_EQ(legacy.mode, 0104755);

    // Applied to a host stat: the owner, and the special bits over the host's mode.
    KernelStat status = file(0100755, 1000, 1000);
    kernel_owner_apply(&status, &owner);
    CHECK_EQ(status.uid, 70000);
    CHECK_EQ(status.gid, 42);
    CHECK_EQ(status.mode, 0106755);
    KernelOwner full = {.uid = 1, .gid = 1, .mode = 0600, .flags = KERNEL_OWNER_FULL_MODE};
    status = file(0100777, 1000, 1000);
    kernel_owner_apply(&status, &full);
    CHECK_EQ(status.mode, 0100600);
    CHECK_EQ(kernel_identity_setup(NULL, NULL), 0);
}

int main(void) {
    test_identity();
    test_setuid();
    test_setgid_groups();
    test_group_lists();
    test_fsuid();
    test_capabilities();
    test_exec();
    test_file_caps();
    test_file_caps_exec();
    test_permission();
    test_owner_record();
    return check_result();
}
