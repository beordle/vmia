// Credentials and Linux's permission rules (cred.h).

#include "core/task/cred.h"
#include "core/fs/posix_acl.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(KernelCredentials) == 216, "the credentials are part of the process table's layout");

enum {
    MODE_TYPE = 0170000,
    MODE_DIRECTORY = 0040000,
    MODE_REGULAR = 0100000,
    MODE_SETUID = 04000,
    MODE_SETGID = 02000,
    MODE_STICKY = 01000,
    MODE_GROUP_EXECUTE = 00010,
    SIGNAL_CONT = 18,
};

static const uint32_t KEEP = (uint32_t)KERNEL_ID_KEEP;

// ---- The instance's identity ----------------------------------------------------------------------

static KernelIdentity identity; // root, set-ID bits off
// The credentials of that identity (kernel_cred_make): root's until it changes.
static KernelCredentials initial = {.cap_permitted = KERNEL_CAP_FULL, .cap_effective = KERNEL_CAP_FULL,
                                    .cap_bounding = KERNEL_CAP_FULL};

void kernel_identity_configure(const KernelIdentity *value) {
    identity = *value;
    initial = kernel_cred_make(identity.uid, identity.gid);
}
const KernelIdentity *kernel_identity(void) { return &identity; }

static int parse_id(const char *text, const char **end, uint32_t *out) {
    if (*text < '0' || *text > '9') return -LINUX_EINVAL;
    uint64_t value = 0;
    while (*text >= '0' && *text <= '9') {
        value = value * 10 + (uint64_t)(*text++ - '0');
        if (value >= KEEP) return -LINUX_EINVAL; // (uid_t)-1 is no id
    }
    *end = text;
    *out = (uint32_t)value;
    return 0;
}

int kernel_identity_parse(const char *text, KernelIdentity *out) {
    KernelIdentity parsed = *out;
    const char *at = text;
    if (!text || parse_id(at, &at, &parsed.uid)) return -LINUX_EINVAL;
    parsed.gid = parsed.uid;
    if (*at == ':' && parse_id(at + 1, &at, &parsed.gid)) return -LINUX_EINVAL;
    if (*at) return -LINUX_EINVAL;
    *out = parsed;
    return 0;
}

int kernel_identity_setup(const char *user, const char *allow_setuid) {
    KernelIdentity parsed = {0};
    if (user && *user && kernel_identity_parse(user, &parsed)) return -LINUX_EINVAL;
    parsed.allow_setuid = allow_setuid && allow_setuid[0] == '1' && !allow_setuid[1];
    kernel_identity_configure(&parsed);
    return 0;
}

KernelCredentials kernel_cred_make(uint32_t uid, uint32_t gid) {
    KernelCredentials cred = {.uid = uid, .euid = uid, .suid = uid, .fsuid = uid,
                              .gid = gid, .egid = gid, .sgid = gid, .fsgid = gid,
                              .cap_bounding = KERNEL_CAP_FULL};
    if (uid == 0) cred.cap_permitted = cred.cap_effective = KERNEL_CAP_FULL;
    return cred;
}

const KernelCredentials *kernel_cred_initial(void) { return &initial; }

// ---- Questions ------------------------------------------------------------------------------------

int kernel_cred_capable(const KernelCredentials *cred, int capability) {
    return !cred->user_namespace && kernel_cred_effective_cap(cred, capability);
}

int kernel_cred_effective_cap(const KernelCredentials *cred, int capability) {
    return capability >= 0 && capability <= KERNEL_CAP_LAST && (cred->cap_effective & KERNEL_CAP_BIT(capability));
}

static int in_groups(const KernelCredentials *cred, uint32_t gid) {
    for (uint32_t index = 0; index < cred->ngroups && index < KERNEL_CRED_GROUPS; ++index)
        if (cred->groups[index] == gid) return 1;
    return 0;
}

int kernel_cred_in_group(const KernelCredentials *cred, uint32_t gid) {
    return gid == cred->fsgid || in_groups(cred, gid);
}

int kernel_cred_in_egroup(const KernelCredentials *cred, uint32_t gid) {
    return gid == cred->egid || in_groups(cred, gid);
}

// ---- Transitions ----------------------------------------------------------------------------------

