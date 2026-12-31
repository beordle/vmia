#include "personality/darwin/program.h"
#include "personality/darwin/shared.h"
#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/fs/kernfs.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/event/wake.h"
#include "core/linux_errno.h"
#include "personality/darwin/state.h"
#include "core/task/task.h"
#include "abi/darwin/codesign.h"
#include "abi/darwin/macho.h"
#include "abi/guest_abi.h"

#include <stdlib.h>
#include <string.h>

// Provide SSL_CERT_FILE for Darwin guests when the caller did not configure
// custom roots and the guest VFS contains a standard CA bundle. This lets
// non-Security.framework TLS stacks (e.g. rustls-native-certs, OpenSSL, Go)
// verify HTTPS peers while legacy com.apple.SecurityServer is isolated,
// without depending on the host OS.
static void darwin_ensure_default_ca_env(KernelFiles *files, KernelExec *exec) {
    if (!files || !exec) return;
    for (size_t i = 0; i < exec->envc; ++i) {
        if (!exec->envp[i]) continue;
        if (!strncmp(exec->envp[i], "SSL_CERT_FILE=", 14) ||
            !strncmp(exec->envp[i], "SSL_CERT_DIR=", 13))
            return;
    }
    static const char *const kBundles[] = {
        "/etc/ssl/cert.pem",
        "/etc/ssl/certs/ca-certificates.crt",
    };
    const char *found = NULL;
    for (size_t i = 0; i < sizeof(kBundles) / sizeof(kBundles[0]); ++i) {
        KernelPath kp;
        if (kernel_path_resolve(files, KERNEL_AT_FDCWD, kBundles[i], KERNEL_PATH_FOLLOW, &kp))
            continue;
        int ok = 0;
        const KernelMount *m = kp.mount;
        KernelStat st;
        if (m && m->ops && m->ops->stat && !m->ops->stat(m->fs, kp.node, kp.rest, 1, &st)) {
            ok = 1;
        } else if (m && m->fallback && m->fallback->ops && m->fallback->ops->stat) {
            const char *rel = kernel_mount_relative_path(m->fallback, kBundles[i]);
            if (rel && !m->fallback->ops->stat(m->fallback->fs, m->fallback->root, rel, 1, &st))
                ok = 1;
        }
        kernel_path_release(&kp);
        if (ok) {
            found = kBundles[i];
            break;
        }
    }
    if (!found) return;
    size_t prefix_len = sizeof("SSL_CERT_FILE=") - 1;
    size_t path_len = strlen(found);
    char *entry = malloc(prefix_len + path_len + 1);
    if (!entry) return;
    memcpy(entry, "SSL_CERT_FILE=", prefix_len);
    memcpy(entry + prefix_len, found, path_len + 1);
    char **grown = realloc(exec->envp, (exec->envc + 2) * sizeof(*grown));
    if (!grown) {
        free(entry);
        return;
    }
    grown[exec->envc] = entry;
    grown[exec->envc + 1] = NULL;
    exec->envp = grown;
    exec->envc += 1;
}

int kernel_program_prepare_darwin(KernelFiles *files, GuestMachine machine, KernelProgram *program) {
    const KernelFileBytes *bytes = &program->exec.contents;
    if (!darwin_macho_candidate(bytes->data, bytes->size))
        return kernel_program_prepare(files, machine, program);

    // Freed with the program (kernel_program_release), planned or not.
    KernelDarwinProgram *darwin = program->personality = calloc(1, sizeof(*darwin));
    if (!darwin) return -LINUX_ENOMEM;
    int error = darwin_macho_plan(bytes->data, bytes->size, DARWIN_MH_EXECUTE, &program->image,
                                 &darwin->executable);
    if (!error && program->image.interpreter) {
        KernelFileBytes *loader = &program->interpreter_contents;
        error = kernel_files_load(files, program->image.interpreter, loader, &program->interpreter_file);
        if (!error) error = darwin_macho_plan(loader->data, loader->size, DARWIN_MH_DYLINKER, &program->interpreter, NULL);
    }
    if (!error) {
        program->machine = program->image.machine = GUEST_AARCH64;
        darwin_ensure_default_ca_env(files, &program->exec);
    }
    return error;
}

int kernel_program_admit(KernelProcessTable *table, const KernelProgram *program, const char **why) {
    int error = kernel_ptable_admit(table, kernel_darwin_program(program) ? KERNEL_PERSONALITY_DARWIN : KERNEL_PERSONALITY_LINUX);
    if (error && why)
        *why = kernel_darwin_program(program) ? "it is a Darwin (Mach-O) program, and this instance runs Linux programs"
                                     : "it is a Linux (ELF) program, and this instance runs Darwin programs";
    return error;
}

