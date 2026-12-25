#include "personality/darwin/runningboard.h"

#include "core/fd/sys_file.h"
#include "personality/darwin/internal.h"
#include "personality/darwin/syscall.h"
#include "personality/darwin/xpc.h"
#include "personality/darwin/ptable.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

// NSKeyedArchiver bplist00 encoding of a single BSAuditToken at $top["1"].
// The 32-byte audit_token_t payload begins at byte offset 122 (right after 0x4f 0x10 0x20).
enum { RBS_AUDIT_TOKEN_ARCHIVE_OFFSET = 122u };

static const unsigned char kRbsAuditTokenArchive[274] = {
    0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd4, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
    0x0a, 0x58, 0x24, 0x76, 0x65, 0x72, 0x73, 0x69, 0x6f, 0x6e, 0x59, 0x24, 0x61, 0x72, 0x63, 0x68,
    0x69, 0x76, 0x65, 0x72, 0x54, 0x24, 0x74, 0x6f, 0x70, 0x58, 0x24, 0x6f, 0x62, 0x6a, 0x65, 0x63,
    0x74, 0x73, 0x12, 0x00, 0x01, 0x86, 0xa0, 0x5f, 0x10, 0x0f, 0x4e, 0x53, 0x4b, 0x65, 0x79, 0x65,
    0x64, 0x41, 0x72, 0x63, 0x68, 0x69, 0x76, 0x65, 0x72, 0xd1, 0x08, 0x09, 0x51, 0x31, 0x80, 0x01,
    0xa4, 0x0b, 0x0c, 0x11, 0x12, 0x55, 0x24, 0x6e, 0x75, 0x6c, 0x6c, 0xd2, 0x0d, 0x0e, 0x0f, 0x10,
    0x56, 0x24, 0x63, 0x6c, 0x61, 0x73, 0x73, 0x5b, 0x5f, 0x61, 0x75, 0x64, 0x69, 0x74, 0x54, 0x6f,
    0x6b, 0x65, 0x6e, 0x80, 0x03, 0x80, 0x02, 0x4f, 0x10, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xd2, 0x13, 0x14, 0x15, 0x16, 0x5a,
    0x24, 0x63, 0x6c, 0x61, 0x73, 0x73, 0x6e, 0x61, 0x6d, 0x65, 0x58, 0x24, 0x63, 0x6c, 0x61, 0x73,
    0x73, 0x65, 0x73, 0x5c, 0x42, 0x53, 0x41, 0x75, 0x64, 0x69, 0x74, 0x54, 0x6f, 0x6b, 0x65, 0x6e,
    0xa2, 0x17, 0x18, 0x5c, 0x42, 0x53, 0x41, 0x75, 0x64, 0x69, 0x74, 0x54, 0x6f, 0x6b, 0x65, 0x6e,
    0x58, 0x4e, 0x53, 0x4f, 0x62, 0x6a, 0x65, 0x63, 0x74, 0x08, 0x11, 0x1a, 0x24, 0x29, 0x32, 0x37,
    0x49, 0x4c, 0x4e, 0x50, 0x55, 0x5b, 0x60, 0x67, 0x73, 0x75, 0x77, 0x9a, 0x9f, 0xaa, 0xb3, 0xc0,
    0xc3, 0xd0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x19, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0xd9,
};