// cap_emulate_setxuid: what a change of uids does to the capability sets.
static void fix_setuid(const KernelCredentials *old, KernelCredentials *new, uint32_t root) {
    if (old->securebits & KERNEL_SECBIT_NO_SETUID_FIXUP) return;
    if ((old->uid == root || old->euid == root || old->suid == root) && new->uid != root && new->euid != root && new->suid != root) {
        if (!(old->securebits & KERNEL_SECBIT_KEEP_CAPS)) new->cap_permitted = new->cap_effective = 0;
        new->cap_ambient = 0;
    }
    if (old->euid == root && new->euid != root) new->cap_effective = 0;
    if (old->euid != root && new->euid == root) new->cap_effective = new->cap_permitted;
}

// The file-system uid follows the effective one, and with it the file-system capabilities.
static void fix_fsuid(uint32_t old_fsuid, KernelCredentials *new, uint32_t root) {
    if (new->securebits & KERNEL_SECBIT_NO_SETUID_FIXUP) return;
    if (old_fsuid == root && new->fsuid != root) new->cap_effective &= ~KERNEL_CAP_FS_MASK;
    if (old_fsuid != root && new->fsuid == root) new->cap_effective |= new->cap_permitted & KERNEL_CAP_FS_MASK;
}

static int one_of(uint32_t id, uint32_t a, uint32_t b, uint32_t c) { return id == a || id == b || id == c; }

static void commit_uids(KernelCredentials *cred, const KernelCredentials *old, KernelCredentials *new, uint32_t root) {
    new->fsuid = new->euid;
    fix_setuid(old, new, root);
    *cred = *new;
}

int kernel_cred_setuid(KernelCredentials *cred, uint32_t uid, uint32_t root) {
    if (uid == KEEP) return -LINUX_EINVAL;
    KernelCredentials new = *cred;
    if (kernel_cred_effective_cap(cred, KERNEL_CAP_SETUID)) new.uid = new.euid = new.suid = uid;
    else if (uid == cred->uid || uid == cred->suid) new.euid = uid;
    else return -LINUX_EPERM;
    commit_uids(cred, cred, &new, root);
    return 0;
}

int kernel_cred_setreuid(KernelCredentials *cred, uint32_t ruid, uint32_t euid, uint32_t root) {
    int capable = kernel_cred_effective_cap(cred, KERNEL_CAP_SETUID);
    KernelCredentials new = *cred;
    if (ruid != KEEP) {
        if (!capable && ruid != cred->uid && ruid != cred->euid) return -LINUX_EPERM;
        new.uid = ruid;
    }
    if (euid != KEEP) {
        if (!capable && !one_of(euid, cred->uid, cred->euid, cred->suid)) return -LINUX_EPERM;
        new.euid = euid;
    }
    if (ruid != KEEP || (euid != KEEP && euid != cred->uid)) new.suid = new.euid;
    commit_uids(cred, cred, &new, root);
    return 0;
}

int kernel_cred_setresuid(KernelCredentials *cred, uint32_t ruid, uint32_t euid, uint32_t suid, uint32_t root) {
    // A call that changes nothing changes nothing, the filesystem id included (Linux 6.3's
    // __sys_setresuid checks for it first).
    if ((ruid == KEEP || ruid == cred->uid) && (euid == KEEP || (euid == cred->euid && euid == cred->fsuid)) &&
        (suid == KEEP || suid == cred->suid))
        return 0;
    int capable = kernel_cred_effective_cap(cred, KERNEL_CAP_SETUID);
    const uint32_t wanted[3] = {ruid, euid, suid};
    for (int index = 0; index < 3; ++index)
        if (wanted[index] != KEEP && !capable && !one_of(wanted[index], cred->uid, cred->euid, cred->suid))
            return -LINUX_EPERM;
    KernelCredentials new = *cred;
    if (ruid != KEEP) new.uid = ruid;
    if (euid != KEEP) new.euid = euid;
    if (suid != KEEP) new.suid = suid;
    commit_uids(cred, cred, &new, root);
    return 0;
}

int kernel_cred_setgid(KernelCredentials *cred, uint32_t gid) {
    if (gid == KEEP) return -LINUX_EINVAL;
    KernelCredentials new = *cred;
    if (kernel_cred_effective_cap(cred, KERNEL_CAP_SETGID)) new.gid = new.egid = new.sgid = gid;
    else if (gid == cred->gid || gid == cred->sgid) new.egid = gid;
    else return -LINUX_EPERM;
    new.fsgid = new.egid;
    *cred = new;
    return 0;
}