void kernel_darwin_commpage_fill(uint8_t *page, size_t size, uint64_t page_size) {
    if (!page || size < 0x100) return;
    memset(page, 0, size);
    memcpy(page + 0x000, "commpage 64-bit", 15);
    const uint8_t cpus = (uint8_t)kernel_online_cpus(); // 64 at most
    // Baseline ARMv8.0 NEON/FMA capabilities + kNumCPUs in bits 16..23 (_COMM_PAGE_NCPUS at 0x022).
    // Without kHasNeon (bit 8, page[0x021] & 1), vImage computes scalar temp buffer sizes while
    // dispatching ARM64 NEON kernels, overflowing malloc'd temp buffers (e.g. SpringBoard Control Center).
    uint64_t caps64 = UINT64_C(0x00000000000001c8) | ((uint64_t)cpus << 16);
    uint32_t caps32 = (uint32_t)caps64;
    uint16_t version = 3;
    uint16_t cache_line = 64;
    uint8_t page_shift = (uint8_t)(page_size == 16384 ? 14 : 12);
    uint64_t mem_size = (uint64_t)KERNEL_RAM_KB * 1024;
    uint32_t cpufamily = 0x1b588bb3u; // CPUFAMILY_ARM_FIRESTORM_ICESTORM
    memcpy(page + 0x010, &caps64, sizeof(caps64));         // _COMM_PAGE_CPU_CAPABILITIES64
    memcpy(page + 0x01e, &version, sizeof(version));       // _COMM_PAGE_VERSION
    memcpy(page + 0x020, &caps32, sizeof(caps32));         // _COMM_PAGE_CPU_CAPABILITIES (incl. _COMM_PAGE_NCPUS at 0x022)
    page[0x024] = page_shift;                              // _COMM_PAGE_USER_PAGE_SHIFT_32
    page[0x025] = page_shift;                              // _COMM_PAGE_USER_PAGE_SHIFT_64
    memcpy(page + 0x026, &cache_line, sizeof(cache_line)); // _COMM_PAGE_CACHE_LINESIZE
    page[0x034] = cpus;                                    // _COMM_PAGE_ACTIVE_CPUS
    page[0x035] = cpus;                                    // _COMM_PAGE_PHYSICAL_CPUS
    page[0x036] = cpus;                                    // _COMM_PAGE_LOGICAL_CPUS
    page[0x037] = page_shift;                              // _COMM_PAGE_KERNEL_PAGE_SHIFT
    memcpy(page + 0x038, &mem_size, sizeof(mem_size));     // _COMM_PAGE_MEMORY_SIZE
    memcpy(page + 0x080, &cpufamily, sizeof(cpufamily));   // _COMM_PAGE_CPUFAMILY
    page[0x090] = 3;                                       // _COMM_PAGE_DEV_FIRM / version
    page[0x091] = 1;                                       // _COMM_PAGE_USER_TIMEBASE (enable CNTVCT)
    page[0x092] = 1;
}

