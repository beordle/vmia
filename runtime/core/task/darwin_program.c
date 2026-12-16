#include "core/task/program.h"
#include "core/instance/instance.h"
#include "abi/darwin/codesign.h"
#include "abi/darwin/macho.h"

#include <string.h>

int kernel_program_prepare_darwin(KernelFiles *files, KernelProgram *program) {
    const KernelFileBytes *bytes = &program->exec.contents;
    if (!darwin_macho_candidate(bytes->data, bytes->size))
        return kernel_program_prepare(files, GUEST_AARCH64, program);

    int error = darwin_macho_plan(bytes->data, bytes->size, DARWIN_MH_EXECUTE, &program->image,
                                 &program->darwin_executable);
    if (!error && program->image.interpreter) {
        KernelFileBytes *loader = &program->interpreter_contents;
        error = kernel_files_load(files, program->image.interpreter, loader, &program->interpreter_file);
        if (!error) error = darwin_macho_plan(loader->data, loader->size, DARWIN_MH_DYLINKER, &program->interpreter, NULL);
    }
    if (!error) program->darwin_macho = 1;
    return error;
}

static void apply_verified_signer(KernelProgram *program, int verified_ok, int apple_platform,
                                  const uint8_t cdhash[20], const char *identifier,
                                  const uint8_t signer[32]) {
    const DarwinExecutable *exec = &program->darwin_executable;
    if (!verified_ok) return;
    // A signed executable can have an identifier without a team. Bind it
    // to the exact CodeDirectory selected by the loader, even in a fat file.
    program->darwin_identity_verified = exec->has_cdhash && exec->identity[0] &&
        !memcmp(exec->cdhash, cdhash, sizeof(exec->cdhash)) &&
        !strcmp(exec->identity, identifier);
    if (!apple_platform || !exec->team_id[0]) return;
    memcpy(program->darwin_signer, signer, sizeof(program->darwin_signer));
    program->darwin_signer_verified = 1;
}

void kernel_program_verify_darwin_signer_cached(KernelProgram *program, Instance *instance) {
    const DarwinExecutable *exec = &program->darwin_executable;
    if (!program->darwin_macho || (!exec->team_id[0] && !(exec->has_cdhash && exec->identity[0]))) return;

    const KernelFileBytes *bytes = &program->exec.contents;
    KernelImageKey key = {0};
    int cacheable = instance && instance->images &&
                    kernel_image_file_key(program->exec.file, bytes, 0, exec->slice_offset, &key);

    if (cacheable) {
        kernel_image_table_lock(instance);
        for (size_t i = 0; i < KERNEL_DARWIN_SIGNERS; ++i) {
            const KernelDarwinSignerSlot *s = &instance->images->darwin_signers[i];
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
        uint32_t idx = instance->images->darwin_signer_next++ % KERNEL_DARWIN_SIGNERS;
        KernelDarwinSignerSlot *s = &instance->images->darwin_signers[idx];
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
    if (!program->darwin_macho) return 0;
    for (size_t i = 0; i < program->exec.envc; ++i)
        if (!strncmp(program->exec.envp[i], "DYLD_", 5)) return 0;
    return file_digest_matches(&program->exec.contents, executable) &&
           file_digest_matches(&program->interpreter_contents, interpreter);
}

void kernel_program_verify_darwin_storage(KernelProgram *program, const DarwinBootCode *boot) {
    program->darwin_storage_folders = boot->verified &&
        !strcmp(program->exec.program, "/usr/libexec/dirhelper") &&
        kernel_program_matches_darwin_code(program, boot->dirhelper, boot->dyld);
}