static void rbs_write_process_handle(DarwinXpcWriter *xw, const char *key,
                                     int32_t pid, uint32_t uid, const char *comm,
                                     const char *bundle_id, uint32_t platform) {
    char desc[96];
    snprintf(desc, sizeof(desc), "anon<%s>(%u)", (comm && comm[0]) ? comm : "process", uid);

    darwin_xpc_write_key(xw, key);
    size_t h_off = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 6u);
    darwin_xpc_write_kv_str(xw, "bsx_class", "RBSProcessHandle");
    darwin_xpc_write_kv_u64(xw, "_data", ((uint64_t)0x52425300u << 32) | (uint32_t)pid);
    darwin_xpc_write_kv_u64(xw, "_pid", (uint64_t)(uint32_t)pid);

    darwin_xpc_write_key(xw, "_bsAuditToken");
    size_t at_off = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_str(xw, "bsx_index", "1");
    darwin_xpc_end_container(xw, at_off, 1u);

    darwin_xpc_write_key(xw, "_identity");
    if (bundle_id && bundle_id[0]) {
        char job_label[160];
        snprintf(job_label, sizeof(job_label), "application.%s.1", bundle_id);
        size_t id_off = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 5u);
        darwin_xpc_write_kv_str(xw, "bsx_class", "RBSMacAppProcessIdentity");
        darwin_xpc_write_kv_i64(xw, "_platform", (int64_t)(platform ? platform : 1u));
        darwin_xpc_write_kv_i64(xw, "_auid", (int64_t)uid);
        darwin_xpc_write_kv_str(xw, "_applicationJobLabel", job_label);
        darwin_xpc_write_kv_str(xw, "_embeddedApplicationIdentifier", bundle_id);
        darwin_xpc_end_container(xw, id_off, 5u);
    } else {
        size_t id_off = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 4u);
        darwin_xpc_write_kv_str(xw, "bsx_class", "RBSOpaqueProcessIdentity");
        darwin_xpc_write_kv_i64(xw, "_pid", (int64_t)pid);
        darwin_xpc_write_kv_i64(xw, "_auid", (int64_t)uid);
        darwin_xpc_write_kv_str(xw, "_description", desc);
        darwin_xpc_end_container(xw, id_off, 4u);
    }

    darwin_xpc_write_key(xw, "_bundle");
    if (bundle_id && bundle_id[0]) {
        size_t b_off = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_str(xw, "bsx_class", "RBSProcessBundle");
        darwin_xpc_write_kv_str(xw, "_identifier", bundle_id);
        darwin_xpc_end_container(xw, b_off, 2u);
    } else {
        size_t b_off = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 1u);
        darwin_xpc_write_kv_str(xw, "bsx_class", "RBSProcessBundle");
        darwin_xpc_end_container(xw, b_off, 1u);
    }

    darwin_xpc_end_container(xw, h_off, 6u);
}

static void rbs_lookup_process_info(KernelTask *task, int32_t target_pid,
                                    char *bundle_out, size_t bundle_cap,
                                    char *comm_out, size_t comm_cap,
                                    uint32_t *platform_out, uint32_t *pidver_out) {
    bundle_out[0] = '\0';
    comm_out[0] = '\0';
    if (platform_out) *platform_out = 1u;
    if (pidver_out) *pidver_out = target_pid > 0 ? kernel_darwin_pid_version((uint32_t)target_pid) : 0u;
    if (!task || !task->process || target_pid <= 0) return;
    KernelProcessTable *ptable = kernel_cred_table(task->process);
    KernelDarwinEntitlements ent = {0};
    if (kernel_ptable_darwin_signature(ptable, task->process->pid, target_pid,
                                       0, NULL, &ent,
                                       KERNEL_DARWIN_SIGNING_METADATA) == 0 &&
        ent.identity[0]) {
        snprintf(bundle_out, bundle_cap, "%s", ent.identity);
    }
    KernelPidRecord rec = {0};
    KernelDarwinRecord darwin;
    if (ptable && kernel_ptable_darwin_get(ptable, target_pid, &rec, &darwin) == 0) {
        if (rec.comm[0]) snprintf(comm_out, comm_cap, "%s", rec.comm);
        if (platform_out && darwin.build_platform) *platform_out = darwin.build_platform;
        if (pidver_out) *pidver_out = kernel_darwin_process_version(&rec, &darwin);
    }
    if (!comm_out[0] && task->comm[0]) snprintf(comm_out, comm_cap, "%s", task->comm);
}

static void rbs_lookup_bundle_id(KernelTask *task, int32_t target_pid, char *out, size_t cap) {
    char comm_tmp[64];
    rbs_lookup_process_info(task, target_pid, out, cap, comm_tmp, sizeof(comm_tmp), NULL, NULL);
}

static void rbs_write_audit_archive(DarwinXpcWriter *xw, const uint32_t audit[8]) {
    unsigned char archive[sizeof(kRbsAuditTokenArchive)];
    memcpy(archive, kRbsAuditTokenArchive, sizeof(archive));
    memcpy(archive + RBS_AUDIT_TOKEN_ARCHIVE_OFFSET, audit, 32u);
    darwin_xpc_write_kv_data(xw, "bsx_archive", archive, sizeof(archive));
}

