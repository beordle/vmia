# Credentials, ownership and permissions

Status: built. Section 9 says what each host has, section 10 how it is tested, and section 11 what
is left (also in 90-known-defects.md, "Credentials").

The guest gets Linux's model of users: every thread has credentials, every file an owner, a group
and a mode, and the kernel decides every access from them, as Linux's `fs/namei.c`,
`kernel/sys.c`, `kernel/capability.c` and `security/commoncap.c` do.

Two things never change:

- **The host process is always the one unprivileged host user.** No guest identity becomes a host
  identity: the worker never calls the host's `setuid`, `chown` or `capset`. Every check is made in
  core/, before the host is asked to do anything, and every owner the guest sees comes from core/'s
  records.
- **The instance is the trust boundary** (13-broker.md, section 1). Credentials live in memory that
  every worker of the instance maps writable. The model separates guest programs from each other, as
  Linux separates users; it does not defend a worker whose translated code has escaped the engine.

## 1. Credentials

`KernelCredentials` (`core/task/cred.h`) is Linux's `struct cred` without user namespaces:

| Field | Meaning |
| --- | --- |
| `uid`, `euid`, `suid`, `fsuid` | real, effective, saved and file-system user id |
| `gid`, `egid`, `sgid`, `fsgid` | the same for the group |
| `ngroups`, `groups[32]`, `group_list` | supplementary groups, sorted, at most 65536 (`NGROUPS_MAX`): up to 32 in `groups`, more in a list of the instance's that `group_list` names (section 27); `setgroups` with more than 65536 is `EINVAL` |
| `cap_inheritable`, `cap_permitted`, `cap_effective`, `cap_bounding`, `cap_ambient` | the five capability sets, bit N = capability N; capabilities 0 to 40 (`CAP_LAST_CAP` = `CAP_CHECKPOINT_RESTORE`) exist |
| `securebits` | `SECBIT_KEEP_CAPS` (keepcaps) and the other `SECBIT_*`, as `prctl(PR_SET_SECUREBITS)` sets them |
| `no_new_privs` | `PR_SET_NO_NEW_PRIVS`: once set, never cleared, inherited by children and across `execve` |

**Credentials are values.** No code changes a field in place. Every call that changes them
(`setuid`, `setresgid`, `capset`, `prctl`, `execve`, ...) copies the thread's credentials, computes
the new value with the pure functions of `core/task/cred.c`, and stores the whole value
(`kernel_cred_commit`). The pure functions take the old value and the arguments and return the new
value or an errno, so the unit tests (`tests/core/test_cred.c`) run every rule without a process.

**Per thread.** Linux keeps credentials per thread; the C library's `setxid` broadcast (glibc's
`__nptl_setxid`, musl's `__synccall`) makes every thread of a process call the system call itself,
so per-thread storage gives the process-wide result the program expects. `clone` (a thread),
`fork`, `vfork` and the Windows fork snapshot inherit the creating thread's credentials. A vfork
child that changes its credentials (before `execve`) does not change its parent's: `core/task/vfork.c`
keeps the parent's and puts them back.

**The default identity.** Root: every id 0, `groups` empty, permitted, effective and bounding sets
full, inheritable and ambient empty. `--user UID[:GID]` on every launcher (`ELFRUN_USER=UID[:GID]`
for the Linux worker) starts the instance's first process with every uid UID and every gid GID
(GID defaults to UID), no supplementary groups, and no capabilities but the full bounding set, as
Linux gives a non-root login. This replaces `ELFRUN_FAKEROOT`, which is gone: before, the guest was
uid 1000 unless `ELFRUN_FAKEROOT=1` made it root; now it is root unless `--user` says otherwise.
The identity given at launch is also the instance's **standard user** (section 4).

## 2. Where credentials live

**The process table.** Each `KernelPidRecord` (`core/process_table.h`) holds its thread's
credentials (`cred`). The process record holds those of the process's first thread. Version 3 of
the table: the record grows from 104 to 320 bytes, `KernelCredentials` (216 bytes) at its end; the
old `uid` field, which nothing set, becomes padding. `KernelPidProgram` is unchanged. Both arrays
are kept in the one table; `kernel_ptable_check` accepts only version 3, so a snapshot of an older
worker is refused rather than read wrong.

```
KernelPidRecord (320 bytes, 8-byte aligned)
  0  id, tgid, parent, pgid, sid, terminal          6 x int32
 24  state, kind, exit_signal, flags                4 x uint8
 28  status (int32), events (atomic uint32)
 36  reserved (uint32; was uid)
 40  host, host_thread                              2 x int64
 56  user_ns, system_ns, start_ns                   3 x uint64
 80  comm[16]
 96  robust_list                                    uint64
104  cred                                           KernelCredentials
       104 uid euid suid fsuid  120 gid egid sgid fsgid   (uint32 each)
       136 cap_inheritable cap_permitted cap_effective cap_bounding cap_ambient (uint64 each)
       176 securebits (uint32)  180 no_new_privs (uint8) + 3 reserved  184 ngroups (uint32)
       188 reserved (uint32)    192 groups[32] (uint32 each)
320
```

That was table version 3. Since table version 29 the credentials are 224 bytes: `user_namespace`
took the reserved word at 188, and `group_list` and a reserved word follow it, before `groups[32]`
(section 27). A snapshot writes the table field by field (section 8), so the layout is the running
build's alone.

```
```

The table header's `reserved2` holds the instance's standard user (uid in the low 32 bits, gid in the
high ones) and `reserved` its flags (`KERNEL_PID_TABLE_SETUID`: `--allow-setuid`), so a snapshot
restores them with the table.

**The thread's own copy.** A thread reads its credentials on every check, so `KernelTask.cred` is
its working copy: `kernel_cred_commit` writes it and, under the table lock, the thread's record.
Only the thread itself changes its credentials, so the copy and the record never disagree; other
threads and processes read the record (`kill`, `/proc/PID/status`, `capget` of another thread,
`SO_PEERCRED`). A host without a table (macOS, Windows ARM64) keeps only the copy. A restore copies
each thread's record into its task.

**Accessors.** `kernel_cred_current()` is the calling thread's credentials (`kernel_current`), or the
instance's initial ones when no system call runs (start-up). `guest_effective_uid()` and
`guest_effective_gid()` stay, as thin accessors of the current thread's `euid` and `egid`, for the
code that only wants "who is asking" (and for the in-kernel `AF_UNIX` work, whichever merges first).

## 3. The system calls

All in `core/task/sys_cred.c`, the same handler for x86-64 and aarch64, registered in both dispatch
tables of `core/linux.c`:

| Call | x86-64 | aarch64 | Rule (Linux, capabilities(7)) |
| --- | --- | --- | --- |
| `getuid` `geteuid` `getgid` `getegid` | 102 107 104 108 | 174 175 176 177 | the thread's |
| `setuid` | 105 | 146 | with `CAP_SETUID` all three uids, else only `euid`, to `uid` or `suid` |
| `setgid` | 106 | 144 | the same with `CAP_SETGID` |
| `setreuid` `setregid` | 113 114 | 145 143 | `-1` keeps; real may become real or effective, effective any of the three; `suid` follows the new `euid` when the real id is set or the effective one changes to other than the old real one |
| `setresuid` `setresgid` | 117 119 | 147 149 | `-1` keeps; each new id must be one of the current three, unless capable |
| `getresuid` `getresgid` | 118 120 | 148 150 | three words |
| `setfsuid` `setfsgid` | 122 123 | 151 152 | returns the old value always; changes it when it is one of the four ids or the caller is capable |
| `getgroups` `setgroups` | 115 116 | 158 159 | `setgroups` needs `CAP_SETGID`, at most 65536 (section 27) |
| `capget` `capset` | 125 126 | 90 91 | versions 1, 2 and 3; `capset` only on the caller (`pid` 0 or its tid) |
| `prctl` | 157 | 167 | `PR_GET/SET_KEEPCAPS`, `PR_CAPBSET_READ/DROP`, `PR_GET/SET_NO_NEW_PRIVS`, `PR_GET/SET_SECUREBITS`, `PR_CAP_AMBIENT` |

Every change of an id also sets the file-system id to the new effective one. The capability
fix-ups of `cap_emulate_setxuid` follow every uid change (not under `SECBIT_NO_SETUID_FIXUP`):

- when one of the old real, effective and saved uids was 0 and none of the new ones is, the
  permitted, effective and ambient sets are cleared, unless keepcaps (`SECBIT_KEEP_CAPS`), which
  then keeps permitted;
- when the effective uid goes from 0 to another, the effective set is cleared;
- when it goes from another to 0, the effective set becomes the permitted set;
- `setfsuid` from 0 to another clears the file-system capabilities (`CAP_CHOWN`,
  `CAP_DAC_OVERRIDE`, `CAP_DAC_READ_SEARCH`, `CAP_FOWNER`, `CAP_FSETID`, `CAP_LINUX_IMMUTABLE`,
  `CAP_MAC_OVERRIDE`, `CAP_MKNOD`) from the effective set; back to 0 raises those of them that are
  permitted.

`execve` (`kernel_cred_exec`) clears keepcaps, takes the file's set-user-ID and set-group-ID bits
when they apply (section 6), sets saved and file-system ids to the new effective ones, and computes
the capability sets as `cap_bprm_creds_from_file` does for a file without file capabilities: a
process whose real or effective uid becomes 0 gets permitted = bounding | inheritable and, with
effective uid 0, effective = permitted; any other gets permitted = effective = ambient. A set-ID
transition clears ambient.

## 4. File ownership

Every file has a guest owner, group and mode. Where they are kept depends on the file system:

