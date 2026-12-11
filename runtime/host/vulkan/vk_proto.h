#ifndef ELF_RUNTIME_HOST_VULKAN_VK_PROTO_H
#define ELF_RUNTIME_HOST_VULKAN_VK_PROTO_H

// Wire protocol for Vulkan API forwarding over virtio-gpu EXECBUFFER (HOST_GPU_CAPSET_VULKAN = 26).
// Shared by both native Vulkan/MoltenVK hosts and browser WebGPU hosts.
// Each command is 4-byte aligned, little-endian: [u32 opcode][u32 total_bytes][payload...].

#include <stdint.h>

enum {
    VK_PROTO_VERSION = 1,
    VK_CAPSET_ID = 26, // matches HOST_GPU_CAPSET_VULKAN in core/host_gpu.h
    VK_CMD_HEADER_BYTES = 8,
    VK_MAX_BINDINGS = 32,
};

typedef enum VkWireOpcode {
    VK_OP_SET_REPLY_BLOB = 1,          // u32 res_id: bind guest-backed blob for synchronous replies
    VK_OP_GET_DEVICE_INFO = 2,         // -> reply: VkWireDeviceInfo [roundtrip]
    VK_OP_CREATE_BUFFER = 10,          // u32 buf_id, u32 usage, u64 size
    VK_OP_DESTROY_BUFFER = 11,         // u32 buf_id
    VK_OP_WRITE_BUFFER = 12,           // u32 buf_id, u32 len, u64 offset, bytes[len]
    VK_OP_READ_BUFFER = 13,            // u32 buf_id, u32 len, u64 offset -> reply: u32 len + bytes [roundtrip]
    VK_OP_COPY_BUFFER = 14,            // u32 src_id, u32 dst_id, u64 src_off, u64 dst_off, u64 size
    VK_OP_CREATE_SHADER = 20,          // u32 shader_id, u32 code_bytes + u32 spirv[...]
    VK_OP_DESTROY_SHADER = 21,         // u32 shader_id
    VK_OP_CREATE_COMPUTE_PIPELINE = 22,// u32 pipe_id, u32 shader_id, u32 entry_len + entry_bytes
    VK_OP_DESTROY_PIPELINE = 23,       // u32 pipe_id
    VK_OP_DISPATCH = 30,               // u32 pipe_id, u32 gx, u32 gy, u32 gz, u32 nbind, u32 push_len,
                                       //   VkWireBinding[nbind], push_bytes[push_len]
    VK_OP_WAIT_IDLE = 31,              // -> reply: i32 vk_result [roundtrip]
} VkWireOpcode;

typedef struct {
    uint32_t api_version;
    uint32_t vendor_id;
    uint32_t device_id;
    uint32_t device_type; // VkPhysicalDeviceType (1=integrated, 2=discrete, 3=virtual)
    uint32_t max_workgroup_count[3];
    uint32_t max_workgroup_size[3];
    uint32_t max_workgroup_invocations;
    uint32_t max_push_constant_size;
    uint64_t memory_heap_size;
    char device_name[256];
} VkWireDeviceInfo;

typedef struct {
    uint32_t binding;
    uint32_t buf_id;
    uint64_t offset;
    uint64_t range;
} VkWireBinding;

#endif