int kernel_cred_setregid(KernelCredentials *cred, uint32_t rgid, uint32_t egid) {
    int capable = kernel_cred_effective_cap(cred, KERNEL_CAP_SETGID);
    KernelCredentials new = *cred;
    if (rgid != KEEP) {
        if (!capable && rgid != cred->gid && rgid != cred->egid) return -LINUX_EPERM;
        new.gid = rgid;
    }
    if (egid != KEEP) {
        if (!capable && !one_of(egid, cred->gid, cred->egid, cred->sgid)) return -LINUX_EPERM;
        new.egid = egid;
    }
    if (rgid != KEEP || (egid != KEEP && egid != cred->gid)) new.sgid = new.egid;
    new.fsgid = new.egid;
    *cred = new;
    return 0;
}

int kernel_cred_setresgid(KernelCredentials *cred, uint32_t rgid, uint32_t egid, uint32_t sgid) {
    if ((rgid == KEEP || rgid == cred->gid) && (egid == KEEP || (egid == cred->egid && egid == cred->fsgid)) &&
        (sgid == KEEP || sgid == cred->sgid))
        return 0; // as setresuid
    int capable = kernel_cred_effective_cap(cred, KERNEL_CAP_SETGID);
    const uint32_t wanted[3] = {rgid, egid, sgid};
    for (int index = 0; index < 3; ++index)
        if (wanted[index] != KEEP && !capable && !one_of(wanted[index], cred->gid, cred->egid, cred->sgid))
            return -LINUX_EPERM;
    KernelCredentials new = *cred;
    if (rgid != KEEP) new.gid = rgid;
    if (egid != KEEP) new.egid = egid;
    if (sgid != KEEP) new.sgid = sgid;
    new.fsgid = new.egid;
    *cred = new;
    return 0;
}

uint32_t kernel_cred_setfsuid(KernelCredentials *cred, uint32_t fsuid, uint32_t root) {
    uint32_t old = cred->fsuid;
    if (fsuid == KEEP || fsuid == old) return old;
    if (!one_of(fsuid, cred->uid, cred->euid, cred->suid) && !kernel_cred_effective_cap(cred, KERNEL_CAP_SETUID))
        return old;
    cred->fsuid = fsuid;
    fix_fsuid(old, cred, root);
    return old;
}

uint32_t kernel_cred_setfsgid(KernelCredentials *cred, uint32_t fsgid) {
    uint32_t old = cred->fsgid;
    if (fsgid == KEEP || fsgid == old) return old;
    if (!one_of(fsgid, cred->gid, cred->egid, cred->sgid) && !kernel_cred_effective_cap(cred, KERNEL_CAP_SETGID))
        return old;
    cred->fsgid = fsgid;
    return old;
}

static int by_id(const void *left, const void *right) {
    uint32_t a = *(const uint32_t *)left, b = *(const uint32_t *)right;
    return (a > b) - (a < b);
}

int kernel_cred_setgroups(KernelCredentials *cred, const uint32_t *groups, size_t count) {
    if (count > KERNEL_CRED_GROUPS) return -LINUX_EINVAL;
    if (!kernel_cred_effective_cap(cred, KERNEL_CAP_SETGID)) return -LINUX_EPERM;
    KernelCredentials new = *cred;
    memset(new.groups, 0, sizeof(new.groups));
    if (count) memcpy(new.groups, groups, count * sizeof(*groups));
    qsort(new.groups, count, sizeof(*new.groups), by_id);
    new.ngroups = (uint32_t)count;
    *cred = new;
    return 0;
}

static int subset(uint64_t part, uint64_t whole) { return (part & ~whole) == 0; }

int kernel_cred_capset(KernelCredentials *cred, uint64_t effective, uint64_t permitted, uint64_t inheritable) {
    effective &= KERNEL_CAP_FULL;
    permitted &= KERNEL_CAP_FULL;
    inheritable &= KERNEL_CAP_FULL;
    if (!kernel_cred_effective_cap(cred, KERNEL_CAP_SETPCAP) &&
        !subset(inheritable, cred->cap_inheritable | cred->cap_permitted))
        return -LINUX_EPERM;
    if (!subset(inheritable, cred->cap_inheritable | cred->cap_bounding)) return -LINUX_EPERM;
    if (!subset(permitted, cred->cap_permitted)) return -LINUX_EPERM;
    if (!subset(effective, permitted)) return -LINUX_EPERM;
    KernelCredentials new = *cred;
    new.cap_effective = effective;
    new.cap_permitted = permitted;
    new.cap_inheritable = inheritable;
    new.cap_ambient &= permitted & inheritable;
    *cred = new;
    return 0;
}