static int rbs_buf_contains(const unsigned char *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || len < nlen) return 0;
    for (size_t i = 0; i + nlen <= len; ++i) {
        if (memcmp(buf + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static int rbs_extract_pid_from_data(const unsigned char *buf, size_t len, int32_t *out_pid) {
    if (!buf || !out_pid) return 0;
    if (len == 32u) {
        uint32_t p = darwin_xpc_rd_u32(buf + 20u);
        if (p > 0u && p < 0x100000u) {
            *out_pid = (int32_t)p;
            return 1;
        }
        return 0;
    }
    // NSKeyedArchiver bplist00 encoding of BSAuditToken: 32-byte NSData marker 0x4f 0x10 0x20.
    if (len >= 48u && memcmp(buf, "bplist00", 8u) == 0 &&
        (rbs_buf_contains(buf, len, "AuditToken") || rbs_buf_contains(buf, len, "auditToken"))) {
        for (size_t i = 8u; i + 35u <= len; ++i) {
            if (buf[i] == 0x4fu && buf[i + 1u] == 0x10u && buf[i + 2u] == 0x20u) {
                uint32_t p = darwin_xpc_rd_u32(buf + i + 3u + 20u);
                if (p > 0u && p < 0x100000u) {
                    *out_pid = (int32_t)p;
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int rbs_find_pid_in_dict(const unsigned char *data, size_t end, size_t *pos,
                                int depth, int32_t *out_pid);

static int rbs_find_pid_in_array(const unsigned char *data, size_t end, size_t *pos,
                                 int depth, int32_t *out_pid) {
    if (depth > 8 || *pos + 12u > end) return 0;
    if (darwin_xpc_rd_u32(data + *pos) != DARWIN_XPC_ARRAY) return 0;
    uint32_t byte_len = darwin_xpc_rd_u32(data + *pos + 4u);
    uint32_t count = darwin_xpc_rd_u32(data + *pos + 8u);
    if (byte_len < 4u || *pos + 8u + byte_len > end) return 0;
    size_t arr_end = *pos + 8u + byte_len;
    size_t cur = *pos + 12u;
    int found = 0;
    for (uint32_t i = 0; i < count && cur + 4u <= arr_end; ++i) {
        uint32_t vtype = darwin_xpc_rd_u32(data + cur);
        if (vtype == DARWIN_XPC_DICTIONARY) {
            if (rbs_find_pid_in_dict(data, arr_end, &cur, depth + 1, out_pid)) found = 1;
        } else if (vtype == DARWIN_XPC_ARRAY) {
            if (rbs_find_pid_in_array(data, arr_end, &cur, depth + 1, out_pid)) found = 1;
        } else if (vtype == DARWIN_XPC_DATA) {
            const unsigned char *ptr = NULL;
            size_t dlen = 0;
            if (!darwin_xpc_read_data(data, arr_end, &cur, &ptr, &dlen)) break;
            if (!found && rbs_extract_pid_from_data(ptr, dlen, out_pid)) found = 1;
        } else {
            if (!darwin_xpc_skip_value(data, arr_end, &cur, depth + 1)) break;
        }
    }
    *pos = arr_end;
    return found;
}

static int rbs_find_pid_in_dict(const unsigned char *data, size_t end, size_t *pos,
                                int depth, int32_t *out_pid) {
    if (depth > 8 || *pos + 12 > end) return 0;
    uint32_t type = darwin_xpc_rd_u32(data + *pos);
    if (type != DARWIN_XPC_DICTIONARY) return 0;
    uint32_t byte_len = darwin_xpc_rd_u32(data + *pos + 4);
    uint32_t count = darwin_xpc_rd_u32(data + *pos + 8);
    if (byte_len < 4u || *pos + 8u + byte_len > end) return 0;
    size_t dict_end = *pos + 8u + byte_len;
    size_t cur = *pos + 12u;
    int found = 0;
    for (uint32_t i = 0; i < count && cur < dict_end; ++i) {
        const char *k = darwin_xpc_read_key(data, dict_end, &cur);
        if (!k || cur + 4u > dict_end) break;
        uint32_t vtype = darwin_xpc_rd_u32(data + cur);
        if ((strcmp(k, "_pid") == 0 || strcmp(k, "pid") == 0 || strcmp(k, "rbs_pid") == 0) &&
            (vtype == DARWIN_XPC_INT64 || vtype == DARWIN_XPC_UINT64)) {
            uint64_t v = 0;
            if (darwin_xpc_read_u64(data, dict_end, &cur, &v)) {
                int32_t p = (int32_t)(v & 0xffffffffu);
                if (p > 0 && p < 0x100000) {
                    *out_pid = p;
                    found = 1;
                }
            } else {
                break;
            }
        } else if (vtype == DARWIN_XPC_DATA) {
            const unsigned char *ptr = NULL;
            size_t dlen = 0;
            if (!darwin_xpc_read_data(data, dict_end, &cur, &ptr, &dlen)) break;
            if (!found && rbs_extract_pid_from_data(ptr, dlen, out_pid)) found = 1;
        } else if (vtype == DARWIN_XPC_DICTIONARY) {
            if (rbs_find_pid_in_dict(data, dict_end, &cur, depth + 1, out_pid)) found = 1;
        } else if (vtype == DARWIN_XPC_ARRAY) {
            if (rbs_find_pid_in_array(data, dict_end, &cur, depth + 1, out_pid)) found = 1;
        } else {
            if (!darwin_xpc_skip_value(data, dict_end, &cur, depth + 1)) break;
        }
    }
    *pos = dict_end;
    return found;
}

size_t darwin_runningboard_handle_xpc(KernelTask *task, const DarwinHost *darwin,
                                      const void *xpc_in, size_t xpc_len,
                                      void *out_buf, size_t out_cap) {
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &count, &pos, &end)) return 0;

    const unsigned char *data = (const unsigned char *)xpc_in;
    char selector[128] = {0};
    uint64_t arg0_u64 = 0;
    int32_t arg0_pid = 0;
    int32_t archive_pid = 0;
    for (uint32_t i = 0; i < count; i++) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) break;
        if (strcmp(key, "rbs_selector") == 0) {
            if (!darwin_xpc_read_string(data, end, &pos, selector, sizeof(selector)))
                break;
        } else if (strcmp(key, "rbs_argument_0") == 0 && pos + 4 <= end &&
                   (darwin_xpc_rd_u32(data + pos) == DARWIN_XPC_UINT64 ||
                    darwin_xpc_rd_u32(data + pos) == DARWIN_XPC_INT64)) {
            if (!darwin_xpc_read_u64(data, end, &pos, &arg0_u64))
                break;
        } else if (strcmp(key, "rbs_argument_0") == 0 && pos + 4 <= end &&
                   darwin_xpc_rd_u32(data + pos) == DARWIN_XPC_DICTIONARY) {
            (void)rbs_find_pid_in_dict(data, end, &pos, 0, &arg0_pid);
        } else if (strcmp(key, "rbs_argument_0") == 0 && pos + 4 <= end &&
                   darwin_xpc_rd_u32(data + pos) == DARWIN_XPC_DATA) {
            const unsigned char *ptr = NULL;
            size_t dlen = 0;
            if (!darwin_xpc_read_data(data, end, &pos, &ptr, &dlen)) break;
            (void)rbs_extract_pid_from_data(ptr, dlen, &arg0_pid);
        } else if (strcmp(key, "bsx_archive") == 0 && pos + 4 <= end &&
                   darwin_xpc_rd_u32(data + pos) == DARWIN_XPC_DATA) {
            const unsigned char *ptr = NULL;
            size_t dlen = 0;
            if (!darwin_xpc_read_data(data, end, &pos, &ptr, &dlen)) break;
            (void)rbs_extract_pid_from_data(ptr, dlen, &archive_pid);
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0))
                break;
        }
    }
    if (arg0_pid <= 0 && archive_pid > 0) arg0_pid = archive_pid;

    if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
        darwin->service_trace_enabled()) {
        char trace[192];
        int tn = snprintf(trace, sizeof(trace), "vmia darwin-runningboard sel=%s pid=%d arg0_pid=%d arg0_u64=%llu\n",
                          selector[0] ? selector : "<none>",
                          task && task->process ? task->process->pid : 0,
                          arg0_pid, (unsigned long long)arg0_u64);
        if (tn > 0) darwin->trace_stderr(trace, (size_t)tn);
    }

    // Empty-selector connection-init/ping messages and async_* one-way methods expect no reply.
    // Note: void_* selectors (e.g. void_subscribeToProcessStateChangesWithConfiguration:error:)
    // are synchronous XPC calls (id=0x40000000) that block waiting for an empty reply dict.
    if (!selector[0] || strncmp(selector, "async_", 6) == 0) return 0;

    uint32_t audit[8] = {0};
    darwin_audit_token(task, audit);
    int32_t caller_pid = (int32_t)audit[5];
    uint32_t caller_uid = audit[1];

    DarwinXpcWriter xw = {.buf = (unsigned char *)out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);

    if (strncmp(selector, "handshake", 9) == 0) {
        char bundle_id[128], target_comm[64];
        uint32_t platform = 1u, target_pidver = audit[7];
        rbs_lookup_process_info(task, caller_pid, bundle_id, sizeof(bundle_id), target_comm, sizeof(target_comm), &platform, &target_pidver);
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
        rbs_write_audit_archive(&xw, audit);
        darwin_xpc_write_key(&xw, "return-value");
        size_t resp = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_str(&xw, "bsx_class", "RBSHandshakeResponse");
        rbs_write_process_handle(&xw, "_handle", caller_pid, caller_uid, target_comm, bundle_id, platform);
        darwin_xpc_end_container(&xw, resp, 2u);
        darwin_xpc_end_container(&xw, root, 2u);
    } else if (strncmp(selector, "handleFor", 9) == 0 ||
               strncmp(selector, "lookupHandleFor", 15) == 0) {
        int32_t target_pid = arg0_pid > 0 ? arg0_pid : caller_pid;
        if (arg0_u64 > 0 && (arg0_u64 & 0xffffffffu) > 0 && (arg0_u64 & 0xffffffffu) < 0x100000u)
            target_pid = (int32_t)(arg0_u64 & 0xffffffffu);
        char bundle_id[128], target_comm[64];
        uint32_t platform = 1u, target_pidver = audit[7];
        rbs_lookup_process_info(task, target_pid, bundle_id, sizeof(bundle_id), target_comm, sizeof(target_comm), &platform, &target_pidver);
        audit[5] = (uint32_t)target_pid;
        audit[7] = target_pidver;
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
        rbs_write_audit_archive(&xw, audit);
        rbs_write_process_handle(&xw, "return-value", target_pid, caller_uid, target_comm, bundle_id, platform);
        darwin_xpc_end_container(&xw, root, 2u);
    } else if (strncmp(selector, "executeLaunchRequest", 20) == 0) {
        int32_t target_pid = arg0_pid > 0 ? arg0_pid : caller_pid;
        char bundle_id[128], target_comm[64];
        uint32_t platform = 1u, target_pidver = audit[7];
        rbs_lookup_process_info(task, target_pid, bundle_id, sizeof(bundle_id), target_comm, sizeof(target_comm), &platform, &target_pidver);
        audit[5] = (uint32_t)target_pid;
        audit[7] = target_pidver;
        uint64_t seq = atomic_fetch_add_explicit(&kernel_darwin_state(task->process)->assertion_sequence, 1u, memory_order_relaxed) + 1u;
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 3u);
        rbs_write_audit_archive(&xw, audit);
        rbs_write_process_handle(&xw, "return-value", target_pid, caller_uid, target_comm, bundle_id, platform);
        darwin_xpc_write_key(&xw, "assertion-identifier");
        size_t aid = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 4u);
        darwin_xpc_write_kv_str(&xw, "bsx_class", "RBSAssertionIdentifier");
        darwin_xpc_write_kv_i64(&xw, "serverPid", 1);
        darwin_xpc_write_kv_i64(&xw, "clientPid", (int64_t)caller_pid);
        darwin_xpc_write_kv_u64(&xw, "count", seq);
        darwin_xpc_end_container(&xw, aid, 4u);
        darwin_xpc_end_container(&xw, root, 3u);
    } else if (strncmp(selector, "acquireAssertion", 16) == 0) {
        uint64_t seq = atomic_fetch_add_explicit(&kernel_darwin_state(task->process)->assertion_sequence, 1u, memory_order_relaxed) + 1u;
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 1u);
        darwin_xpc_write_key(&xw, "return-value");
        size_t aid = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 4u);
        darwin_xpc_write_kv_str(&xw, "bsx_class", "RBSAssertionIdentifier");
        darwin_xpc_write_kv_i64(&xw, "serverPid", 1);
        darwin_xpc_write_kv_i64(&xw, "clientPid", (int64_t)caller_pid);
        darwin_xpc_write_kv_u64(&xw, "count", seq);
        darwin_xpc_end_container(&xw, aid, 4u);
        darwin_xpc_end_container(&xw, root, 1u);
    } else if (strncmp(selector, "statesForPredicate", 18) == 0) {
        int32_t target_pid = arg0_pid > 0 ? arg0_pid : caller_pid;
        char bundle_id[128], target_comm[64];
        uint32_t platform = 1u, target_pidver = audit[7];
        rbs_lookup_process_info(task, target_pid, bundle_id, sizeof(bundle_id), target_comm, sizeof(target_comm), &platform, &target_pidver);
        audit[5] = (uint32_t)target_pid;
        audit[7] = target_pidver;
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
        rbs_write_audit_archive(&xw, audit);
        darwin_xpc_write_key(&xw, "return-value");
        size_t arr = darwin_xpc_begin_container(&xw, DARWIN_XPC_ARRAY, 1u);
        size_t st = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 2u);
        darwin_xpc_write_kv_str(&xw, "bsx_class", "RBSProcessState");
        darwin_xpc_write_key(&xw, "_codedState");
        size_t cs = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 7u);
        rbs_write_audit_archive(&xw, audit);
        darwin_xpc_write_kv_i64(&xw, "_debugState", 1);
        darwin_xpc_write_kv_i64(&xw, "_cpuRole", 1);
        darwin_xpc_write_kv_i64(&xw, "_terminationResistance", 20);
        darwin_xpc_write_kv_i64(&xw, "_taskState", 4); // RBSProcessTaskStateRunning
        darwin_xpc_write_kv_i64(&xw, "_appNapState", 501);
        rbs_write_process_handle(&xw, "_process", target_pid, caller_uid, target_comm, bundle_id, platform);
        darwin_xpc_end_container(&xw, cs, 7u);
        darwin_xpc_end_container(&xw, st, 2u);
        darwin_xpc_end_container(&xw, arr, 1u);
        darwin_xpc_end_container(&xw, root, 2u);
    } else {
        // Default: empty success dictionary (no __RBSXPCError__).
        size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 0u);
        darwin_xpc_end_container(&xw, root, 0u);
    }

    return xw.overflow ? 0 : xw.pos;
}

