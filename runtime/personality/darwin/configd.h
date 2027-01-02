#ifndef VMIA_CORE_TASK_DARWIN_CONFIGD_H
#define VMIA_CORE_TASK_DARWIN_CONFIGD_H

#include <stddef.h>
#include <stdint.h>

// Built-in minimal SCDynamicStore (com.apple.SystemConfiguration.configd) MIG
// responder. Pure core/ implementation with no host dependency so macOS guests
// running on macOS, Linux, or Windows hosts get a working SCDynamicStore.
enum {
    DARWIN_CONFIGD_OPEN = 20000,
    DARWIN_CONFIGD_LIST = 20008,
    DARWIN_CONFIGD_ADD = 20009,
    DARWIN_CONFIGD_GET = 20010,
    DARWIN_CONFIGD_SET = 20011,
    DARWIN_CONFIGD_REMOVE = 20012,
    DARWIN_CONFIGD_ADD_S = 20014,
    DARWIN_CONFIGD_GET_M = 20016,
    DARWIN_CONFIGD_SET_M = 20017,
    DARWIN_CONFIGD_NOTIFY_ADD = 20018,
    DARWIN_CONFIGD_NOTIFY_REMOVE = 20019,
    DARWIN_CONFIGD_NOTIFY_CHANGES = 20020,
    DARWIN_CONFIGD_NOTIFY_VIA_PORT = 20021,
    DARWIN_CONFIGD_NOTIFY_CANCEL = 20024,
    DARWIN_CONFIGD_NOTIFY_SET = 20025,
    DARWIN_CONFIGD_NOTIFY_VIA_FD = 20026,

    DARWIN_SC_STATUS_OK = 0,
    DARWIN_SC_STATUS_NO_KEY = 1008,
    DARWIN_SC_STATUS_INVALID_ARGUMENT = 1002,
};

// Look up a static XML plist value for a well-known SCDynamicStore key.
// Returns NULL if the key is not present (caller should report kSCStatusNoKey).
const char *darwin_configd_lookup_key(const char *key, size_t key_len, size_t *out_len);
const char *darwin_configd_empty_array_plist(size_t *out_len);
const char *darwin_configd_empty_dict_plist(size_t *out_len);

// Encode MIG replies into `out` (must hold at least 72 bytes). Return total byte
// size including the 8-byte Mach trailer.
size_t darwin_configd_open_reply(void *out, uint32_t local_port, uint32_t session_port, int32_t sc_status);
size_t darwin_configd_simple_reply(void *out, uint32_t local_port, int32_t req_id,
                                   int with_instance, int32_t sc_status);
size_t darwin_configd_ool_reply(void *out, uint32_t local_port, int32_t req_id,
                                int with_instance, uint64_t ool_addr, uint32_t ool_size, int32_t sc_status);

// Handle one @XPC v5 request to com.apple.SystemConfiguration.NetworkInformation[_sim]
// (request_op = 0x20001 -> { "configuration": <nwi_state bytes> }).
size_t darwin_nwi_handle_xpc(const void *xpc_in, size_t xpc_in_len, void *out_buf, size_t out_cap);

#endif