int64_t kernel_cred_prctl(KernelCredentials *cred, int option, const uint64_t args[6], int *changed) {
    enum {
        PR_GET_KEEPCAPS = 7, PR_SET_KEEPCAPS = 8, PR_CAPBSET_READ = 23, PR_CAPBSET_DROP = 24,
        PR_GET_SECUREBITS = 27, PR_SET_SECUREBITS = 28, PR_SET_NO_NEW_PRIVS = 38, PR_GET_NO_NEW_PRIVS = 39,
        PR_CAP_AMBIENT = 47,
        AMBIENT_IS_SET = 1, AMBIENT_RAISE = 2, AMBIENT_LOWER = 3, AMBIENT_CLEAR_ALL = 4,
    };
    *changed = 0;
    KernelCredentials new = *cred;
    switch (option) {
    case PR_GET_KEEPCAPS:
        return (cred->securebits & KERNEL_SECBIT_KEEP_CAPS) != 0;
    case PR_SET_KEEPCAPS:
        if (args[1] > 1) return -LINUX_EINVAL;
        if (cred->securebits & KERNEL_SECBIT_KEEP_CAPS_LOCKED) return -LINUX_EPERM;
        if (args[1]) new.securebits |= KERNEL_SECBIT_KEEP_CAPS;
        else new.securebits &= ~(uint32_t)KERNEL_SECBIT_KEEP_CAPS;
        break;
    case PR_CAPBSET_READ:
        if (args[1] > KERNEL_CAP_LAST) return -LINUX_EINVAL;
        return (cred->cap_bounding & KERNEL_CAP_BIT(args[1])) != 0;
    case PR_CAPBSET_DROP:
        if (!kernel_cred_effective_cap(cred, KERNEL_CAP_SETPCAP)) return -LINUX_EPERM;
        if (args[1] > KERNEL_CAP_LAST) return -LINUX_EINVAL;
        new.cap_bounding &= ~KERNEL_CAP_BIT(args[1]);
        break;
    case PR_GET_SECUREBITS:
        return cred->securebits;
    case PR_SET_SECUREBITS: {
        uint64_t bits = args[1], old = cred->securebits;
        if ((((old & KERNEL_SECBIT_ALL_LOCKS) >> 1) & (old ^ bits)) || (old & KERNEL_SECBIT_ALL_LOCKS & ~bits) ||
            (bits & ~(uint64_t)(KERNEL_SECBIT_ALL_LOCKS | KERNEL_SECBIT_ALL)) ||
            !kernel_cred_effective_cap(cred, KERNEL_CAP_SETPCAP))
            return -LINUX_EPERM;
        new.securebits = (uint32_t)bits;
        break;
    }
    case PR_SET_NO_NEW_PRIVS:
        if (args[1] != 1 || args[2] || args[3] || args[4]) return -LINUX_EINVAL;
        new.no_new_privs = 1;
        break;
    case PR_GET_NO_NEW_PRIVS:
        if (args[1] || args[2] || args[3] || args[4]) return -LINUX_EINVAL;
        return cred->no_new_privs;
    case PR_CAP_AMBIENT:
        if (args[1] == AMBIENT_CLEAR_ALL) {
            if (args[2] || args[3] || args[4]) return -LINUX_EINVAL;
            new.cap_ambient = 0;
            break;
        }
        if (args[3] || args[4] || args[2] > KERNEL_CAP_LAST) return -LINUX_EINVAL;
        if (args[1] == AMBIENT_IS_SET) return (cred->cap_ambient & KERNEL_CAP_BIT(args[2])) != 0;
        if (args[1] == AMBIENT_LOWER) {
            new.cap_ambient &= ~KERNEL_CAP_BIT(args[2]);
        } else if (args[1] == AMBIENT_RAISE) {
            uint64_t bit = KERNEL_CAP_BIT(args[2]);
            if (!(cred->cap_permitted & bit) || !(cred->cap_inheritable & bit) ||
                (cred->securebits & KERNEL_SECBIT_NO_CAP_AMBIENT_RAISE))
                return -LINUX_EPERM;
            new.cap_ambient |= bit;
        } else {
            return -LINUX_EINVAL;
        }
        break;
    default:
        return -LINUX_ENOSYS;
    }
    *changed = memcmp(&new, cred, sizeof(new)) != 0;
    *cred = new;
    return 0;
}