size_t darwin_secinitd_handle_xpc(KernelTask *task, const DarwinHost *darwin,
                                  const char *home, const void *xpc_in, size_t xpc_len,
                                  void *out_buf, size_t out_cap) {
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &count, &pos, &end)) return 0;

    const unsigned char *data = (const unsigned char *)xpc_in;
    char req_home[256] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) break;
        if (strcmp(key, "SECINITD_REGISTRATION_MESSAGE_CFFIXED_USER_HOME") == 0) {
            if (!darwin_xpc_read_string(data, end, &pos, req_home, sizeof(req_home))) break;
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0)) break;
        }
    }

    const char *container_path = req_home[0] ? req_home : (home && home[0] ? home : "/Users/root");
    if (task && task->process && task->process->files) {
        (void)kernel_files_mkdir_path(task->process->files, container_path, 0755u);
        char ctmp[300];
        if (snprintf(ctmp, sizeof(ctmp), "%s/tmp", container_path) < (int)sizeof(ctmp))
            (void)kernel_files_mkdir_path(task->process->files, ctmp, 0755u);
    }
    char container_id[128] = "com.apple.app";
    if (task && task->process) {
        KernelDarwinEntitlements ent = {0};
        if (kernel_ptable_darwin_signature(kernel_cred_table(task->process), task->process->pid,
                                           task->process->pid, 0, NULL, &ent,
                                           KERNEL_DARWIN_SIGNING_METADATA) == 0 &&
            ent.identity[0]) {
            snprintf(container_id, sizeof(container_id), "%s", ent.identity);
        } else if (task->comm[0]) {
            snprintf(container_id, sizeof(container_id), "com.apple.%s", task->comm);
        }
    }

    if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
        darwin->service_trace_enabled()) {
        char trace[256];
        int tn = snprintf(trace, sizeof(trace), "vmia darwin-secinitd pid=%d id=%s path=%s\n",
                          task && task->process ? task->process->pid : 0, container_id, container_path);
        if (tn > 0) darwin->trace_stderr(trace, (size_t)tn);
    }

    static const unsigned char kDummyProfile[16] = {0};
    DarwinXpcWriter xw = {.buf = (unsigned char *)out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 9u);
    darwin_xpc_write_kv_u64(&xw, "SECINITD_MESSAGE_TYPE_KEY", 2u);
    darwin_xpc_write_kv_u64(&xw, "SECINITD_REPLY_MESSAGE_VERSION_NUMBER_KEY", 2u);
    darwin_xpc_write_kv_str(&xw, "SECINITD_REPLY_MESSAGE_CONTAINER_ID_KEY", container_id);
    darwin_xpc_write_kv_str(&xw, "SECINITD_REPLY_MESSAGE_CONTAINER_ROOT_PATH_KEY", container_path);
    darwin_xpc_write_kv_str(&xw, "SECINITD_REPLY_MESSAGE_CONTAINER_ROOT_EXTENSION_KEY", "vmia-container-ext");
    darwin_xpc_write_kv_data(&xw, "SECINITD_REPLY_MESSAGE_SANDBOX_PROFILE_DATA_KEY",
                             kDummyProfile, sizeof(kDummyProfile));
    darwin_xpc_write_kv_u64(&xw, "SECINITD_REPLY_MESSAGE_QTN_PROC_FLAGS_KEY", 0u);
    darwin_xpc_write_kv_bool(&xw, "SECINITD_REPLY_MESSAGE_REQUIRES_MIGRATION_KEY", 0);
    darwin_xpc_write_kv_empty_array(&xw, "SECINITD_REPLY_MESSAGE_TOKENS_KEY");
    darwin_xpc_end_container(&xw, root, 9u);
    return xw.overflow ? 0 : xw.pos;
}