// On a read-only macOS System Volume (paired with an ephemeral --upper), Data-volume
// system daemon home directories (e.g. /var/db/biome, /var/db/locationd, /var/db/analyticsd)
// may not exist yet. Daemons such as biomed call realpath(getpwuid(getuid())->pw_dir) at
// startup and exit(1) on ENOENT, which cascades into corebrightnessd and ControlCenter
// hanging. Populate any missing system-daemon home directories (0 < uid < 500) from
// /private/etc/passwd once on PID 1 Darwin boot through the guest VFS.
static void darwin_ensure_system_daemon_homes(KernelProcess *process, KernelTask *task) {
    if (!process || !process->files) return;
    KernelTask *prev_current = kernel_current;
    if (!kernel_current && task) kernel_current = task;
    KernelFiles *files = process->files;
    GuestFileDescription *file = NULL;
    if (kernel_files_open(files, "/private/etc/passwd", 0, &file) != 0 || !file) {
        kernel_current = prev_current;
        return;
    }
    const GuestFdResource *res = guest_file_resource(file);
    char *buf = malloc(65536u);
    size_t total = 0;
    if (buf && res && res->ops && res->ops->pread) {
        while (total + 1u < 65536u) {
            int64_t got = res->ops->pread(res->metadata, buf + total, 65535u - total, (int64_t)total);
            if (got <= 0) break;
            total += (size_t)got;
        }
        buf[total] = '\0';
    }
    guest_file_release(file);
    if (!buf || !total) {
        free(buf);
        kernel_current = prev_current;
        return;
    }
    char *line = buf;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (line[0] && line[0] != '#') {
            char *fields[7] = {0};
            char *p = line;
            int nf = 0;
            while (nf < 7) {
                fields[nf++] = p;
                char *colon = strchr(p, ':');
                if (!colon) break;
                *colon = '\0';
                p = colon + 1;
            }
            if (nf >= 6 && fields[2] && fields[3] && fields[5] && fields[5][0] == '/') {
                char *end_u = NULL, *end_g = NULL;
                unsigned long uid = strtoul(fields[2], &end_u, 10);
                unsigned long gid = strtoul(fields[3], &end_g, 10);
                const char *home = fields[5];
                if (end_u && *end_u == '\0' && end_g && *end_g == '\0' &&
                    uid > 0ul && uid < 500ul &&
                    strcmp(home, "/") != 0 &&
                    strcmp(home, "/var/empty") != 0 &&
                    strcmp(home, "/private/var/empty") != 0 &&
                    strcmp(home, "/nonexistent") != 0 &&
                    strcmp(home, "/dev/null") != 0) {
                    KernelPath kp = {0};
                    int exists = 0;
                    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, home, KERNEL_PATH_FOLLOW, &kp) == 0) {
                        const KernelMount *m = kp.mount;
                        KernelStat st;
                        if (m && m->ops && m->ops->stat && !m->ops->stat(m->fs, kp.node, kp.rest, 1, &st))
                            exists = 1;
                        else if (m && m->fallback && m->fallback->ops && m->fallback->ops->stat &&
                                 !m->fallback->ops->stat(m->fallback->fs, kp.node, kp.rest, 1, &st))
                            exists = 1;
                        kernel_path_release(&kp);
                    }
                    if (!exists) {
                        if (kernel_files_mkdir_path(files, home, 0755u) == 0) {
                            KernelPath ckp = {0};
                            if (kernel_path_resolve(files, KERNEL_AT_FDCWD, home, KERNEL_PATH_ENTRY, &ckp) == 0) {
                                if (ckp.mount && ckp.mount->ops && ckp.mount->ops->chown && ckp.rest[0]) {
                                    (void)ckp.mount->ops->chown(ckp.mount->fs, ckp.node, ckp.rest,
                                                                (uint32_t)uid, (uint32_t)gid, 0755u, 1);
                                }
                                kernel_path_release(&ckp);
                            }
                        }
                    }
                }
            }
        }
        line = nl ? (nl + 1) : NULL;
    }
    free(buf);
    kernel_current = prev_current;
}

int kernel_darwin_activate_process(KernelProcess *process, KernelTask *main_task,
                                   const DarwinHost *darwin,
                                   char *const *envp, size_t envc,
                                   KernelProcessTable *ptable, KernelWake *wake,
                                   int start_client) {
    if (!process) return -LINUX_EINVAL;
    int error = kernel_darwin_attach(process);
    if (error) return error;
    DarwinAbiState *state = kernel_darwin_state(process);
    if (process->abi && process->abi != &state->abi) {
        state->linux_abi = process->abi;
        kernel_darwin_abi_from(&state->abi, process->abi);
        process->abi = &state->abi;
    }
    kernel_darwin_reset(state, darwin, 1);
    if (main_task) {
        const DarwinAbiThread *old = kernel_darwin_thread(main_task);
        const DarwinAbiThread fresh = {.wait_blocker = old ? old->wait_blocker : NULL};
        error = kernel_darwin_thread_attach(main_task, &fresh);
        if (error) return error;
    }
    state->active = 1;
    if (envp && envc) kernel_darwin_set_env_meta(state, envp, envc);
    if (process->pid == 1 && ptable && ptable->records &&
        (ptable->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT)) {
        darwin_ensure_system_daemon_homes(process, main_task);
    }
    if (start_client && process->pid == 1 && ptable && ptable->records &&
        !(ptable->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT)) {
        int dpid = kernel_ptable_darwin_start_client(ptable);
        if (dpid < 0) return dpid;
        if (wake) kernel_wake_rebind_pid(wake);
        process->pid = dpid;
        if (main_task) main_task->tid = dpid;
    }
    return 0;
}

static void apply_verified_signer(KernelProgram *program, int verified_ok, int apple_platform,
                                  const uint8_t cdhash[20], const char *identifier,
                                  const uint8_t signer[32]) {
    KernelDarwinProgram *darwin = kernel_darwin_program(program);
    const DarwinExecutable *exec = &darwin->executable;
    if (!verified_ok) return;
    // A signed executable can have an identifier without a team. Bind it
    // to the exact CodeDirectory selected by the loader, even in a fat file.
    darwin->identity_verified = exec->has_cdhash && exec->identity[0] &&
        !memcmp(exec->cdhash, cdhash, sizeof(exec->cdhash)) &&
        !strcmp(exec->identity, identifier);
    if (!apple_platform || !exec->team_id[0]) return;
    memcpy(darwin->signer, signer, sizeof(darwin->signer));
    darwin->signer_verified = 1;
}