static uint32_t get32le(const unsigned char *in) {
    return (uint32_t)in[0] | (uint32_t)in[1] << 8 | (uint32_t)in[2] << 16 | (uint32_t)in[3] << 24;
}

static void put32le(unsigned char *out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out[i] = (unsigned char)(value >> (8 * i));
}

int kernel_fcaps_decode(const void *value, size_t size, KernelFileCaps *out) {
    const unsigned char *in = value;
    if (!in || size < KERNEL_FCAPS_SIZE_V2) return -LINUX_EINVAL;
    uint32_t magic = get32le(in), revision = magic & KERNEL_FCAPS_REVISION_MASK;
    if (!(revision == KERNEL_FCAPS_REVISION_2 && size == KERNEL_FCAPS_SIZE_V2) &&
        !(revision == KERNEL_FCAPS_REVISION_3 && size == KERNEL_FCAPS_SIZE_V3))
        return -LINUX_EINVAL;
    *out = (KernelFileCaps){
        .permitted = (get32le(in + 4) | (uint64_t)get32le(in + 12) << 32) & KERNEL_CAP_FULL,
        .inheritable = (get32le(in + 8) | (uint64_t)get32le(in + 16) << 32) & KERNEL_CAP_FULL,
        .rootid = revision == KERNEL_FCAPS_REVISION_3 ? get32le(in + 20) : 0,
        .effective = (magic & KERNEL_FCAPS_EFFECTIVE) != 0,
    };
    return 0;
}

size_t kernel_fcaps_encode(const KernelFileCaps *caps, int v2, uint32_t rootid, unsigned char out[KERNEL_FCAPS_MAX]) {
    memset(out, 0, KERNEL_FCAPS_MAX);
    put32le(out, (v2 ? KERNEL_FCAPS_REVISION_2 : KERNEL_FCAPS_REVISION_3) | (caps->effective ? KERNEL_FCAPS_EFFECTIVE : 0));
    put32le(out + 4, (uint32_t)caps->permitted);
    put32le(out + 8, (uint32_t)caps->inheritable);
    put32le(out + 12, (uint32_t)(caps->permitted >> 32));
    put32le(out + 16, (uint32_t)(caps->inheritable >> 32));
    if (v2) return KERNEL_FCAPS_SIZE_V2;
    put32le(out + 20, rootid);
    return KERNEL_FCAPS_SIZE_V3;
}

// cap_bprm_creds_from_file, with handle_privileged_root and bprm_caps_from_vfs_caps:
//   pP' = (fP & X) | (fI & pI) | pA', pE' = fE ? pP' : pA', pA' = (file caps or set-ID) ? 0 : pA
// where root (by the real or the effective uid) takes X | pI for the file's sets, and a root by
// the effective uid an effective file. A program that would gain capabilities under no_new_privs
// keeps no more than it had, and runs with its real ids.
void kernel_cred_exec(KernelCredentials *cred, const KernelStat *file, const KernelFileCaps *fcaps, uint32_t root_uid,
                      int nosuid, int *secure) {
    KernelCredentials new = *cred;
    new.securebits &= ~(uint32_t)KERNEL_SECBIT_KEEP_CAPS;
    int setid = 0;
    if (identity.allow_setuid && !nosuid && !cred->no_new_privs && file && (file->mode & MODE_TYPE) == MODE_REGULAR) {
        if ((file->mode & MODE_SETUID) && file->uid != new.euid) new.euid = file->uid, setid = 1;
        if ((file->mode & MODE_SETGID) && (file->mode & MODE_GROUP_EXECUTE) && file->gid != new.egid)
            new.egid = file->gid, setid = 1;
    }
    // File capabilities are privileges an exec gains as set-ID bits are: off without
    // --allow-setuid, as on a nosuid mount (15-credentials.md, section 6).
    int has_fcap = identity.allow_setuid && fcaps && !nosuid && file && (file->mode & MODE_TYPE) == MODE_REGULAR;
    int effective = has_fcap && fcaps->effective;
    new.cap_permitted = has_fcap ? ((cred->cap_bounding & fcaps->permitted) | (cred->cap_inheritable & fcaps->inheritable))
                                 : 0;
    // handle_privileged_root: a set-user-ID-root program with file capabilities keeps the file's.
    int root_privileged = !(new.securebits & KERNEL_SECBIT_NOROOT);
    int real_root = new.uid == root_uid, effective_root = new.euid == root_uid;
    if (root_privileged && !(has_fcap && effective_root && !real_root)) {
        if (effective_root || real_root) new.cap_permitted = (cred->cap_bounding | cred->cap_inheritable) & KERNEL_CAP_FULL;
        if (effective_root) effective = 1;
    }
    int gained = !subset(new.cap_permitted, cred->cap_permitted);
    if ((setid || gained) && cred->no_new_privs) {
        new.euid = new.uid;
        new.egid = new.gid;
        new.cap_permitted &= cred->cap_permitted;
    }
    new.suid = new.fsuid = new.euid;
    new.sgid = new.fsgid = new.egid;
    if (has_fcap || setid) new.cap_ambient = 0;
    new.cap_permitted |= new.cap_ambient;
    new.cap_effective = effective ? new.cap_permitted : new.cap_ambient;
    // secureexec: the ids changed, or a program not run by root has more than its ambient set
    // (__cap_grew(permitted, ambient)) or an effective file.
    int grew = !subset(new.cap_permitted, new.cap_ambient);
    *secure = setid || new.euid != new.uid || new.egid != new.gid ||
              (new.uid != root_uid && (effective || grew));
    *cred = new;
}