| File system | Owner and group | Mode |
| --- | --- | --- |
| Host directory, Linux and macOS (`host/posix/dir_fs.c`) | the `user.vmia.owner` extended attribute of the host file; without it, the standard user | permission bits (0777) on the host file; set-user-ID, set-group-ID and sticky (07000) in the attribute |
| Host directory, Windows (`windows/`) | the NTFS extended attribute `VMIA.OWNER` (`NtQueryEaFile`, `NtSetEaFile`); without it, the standard user | the whole mode (07777) in the attribute, the host keeps none; without it, what the worker reports today |
| tmpfs | its inodes | its inodes |
| imagefs (rootfs packs) | the records of an `ELFROOT3` image, which the packer takes from the tar headers; root for older images | the records |
| overlayfs | the layer the file is in; copy-up copies owner, group and mode to the upper layer, which stores them as its own kind does | the same |
| FUSE | what the daemon reports; `chown` is a `SETATTR` | the same |
| procfs, sysfs, devfs, `/etc` identity files | root, as Linux shows them (`/proc/PID` the process's effective ids) | fixed |

**Why the host keeps the permission bits.** On Linux and macOS the host can hold 0777, and keeping
them there means the host's own tools see sensible modes on a shared directory. The bits the host
should not hold are the special ones: a host set-user-ID bit on a file the host user owns would be a
host privilege matter, and the guest's meaning of them is the guest kernel's. Windows has no mode,
so the attribute holds all of it.

**The attribute** (`core/owner.h`, one codec for every host). 16 bytes, little-endian:

```
0  uint8   version (1)
1  uint8   flags: 1 = `mode` holds every permission bit (07777); 0 = only 07000, the host has 0777
2  uint16  0
4  uint32  uid
8  uint32  gid
12 uint32  mode bits
```

A value that is shorter, or of another version, is ignored (the file shows the standard user). The
hosts only read, write and remove the attribute's bytes: `host_owner_apply_at`,
`host_owner_chown_at` and `host_owner_chmod_at` in `host/posix/host_file.c` (by the
`/proc/self/fd/N/name` path on Linux, `F_GETPATH` on macOS, `lgetxattr` or Darwin's
`XATTR_NOFOLLOW` for a name not to follow), and `nt_owner_read`, `nt_set_owner` and `nt_chmod` in
`windows/nt.c` (`NtQueryEaFile`, `NtSetEaFile`; Wine has neither, so under Wine every file is the
standard user's and a chown to another owner is `EPERM`). Everything else is core's: `kernel_owner_apply` turns a host's stat and the
attribute into the guest's `KernelStat`, `kernel_owner_record` builds the attribute for a new owner
and mode (or says to remove it, when the file is back to the standard user without special bits).

**The standard user.** A file without the attribute belongs to the instance's standard user, the
`--user` identity at launch (root by default). So a host directory mounted into a fresh instance
looks owned by the guest's default user, and the instance's first process can use it as before.
Files that the guest creates as another user, or `chown`s, get the attribute.

**File systems without extended attributes** (FAT, some network file systems; `ENOTSUP` from the
host): every file belongs to the standard user, and a `chown` that would change the owner or the
group fails with `EPERM`, as Linux answers on vfat. `chmod` of the bits the host holds still goes to
the host; setting a special bit there is `EPERM` as well, and a file made with one is made without
it (`hostfs`'s `drops_special_bits`), as vfat makes it: the host file never takes them in their
place (below).

**The host file holds 0777, always.** No host call vmia makes carries a set-ID or sticky bit
(`HOST_FILE_PERMISSIONS`, `host/posix/host_file.h`; the broker masks what it is asked too): a
host set-user-ID file of the host user's is not the guest's to make, and a host that refuses them
(systemd's `RestrictSUIDSGID=yes`, as the CI runner's service runs) would otherwise refuse the
guest's `chmod u+s` or `mkdir` in a set-group-ID directory. `chmod` writes the record first
(`host_owner_chmod_at`, `kernel_owner_chmod`: a file without a record gains one for a special bit,
and loses it when no longer needed), then the host's permission bits; `chown` the same way. A file
made before this with set-ID bits on the host and no record shows them (`kernel_owner_apply`
leaves the host's mode when there is no record), and its next `chmod` or `chown` moves them into
the record and clears them on the host (refactor/29-host-files.md, 7.6). `mkdir` keeps only the
permission and sticky bits of its mode, as Linux's `vfs_mkdir`; set-group-ID comes from a
set-group-ID parent. The user extended attributes of Linux
cannot be set on symbolic links or on FIFOs, sockets and devices. FIFOs and sockets the guest makes
in a host directory are therefore plain marker files on every host (core/fs/hostfs.h,
refactor/29-host-files.md 2.4), whose record holds their type with their owner: they belong to
whoever made them, and `chown` and `chmod` of them work. What stays the standard user's: symbolic
links (an `lchown` succeeds without storing anything; Linux ignores a link's owner for every access
but `protected_symlinks`), and the host's own FIFOs, sockets and devices (a `chown` of one fails with
`EPERM`).

The host attribute of Linux's `user.` namespace needs write permission on the host file to be set:
the primitive adds the owner's write bit for the moment of the change when the host mode lacks it.
For the same reason an `open` that core/ allows but the host refuses (root opening a 0400 file for
writing, or a 0000 file) is retried once with the host owner's bits added and then restored
(`open_lent` in `host/posix/dir_fs.c`, for a regular file or directory the host user owns).

**New files** get the creating thread's `fsuid`, and its `fsgid` unless the directory is
set-group-ID, when they get the directory's group (and a new directory the bit too):
`kernel_cred_new_owner`, whoever creates them, root included. As Linux's VFS gives a file system the
owner of the inode it makes (`inode_init_owner`), core/ decides the owner before the file exists and
hands it to the file system's `open` (`O_CREAT`), `mkdir`, `mknod` and `symlink` (`KernelNewOwner`,
core/fs/fs.h); the file system makes the file with it, so that no process ever sees a new file as
anyone else's. tmpfs sets the node's owner before it links the node. A host directory
(core/fs/hostfs.h) makes a file whose owner needs a record with the record in one step
(`KernelHostfsLower.create`): Linux an unnamed file (`O_TMPFILE`), its attribute, then `linkat`;
a directory, or a file where the host has no unnamed files (macOS), under a staging name in the
mount's `.vu~staging` directory (or the target directory, when that is another host file system),
renamed into place without replacing anything (`renameat2(RENAME_NOREPLACE)`, `RENAME_EXCL`);
Windows `NtCreateFile` with the attribute in its EA buffer. Before this, the owner was written after
the file had its name (`stamp_owner`), and two of postgres's backends making `base/pgsql_tmp`
together saw it as root's 0700 in between (`create-owner-race` in `tests/linux/smoke.c`).

## 5. Permission checks

All decisions are core's: `core/task/cred.c` holds Linux's rules as pure functions of credentials and
the file's `KernelStat`; `core/sys_file.c`, `core/fs.c` and `core/task/sys_exec.c` call them before they
ask a file system to do anything; and the file systems no longer check (tmpfs, overlayfs and FUSE
lose their own checks). `kernel_fs_permitted(mode, uid, gid, access)` stays, as the current thread's
`kernel_cred_permission`.

| Check | Where | Rule |
| --- | --- | --- |
| `generic_permission` | `kernel_cred_permission` | owner bits when `fsuid` is the owner, group bits when `fsgid` or a supplementary group is the group, else other bits; then `CAP_DAC_OVERRIDE` grants read and write, and execute when the file is a directory or has an execute bit; `CAP_DAC_READ_SEARCH` grants read of anything and search of directories |
| path lookup | `kernel_path_resolve` | search (execute) permission on each directory a path passes through |
| `open` | `sys_openat` | read and/or write on the file by its access mode (and write for `O_TRUNC`); creating needs write and search on the directory. A file system that decides for itself (FUSE without `default_permissions`, `KernelFsOps.access`) is asked instead |
| `access`, `faccessat2` | `sys_accessat` | the same with real ids, or effective ones with `AT_EACCESS`, as Linux's `access_override_creds` (real uid 0 keeps all capabilities) |
| `execve` | `kernel_file_load` | execute permission and a regular file; a mount with `noexec` is `EACCES` |
| create, `mkdir`, `mknod`, `symlink`, `link`, `rename` target | `may_create` | write and search on the directory |
| `unlink`, `rmdir`, `rename` source and target | `may_delete` | write and search on the directory; in a sticky directory, only the file's owner, the directory's owner, or `CAP_FOWNER` |
| `chmod` | `kernel_cred_may_chmod` | the owner or `CAP_FOWNER`; set-group-ID is dropped when the caller is not in the file's group and lacks `CAP_FSETID` |
| `chown` | `kernel_cred_may_chown` | changing the owner needs `CAP_CHOWN`; the group, the owner who is a member of the new group, or `CAP_CHOWN`; a non-directory loses set-user-ID, and set-group-ID when group-executable |
| `utimensat` | `kernel_cred_may_utimes` | setting explicit times: the owner or `CAP_FOWNER` (`EPERM`); setting both to now: also anyone who may write (`EACCES`) |
| `kill`, `tkill`, `tgkill`, `rt_sigqueueinfo` | `kernel_process_signal` | the sender's real or effective uid is the target's real or saved uid, or `CAP_KILL`; `SIGCONT` within the session always |
| `setpgid`, `getpriority` ... | unchanged | — |

What the checks look at for a thread is always its current credentials. Fast path: a thread whose
effective set holds `CAP_DAC_OVERRIDE` and `CAP_DAC_READ_SEARCH` skips the stat that a check would
need (the default root does), except where the rule still applies to root (execute needs an
execute bit, sticky directories, chmod and chown of others' files need `CAP_FOWNER`, which root
has).

## 6. Set-user-ID and set-group-ID programs

Off by default: the bits are kept and shown, and `execve` ignores them, as on a `nosuid` mount.
`--allow-setuid` (`ELFRUN_ALLOW_SETUID=1` for the Linux worker) turns them on for the instance:
`execve` of a file with `S_ISUID` makes the new effective uid the file's owner, with `S_ISGID` and
group execute the new effective gid the file's group, and `AT_SECURE` is 1 when the effective ids
differ from the real ones afterwards or the program gained capabilities. A thread with
`no_new_privs` ignores the bits. The setting is a flag of the process table's header, so every
process of the instance sees it and a snapshot keeps it. The same switch governs file capabilities
(`security.capability`, section 26), as Linux's `nosuid` governs both.

## 7. Identities shown elsewhere

| Where | What |
| --- | --- |
| `/proc/PID/status` `Uid:`/`Gid:`/`Groups:`, `CapInh` ... `CapAmb`, `NoNewPrivs` | the thread's record (real, effective, saved, file-system) |
| `/proc/PID` directories' owner | the process's effective ids |
| `SO_PEERCRED` | the effective ids of the peer when it connected (`socketpair`: the creator) |
| `SCM_CREDENTIALS` | the sender's; a sender may claim other ids only with `CAP_SETUID`/`CAP_SETGID` |
| `wait`'s `si_uid`, `SIGCHLD`'s `ssi_uid` | the child's real uid, from the table |
| `kill`'s `si_uid` | the sender's real uid |
| auxv `AT_UID` `AT_EUID` `AT_GID` `AT_EGID` `AT_SECURE` | the credentials `execve` computed |
| `/etc/passwd`, `/etc/group` (the `etc-identity` files when the root has none) | a `root` entry, and with `--user` an entry for that uid and gid (`user`), so `id`, `whoami` and shells name the launch identity |

## 8. Snapshots

The credentials are part of the process table, which a snapshot writes field by field
(11-snapshot.md, PROCESS_TABLE; core/snapshot/snapshot_process_table.h). The groups are written as
they are, however many: a list of the instance's (section 27) becomes, as the snapshot is read, a
list of the restoring instance's, which the record holds. A build from before section 27 refuses a
snapshot with more than 32 groups in a thread's credentials. The restoring worker copies each thread's record into its
`KernelTask` as it starts the thread. The standard user and `--allow-setuid` come back with the
table's header, whatever the restoring worker's `--user` says.

## 9. Per host

| | Linux worker | Windows x64 | Windows ARM64 | macOS |
| --- | --- | --- | --- | --- |
| credentials, set*id, capabilities, prctl | table | table | task only (no table) | task only (no table) |
| `--user`, `--allow-setuid` | `ELFRUN_USER`, `ELFRUN_ALLOW_SETUID` | launcher options, worker flags | launcher options, worker flags | launcher options, environment of the worker |
| ownership of host files | `user.vmia.owner` | `VMIA.OWNER` EA | `VMIA.OWNER` EA | `user.vmia.owner` (compiled, not run here) |
| kill permission | table | table | — (signals stay in the process) | host pids |

## 10. Tests

- `tests/core/test_cred.c`: the transition rules (the set*id family, `setfsuid`, keepcaps,
  `capset`, the bounding set, `no_new_privs`, `execve` of set-ID files), the permission predicates
  (DAC, sticky, chmod, chown, utimes, kill, new files' owner), `--user`'s parsing, the owner codec
  and `kernel_owner_apply`. `test_imagefs.c` reads `ELFROOT3` owners; `test_tmpfs.c` and
  `test_overlayfs.c` run as uid 1000 (`kernel_identity_configure`), the checks being core's.
- `tests/linux/cred.c` (`run.sh`, both engines): default root and `--user`; the transitions as a
  program sees them; `capget`/`capset`; `EACCES` as non-root; a `chown` that persists across runs on
  a host directory, whatever the later run's identity; `EPERM` when the attribute cannot be set
  (`ELFRUN_TEST_HOOKS=owner-unsupported` makes the primitive fail as on vfat); kill permission; the
  sticky bit; set-user-ID `execve` off, on, and under `no_new_privs`; set-ID and sticky bits as
  files are made, `chmod`ed and `chown`ed (`setid-*`), after which no host file has a set-ID bit
  (`shadow-cred-no-host-setid`). As root on Linux, `run.sh` first runs the root checks on the host
  kernel, and then runs them again with the worker dropped to nobody under the seccomp filter of
  systemd's `RestrictSUIDSGID=yes` (`tests/linux/restrict_suid.c`, `shadow-cred-restricted*`).
- The wine smoke (`tools/wine_smoke.sh`) runs the checks that need no fork: `whoami` as root and
  with `--user`, the user checks on the guest's tmpfs, and a chown refused on a host directory
  (Wine keeps no EAs). Its overlay checks run on an `ELFROOT3` pack.
- The Alpine rootfs scenario (`run.sh`, with `VMIA_TEST_ROOTFS`): `adduser`, then `su` (busybox)
  to the new user, who cannot read a root-only file nor write in `/etc` and owns what it makes;
  `setpriv --nnp`; a later run sees the owners the upper layer keeps.

## 11. What is left

- File capabilities: what section 26 leaves out (a traced `execve`, writes through `mmap`, the
  per-description memory of a removal, rootfs packs and Windows host directories without them).
- A file the standard user owns without special bits has no record, so after the instance's
  standard user changes (another `--user`), those files change owner with it. That is the design
  (section 4), but a host directory shared by instances with different `--user` sees it.
- A descriptor that an overlay opened read-only on a lower-layer file is the lower file system's
  own: `fchown` (and `fchmod`, as before) through it changes the lower layer's file, or fails where
  that layer is read-only (an image), where Linux copies the file up. `chown` and `chmod` of the
  path copy up.
- The starting working directory and the root are not search-checked: only directories a path
  passes through are.
- `vmia import` and `vmia pull` extract a tar archive with the host's tar, as the host user: the
  archive's owners are lost (the files show the standard user). `windows/build.py pack_rootfs_tar`
  keeps them in an `ELFROOT3` image; the macOS CLI has no such path yet.
- The Windows EA primitives are compiled and linked but not run here: Wine has no EAs, so only
  their fallback (standard user, `EPERM` for another owner) is tested.
- System V IPC objects check permissions (ipcperms) and `IPC_SET`/`IPC_RMID` ownership, but the
  arena of the macOS and Windows workers is the process's own.

## 12. Darwin thread IDs

Darwin calls 285 and 286 implement the guest side of `pthread_setugid_np` and
`pthread_getugid_np`. A privileged guest worker can adopt one UID and one GID.
Core maps the IDs, replaces the groups, then changes real, effective, saved and
filesystem IDs in a private copy. The normal credential transitions drop capabilities.
`kernel_task_cred` uses that copy for the calling thread, including file permission
checks. No host identity changes. The process table and sibling threads keep the
process credentials. Reverting with `KAUTH_UID_NONE` exposes the current process
credentials again. A nested change or a revert without an override returns EPERM.
The native unprivileged probe on macOS 26 returns ESRCH for a missing override.

Check I compares the unprivileged case on macOS and Shadow. Only the disposable
root guest exercises a restricted worker, a sibling, access to its own test file
and restoration. The desktop account probe additionally runs a scoped Spotlight
query and checks the service's original PID and exit history. A successful client
exit alone does not establish that the service survived the query.

Not covered here are `settid_with_pid`, process-wide ID changes, fork, spawn or
exec by an overridden thread. The latter transitions are rejected while the
override is active. Saving a snapshot in that interval returns ENOTSUP because
version 2 cannot represent the restricted identity. Snapshot restore, privileged
native calls, iOS and other host platforms were not tested.

## 13. Darwin account creation diagnostics

On macOS 26 an account can have a UID and a populated home even when
opendirectoryd failed to finish setting up the account. In a disposable guest
use `darwin_account_events.py` during one creation operation. It starts the
guest's log stream over the control socket. It does not create a user or
submit a login. It classifies static format strings for opendirectoryd, with
no record names or interpolated log messages in the output.

The observation must include a record creation request followed by password
setup. The first known failure during setup survives further requests. The
observer drains the stream until the guest timeout. Missing requests and a
failed log stream are inconclusive and return a nonzero exit code. A clean
observation cannot establish successful authentication or a graphical login.
The desktop probe checks the login UI and the GUI domain separately.

A failed SEP credential update can occur without a visible AKS verifier
message. Include SEP credential events in the guest stream and require both
the failure marker and the credential label in the same format string.
Progress messages and other processes do not count. The isolated SEP failure
is covered by a synthetic test. A live guest showed both failures together.

Check I exercises the parser using synthetic events. The live check depends
on the macOS log formats and a single setup operation in the observation
window. Concurrent account changes, different OS releases, missing failure
messages and successful login have not been validated.

## 14. Darwin account provider discovery

The launch events of AppleCredentialManagerDaemon on macOS 26 use a string
`IOPropertyExistsMatch` alongside the provider class. Decode this selector in
the binary matching dictionary. Check the named property directly on each
candidate in the instance registry, subject to the caller's property policy.
The value and type do not matter. Matching a service, obtaining an iterator,
registering for matching notifications and matching a property table share
this predicate. Array selectors and later publication events remain unsupported.

Check I runs `darwin_iokit_child.c --registry` on native macOS and Shadow.
It checks present and absent properties against both the global registry and
specific entries. The full guest IOKit smoke also checks a restricted property.
The separate `--account-services` diagnostic checks for AppleKeyStore and
AppleCredentialManager under IOResources. It reports physical SEP and virtual
platform presence separately. These checks only inspect the registry. No user
clients are opened by either mode.

A running user-space daemon cannot supply the missing kernel provider by
itself. This change does not implement a key store, run kernel extensions or
forward requests to host security services. On this machine the native
diagnostic passed and the guest was missing both providers. No successful
account login or other macOS version was tested.

## 15. Darwin service providers and IOParentMatch

A service can be matched through a provider above its immediate parent.
The macOS 26 registry, for example, matches IOSurfaceRoot with either
IOResources or IOPlatformExpertDevice as an ancestor. IOResources does not
match itself. Decode the outer dictionary and one IOParentMatch dictionary
with the same binary object table. IOCFSerialize can refer to the original
IOProviderClass symbol by index. It can also reuse the IOKit property name
as a string value in IOResourceMatch. A symbol includes a terminating zero
in its serialized length while a string does not.

The core computes candidates and providers separately using the same
selector and caller visibility for IOPropertyExistsMatch. For each candidate
walk the IOService plane with a visited mask, excluding the candidate itself.
IOPropertyMatch inside the provider dictionary applies to that provider.
Nested IOParentMatch chains and loading kernel drivers are outside this
implementation. Check I runs the registry fixture on macOS and Shadow,
including direct, transitive, self, absent and resource-constrained queries,
a shared symbol, the actual platform name, and property presence.
The Shadow IOKit smoke also
checks that a restricted platform property cannot satisfy an ancestor query.

The read-only account probe reports platform and resource matching before
looking for published services. On this macOS installation the personality
in AppleVirtualPlatform requires IOPlatformExpertDevice with IONameMatch
AppleVirtualPlatformARM to publish AppleVirtualPlatformARMPE. AppleVPKeyStore
declares dependencies on AppleVirtualPlatform and AppleVPCredentialManager.
The service classes AppleKeyStore and AppleCredentialManager are shared
with other drivers. Report CFBundleIdentifier where available to identify
their implementations. A matching IOResources node establishes neither
driver availability nor a working user client. These checks do not change
the platform identity, create credential providers or verify login.

The fixture ran on this Mac and Shadow, including full guest discovery.
It has not been validated on an Apple virtual machine publishing the VP
drivers. No complete check I, snapshot run or Windows run was performed.

## 16. Linux macOS guests as a reference for the VP services

The useful distinction for VMIA is which kernel runs the drivers. The
[OSX-KVM launch script](https://github.com/kholia/OSX-KVM/blob/master/OpenCore-Boot.sh)
pairs x86-64 QEMU/KVM with OVMF and OpenCore. For an ARM64 comparison,
[the Asahi experiment](https://github.com/steelbrain/experiment-macOS-arm64-on-asahi-linux-arm64)
pins its QEMU fork and firmware, starts an already installed guest and keeps
the system disk, auxiliary disk and machine identity together. The
[upstream VMApple instructions](https://www.qemu.org/docs/master/system/arm/vmapple.html)
describe an older HVF configuration. Check the exact fork and guest build
before comparing results.

QEMU models the [machine](https://github.com/qemu/qemu/blob/master/hw/vmapple/vmapple.c)
and distinguishes [auxiliary and root block devices](https://github.com/qemu/qemu/blob/master/hw/vmapple/virtio-blk.c).
The guest boots its own kernel. In an earlier [public QEMU boot log](https://gist.github.com/zhuowei/6cd8b5cab15b5274cfc02186ac615095)
the credential manager and key store drivers start and register their
respective service classes. This historical example is independent of the
Asahi experiment. Neither the existence of the auxiliary disk nor the
presence of an AES device proves a credential transaction succeeded.

For the user-space path, [Darling's server](https://github.com/darlinghq/darlingserver)
uses portions of XNU in a server process. Its [kqueue channels](https://docs.darlinghq.org/internals/darlingserver/kqchannels.html)
separate readiness notification from event retrieval. Compare the time
between enqueue, receiver wakeup, ABI lock acquisition and consumption
before changing VMIA's message path. A ready notification alone says
nothing about whether the receiving process has consumed a message.

### Reproducing the comparison

Use one boot per input. The two reports have independent exit statuses.
The first accepts verbose XNU serial output from a reference machine.
The second reads the existing IOKit fixture's output captured inside the
guest under test. Keep the original fixture's exit status separately.

```sh
python3 -B tests/elf-runtime/darwin_vp_report.py boot serial.log
python3 -B tests/elf-runtime/darwin_vp_report.py services account-services.log
```

* Boot requires evidence that AppleVirtualPlatform loaded and that both VP
  account drivers started and registered the expected service classes.
  Missing verbose records are inconclusive. Boot evidence cannot establish
  that an IOService instance was published.
* Services uses the macOS 26 VP profile from section 15. It checks platform
  matching, the IOKit resource, service parents, provider matches and driver
  identities. A physical Mac can pass the generic account probe and differ
  from this profile. AppleSEPManager is optional. An unavailable driver
  identifier is inconclusive for a present service.
* Exit 0 means the selected stage matched, 1 means an observed difference
  and 2 means incomplete or malformed evidence. Raw log lines and unknown
  values are never echoed. Neither stage opens a user client.
* Run `darwin_account_events.py` during one disposable account creation and
  `darwin_desktop.py` for the appropriate UI stage. An incomplete log stream,
  a login screen or a background user domain cannot establish graphical login.
  The [Reims boot check](https://github.com/steelbrain/reims-vgpu/blob/6179228984e33c643799b2249f5a5f6bea1d1fac/firmware/ambrosia/check-boot.sh)
  checks processes and display content independently. Keep VMIA's visual
  inspection until equivalent checks are validated on VMIA desktop frames.

Check I runs the synthetic cases in `test_darwin_desktop.py`. The boot
parser was exercised on selected public log records and the service parser
on local native, Shadow and saved full-system captures. No Linux-hosted
macOS guest, real VP registry positive sample, full check I or successful
login was verified in this comparison.

## 17. Darwin platform identity and boot sessions

On the reference Mac, parsing the IOPlatformExpertDevice property
`IOPlatformUUID` yielded the 16 bytes returned by `gethostuuid`. The
registry dictionary, a single property read and matching by the property's
value all agreed. The original Shadow worker used two different constants.
The native comparison checks these relationships without logging host IDs.

The Darwin supervisor generates two independent random v4 UUIDs when it
formats an instance. Before the first worker starts, `boot-darwin` loads
or creates a 16-byte `org.vmia.darwin.platform-uuid` extended attribute on
the open upper directory. Creation uses XATTR_CREATE and a competing creator
reads back the winning value. A malformed value or an unsupported filesystem
fails configuration without replacing existing data. This does not make it
safe for two systems to write the same upper concurrently.

All workers share the resulting immutable bytes and uppercase text.
`kern.bootsessionuuid` includes its trailing NUL and changes at each cold
start. Ordinary `run` creates a fresh identity even with an explicit upper.
An automatic scratch upper is disposable. Copying the upper with its extended
attributes preserves platform identity. Create a fresh upper for a different
machine. Core tests without a Darwin supervisor use a consistent fixed pair.

The UUID is public metadata controlled by the owner of the upper. It cannot
serve as a secret, proof of hardware identity or authorization for credentials.
No host hardware identifiers are read by this implementation. There is no
change to device class names, the serial number, user clients, login policy
or persistent key storage. Snapshot resume semantics remain unverified.

Check I runs the native and Shadow registry checks, compares two independent
instances and exercises the metadata lifecycle with an empty lower in
`darwin_boot_identity.sh`. In a disposable live system run
`sh tests/elf-runtime/darwin_boot_storage.sh VMIA UPPER CONTROL_SOCKET` to
check two separate workers and compare with the upper. For a cold restart
comparison, capture the fixture's `--identity` output in each guest. The
first field must stay equal and the second must change. Keep both fields
out of logs. Run `--account-services` separately to check actual providers.

### Hardware model

On the same macOS 26 build, the string from MobileGestalt's `HWModelStr`
matched `sysctl({CTL_HW, HW_TARGET})` and `sysctlbyname("hw.target")`.
The worker previously reported ENOENT for the numeric query and the
MobileGestalt call returned NULL. Repeated locationd reports ended in
CFRelease after this query. A minimal native and Shadow probe reproduced
the difference without launching the daemon.

Both forms now return the virtual platform's model including the trailing
NUL. They use the normal read-only sysctl path and its sandbox checks.
The runtime does not depend on MobileGestalt. The macOS registry fixture
loads it dynamically to test the consumer path. This does not implement
other hardware selectors such as `hw.targettype` or `hw.product`, or
change the pre-existing handlers for `hw.model` and `hw.machine`.

## 18. Mach send failures and VP consumer lookups

For a send to an unallocated name there is no server to reject an RPC.
The send must fail before the synchronous RPC checks run. After vector
decoding, the dispatcher checks both the dynamic name table and the fixed
task, thread and system send rights. A missing destination returns
`MACH_SEND_INVALID_DEST`. Existing dead names still follow the notification
path. A live endpoint can still report an unsupported operation. This does
not change port ownership, retry sends or manufacture replies.

The native and Shadow fixture in check I uses ordinary sends and the
single-vector form seen in a guest XPC notification. It checks a released
name, null, the dead sentinel and a live local queue. It also checks the
two-word HOST_SCHED_INFO and HOST_PREFERRED_USER_ARCH replies and short
buffers. The existing Darwin host primitive supplies the two values for
each flavor. The core checks counts, sizes and reply framing.

The per-process inspection report retains counts and the last destination,
message ID and options separately for missing destinations, unsupported
one-way sends and unsupported combined calls. A kind of -1 means there
was no dynamic table entry when the syscall recorded the error, which also
applies to fixed ports. The two extra selectors record an unsupported
host_info flavor or task_set_special_port selector when available. These
observations do not imply that all failures share the latest arguments.
The test's guest-only `--report` mode deliberately triggers a diagnostic
trap after the syscall ring has wrapped.

An empty IOKit match records up to eight distinct provider-class
names in a cyclic table. Only simple class identifiers are retained.
A more specific selector can miss even when a class exists. An evicted
class starts counting again on the next miss. No message body or property
value is copied. Fork and exec rebuild the process state.

Run `python3 -B tests/elf-runtime/darwin_vp_report.py clients` on stdin
containing the inspection reports of the three guest consumers, once per
process, from the same boot. It reports the expected class if a lookup
missed (exit 1) or insufficient evidence (exit 2). It cannot establish
successful service publication. Use the separate `services` stage to
check publication, then verify account operations and the GUI separately.
There is no emulated credential user client or key storage backend here.

## 19. VP records and Mach dependencies during boot

The supervisor opens a DarwinVPStore on the already open upper directory
when it configures a Darwin boot. It retains a borrowed descriptor for the
mount lifetime. The public v4 platform UUID from section 17 is still the
identity. The store never resolves a guest pathname. Separate KeyStore and
CredentialManager xattrs contain a 40-byte little-endian header (VPS1,
domain index, platform UUID, revision, byte length and reserved zero)
and up to 16 KiB of opaque bytes. An absent record has revision zero.
A write with no data is a tombstone. Cooperating writers use a fresh open
file description, flock and an expected revision to serialize replacement
of one attribute. A stale writer gets EAGAIN. There is no transaction
across the two domains. Boot rejects orphaned or malformed records and
leaves them in place.

The upper is untrusted. Its owner can remove, replay or change attributes,
including the UUID. A provider must seal and authenticate its own records,
bind them to the correct platform and domain, and address rollback. Only
initialization and validation are wired to boot. Read and commit are
exercised with synthetic fixtures. No Apple credential user client calls
these operations yet. This layer does not publish services or read host
credentials.

Mach behavior is independent of the provider lookup result.

* A task may set and retrieve its own guest debug control port (selector
  10). Retain a guest send right across replacement, fork and exec, and
  drop it on clear or teardown. The optional channel follows the task
  access channel in Darwin process snapshot version 3. Without it the
  writer still emits version 2.
* Host statistics calls 216 and 219 use bounded scratch storage for
  read-only host aggregates. The legacy flavors are load, VM and CPU.
  The wide form adds VM64 and EXTMOD64. Guest addresses and port names
  stay in core. Invalid flavors and short buffers return MIG errors.
* Host notification 217 uses two independent supervisor receive rights for
  calendar change and calendar set. The supervisor rearms before waking
  readers. Only SET cancels absolute realtime timerfds. One instance can
  hold 256 transient subscriptions, at most one per receive channel.
  The channel lock protects registration and batch removal. Send after
  unlocking so a receiver can rearm. The generation is part of the handle,
  so delivery to a destroyed channel cannot target its replacement.
  Duplicate or invalid requests with a valid receive right return a
  send-once notification. Receive status includes outstanding watches and
  queued send-once destinations. Subscriptions are not snapshotted.
  As with other urgent notifications, global queue exhaustion can drop
  delivery. Host kext requests (425) remain unsupported.

Check I covers store isolation, contention, malformed metadata during
boot, the native and Shadow Mach fixture, and a simulated calendar batch
with re-registration during delivery. The batch test substitutes the
channel transport and leaves the host clock untouched. Real clock changes,
snapshot restoration, the full check I and a post-login Finder session
have not been verified.

## 20. Authenticated VP records

For keyed storage, pass a dedicated descriptor numbered 3 or higher to
`boot-darwin --vp-key-fd FD`. The supervisor reads exactly 32 bytes and EOF
before starting workers. Close the write end of a pipe after writing. Keep a
separate random key for each VM outside the guest and its upper. Only the FD
number belongs in the command line. The supervisor closes the FD and clears
its key buffers at teardown. The shared instance identity retains the public
platform UUID.

VPS2 uses the bundled mbedTLS ChaCha20-Poly1305 implementation. The 40-byte
header from section 19 with VPS2 magic is associated data. Ciphertext of the
declared length is followed by a fresh random 12-byte nonce and a 16-byte
tag. This also covers tombstones. Open validates both slots. Read and commit
authenticate the current value before returning bytes or replacing it. Keyed
mode rejects VPS1. Without a key the supervisor still accepts opaque VPS1
records and rejects VPS2. There is no automatic migration. Empty slots carry
no key verifier. Deleting a slot or replaying an older valid attribute is
still possible without independent trusted state.

Check I exercises both slots with synthetic data, invalid input lengths,
wrong keys, header and payload changes, domain substitution, tombstones
and boot into an empty lower. Production boot only opens the store. This
implements storage for a future provider. The AppleKeyStore and
AppleCredentialManager user clients, provisioning, rollback protection and
post-login behavior remain unverified or unimplemented.

## 21. VP client evidence collected on macOS 26

The host's `/System/Library/Extensions` Info.plists give the following
publication chain. These are driver declarations, not proof that the VMIA
guest loaded the drivers or that a user client call would succeed.

| Bundle and personality | Declared provider | Declared user client or dependency |
| --- | --- | --- |
| AppleVirtualPlatform, AppleVirtualPlatformARMPE | IOPlatformExpertDevice, IONameMatch AppleVirtualPlatformARM | platform expert instance |
| AppleVPCredentialManager, AppleCredentialManager | IOResources | AppleCredentialManagerUserClient |
| AppleVPKeyStore, AppleKeyStore | IOResources, IOResourceMatch IOKit | AppleKeyStoreUserClient; bundle depends on AppleVirtualPlatform and AppleVPCredentialManager |

In the retained `vpbackend/two` guest sample, `vp-services` reports all
three instances absent. The matching `final.inspect` records
`IOKIT_NO_MATCH` for AppleKeyStore in applekeystored and keybagd and for
AppleCredentialManager in AppleCredentialManagerDaemon. The same sample
shows all three launch services running once. A running daemon therefore
does not establish that its driver service was published. The earlier
`mach46/one/clients.inspect` has the same three class misses; its
`MACH_SEND_UNSUPPORTED` counts are a separate failure category and do not
identify a KeyStore method call.

The macOS SDK's `AppleKeyStore.tbd` exports `_aks_get_lock_state`,
`_aks_verify_password`, `_aks_change_secret` and other `_aks_*` symbols.
The export list supplies names only: it does not give the `IOConnectCallMethod`
selector numbers, argument shapes, return values or the mapping from each
function to a user client. Do not reuse a selector map from a different OS
version as if it were the macOS 26 VP protocol.

[QEMU's vmapple AES device](https://github.com/qemu/qemu/blob/master/hw/vmapple/aes.c)
is a useful reference for the virtual hardware boundary. A
[Linux macOS guest setup](https://github.com/DenrianWeiss/w515y-vmapple-scripts)
reports that a missing QEMU crypto backend can leave its guest hanging in
AppleVPKeyStore before launchd. This is evidence for an AES device dependency,
not a user client ABI or a diagnosis of VMIA's current service misses.

The missing evidence for a provider implementation is a positive capture
from a same-version working VP guest: service publication, then for
applekeystored, keybagd and AppleCredentialManagerDaemon the service class,
`IOServiceOpen` type/status, `IOConnectCallMethod` selector, scalar counts,
structure byte counts and status. Capture account creation and successful
and failed login separately, with no password or message payload in the
report. Keep those results tied to the same boot and then verify gui/<uid>,
Finder and Dock. The directories checked on this host did not contain an
installed macOS reference VM, so this positive capture is still outstanding.

### Open-source implementations found

Two independently maintained UniXNU components implement the relevant IOKit
service and user-client shape. Their code is useful for the VMIA user-space
provider, but their supported operations are deliberately narrower than the
Apple VP drivers and the versions do not match this macOS 26 guest.

| Project | Implemented boundary | Evidence and limit |
| --- | --- | --- |
| [AppleKeyStoreState](https://github.com/UniXNU/AppleKeyStoreState/blob/main/NativeKeyStoreEvents.cpp) | Registers AppleKeyStore and AppleKeyStoreUserClient; handles open, lock/device state, system bag, key wrap/unwrap and bookkeeping selectors | Its source says the selector set was established for iOS 16.7. Per-user keybags and passcode operations remain unsupported. The software wrapping key derives from a board identity. |
| [MinimalAppleACM](https://github.com/TongHuaQWQ/MinimalAppleACM) | Registers AppleCredentialManager and AppleCredentialManagerUserClient; selector 0 carries an 8-byte command header and variable-size data, selectors 1 and 2 return scalars | Its [ABI header](https://github.com/TongHuaQWQ/MinimalAppleACM/blob/main/MinimalAppleACMAbi.h) identifies macOS 27.3 build 26C5035r. It implements a subset for LocalAuthentication and leaves actual password verification to authd/opendirectoryd. |

Both projects include host-only tests. At the reviewed revisions
`309cf58559f4` (AppleKeyStoreState) and `2f85f24baa59`
(MinimalAppleACM), `python3 test_closed_boundary.py` and the documented
`minimal_acm_host_test` compile/run both passed locally. Those tests validate
their own state machines and dispatch, not compatibility with VMIA's macOS 26
guest. Compare actual guest call shapes before copying selector behavior.

## 22. VMIA VP service discovery and first client calls

The static IOKit registry now has AppleKeyStore and AppleCredentialManager
under IOResources with their macOS 26 bundle and user-client classes. Their
`IOServiceOpen` connections pass through the existing sandbox class checks.
The registry entry and iterator masks expand to 64 bits. Darwin process
snapshot section version 4 stores the full masks and the current IOKit object
tags; restore still maps versions 1-3's former client tags to their current
values. Restore from a historical Darwin snapshot was not exercised in this
run. No platform-expert personality or kernel driver has been loaded.

The client dispatcher accepts only calls observed in an isolated full guest
or identified by a matching open-source ABI header. It rejects every other
method as unsupported and records the last 16 calls per class in sequence,
with selector, argument counts, buffer sizes, the ACM command byte and
KeyStore's first scalar for inspection. No message payload or password is
recorded.

| Guest consumer | Observed request | Implemented response |
| --- | --- | --- |
| keybagd | AppleKeyStore selector 0, no arguments | Empty open handshake |
| keybagd | AppleKeyStore selector 7, input handle -3, one scalar output | Lock-state scalar 4 (unlocked since boot) |
| AppleCredentialManagerDaemon | AppleCredentialManager selector 0, 9-byte `DRCS` command 0x16, one-byte output | Zero feature byte |

The last two responses follow the limited operation in AppleKeyStoreState
and MinimalAppleACM respectively. VMIA's fixture checks matching, opening,
the handshake, state query and feature probe. A full-system run confirmed
the three requests above returned success and both daemons stayed running
through the sampled boot interval. It did not establish user provisioning,
successful login, a GUI domain or Finder. The existing VPS2 store is still
not connected to either user client.

On an account-bearing copy of the upper, the full guest reached the Desktop
Test password screen. The 30-second `darwin_desktop.py login` check passed for
vmtestui (504:20), with stable WindowServer, opendirectoryd, loginwindow,
SecurityAgent and mds PIDs. A disposable account created by `sysadminctl`
then returned `eDSAuthMethodNotSupported` for both its correct and an
incorrect password through `dscl . -authonly`. In the subsequent
opendirectoryd inspection, AppleKeyStore decimal selector 76 was the last
unsupported call (three scalar inputs, 4096-byte output capacity). This
does not establish that the call caused the directory error. The public
iOS 16.7 selector map groups 74-79 with FileVault, but is insufficient to
implement macOS 26 selector 76. Keep it unsupported until the operation and
response are identified. No password was recorded in the inspection report.

The new `--vp-clients` fixture passed under Shadow. Check I reached the
pre-existing guarded SQLite test, then failed because `--root /:ro` made its
mounted database directory read-only; the same test passed with `--root /`.
The remainder of check I was not run in this pass.

## 23. Authentication call order

After pulling `main` (already current at `a35030e9`), an isolated account
upper was rebooted with a 16-entry per-class VP call history. Before the
first authentication request, `opendirectoryd` had made no KeyStore client
calls. `dscl . -authonly vpiaprobe` with an incorrect password returned
`eDSAuthMethodNotSupported` and left this ordered sequence:

| Sequence | Selector | Shape | Result |
| --- | --- | --- | --- |
| 1 | 0 | no arguments | success |
| 2 | 78 | one scalar `2`, four input bytes, one scalar output | unsupported |
| 3 | 78 | one scalar `1`, four input bytes, one scalar output | unsupported |

An authentication attempt for a nonexistent account returned `eDSAuthFailed`
without adding KeyStore calls. A second incorrect password for `vpiaprobe`
again returned `eDSAuthMethodNotSupported`, also without adding calls. Thus
selector 78 occurs during the first request's initialization but is not
repeated for each failed authentication. The public iOS 16.7 selector map
places 78 among FileVault operations; it does not specify the macOS 26
operation or justify a fabricated success response. The previous run's
selector 76 was not reproduced in this `dscl` path.

In this boot, `sysadminctl -addUser` did not return within 120 seconds and
was still blocked in a Mach receive when inspected. This is a separate
account-provisioning issue; the `dscl` attempts used an existing account.
The call-history build and `--vp-clients` Shadow fixture passed. The
historical-snapshot restore path and successful GUI login remain untested.

## 24. Local password hash isolation test

The original account upper had five local users with UID >= 500. All five
plists had a `ShadowHash` authentication authority but lacked
`ShadowHashData`; the disposable clone inherited this state. Their `passwd`
values were the normal `********` placeholder. That is an incomplete local
password record. For this test
only, a stopped disposable clone's `vpiaprobe` plist was given a nested
binary `ShadowHashData` plist containing a random salt and a
`SALTED-SHA512-PBKDF2` derived key, following the [vz-macos implementation](https://github.com/tmc/vz-macos/blob/main/password.go).
The original upper was not modified, and the test password was kept in a
local mode-0600 file outside the repository.

After reboot, `dscl . -authonly vpiaprobe` returned 0 for that password,
`eDSAuthFailed` for a wrong password, and `eDSAuthFailed` for a nonexistent
account. Before the hash was added, the existing account returned
`eDSAuthMethodNotSupported`. `tests/elf-runtime/darwin_auth.py` repeats
these three live-guest assertions without printing the password; it passed
against the disposable clone. This isolates the observed directory error to
an incomplete account record, independent of selector 78's unsupported
response.

On a different existing account in the same disposable boot, root's
`dscl . -passwd /Users/vmiatmp` returned `eDSOperationFailed` and still did
not write `ShadowHashData`. The `opendirectoryd` VP call history added
AppleKeyStore selector 84 (four scalars in, 4096-byte output capacity) and
then selector 76 (three scalars in, 4096-byte output capacity); both returned
unsupported. Unlike selector 78's first-use queries, these occurred on the
password-setting path. Their exact macOS 26 operations and response formats
remain unknown. A `sysadminctl -addUser` attempt in the preceding boot also
timed out before creating its account record. GUI login and Finder remain
unverified.

The hash-bearing clone was then left booting for about 12 minutes. Its
WindowServer, loginwindow and opendirectoryd stayed alive, but the captured
1280x720 frame remained entirely black and SecurityAgent was not launched.
The waitgraph showed a loginwindow thread waiting synchronously on `lsd`,
while loginwindow's main thread waited on CoreServicesInternal's file-cache
lock. `lsd` had 64 workqueue workers and a running main loop. The boot was
stopped deliberately. Password validation is now separately proven; this
boot did not reach a graphical password prompt or Finder. The next diagnosis
is the LaunchServices/file-cache wait and its effect on loginwindow startup.

## 25. Unfair-lock owner identity and LaunchServices backlog

After the cooperative workqueue update, a fresh full boot still reached a
black 1280x720 frame. A loginwindow XPC reply waited on `lsd`; its local
file-cache lock was owned by its own XPC-waiting thread. Launchd's
`com.apple.lsd.mapdb` receive carrier accumulated messages while `lsd`
initialized. A separate `lsd` database-lock wait had lock word `0x10a`.

The owner of that word is `0x10b`, the process's reserved initial-thread
port. The initial thread was alive in the `lsd` main run loop. VMIA creates
that port object lazily, so a lookup in the port table alone incorrectly
labels the live owner as dead. An initial attempt to return `EOWNERDEAD`
for every absent port caused `configd` to crash repeatedly during a
`dispatch_once` wait: its lock word `0x109` also named initial-thread port
`0x10b`. The final check recognizes a live initial thread and reconstructs
port names with the low two bits set, as [XNU's ulock header](https://github.com/apple-oss-distributions/xnu/blob/main/bsd/sys/ulock.h)
specifies. Waiters recheck after one-second intervals to detect an owner
that exits after they start waiting.

`tests/elf-runtime/darwin_ulock_dead_owner.py` compares three cases against
native macOS: an already exited owner, a live pthread owner, and a live
initial-thread owner. All three passed under the Shadow engine. In a new
full-system boot, `configd` stayed running after its first launch; `lsd`
and WindowServer also ran, and the password authentication regression
passed. `lsd` initialized its `com.apple.lsd.mapdb` endpoint. After about
seven minutes, the 1280x720 frame showed the graphical password prompt.
The test selected the `vpiaprobe` account through keyboard navigation and
submitted the password stored outside the repository. Loginwindow created
`user/507` and `gui/507`, then the frame showed a loading spinner. Finder
remained `not running` with `runs = 0` when the test ended. The observed
post-login chain included `UserAccountUpdater` waiting on a `pboard` worker;
that worker was blocked in a synchronous BiomeFoundation XPC call while
Mach events remained pending on its workloop. `BiomeAgent` was restarting
with exit code 133. The reserved-port correction removes a false crash and
allows the graphical login prompt, but the desktop and Finder are not yet
verified.

## 26. 文件能力（`security.capability`）

Linux 给程序特权的第二条路是文件能力：可执行文件的 `security.capability` 扩展属性
（`struct vfs_cap_data`，小端）。ReDroid 10 的镜像靠它：`/system/bin/surfaceflinger` 以 system 用户运行，
由文件能力得到 `CAP_SYS_NICE`；`run-as` 和 `simpleperf_app_runner` 得到 `CAP_SETUID|CAP_SETGID`。
此前 vmia 的 `execve` 把每个文件都当作没有文件能力。现在 core/ 一次实现 Linux 的语义，每个宿主都一样。

### 26.1 属性的格式（`core/task/cred.h`）

| 版本 | 大小 | 内容 |
| --- | --- | --- |
| `VFS_CAP_REVISION_1` (0x01000000) | 12 | magic、permitted 低 32 位、inheritable 低 32 位 |
| `VFS_CAP_REVISION_2` (0x02000000) | 20 | magic、两组 {permitted, inheritable}（低字、高字） |
| `VFS_CAP_REVISION_3` (0x03000000) | 24 | 同 2，后跟 `rootid`：这组能力属于哪个用户命名空间的 root |

magic 的最低位 `VFS_CAP_FLAGS_EFFECTIVE` 是文件的 effective 位。`kernel_file_caps_decode` 按
`get_vfs_caps_from_disk` 读：版本未知或大小与版本不符是 `-EINVAL`，两组集合只留 Linux 有的位。
`kernel_file_caps_settable` 是 `cap_convert_nscap` 的 `validheader`：`setxattr` 只收 20 字节的版本 2
和 24 字节的版本 3（版本 1 读得出、写不进，同 Linux）。

### 26.2 `execve`（`kernel_cred_exec`，`cap_bprm_creds_from_file`）

`core/task/sys_exec.c` 在找到最终的 ELF 文件（脚本已换成解释器）之后、不可回头点之前读它的
`security.capability`（`exec_caps`），并把能用的结果放进 `KernelExec.caps`；不可回头之后
`exec_credentials` 交给 `kernel_cred_on_exec`。算法逐条照 `security/commoncap.c`：

- 读的条件同 `get_file_caps`：`mnt_may_suid`。vmia 的 `mnt_may_suid` 是 `--allow-setuid` 且挂载不是
  `nosuid`（第 6 节：不加 `--allow-setuid` 时 vmia 像整个实例都在 `nosuid` 挂载上；Linux 的 `nosuid`
  同时管 set-ID 位和文件能力，所以文件能力跟着同一个开关）。不满足时根本不读，属性坏了也不影响 `execve`。
- `rootid` 必须是调用者用户命名空间或某个祖先命名空间的 root（`rootid_owns_currentns`,
  `kernel_userns_root_owns`），否则当作没有（`-ENODATA`）。版本 1、2 的 rootid 是 0。
- `pP' = (X & fP) | (pI & fI)`；文件的 effective 位要求的 fP 有被边界集拦下的，`execve` 失败 `EPERM`
  （`bprm_caps_from_vfs_caps`；在 `kernel_cred_exec_check` 里、不可回头之前判）。属性读得出但格式不对，
  `execve` 失败 `EINVAL`，同 Linux。
- `handle_privileged_root`：real 或 effective uid 是 root 时 `pP'` 是 bounding|inheritable，effective uid
  是 root 时 effective 位为真；例外是带文件能力的 set-user-ID-root 程序被非 root 运行，只拿文件能力给的。
- `no_new_privs`：有所得（ids 变了或 `pP'` 不是旧 `pP` 的子集）时 euid/egid 退回 real，`pP' &= pP`。
  被跟踪（ptrace）时 Linux 的同样降级没有实现，set-ID 也没有（90-known-defects.md）。
- 有文件能力或 ids 变了时 ambient 清空；`pP' |= pA'`；`pE' = fE ? pP' : pA'`。
- `AT_SECURE`：ids 变了、euid/egid 不等于旧的 real，或者非 root 的 real uid 且（effective 位为真或
  `pP'` 超出 `pA'`）。

/proc 的 `CapPrm`、`CapEff` 和 `AT_SECURE` 就是这些值。

### 26.3 `setxattr`、`getxattr`、`removexattr`（`core/fd/sys_file.c` 的 `sys_xattr`）

名字是 `security.capability` 时，core/ 在文件系统之前做 Linux commoncap 做的事
（`core/task/sys_cred.h`），文件系统只存值：

- 写：值不是 20 字节版本 2 或 24 字节版本 3 是 `EINVAL`；没有 `CAP_SETFCAP`（调用者命名空间里的
  effective 能力，且文件的 owner、group 在那里有映射，`capable_wrt_inode_uidgid`）是 `EPERM`，文件属主
  也一样。初始命名空间里写版本 2 原样存；其余一律存成版本 3，rootid 换成规范 uid
  （`cap_convert_nscap`）。rootid 没有映射是 `EINVAL`。
- 删：同样要 `CAP_SETFCAP`。
- 读：不要特权（VFS 对 `security.*` 不查文件权限）。存的值按读者改写（`cap_inode_getsecurity`）：rootid
  在读者命名空间里映射到非 0 的 uid 时给版本 3 和那个 uid，属于读者的 root 时给版本 2，否则
  `EOVERFLOW`；版本 1 是 `EINVAL`。所以读出的大小可能与存的不同：core/ 读进自己的缓冲再按调用者的
  大小给（大小 0 是查询，不够是 `ERANGE`）。

### 26.4 写入、截断、chown 去掉特权（`file_remove_privs`）

Linux 在改文件内容之前（`write`、`pwrite`、`truncate`、`ftruncate`、`O_TRUNC` 打开已有的文件）调
`file_remove_privs`：没有 `CAP_FSETID` 的写者去掉 set-user-ID 位，以及带组执行位时的 set-group-ID 位
（`should_remove_suid`）；`security.capability` 不论谁写（root 也一样）都去掉
（`security_inode_killpriv`）。`chown`（非目录）也去掉它（`ATTR_KILL_PRIV`）。vmia 此前两样都没做：
chown 已经清 set-ID 位（`kernel_cred_may_chown`），写入什么都不清。

现在 `remove_privileges`（`core/fd/sys_file.c`）用文件系统自己的原语（打开文件的 `stat`、`chmod`、
`xattr`）做这两件事，不再查写者的权限；只对能写的描述（不是 `O_RDONLY`、`O_PATH`）、普通文件。
Linux 用 inode 的 `S_NOSEC` 记住"已经没有可去的了"；vmia 每个打开的文件描述只在第一次非空写时查一次
（`guest_file_privileges_removed`），省去每次写的 stat 和属性读（宿主文件上是系统调用，受困的 worker
是经纪进程的往返）。`ftruncate`、`truncate`、`O_TRUNC` 每次都查。`fchown`、`chown`、`lchown` 之后删
`security.capability`；FUSE 的守护进程自己决定。经 `mmap` 的写入、`copy_file_range`/`sendfile` 的目标
不去特权（Linux 前者在缺页时、后者在 `file_modified` 里做）。

### 26.5 存放：各文件系统

| 文件系统 | 存在哪 |
| --- | --- |
| tmpfs | 节点的属性表，名字 `security.capability`（此前只收 `user.*`、`trusted.*`、`security.selinux`）；VFS 对 `security.*` 不查节点权限，tmpfs 也不查；快照带着属性 |
| 宿主目录（Linux、macOS，`host/posix/host_file.c` 的 `host_xattr_at`） | vmia 的记录 `user.vmia.capability`，规则见下 |
| overlayfs | 文件所在的层；向上复制（copy-up）把下层的 `security.capability` 复制到上层（`copy_file_caps`），chmod 一个下层程序不丢它的能力；以截断方式的复制不复制（写入马上会去掉）。其余属性仍不随复制上来（90-known-defects.md） |
| rootfs 包（ELFROOT3，imagefs） | 不带扩展属性：包里的文件没有文件能力；`--upper` 之上设的在上层 |
| Windows 宿主目录 | 没有来宾扩展属性（EA 只存 `VMIA.OWNER`）：`setxattr` 是 `EOPNOTSUPP`，文件没有文件能力 |
| FUSE | 守护进程的 |

**宿主目录的规则。** 来宾的 `security.capability` 永远不写进宿主文件自己的 `security.capability`，而写进
vmia 的记录 `user.vmia.capability`（`HOST_FILE_CAPS_XATTR`，在 vmia 的隐藏前缀 `user.vmia.` 之下，
来宾看不见、不能直接改）：

1. 有记录时，记录就是来宾看到的值；空记录表示"没有"。
2. 没有记录时，宿主文件自己的 `security.capability` 是来宾看到的值（只读）：`--root /` 下宿主给
   `/usr/bin/ping` 的 `cap_net_raw+ep`，来宾照样看到、用 `--allow-setuid` 执行时照样得到——在来宾里。
3. 写一律写记录（`XATTR_CREATE`、`XATTR_REPLACE` 按来宾看到的值判断）。删：宿主文件有自己的属性时把记录
   写成空的（遮住宿主的），否则删记录。
4. 列表：有记录时把它列成 `security.capability`（空记录不列），并隐去宿主自己的那一项；没有记录时列宿主的。

为什么不在宿主允许时（以 root 运行 vmia）直接写宿主的属性：那样来宾给的能力就成了宿主给宿主程序的
能力，和第 4 节"宿主文件从不带来宾给的 set-ID 位"是同一个问题；来宾的特权只在来宾里。代价是宿主工具
（`getcap`）看不到来宾设的能力，宿主上直接执行那个文件也得不到——这正是要的。宿主内核在写入时
去掉宿主自己的属性（它自己的 killpriv），来宾的去特权去掉记录，两边一致。

记录是 `user.*` 属性，和属主记录一样要宿主用户对文件有写权限（读要读权限）：宿主用户拥有文件而缺这一位时
借用一下属主的位（`lend_permission`）。受困的 worker 经经纪进程（`host/linux/broker.c` 的 `BIO_XATTR`）
做属性调用，经纪进程照旧拒绝 `user.vmia.*` 名字：来宾的名字是 `security.capability`，映射发生在两边共用的
`host_xattr_at` 里，所以受困与否行为相同（`shadow-cred-fcaps-uncaged`）。macOS 用同一份代码（编译过，
没有运行）。

`tests/android/unpack_layer.py` 把层的 tar 头 `SCHILY.xattr.security.capability` 写成这个记录，`cp -a`
（`run_redroid_shadow.sh` 复制分区时）保留它。

### 26.6 `nosuid` 找到 tmpfs 和 overlay

`kernel_files_mount_flags` 原先只问挂载的 `owns`，tmpfs、overlay 没有，所以它们的 `nosuid`（来宾自己
`mount -o nosuid` 的 tmpfs）从未到达 `execve`。现在找不到时用 `kernel_files_describe_file_mount` 的挂载：
set-ID 位和文件能力在 `nosuid` 的 tmpfs 上都不算。

### 26.7 检查

- `tests/core/test_cred.c` `test_file_caps`：三个版本的编码、解码和 `settable`；`execve` 的算术：不开
  `--allow-setuid`、`nosuid` 时忽略，fP 与边界集、fI 与 pI、effective 位、ambient 清空、边界集拦下时
  `EPERM` 且凭据不变、`no_new_privs`、root、带文件能力的 set-user-ID-root。
- `tests/linux/cred.c fcaps DIR HONORED MOUNT`（`run.sh` 的 `shadow-cred-fcaps-*`）：先以 root 在本机跑
  （宿主目录、tmpfs、`nosuid` 的 tmpfs），作为基准；再在 vmia 里跑：宿主目录加/不加 `--allow-setuid`、
  不受困、来宾 tmpfs、来宾 `nosuid` tmpfs。内容：`setxattr` 收什么、拒什么（3 字节、版本 1、24 字节的
  版本 2、版本 4 都是 `EINVAL`），版本 3 的 rootid（0 读回版本 2；1000 读回原样且不给 uid 2000 任何能力），
  uid 2000 执行时的 `CapPrm`、`CapEff`、`AT_SECURE`（有/无 effective 位、`no_new_privs`、边界集去掉
  `CAP_SYS_NICE` 时 `EPERM`），没有 `CAP_SETFCAP` 的 `setxattr`/`removexattr` 是 `EPERM`（属主也是），
  读不变、写（属主的和 root 的）、`ftruncate`、`O_TRUNC`、chown 去掉，没有 `CAP_FSETID` 的写去掉
  set-user-ID 位而 root 的写不去。最后 `shadow-cred-fcaps-host-record` 在宿主上查：来宾设的能力在
  `user.vmia.capability`，宿主的 `security.capability` 没有。
- 已有的 `shadow-cred-xattr*`（以 root 时的 `security.capability` 读写删，与本机输出比较）不变地通过。

### 26.8 ReDroid

用新的 `unpack_layer.py` 解开的根、`--allow-setuid` 启动（`run_redroid_shadow.sh` 现在默认带它，
`VMIA_ANDROID_ALLOW_SETUID=0` 不带）：`sys.boot_completed=1`，`/proc/$(pidof surfaceflinger)/status` 是
`Uid 1000`、`CapPrm`/`CapEff` `0000000000800000`（`CAP_SYS_NICE`）；旧的构建同一个根是 0。默认带
`--allow-setuid` 的理由：这个镜像是给会认 set-ID 位和文件能力的内核做的（还有 `/system/xbin/su` 4750），
来宾的 init 本来就是 root，在来宾里认这些位不给来宾任何它的 root 没有的东西，也不给宿主任何东西。

surfaceflinger 不再报 SCHED_FIFO 失败这一点没法用 logcat 比较：vmia 的 `sched_setscheduler`
（`core/syscall.c`）对任何请求都返回 0、不查 `CAP_SYS_NICE`、仍是 `SCHED_OTHER`，所以旧构建也从未记过
"Couldn't set SCHED_FIFO"；新旧两次启动的 logcat 在调度、能力相关的行上没有差别。`CAP_SYS_NICE` 现在
实际起作用的地方是 `setpriority` 降 nice 和改别人的 CPU 亲和（`core/instance/process_table.c`）。

## 27. 附属组到 Linux 的上限（`NGROUPS_MAX` = 65536）

以前凭据里固定 32 个附属组（`groups[32]`），`setgroups` 多于 32 个就 `EINVAL`。Linux 的上限是 65536；
Android 的 zygote 给应用进程的组不多，但 `setgroups` 的语义、`getgroups`、`/proc/PID/status` 的
`Groups:` 应当和 Linux 一样。

### 27.1 存放：凭据里放少的，多的放进实例的列表（`core/task/group_lists.h`）

凭据是值（第 1 节），而且在进程表里，每个线程一份，表在所有宿主进程共享的内存里。65536 个组是
256 KiB，不能内联进每个线程的凭据。办法同 Linux 的 `struct group_info`：一份不可变、有引用计数的列表。

- 不多于 32 个（`KERNEL_CRED_GROUPS_INLINE`）：照旧放在凭据的 `groups` 里，`group_list` 为 0。常见的
  情况一点不变，也不依赖进程表（没有表的宿主照旧）。
- 多于 32 个：放进实例的列表（`KernelGroupLists`，进程表 `KernelPidTable.group_lists`，和用户命名
  空间一样受表锁保护）。凭据只记 `ngroups` 和列表的句柄 `group_list`（描述符下标 + 1），`groups` 全 0。
  `KernelGroupLists` 是 1024 个描述符（组数、在 `words` 里的起点、引用数、按起点排好的下一个）和
  1M 个字（4 MiB，十六份 65536 个组）；零即空，页在用到时才提交（`HOST_GROUP_LISTS`、`HOST_GROUP_WORDS`
  由宿主定）。分配是按起点顺序找第一个够大的空隙；内容相同的列表共用一份（`setgroups` 同一组时再加
  一个引用）。没有描述符或没有空间是 `ENOMEM`，如 Linux 的 `groups_alloc` 失败。
- 列表不可变，所以一个线程不加锁地读自己的列表：它自己的进程表记录持有引用，没有别的东西会改那些字。
  `kernel_cred_groups` 给出组和个数，供 `in_group_p`（二分查找，组已排序，如 Linux 的 `groups_search`）
  和 `getgroups`；它要找到实例的列表，每个宿主进程挂上实例的内存时设一次
  （`kernel_cred_group_lists_attach`，`instance_local.c`）。别的线程的组由 `kernel_ptable_cred_groups`
  在表锁下复制（`/proc/PID/status`）。

### 27.2 引用：记录持有

引用的主人是进程表的记录，规则和用户命名空间的引用一样：

- `setgroups` 多于 32 个：`kernel_ptable_group_list_add` 做出（或找到）列表，带一个调用者的引用；
  `kernel_cred_set_group_list` 算出新凭据；`kernel_cred_commit` 让线程的记录持有它
  （`kernel_ptable_set_cred`：句柄变了就给新的加、给旧的减）；然后放掉调用者自己的那个引用。没有记录
  的线程（没有表的宿主，或还没有 tid）多于 32 个是 `ENOMEM`。
- `fork`/`clone` 的新记录复制创建者的凭据并加一个引用（`add_process`、`add_thread`）。`add_thread`
  以前复制的是进程首线程的凭据，而新线程的 `KernelTask` 复制的是创建它的线程的：两者不同时任务的副本
  会指向一个没有记录持有的列表。现在都是创建线程的（Linux 的 `copy_creds`）。
- 记录释放时减（`release`）；非首线程 `execve` 时，首线程记录放掉自己的列表、接过这个线程的
  （`kernel_ptable_exec`，同命名空间的引用一起移过去）。
- 句柄不可信：`kernel_group_lists_get` 检查下标、组数和范围，对不上就当没有组，所以一份过期的副本
  最坏是读到错的组，不会越界。

### 27.3 系统调用和 `/proc`

- `setgroups`：`size` 大于 65536 或为负是 `EINVAL`（在查 `CAP_SETGID` 之前，如 Linux）；用 `malloc`
  拷入，映射到规范 id，排序（`groups_sort`）。`getgroups`：`size` 小于组数是 `EINVAL`；按 256 个一块
  映射回来宾的 id 再拷出。IA-32 的 `setgroups32`/`getgroups32`（206/205）是同一个处理函数；16 位的
  `setgroups`/`getgroups`（81/80）vmia 的 IA-32 表里本来就没有（所有 16 位 uid 调用都没有）。
- `/proc/PID/status` 的 `Groups:` 每个组后面一个空格，没有组时也是一个空格（`"Groups:\t \n"`，
  Linux 的 `seq_putc(m, ' ')`）；以前没有组时少了这个空格。

### 27.4 快照

格式不变（第 8 节）：本来就是 `ngroups` 后跟每个组。读入时多于 32 个的做成恢复方实例的列表，记录持有；
超过 65536 或比剩下的字节多是 `EINVAL`。旧的构建读到多于 32 个会拒绝。

### 27.5 检查

- `tests/core/test_cred.c` `test_group_lists`：排序、共享同样的列表、二分查找的 `in_group`、按组读文件
  的权限、空隙的再利用、放完后列表为空、`ENOMEM`、`EPERM`。
- `tests/core/test_snapshot_process_table.c` `check_group_lists`：记录持有、fork 和线程各加一个、
  `execve` 移给首线程、`setgroups` 回到 0 放掉、快照写出 1000 个组、读回成恢复方的列表。
- `tests/linux/groups.c`（`run.sh` 的 `shadow-cred-groups-native`、`shadow-cred-groups`）：先以 root
  在本机跑，再在 vmia 里：1000 和 65536 个组由 `getgroups`、`/proc/self/status`、一个线程、一个 fork 的
  子进程、一个 `execve` 的程序读回（排好序）；`getgroups(4)` 是 `EINVAL`；uid 1000 凭第 65536 个组读一个
  0040 的文件，没有的组读不了；65537 和 -1 是 `EINVAL` 且原来的组不变；回到 3 个、0 个。旧构建在
  `setgroups(1000)` 就 `EINVAL`。

### 27.6 没做的、没跑的

- 没有表的宿主（macOS 的工作进程、Windows ARM64）多于 32 个组是 `ENOMEM`：没有记录能持有列表。
- 一个进程的 `KernelTask` 副本和它的记录一致是前提；Darwin 来宾的线程凭据（`darwin.thread_cred`）是
  另一份副本，只会放不多于 16 个组，但若是从一份多于 32 个组的凭据复制来的，那份列表由记录持有，
  记录换了列表后副本会读到空（不会越界）。
- macOS、Windows 的工作进程只编译过。

## 28. `/proc` 的挂载选项 `hidepid=` 和 `gid=`

Android 的 init 以 `hidepid=2,gid=3009`（`AID_READPROC`）挂 `/proc`，之后也会重新挂载。以前 vmia 的
`mount(2)` 不认 `proc` 类型（`ENODEV`），也不认非绑定挂载的 `MS_REMOUNT`（`EINVAL`）。

### 28.1 语义（Linux 5.8 以后，`fs/proc/base.c`、`fs/proc/root.c`）

- `hidepid=`：0/`off`、1/`noaccess`、2/`invisible`、4/`ptraceable`；别的数或名字是 `EINVAL`。
  `gid=N`：调用者用户命名空间的 id。别的选项（`subset=pid` 也在内，没做）是 `EINVAL`。
  重新挂载只改给出的选项。
- `has_pid_permissions`：自己的进程总是看得到；`ptraceable` 只看 ptrace 的读检查
  （`PTRACE_MODE_READ_FSCREDS`）；否则 hidepid 低于所需的最低档就放行，`gid=` 组（没给时是 0，root 的组）
  的成员放行，再看 ptrace 的读检查。
- `noaccess`：`/proc/PID` 在、能 `stat`、列得出，打开它和它下面的东西是 `EPERM`。`invisible`：
  `stat`、打开都是 `ENOENT`，也不列出。`ptraceable`：查不到（`ENOENT`），不列出。
- `/proc/mounts` 在挂载标志后加 `,gid=N`（N 不是 0 时）再加 `,hidepid=名字`（不是 off 时），
  `mountinfo` 加在超级块选项 `rw` 后，如 Linux 的 `proc_show_options`。

### 28.2 实现（`core/fs/proc_mount.c`）

- 选项是一个 64 位的字：低字节 hidepid，`KERNEL_PROC_GID` 位，高 32 位 gid（规范 id）。
- 每个进程有自己的 procfs（`KernelProcFs`，显示这个进程看到的实例）。进程起来时就有的 `/proc` 没有挂载
  记录：它的选项是实例的（`KernelInstanceShared.proc_options`，`Instance.proc_options`），所以
  `mount -o remount,hidepid=2 /proc` 对实例的每个进程生效，如 Linux 里所有用这个超级块的挂载。它的
  挂载标志是固定的，重新挂载给的标志不改它们。
- `mount -t proc`（`kernel_proc_fs_type`，注册后也出现在 `/proc/filesystems`）：选项放在挂载记录里
  （`KernelMountRecord.options` 的头 8 字节）。每个进程挂上这个记录时得到一个视图（一个 `KernelProcFs`，
  `process` 指向这个进程自己的 procfs，`mount_options` 是记录的选项）；procfs 的每个入口先换成进程自己
  的 procfs（`kernel_procfs_process`），选项从视图取（`kernel_procfs_options`）。重新挂载改记录的选项和
  标志（`kernel_mount_space_remount`，同绑定挂载的重新挂载，代数加一），各进程下次同步挂载表时由类型的
  `reconfigure` 更新视图。
- 检查在 `process_target`（`/proc/PID` 和下面的路径，`stat` 用 `getattr`，`O_PATH` 打开同 `stat`）、
  经由打开的 fdinfo 目录的路径（`hidepid_of`）和根目录的列表（`root_entries`）。`/proc/PID` 看进程
  （首线程）的凭据，`/proc/TID` 看那个线程的；ptrace 的读检查是 `kernel_ptrace_may_attach` 的
  `KERNEL_PTRACE_FSCREDS`，和 `/proc/PID/fd` 的检查一样。
- `MS_REMOUNT`（不带 `MS_BIND`）只对 procfs 的挂载根做；别的类型照旧 `EINVAL`。要 `CAP_SYS_ADMIN`。

### 28.3 检查

`tests/linux/procmount.c`（`run.sh` 的 `shadow-cred-procmount-native`、`shadow-cred-procmount`、
`shadow-cred-procmount-builtin`）：`mount DIR` 先以 root 在本机跑（自己的挂载命名空间，`/` 设为私有），
再在 vmia 里：`hidepid=2,gid=3009` 挂上，再依次重新挂载成 `hidepid=1`、`off`、`ptraceable,gid=0`；
每一步查 `/proc/self/mounts` 和 `mountinfo` 的选项，并让 uid 1000 的进程看 root 的进程、一个同 uid 的
（可 dump 的）进程和它自己（`stat`、打开目录、打开 `status`、是否列出），带和不带 3009（`ptraceable` 时
带 0）组；错的选项是 `EINVAL` 且不改原来的；最后卸载。`builtin` 对进程起来就有的 `/proc` 做同样的事，
只在 vmia 里跑：在本机会改宿主的 `/proc`。旧构建：`mount -t proc` 是 `ENODEV`，重新挂载 `EINVAL`。

### 28.4 没做的、没跑的

- `subset=pid` 不认（`EINVAL`）。
- 选项在挂载记录里，而记录每个挂载命名空间一份：在一个命名空间里重新挂载一个 `mount -t proc` 的挂载，
  不会改到另一个命名空间里复制来的那份（Linux 里它们共用超级块）。进程起来就有的 `/proc` 没有这个问题。
- 进程起来就有的 `/proc` 的选项不进快照：恢复后是 `hidepid=0`。有 `mount -t proc` 挂载时快照本来就拒绝
  （运行时挂载）。
- 经由视图打开的文件算进程自己的 procfs 的：`/proc/self/fd/N` 读出的是 `/proc/...` 而不是视图的挂载点。
- macOS、Windows 的工作进程只编译过；macOS 的工作进程没有挂载命名空间，`mount -t proc` 在那里没跑过。
