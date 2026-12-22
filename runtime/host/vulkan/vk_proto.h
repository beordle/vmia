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
    VK_MAX_COLOR_ATTACHMENTS = 4,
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
    // Vulkan 1.1 Graphics opcodes (for Mesa Zink & native Vulkan graphics apps)
    VK_OP_CREATE_IMAGE = 40,           // u32 img_id, u32 width, u32 height, u32 vk_format, u32 usage
    VK_OP_DESTROY_IMAGE = 41,          // u32 img_id
    VK_OP_CREATE_SAMPLER = 42,         // u32 samp_id, u32 mag, u32 min, u32 addr_u, u32 addr_v
    VK_OP_DESTROY_SAMPLER = 43,        // u32 samp_id
    VK_OP_COPY_BUFFER_TO_IMAGE = 44,   // u32 buf_id, u32 img_id, u32 width, u32 height, u32 bytes_per_row
    VK_OP_CREATE_GRAPHICS_PIPELINE = 45,// VkWireGraphicsPipelineDesc
    VK_OP_BEGIN_RENDER_PASS = 46,      // VkWireRenderPassBegin
    VK_OP_END_RENDER_PASS = 47,        // (empty)
    VK_OP_DRAW = 48,                   // u32 pipe_id, u32 vcnt, u32 icnt, u32 first_v, u32 first_i, u32 nvbuf, u32 nbind, u32 vbufs[nvbuf], VkWireBinding[nbind]
    VK_OP_DRAW_INDEXED = 49,           // u32 pipe_id, u32 idx_cnt, u32 icnt, u32 first_idx, i32 voff, u32 first_i, u32 ibuf_id, u32 idx_type, u32 nvbuf, u32 nbind, u32 vbufs[nvbuf], VkWireBinding[nbind]
    VK_OP_EXPORT_IMAGE = 50,           // u32 img_id, u32 gpu_res_id: bind Vulkan image to virtio-gpu resource for zero-copy display
    VK_OP_SET_VIEWPORT = 51,           // f32 x, y, w, h, min_depth, max_depth
    VK_OP_SET_SCISSOR = 52,            // i32 x, y, u32 w, h
    VK_OP_SET_STENCIL_REF = 53,        // u32 ref
    VK_OP_BLIT_IMAGE = 54,             // u32 src, dst; i32 sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1; u32 filter
    VK_OP_RESOLVE_IMAGE = 55,          // u32 src, dst, width, height
    VK_OP_COPY_IMAGE_TO_BUFFER = 56,   // u32 img_id, buf_id, x, y, w, h, bytes_per_row, dst_off
    VK_OP_DRAW_INDIRECT = 57,          // u32 pipe_id, ind_buf_id, u64 ind_off, u32 draw_cnt, stride, nvbuf, nbind, u32 vbufs[nvbuf*2], VkWireBinding[nbind]
    VK_OP_DRAW_INDEXED_INDIRECT = 58,  // u32 pipe_id, ind_buf_id, u64 ind_off, u32 draw_cnt, stride, ibuf_id, idx_type, nvbuf, nbind, u32 vbufs[nvbuf*2], VkWireBinding[nbind]
    VK_OP_SET_BLEND_CONSTANTS = 59,    // f32 r, g, b, a
    VK_OP_SET_DEPTH_BIAS = 60,         // f32 constant_factor, clamp, slope_factor
} VkWireOpcode;

typedef struct {
    uint32_t binding;
    uint32_t stride;
    uint32_t input_rate; // 0=vertex, 1=instance
} VkWireVertexBinding;

typedef struct {
    uint32_t location;
    uint32_t binding;
    uint32_t format; // VkFormat
    uint32_t offset;
} VkWireVertexAttrib;

typedef struct {
    uint8_t blend_enable;
    uint8_t src_color_factor; // VkBlendFactor
    uint8_t dst_color_factor;
    uint8_t color_blend_op;   // VkBlendOp
    uint8_t src_alpha_factor;
    uint8_t dst_alpha_factor;
    uint8_t alpha_blend_op;
    uint8_t write_mask;       // VkColorComponentFlags (0xF = RGBA)
} VkWireBlendState;

typedef struct {
    uint8_t fail_op;       // VkStencilOp
    uint8_t pass_op;
    uint8_t depth_fail_op;
    uint8_t compare_op;    // VkCompareOp
} VkWireStencilFace;

typedef struct {
    uint32_t pipe_id;
    uint32_t vs_shader_id;
    uint32_t fs_shader_id;
    uint32_t color_format;
    uint32_t depth_format;
    uint32_t topology;
    uint32_t cull_mode;
    uint32_t flags; // bit0=blend, bit1=depth_test, bit2=depth_write
    uint32_t num_vbindings;
    uint32_t num_vattribs;
    VkWireVertexBinding vbindings[8];
    VkWireVertexAttrib vattribs[16];
    // Extended raster / depth-stencil / blend / MRT state (offset 392)
    uint32_t front_face;       // 0=CCW, 1=CW
    uint32_t depth_compare_op; // VkCompareOp (0..7); 0 when unset -> LESS_OR_EQUAL(3)
    uint32_t color_count;      // 1..4 (0 -> legacy 1 using color_format)
    uint32_t color_formats[VK_MAX_COLOR_ATTACHMENTS];
    VkWireBlendState blend_states[VK_MAX_COLOR_ATTACHMENTS];
    uint32_t stencil_enable;
    uint32_t stencil_read_mask;
    uint32_t stencil_write_mask;
    VkWireStencilFace stencil_front;
    VkWireStencilFace stencil_back;
    float depth_bias_const;
    float depth_bias_slope;
} VkWireGraphicsPipelineDesc;

typedef struct {
    uint32_t color_img_id;
    uint32_t depth_img_id;
    uint32_t flags; // bit0=clear_color0, bit1=clear_depth, bit2=clear_stencil
    float clear_r, clear_g, clear_b, clear_a;
    float clear_depth;
    // Extended MRT + Stencil clear (offset 32)
    uint32_t color_count; // 0 or 1 -> single color_img_id; 2..4 -> extra_color_img_ids[0..color_count-2]
    uint32_t clear_stencil;
    uint32_t extra_color_img_ids[VK_MAX_COLOR_ATTACHMENTS - 1];
    uint32_t color_clear_mask; // bit i = clear color attachment i
    float extra_clear_colors[VK_MAX_COLOR_ATTACHMENTS - 1][4];
} VkWireRenderPassBegin;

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