void kernel_program_verify_darwin_signer_cached(KernelProgram *program, Instance *instance) {
    if (!kernel_darwin_program(program)) return;
    const DarwinExecutable *exec = &kernel_darwin_program(program)->executable;
    if (!exec->team_id[0] && !(exec->has_cdhash && exec->identity[0])) return;
    KernelDarwinShared *shared = kernel_darwin_shared(instance);

    const KernelFileBytes *bytes = &program->exec.contents;
    KernelImageKey key = {0};
    int cacheable = shared && instance->images &&
                    kernel_image_file_key(program->exec.file, bytes, 0, exec->slice_offset, &key);

    if (cacheable) {
        kernel_image_table_lock(instance);
        for (size_t i = 0; i < KERNEL_DARWIN_SIGNERS; ++i) {
            const KernelDarwinSignerSlot *s = &shared->signers[i];
            if (s->valid && kernel_image_key_equal(&s->key, &key)) {
                int ok = (int)s->verified_ok;
                int plat = (int)s->apple_platform;
                uint8_t cdhash[20], signer[32];
                char ident[128];
                memcpy(cdhash, s->cdhash, sizeof(cdhash));
                memcpy(signer, s->signer, sizeof(signer));
                memcpy(ident, s->identifier, sizeof(ident));
                kernel_image_table_unlock(instance);
                apply_verified_signer(program, ok, plat, cdhash, ident, signer);
                return;
            }
        }
        kernel_image_table_unlock(instance);
    }

    DarwinCodesignResult verified = {0};
    const DarwinCodesignPolicy policy = {.require_apple_anchor = 0};
    int ok = darwin_codesign_verify_arm64_at_policy(bytes->data, bytes->size,
                                                    exec->slice_offset, &policy, &verified);
    if (cacheable) {
        kernel_image_table_lock(instance);
        uint32_t idx = shared->signer_next++ % KERNEL_DARWIN_SIGNERS;
        KernelDarwinSignerSlot *s = &shared->signers[idx];
        memset(s, 0, sizeof(*s));
        s->valid = 1;
        s->verified_ok = ok ? 1u : 0u;
        s->apple_platform = verified.apple_platform ? 1u : 0u;
        s->key = key;
        if (ok) {
            memcpy(s->signer, verified.signer, sizeof(s->signer));
            memcpy(s->cdhash, verified.cdhash, sizeof(s->cdhash));
            size_t idlen = strlen(verified.identifier);
            if (idlen >= sizeof(s->identifier)) idlen = sizeof(s->identifier) - 1;
            memcpy(s->identifier, verified.identifier, idlen);
            s->identifier[idlen] = '\0';
        }
        kernel_image_table_unlock(instance);
    }
    apply_verified_signer(program, ok, verified.apple_platform, verified.cdhash,
                          verified.identifier, verified.signer);
}

void kernel_program_verify_darwin_signer(KernelProgram *program) {
    kernel_program_verify_darwin_signer_cached(program, NULL);
}

static int file_digest_matches(const KernelFileBytes *bytes, const uint8_t measured[SHA256_DIGEST_BYTES]) {
    if (!bytes->data) return 0;
    uint8_t digest[SHA256_DIGEST_BYTES];
    sha256(bytes->data, bytes->size, digest);
    return !memcmp(digest, measured, sizeof(digest));
}

int kernel_program_matches_darwin_code(const KernelProgram *program,
                                      const uint8_t executable[SHA256_DIGEST_BYTES],
                                      const uint8_t interpreter[SHA256_DIGEST_BYTES]) {
    if (!kernel_darwin_program(program)) return 0;
    for (size_t i = 0; i < program->exec.envc; ++i)
        if (!strncmp(program->exec.envp[i], "DYLD_", 5)) return 0;
    return file_digest_matches(&program->exec.contents, executable) &&
           file_digest_matches(&program->interpreter_contents, interpreter);
}

void kernel_program_verify_darwin_storage(KernelProgram *program, const DarwinBootCode *boot) {
    KernelDarwinProgram *darwin = kernel_darwin_program(program);
    if (darwin) darwin->storage_folders = boot->verified &&
        !strcmp(program->exec.program, "/usr/libexec/dirhelper") &&
        kernel_program_matches_darwin_code(program, boot->dirhelper, boot->dyld);
}