// ---- Permissions ----------------------------------------------------------------------------------

int kernel_cred_permission(const KernelCredentials *cred, uint32_t mode, uint32_t uid, uint32_t gid, unsigned access) {
    return kernel_cred_permission_acl(cred, mode, uid, gid, NULL, access);
}

int kernel_cred_permission_acl(const KernelCredentials *cred, uint32_t mode, uint32_t uid, uint32_t gid,
                               const struct KernelAcl *acl, unsigned access) {
    access &= 7;
    // acl_permission_check: the owner by the mode's bits; anyone else by an access ACL where the
    // file has one and its group class grants anything, by the mode otherwise.
    if (cred->fsuid != uid && acl && acl->count && (mode & 070)) {
        if (!kernel_acl_permission(acl, cred, uid, gid, access)) return 0;
    } else {
        uint32_t granted = cred->fsuid == uid ? mode >> 6 : kernel_cred_in_group(cred, gid) ? mode >> 3 : mode;
        if ((granted & access) == access) return 0;
    }
    if ((mode & MODE_TYPE) == MODE_DIRECTORY) {
        if (!(access & KERNEL_MAY_WRITE) && kernel_cred_capable(cred, KERNEL_CAP_DAC_READ_SEARCH)) return 0;
        return kernel_cred_capable(cred, KERNEL_CAP_DAC_OVERRIDE) ? 0 : -LINUX_EACCES;
    }
    if (access == KERNEL_MAY_READ && kernel_cred_capable(cred, KERNEL_CAP_DAC_READ_SEARCH)) return 0;
    if ((!(access & KERNEL_MAY_EXECUTE) || (mode & 0111)) && kernel_cred_capable(cred, KERNEL_CAP_DAC_OVERRIDE))
        return 0;
    return -LINUX_EACCES;
}

int kernel_cred_overrides(const KernelCredentials *cred) {
    return kernel_cred_capable(cred, KERNEL_CAP_DAC_OVERRIDE) && kernel_cred_capable(cred, KERNEL_CAP_DAC_READ_SEARCH);
}

int kernel_cred_owns(const KernelCredentials *cred, uint32_t uid) {
    return cred->fsuid == uid || kernel_cred_capable(cred, KERNEL_CAP_FOWNER);
}

int kernel_cred_may_create(const KernelCredentials *cred, const KernelStat *dir) {
    return kernel_cred_permission(cred, dir->mode, dir->uid, dir->gid, KERNEL_MAY_WRITE | KERNEL_MAY_EXECUTE);
}