static void cm_derive_uuid(const char *ident, uint64_t cls, uint8_t uuid[16]) {
    uint64_t h1 = 0xcbf29ce484222325ull ^ cls;
    uint64_t h2 = 0x9e3779b97f4a7c15ull ^ (cls * 0x100000001b3ull);
    for (const unsigned char *p = (const unsigned char *)ident; p && *p; ++p) {
        h1 = (h1 ^ *p) * 0x100000001b3ull;
        h2 = (h2 ^ ((uint64_t)*p << 3)) * 0x100000001b3ull;
    }
    memcpy(uuid, &h1, 8u);
    memcpy(uuid + 8u, &h2, 8u);
    uuid[6] = (uint8_t)((uuid[6] & 0x0fu) | 0x40u);
    uuid[8] = (uint8_t)((uuid[8] & 0x3fu) | 0x80u);
}

static void cm_read_first_str_in_array(const unsigned char *data, size_t end, size_t *pos,
                                       char *out, size_t cap) {
    if (*pos + 12u > end || darwin_xpc_rd_u32(data + *pos) != DARWIN_XPC_ARRAY) {
        (void)darwin_xpc_skip_value(data, end, pos, 0);
        return;
    }
    uint32_t byte_len = darwin_xpc_rd_u32(data + *pos + 4u);
    uint32_t count = darwin_xpc_rd_u32(data + *pos + 8u);
    if (byte_len < 4u || *pos + 8u + byte_len > end) {
        *pos = end;
        return;
    }
    size_t arr_end = *pos + 8u + byte_len;
    size_t cur = *pos + 12u;
    if (count > 0 && cur + 4u <= arr_end && darwin_xpc_rd_u32(data + cur) == DARWIN_XPC_STRING) {
        (void)darwin_xpc_read_string(data, arr_end, &cur, out, cap);
    }
    *pos = arr_end;
}