int kernel_cred_may_link(const KernelCredentials *cred, const KernelStat *source) {
    if (cred->fsuid == source->uid || kernel_cred_capable(cred, KERNEL_CAP_FOWNER)) return 0;
    // safe_hardlink_source: a regular file, not set-user-ID nor set-group-ID and group-executable,
    // that the caller may read and write.
    uint32_t mode = source->mode;
    if ((mode & 0170000) != 0100000 || (mode & 04000) || (mode & 02010) == 02010 ||
        kernel_cred_permission(cred, mode, source->uid, source->gid, KERNEL_MAY_READ | KERNEL_MAY_WRITE))
        return -LINUX_EPERM;
    return 0;
}

int kernel_cred_may_delete(const KernelCredentials *cred, const KernelStat *dir, const KernelStat *victim) {
    int error = kernel_cred_may_create(cred, dir);
    return error ? error : kernel_cred_sticky(cred, dir, victim);
}

int kernel_cred_sticky(const KernelCredentials *cred, const KernelStat *dir, const KernelStat *victim) {
    if (!(dir->mode & MODE_STICKY) || cred->fsuid == victim->uid || cred->fsuid == dir->uid ||
        kernel_cred_capable(cred, KERNEL_CAP_FOWNER))
        return 0;
    return -LINUX_EPERM;
}

uint32_t kernel_mode_without_privs(uint32_t mode) {
    uint32_t bits = mode & 07777;
    if ((mode & MODE_TYPE) == MODE_DIRECTORY) return bits;
    bits &= ~(uint32_t)MODE_SETUID;
    if (bits & MODE_GROUP_EXECUTE) bits &= ~(uint32_t)MODE_SETGID;
    return bits;
}

int kernel_cred_may_chmod(const KernelCredentials *cred, const KernelStat *file, uint32_t *mode) {
    if (!kernel_cred_owns(cred, file->uid)) return -LINUX_EPERM;
    if ((*mode & MODE_SETGID) && !kernel_cred_in_group(cred, file->gid) && !kernel_cred_capable(cred, KERNEL_CAP_FSETID))
        *mode &= ~(uint32_t)MODE_SETGID;
    return 0;
}

int kernel_cred_may_chown(const KernelCredentials *cred, const KernelStat *file, uint32_t *uid, uint32_t *gid,
                          uint32_t *mode) {
    int capable = kernel_cred_capable(cred, KERNEL_CAP_CHOWN);
    uint32_t new_uid = *uid == KEEP ? file->uid : *uid, new_gid = *gid == KEEP ? file->gid : *gid;
    if (*uid != KEEP && !(cred->fsuid == file->uid && new_uid == file->uid) && !capable) return -LINUX_EPERM;
    if (*gid != KEEP && !capable &&
        !(cred->fsuid == file->uid && (new_gid == file->gid || kernel_cred_in_group(cred, new_gid))))
        return -LINUX_EPERM;
    *uid = new_uid;
    *gid = new_gid;
    *mode = kernel_mode_without_privs(file->mode);
    return 0;
}

int kernel_cred_may_utimes(const KernelCredentials *cred, const KernelStat *file, int explicit_times, int touch) {
    if (explicit_times) return kernel_cred_owns(cred, file->uid) ? 0 : -LINUX_EPERM;
    if (touch && !kernel_cred_owns(cred, file->uid))
        return kernel_cred_permission(cred, file->mode, file->uid, file->gid, KERNEL_MAY_WRITE);
    return 0;
}

void kernel_cred_new_owner(const KernelCredentials *cred, const KernelStat *dir, uint32_t *mode, uint32_t *uid,
                           uint32_t *gid) {
    *uid = cred->fsuid;
    *gid = cred->fsgid;
    if (dir && (dir->mode & MODE_SETGID)) {
        *gid = dir->gid;
        if ((*mode & MODE_TYPE) == MODE_DIRECTORY) *mode |= MODE_SETGID;
    } else if ((*mode & MODE_TYPE) != MODE_DIRECTORY && (*mode & MODE_SETGID) && !kernel_cred_in_group(cred, *gid) &&
               !kernel_cred_capable(cred, KERNEL_CAP_FSETID)) {
        *mode &= ~(uint32_t)MODE_SETGID;
    }
}

int kernel_cred_may_signal(const KernelCredentials *sender, uint32_t uid, uint32_t suid, int signal, int same_session) {
    if (sender->euid == suid || sender->euid == uid || sender->uid == suid || sender->uid == uid)
        return 0;
    if (kernel_cred_capable(sender, KERNEL_CAP_KILL)) return 0;
    if (signal == SIGNAL_CONT && same_session) return 0;
    return -LINUX_EPERM;
}