static void cm_write_container_dict(DarwinXpcWriter *xw, const char *ident, const char *cpath,
                                    uint64_t cls, uint64_t uid, const uint8_t uuid[16]) {
    size_t d = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 7u);
    darwin_xpc_write_kv_str(xw, "ContainerPersonaUniqueString", "personal");
    darwin_xpc_write_kv_uuid(xw, "ContainerUUID", uuid);
    darwin_xpc_write_kv_str(xw, "ContainerUniquePathComponent", ident);
    darwin_xpc_write_kv_str(xw, "ContainerIdentifier", ident);
    darwin_xpc_write_kv_u64(xw, "ContainerClass", cls);
    darwin_xpc_write_kv_u64(xw, "ContainerUID", uid);
    darwin_xpc_write_key(xw, "ContainerMetadata");
    size_t md = darwin_xpc_begin_container(xw, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_bool(xw, "ContainerMetadataExisted", 1);
    darwin_xpc_write_kv_str(xw, "ContainerMetadataPath", cpath);
    darwin_xpc_write_kv_bool(xw, "ContainerMetadataTransient", 0);
    darwin_xpc_end_container(xw, md, 3u);
    darwin_xpc_end_container(xw, d, 7u);
}

size_t darwin_containermanagerd_handle_xpc(KernelTask *task, const DarwinHost *darwin,
                                           const char *home, const void *xpc_in, size_t xpc_len,
                                           void *out_buf, size_t out_cap) {
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc_in, xpc_len, &count, &pos, &end)) return 0;

    const unsigned char *data = (const unsigned char *)xpc_in;
    uint64_t command = 0;
    uint64_t cls = 7u; // CONTAINER_CLASS_APP_GROUP default
    char ident[160] = {0};
    char keys_log[256] = {0};
    size_t klen = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) break;
        if (klen + strlen(key) + 2u < sizeof(keys_log)) {
            if (klen) keys_log[klen++] = ',';
            size_t kl = strlen(key);
            memcpy(keys_log + klen, key, kl);
            klen += kl;
            keys_log[klen] = '\0';
        }
        if (strcmp(key, "Command") == 0) {
            if (!darwin_xpc_read_u64(data, end, &pos, &command)) break;
        } else if (strcmp(key, "Class") == 0 || strcmp(key, "ContainerClass") == 0) {
            if (!darwin_xpc_read_u64(data, end, &pos, &cls)) break;
        } else if (strcmp(key, "Identifier") == 0 || strcmp(key, "ContainerIdentifier") == 0) {
            if (!darwin_xpc_read_string(data, end, &pos, ident, sizeof(ident))) break;
        } else if (strcmp(key, "IdentifiersArray") == 0 || strcmp(key, "GroupIdentifiers") == 0) {
            cm_read_first_str_in_array(data, end, &pos, ident, sizeof(ident));
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0)) break;
        }
    }

    if (!ident[0] && task && task->process) {
        rbs_lookup_bundle_id(task, task->process->pid, ident, sizeof(ident));
    }
    if (!ident[0]) snprintf(ident, sizeof(ident), "com.apple.app");

    uint32_t audit[8] = {0};
    darwin_audit_token(task, audit);
    uint64_t uid = (uint64_t)audit[1];

    const char *base_home = (home && home[0]) ? home : "/var/root";
    char rel_path[256];
    char cpath[384];
    if (cls == 7u) {
        snprintf(rel_path, sizeof(rel_path), "Library/Group Containers/%s", ident);
    } else {
        snprintf(rel_path, sizeof(rel_path), "Library/Containers/%s/Data", ident);
    }
    snprintf(cpath, sizeof(cpath), "%s/%s", base_home, rel_path);
    if (task && task->process && task->process->files) {
        (void)kernel_files_mkdir_path(task->process->files, cpath, 0755u);
    }

    if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
        darwin->service_trace_enabled()) {
        char trace[512];
        int tn = snprintf(trace, sizeof(trace),
                          "vmia darwin-cm cmd=%llu cls=%llu id=%s path=%s keys=[%s]\n",
                          (unsigned long long)command, (unsigned long long)cls,
                          ident, cpath, keys_log);
        if (tn > 0) darwin->trace_stderr(trace, (size_t)tn);
    }

    // Empty/connection-init message without Command expects no reply.
    if (command == 0u && count == 0u) return 0;

    uint8_t uuid[16];
    cm_derive_uuid(ident, cls, uuid);

    DarwinXpcWriter xw = {.buf = (unsigned char *)out_buf, .cap = out_cap};
    darwin_xpc_write_header(&xw);
    size_t root = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 12u);
    darwin_xpc_write_kv_str(&xw, "ContainerPersonaUniqueString", "personal");
    darwin_xpc_write_kv_uuid(&xw, "ContainerUUID", uuid);
    darwin_xpc_write_kv_str(&xw, "ContainerUniquePathComponent", ident);
    darwin_xpc_write_kv_str(&xw, "ContainerIdentifier", ident);
    darwin_xpc_write_kv_u64(&xw, "ContainerClass", cls);
    darwin_xpc_write_kv_u64(&xw, "ContainerUID", uid);
    darwin_xpc_write_key(&xw, "ContainerMetadata");
    size_t md = darwin_xpc_begin_container(&xw, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_bool(&xw, "ContainerMetadataExisted", 1);
    darwin_xpc_write_kv_str(&xw, "ContainerMetadataPath", cpath);
    darwin_xpc_write_kv_bool(&xw, "ContainerMetadataTransient", 0);
    darwin_xpc_end_container(&xw, md, 3u);
    darwin_xpc_write_kv_str(&xw, "ReplyPath", cpath);
    darwin_xpc_write_kv_str(&xw, "ReplyRelativePath", rel_path);
    darwin_xpc_write_kv_bool(&xw, "ReplyExisted", 1);
    darwin_xpc_write_kv_bool(&xw, "ReplyCacheable", 1);
    darwin_xpc_write_key(&xw, "ReplyContainersArray");
    size_t arr = darwin_xpc_begin_container(&xw, DARWIN_XPC_ARRAY, 1u);
    cm_write_container_dict(&xw, ident, cpath, cls, uid, uuid);
    darwin_xpc_end_container(&xw, arr, 1u);
    darwin_xpc_end_container(&xw, root, 12u);
    return xw.overflow ? 0 : xw.pos;
}
