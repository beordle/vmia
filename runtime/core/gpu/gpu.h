#ifndef VMIA_CORE_GPU_H
#define VMIA_CORE_GPU_H

#include <stddef.h>
#include <stdint.h>

enum {
    VMIA_GPU_PROTOCOL_VERSION = 1,
    VMIA_GPU_INIT_HANDLES = 4096,
    VMIA_GPU_MAX_HANDLES = 65536,
    VMIA_GPU_MAX_COLOR_ATTACHMENTS = 8,
    VMIA_GPU_NAME_MAX = 128,
    VMIA_GPU_TRACE_RING_SIZE = 128,
};

typedef struct {
    uint64_t ts_ns;
    uint32_t op;
    int32_t status; // 1 = IN-FLIGHT, 0 = OK, <0 = error
    uint32_t dur_us;
    uint32_t handle;
    uint64_t arg0;
    uint64_t arg1;
} VmiaGpuTraceEntry;

typedef struct {
    _Atomic uint64_t head;
    _Atomic uint64_t total_ops;
    _Atomic uint64_t total_submits;
    _Atomic uint64_t total_errors;
    VmiaGpuTraceEntry entries[VMIA_GPU_TRACE_RING_SIZE];
} KernelGpuTraceRing;

// Standardized high-level virtual GPU opcodes (shared across Darwin VMIAMetal and future Linux guests).
enum VmiaGpuOp {
    VMIA_GPU_OP_GET_CAPS = 1,
    VMIA_GPU_OP_CREATE_BUFFER = 2,
    VMIA_GPU_OP_DESTROY_OBJECT = 3,
    VMIA_GPU_OP_CREATE_TEXTURE = 4,
    VMIA_GPU_OP_CREATE_LIBRARY = 5,
    VMIA_GPU_OP_CREATE_RENDER_PIPELINE = 6,
    VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE = 7,
    VMIA_GPU_OP_CREATE_SAMPLER = 8,
    VMIA_GPU_OP_CREATE_DEPTH_STENCIL = 9,
    VMIA_GPU_OP_SUBMIT = 10,
    VMIA_GPU_OP_WAIT_FENCE = 11,
    VMIA_GPU_OP_GET_FUNCTION_TYPE = 12,
    VMIA_GPU_OP_CREATE_FUNCTION = 13,
    VMIA_GPU_OP_UPLOAD_TEXTURE = 14,
    VMIA_GPU_OP_CREATE_FENCE = 15,
    VMIA_GPU_OP_READ_TEXTURE = 16,
    VMIA_GPU_OP_CREATE_TILE_PIPELINE = 17,
    VMIA_GPU_OP_CREATE_EVENT = 18,
    VMIA_GPU_OP_EVENT_OP = 19,
    VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS = 20,
    VMIA_GPU_OP_CREATE_VISIBLE_FUNC_TABLE = 21,
    VMIA_GPU_OP_GET_FUNC_HANDLE = 22,
    VMIA_GPU_OP_SET_VISIBLE_FUNC = 23,
    VMIA_GPU_OP_CREATE_ICB = 24,
    VMIA_GPU_OP_CREATE_STITCHED_LIBRARY = 25,
    VMIA_GPU_OP_GET_ARGBUF_LAYOUT = 26,
    VMIA_GPU_OP_GET_FUNC_REFLECTION = 27,
};

enum VmiaGpuStitchNodeKind {
    VMIA_GPU_STITCH_NODE_FUNCTION = 1,
    VMIA_GPU_STITCH_NODE_EARLY_RETURN = 2,
    VMIA_GPU_STITCH_NODE_FUNCTION_SPI = 3,
    VMIA_GPU_STITCH_NODE_INPUT = 4,
    VMIA_GPU_STITCH_NODE_BUILTIN_TPIG = 5,
    VMIA_GPU_STITCH_NODE_BUILTIN_TPITG = 6,
    VMIA_GPU_STITCH_NODE_INPUT_BUFFER = 7,
    VMIA_GPU_STITCH_NODE_INPUT_BUFFER_ADDR = 8,
    VMIA_GPU_STITCH_NODE_INPUT_TEXTURE = 9,
    VMIA_GPU_STITCH_NODE_INPUT_SAMPLER = 10,
    VMIA_GPU_STITCH_NODE_INPUT_THREADGROUP = 11,
    VMIA_GPU_STITCH_NODE_INPUT_IMAGEBLOCK = 12,
};

enum {
    VMIA_GPU_STITCH_MAGIC = 0x53544348u, // "STCH"
    VMIA_GPU_STITCH_DESC_SPI = 1u << 0,
    VMIA_GPU_STITCH_GRAPH_SPI = 1u << 0,
    VMIA_GPU_STITCH_ATTR_ALWAYS_INLINE = 1u << 0,
    VMIA_GPU_STITCH_ATTR_KERNEL = 1u << 1,
    VMIA_GPU_STITCH_NODE_DEREF = 1u << 0,
    VMIA_GPU_STITCH_NODE_IS_EARLY_RETURN = 1u << 1,
};

typedef struct {
    uint32_t magic;
    uint32_t flags;
    uint64_t options;
    uint32_t function_count;
    uint32_t graph_count;
} VmiaGpuStitchedHeader;

typedef struct {
    uint32_t flags;
    uint32_t attr_mask;
    uint32_t name_len;
    uint32_t total_node_count;
    uint32_t graph_node_count;
    int32_t output_node_index;
} VmiaGpuStitchedGraphHeader;

typedef struct {
    uint32_t kind;
    uint32_t flags;
    uint64_t value0;
    uint64_t value1;
    uint32_t name_len;
    uint32_t arg_count;
    uint32_t ctrl_dep_count;
    uint32_t reserved;
} VmiaGpuStitchedNodeHeader;

enum VmiaGpuObjectKind {
    VMIA_GPU_OBJ_NONE = 0,
    VMIA_GPU_OBJ_BUFFER = 1,
    VMIA_GPU_OBJ_TEXTURE = 2,
    VMIA_GPU_OBJ_LIBRARY = 3,
    VMIA_GPU_OBJ_RENDER_PIPELINE = 4,
    VMIA_GPU_OBJ_COMPUTE_PIPELINE = 5,
    VMIA_GPU_OBJ_SAMPLER = 6,
    VMIA_GPU_OBJ_DEPTH_STENCIL = 7,
    VMIA_GPU_OBJ_FUNCTION = 8,
    VMIA_GPU_OBJ_FENCE = 9,
    VMIA_GPU_OBJ_EVENT = 10,
    VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE = 11,
    VMIA_GPU_OBJ_FUNC_HANDLE = 12,
    VMIA_GPU_OBJ_ICB = 13,
};

// Batched command stream opcodes encoded into a single flat buffer per [MTLCommandBuffer commit].
enum VmiaGpuCmdOp {
    VMIA_GPU_CMD_NOP = 0,
    VMIA_GPU_CMD_BEGIN_RENDER_PASS = 1,
    VMIA_GPU_CMD_END_RENDER_PASS = 2,
    VMIA_GPU_CMD_SET_RENDER_PIPELINE = 3,
    VMIA_GPU_CMD_SET_DEPTH_STENCIL = 4,
    VMIA_GPU_CMD_SET_VIEWPORT = 5,
    VMIA_GPU_CMD_SET_SCISSOR = 6,
    VMIA_GPU_CMD_SET_CULL_MODE = 7,
    VMIA_GPU_CMD_SET_FRONT_FACING = 8,
    VMIA_GPU_CMD_SET_VERTEX_BUFFER = 9,
    VMIA_GPU_CMD_SET_VERTEX_BYTES = 10,
    VMIA_GPU_CMD_SET_FRAGMENT_BUFFER = 11,
    VMIA_GPU_CMD_SET_FRAGMENT_BYTES = 12,
    VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE = 13,
    VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER = 14,
    VMIA_GPU_CMD_DRAW_PRIMITIVES = 15,
    VMIA_GPU_CMD_DRAW_INDEXED = 16,
    VMIA_GPU_CMD_BLIT_COPY_BUF_TO_BUF = 17,
    VMIA_GPU_CMD_BLIT_FILL_BUF = 18,
    VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX = 19,
    VMIA_GPU_CMD_BEGIN_COMPUTE = 20,
    VMIA_GPU_CMD_END_COMPUTE = 21,
    VMIA_GPU_CMD_SET_COMPUTE_PIPELINE = 22,
    VMIA_GPU_CMD_SET_COMPUTE_BUFFER = 23,
    VMIA_GPU_CMD_SET_COMPUTE_BYTES = 24,
    VMIA_GPU_CMD_SET_COMPUTE_TEXTURE = 25,
    VMIA_GPU_CMD_DISPATCH_THREADGROUPS = 26,
    VMIA_GPU_CMD_SET_VERTEX_TEXTURE = 27,
    VMIA_GPU_CMD_SET_VERTEX_SAMPLER = 28,
    VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET = 29,
    VMIA_GPU_CMD_SET_FRAGMENT_BUFFER_OFFSET = 30,
    VMIA_GPU_CMD_SET_COMPUTE_BUFFER_OFFSET = 31,
    VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX = 32,
    VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF = 33,
    VMIA_GPU_CMD_SET_BLEND_COLOR = 34,
    VMIA_GPU_CMD_SET_STENCIL_REF = 35,
    VMIA_GPU_CMD_MEMORY_BARRIER = 36,
    VMIA_GPU_CMD_SET_COMPUTE_SAMPLER = 37,
    VMIA_GPU_CMD_SET_THREADGROUP_MEM = 38,
    VMIA_GPU_CMD_SET_IMAGEBLOCK_SIZE = 39,
    VMIA_GPU_CMD_DISPATCH_THREADS = 40,
    VMIA_GPU_CMD_SET_STAGE_IN_REGION = 41,
    VMIA_GPU_CMD_COMPUTE_BARRIER = 42,
    VMIA_GPU_CMD_BLIT_GENERATE_MIPMAPS = 43,
    VMIA_GPU_CMD_SET_TRIANGLE_FILL_MODE = 44,
    VMIA_GPU_CMD_SET_DEPTH_CLIP_MODE = 45,
    VMIA_GPU_CMD_SET_DEPTH_BIAS = 46,
    VMIA_GPU_CMD_SET_COLOR_STORE_ACTION = 47,
    VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION = 48,
    VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION = 49,
    VMIA_GPU_CMD_DRAW_INDIRECT = 50,
    VMIA_GPU_CMD_DRAW_INDEXED_INDIRECT = 51,
    VMIA_GPU_CMD_SET_VIEWPORTS = 52,
    VMIA_GPU_CMD_SET_SCISSOR_RECTS = 53,
    VMIA_GPU_CMD_SET_COLOR_STORE_ACTION_OPTS = 54,
    VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION_OPTS = 55,
    VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION_OPTS = 56,
    VMIA_GPU_CMD_SET_VISIBILITY_RESULT_MODE = 57,
    VMIA_GPU_CMD_DISPATCH_THREADGROUPS_INDIRECT = 58,
    VMIA_GPU_CMD_SET_STAGE_IN_REGION_INDIRECT = 59,
    VMIA_GPU_CMD_UPDATE_FENCE = 60,
    VMIA_GPU_CMD_WAIT_FENCE = 61,
    VMIA_GPU_CMD_SET_TILE_BUFFER = 62,
    VMIA_GPU_CMD_SET_TILE_BUFFER_OFFSET = 63,
    VMIA_GPU_CMD_SET_TILE_BYTES = 64,
    VMIA_GPU_CMD_SET_TILE_TEXTURE = 65,
    VMIA_GPU_CMD_SET_TILE_SAMPLER = 66,
    VMIA_GPU_CMD_SET_RENDER_THREADGROUP_MEM = 67,
    VMIA_GPU_CMD_DISPATCH_THREADS_PER_TILE = 68,
    VMIA_GPU_CMD_SIGNAL_EVENT = 69,
    VMIA_GPU_CMD_WAIT_EVENT = 70,
    VMIA_GPU_CMD_USE_RESOURCE = 71,
    VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_BUF = 72,
    VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_SCALE = 73,
    VMIA_GPU_CMD_DRAW_PATCHES = 74,
    VMIA_GPU_CMD_DRAW_INDEXED_PATCHES = 75,
    VMIA_GPU_CMD_SET_VERTEX_AMP_COUNT = 76,
    VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE = 77,
    VMIA_GPU_CMD_EXEC_ICB = 78,
    VMIA_GPU_CMD_RESET_ICB = 79,
    VMIA_GPU_CMD_COPY_ICB = 80,
    VMIA_GPU_CMD_OPT_ICB = 81,
};

// Fixed-width wire structure returned by VMIA_GPU_OP_GET_CAPS.
typedef struct {
    uint32_t protocol_version;
    uint32_t flags; // bit 0: has_host_backend, bit 1: unified_memory
    uint64_t max_buffer_length;
    uint32_t max_texture_dimension_2d;
    uint32_t max_threads_per_threadgroup;
    uint64_t recommended_max_working_set_size;
    uint64_t registry_id;
    char name[64];
} VmiaGpuCaps;

typedef struct {
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_element;
    uint32_t bytes_per_row;
    uint64_t offset;
    uint64_t size;
} VmiaGpuSurfacePlane;

typedef struct {
    uint32_t texture_type;
    uint32_t pixel_format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipmap_level_count;
    uint32_t sample_count;
    uint32_t array_length;
    uint32_t usage;
    uint32_t storage_mode;
    uint32_t bytes_per_row;
    uint32_t has_surface;
    uint64_t guest_pixels_addr; // optional IOSurface / backing plane base address in guest VA
    uint64_t pixels_size;
    uint32_t backing_buffer; // optional MTLBuffer handle for linear buffer-backed texture
    uint32_t parent_texture; // optional parent MTLTexture handle for texture view
    uint64_t buffer_offset;
    uint32_t base_level;
    uint32_t level_count;
    uint32_t base_slice;
    uint32_t slice_count;
    uint8_t swizzle[4]; // MTLTextureSwizzle (r, g, b, a)
    uint32_t has_swizzle;
    uint32_t surface_pixel_format;
    uint32_t surface_plane;
    uint32_t plane_count;
    VmiaGpuSurfacePlane planes[4];
} VmiaGpuTextureDesc;

typedef struct {
    uint32_t pixel_format;
    uint32_t blending_enabled;
    uint32_t rgb_blend_op;
    uint32_t alpha_blend_op;
    uint32_t src_rgb_factor;
    uint32_t dst_rgb_factor;
    uint32_t src_alpha_factor;
    uint32_t dst_alpha_factor;
    uint32_t write_mask;
} VmiaGpuColorAttachmentDesc;

typedef struct {
    uint32_t is_named;
    uint32_t index;
    uint32_t data_type;
    uint32_t data_len;
    char name[64];
    uint8_t data[64];
} VmiaGpuFuncConst;

typedef struct {
    uint32_t tile_library;
    uint32_t tile_function_handle;
    char tile_function[VMIA_GPU_NAME_MAX];
    uint32_t color_count;
    uint32_t color_formats[VMIA_GPU_MAX_COLOR_ATTACHMENTS];
    uint32_t sample_count;
    uint32_t threadgroup_size_matches_tile_size;
    uint32_t max_total_threads;
    uint32_t linked_function_count;
    uint32_t linked_is_private_mask;
    uint32_t linked_functions[16];
} VmiaGpuTilePipelineDesc;

typedef struct {
    uint32_t max_total_threads;
    uint32_t thread_execution_width;
    uint32_t static_tg_mem_or_imageblock;
    uint32_t reserved;
} VmiaGpuPipelineInfo;

typedef struct {
    uint32_t library;
    uint32_t const_count;
    uint32_t options;
    uint32_t reserved;
    char name[VMIA_GPU_NAME_MAX];
    char specialized_name[VMIA_GPU_NAME_MAX];
    // followed by const_count * VmiaGpuFuncConst
} VmiaGpuFunctionDesc;

typedef struct {
    uint32_t index;
    uint32_t format;
    uint32_t offset;
    uint32_t buffer_index;
} VmiaGpuVertexAttrDesc;

typedef struct {
    uint32_t index;
    uint32_t stride;
    uint32_t step_function;
    uint32_t step_rate;
} VmiaGpuVertexLayoutDesc;

typedef struct {
    uint32_t vertex_library;
    uint32_t fragment_library;
    char vertex_function[VMIA_GPU_NAME_MAX];
    char fragment_function[VMIA_GPU_NAME_MAX];
    uint32_t color_count;
    VmiaGpuColorAttachmentDesc colors[VMIA_GPU_MAX_COLOR_ATTACHMENTS];
    uint32_t depth_format;
    uint32_t stencil_format;
    uint32_t sample_count;
    uint32_t vertex_function_handle;
    uint32_t fragment_function_handle;
    uint32_t vertex_attr_count;
    uint32_t vertex_layout_count;
    VmiaGpuVertexAttrDesc vertex_attrs[16];
    VmiaGpuVertexLayoutDesc vertex_layouts[16];
    uint32_t input_primitive_topology;
    uint32_t alpha_to_coverage;
    uint32_t alpha_to_one;
    uint32_t rasterization_enabled;
    uint32_t linked_function_count;
    uint32_t linked_is_private_mask;
    uint32_t linked_functions[16];
    uint32_t max_tessellation_factor;
    uint32_t tessellation_factor_scale_enabled;
    uint32_t tessellation_factor_format;
    uint32_t tessellation_control_point_index_type;
    uint32_t tessellation_factor_step_function;
    uint32_t tessellation_output_winding_order;
    uint32_t tessellation_partition_mode;
    uint32_t max_vertex_amplification_count;
    uint32_t support_icb;
    uint32_t rpd_reserved;
} VmiaGpuRenderPipelineDesc;

typedef struct {
    uint32_t library;
    uint32_t function_handle;
    char function_name[VMIA_GPU_NAME_MAX];
    uint32_t threadgroup_size_is_multiple;
    uint32_t max_total_threads;
    uint32_t linked_function_count;
    uint32_t linked_is_private_mask;
    uint32_t linked_functions[16];
    uint32_t stage_attr_count;
    uint32_t stage_layout_count;
    uint32_t stage_index_type;
    uint32_t stage_index_buffer_index;
    VmiaGpuVertexAttrDesc stage_attrs[16];
    VmiaGpuVertexLayoutDesc stage_layouts[16];
} VmiaGpuComputePipelineDesc;

typedef struct {
    uint32_t texture;
    uint32_t x, y, z, width, height, depth;
    uint32_t bytes_per_row;
    uint32_t bytes_per_image;
    uint32_t level, slice;
    uint32_t reserved;
    uint64_t guest_pixels_addr;
    uint64_t pixels_size;
} VmiaGpuTexUploadDesc;

typedef struct {
    uint32_t min_filter;
    uint32_t mag_filter;
    uint32_t mip_filter;
    uint32_t s_address;
    uint32_t t_address;
    uint32_t r_address;
    uint32_t max_anisotropy;
    uint32_t normalized_coords;
    float lod_min_clamp;
    float lod_max_clamp;
    uint32_t lod_average;
    uint32_t compare_function;
    uint32_t border_color;
    uint32_t has_lod_clamp;
} VmiaGpuSamplerDesc;

typedef struct {
    uint32_t enabled;
    uint32_t stencil_compare;
    uint32_t stencil_failure_op;
    uint32_t depth_failure_op;
    uint32_t depth_stencil_pass_op;
    uint32_t read_mask;
    uint32_t write_mask;
    uint32_t reserved;
} VmiaGpuStencilDesc;

typedef struct {
    uint32_t depth_compare;
    uint32_t depth_write_enabled;
    VmiaGpuStencilDesc front_stencil;
    VmiaGpuStencilDesc back_stencil;
} VmiaGpuDepthStencilDesc;

// Command stream wire structures (all 8-byte aligned).
typedef struct {
    uint32_t op;
    uint32_t size; // total bytes including header (multiple of 8)
} VmiaGpuCmdHeader;

typedef struct {
    uint32_t texture;
    uint32_t load_action;
    uint32_t store_action;
    uint32_t level;
    uint32_t slice;
    uint32_t depth_plane;
    uint32_t resolve_texture;
    uint32_t resolve_level;
    uint32_t resolve_slice;
    uint32_t resolve_depth_plane;
    double clear_r, clear_g, clear_b, clear_a;
} VmiaGpuPassColorAttachment;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t color_count;
    uint32_t depth_texture;
    uint32_t depth_load_action;
    uint32_t depth_store_action;
    double clear_depth;
    uint32_t stencil_texture;
    uint32_t stencil_load_action;
    uint32_t stencil_store_action;
    uint32_t clear_stencil;
    uint32_t depth_level;
    uint32_t depth_slice;
    uint32_t depth_resolve_texture;
    uint32_t depth_resolve_filter;
    uint32_t stencil_level;
    uint32_t stencil_slice;
    uint32_t stencil_resolve_texture;
    uint32_t stencil_resolve_filter;
    uint32_t render_target_width;
    uint32_t render_target_height;
    uint32_t render_target_array_length;
    uint32_t default_raster_sample_count;
    uint32_t visibility_result_buffer;
    uint32_t tile_width;
    uint32_t tile_height;
    uint32_t imageblock_sample_length;
    uint32_t threadgroup_memory_length;
    uint32_t sample_position_count;
    uint32_t rp_reserved;
    float sample_positions[8][2];
    VmiaGpuPassColorAttachment colors[VMIA_GPU_MAX_COLOR_ATTACHMENTS];
} VmiaGpuCmdBeginRenderPass;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t scope;
    uint32_t after_stages;
    uint32_t before_stages;
    uint32_t reserved;
} VmiaGpuCmdBarrier;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t handle;
    uint32_t reserved;
} VmiaGpuCmdHandle;

typedef struct {
    VmiaGpuCmdHeader hdr;
    double origin_x, origin_y, width, height, znear, zfar;
} VmiaGpuCmdViewport;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t x, y, width, height;
} VmiaGpuCmdScissor;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t value;
    uint32_t reserved;
} VmiaGpuCmdU32;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t handle;
    uint32_t index;
    uint64_t offset;
    uint64_t attribute_stride; // UINT64_MAX = unset (MTLAttributeStrideStatic / default)
} VmiaGpuCmdBindBuffer;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t index;
    uint32_t byte_length;
    uint64_t attribute_stride; // UINT64_MAX = unset
    // followed by byte_length bytes padded to 8
} VmiaGpuCmdBindBytes;

typedef struct {
    double origin_x, origin_y, width, height, znear, zfar;
} VmiaGpuViewportItem;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t count;
    uint32_t reserved;
    // followed by count * VmiaGpuViewportItem
} VmiaGpuCmdViewports;

typedef struct {
    uint32_t x, y, width, height;
} VmiaGpuScissorItem;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t count;
    uint32_t reserved;
    // followed by count * VmiaGpuScissorItem
} VmiaGpuCmdScissorRects;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t mode;
    uint32_t reserved;
    uint64_t offset;
} VmiaGpuCmdVisibilityMode;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t indirect_buffer;
    uint32_t tx, ty, tz;
    uint64_t indirect_offset;
} VmiaGpuCmdDispatchIndirect;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t indirect_buffer;
    uint32_t reserved;
    uint64_t indirect_offset;
} VmiaGpuCmdStageInIndirect;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t fence;
    uint32_t stages;
    uint32_t encoder_kind; // 0 = render, 1 = compute, 2 = blit
    uint32_t reserved;
} VmiaGpuCmdFenceOp;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t length;
    uint32_t offset;
    uint32_t index;
    uint32_t reserved;
} VmiaGpuCmdRenderTgMem;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t event;
    uint32_t reserved;
    uint64_t value;
} VmiaGpuCmdEventOp;

typedef struct {
    uint32_t command_types;
    uint32_t inherit_buffers;
    uint32_t inherit_pipeline_state;
    uint32_t max_vertex_buffer_bind_count;
    uint32_t max_fragment_buffer_bind_count;
    uint32_t max_kernel_buffer_bind_count;
    uint32_t max_command_count;
    uint32_t options;
} VmiaGpuIcbDesc;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t buffer;
    uint32_t instance_stride;
    uint64_t offset;
} VmiaGpuCmdTessFactorBuf;

typedef struct {
    VmiaGpuCmdHeader hdr;
    float scale;
    uint32_t reserved;
} VmiaGpuCmdFloat;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t number_of_patch_control_points;
    uint32_t patch_start;
    uint32_t patch_count;
    uint32_t patch_index_buffer;
    uint64_t patch_index_offset;
    uint32_t control_point_index_buffer;
    uint32_t instance_count;
    uint64_t control_point_index_offset;
    uint32_t base_instance;
    uint32_t reserved;
} VmiaGpuCmdDrawPatches;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t count;
    uint32_t has_mappings;
    uint32_t viewport_indices[4];
    uint32_t rt_array_indices[4];
} VmiaGpuCmdVertexAmp;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t table;
    uint32_t index;
    uint32_t stage; // 0=vertex, 1=fragment, 2=compute, 3=tile
    uint32_t reserved;
} VmiaGpuCmdBindVft;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t icb;
    uint32_t encoder_kind; // 0=render, 1=compute
    uint32_t range_loc;
    uint32_t range_len;
    uint32_t indirect_buffer;
    uint32_t reserved;
    uint64_t indirect_offset;
} VmiaGpuCmdExecIcb;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t src_icb;
    uint32_t dst_icb;
    uint32_t src_loc;
    uint32_t src_len;
    uint32_t dst_idx;
    uint32_t reserved;
} VmiaGpuCmdCopyIcb;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t resource;
    uint32_t resource_kind; // VMIA_GPU_OBJ_BUFFER or VMIA_GPU_OBJ_TEXTURE
    uint32_t usage;
    uint32_t stages;
    uint32_t encoder_kind; // 0 = render, 1 = compute
    uint32_t reserved;
} VmiaGpuCmdUseResource;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t handle;
    uint32_t index;
} VmiaGpuCmdBindSlot;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t handle;
    uint32_t index;
    float lod_min;
    float lod_max;
    uint32_t has_lod;
    uint32_t reserved;
} VmiaGpuCmdSamplerLod;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t a;
    uint32_t b;
} VmiaGpuCmdU32Pair;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t x, y, z;
    uint32_t w, h, d;
} VmiaGpuCmdRegion;

typedef struct {
    VmiaGpuCmdHeader hdr;
    float bias;
    float slope_scale;
    float clamp;
    uint32_t reserved;
} VmiaGpuCmdDepthBias;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t primitive_type;
    uint32_t indirect_buffer;
    uint64_t indirect_offset;
} VmiaGpuCmdDrawIndirect;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t primitive_type;
    uint32_t index_type;
    uint32_t index_buffer;
    uint32_t indirect_buffer;
    uint64_t index_offset;
    uint64_t indirect_offset;
} VmiaGpuCmdDrawIndexedIndirect;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t primitive_type;
    uint32_t vertex_start;
    uint32_t vertex_count;
    uint32_t instance_count;
    uint32_t base_instance;
    uint32_t reserved;
} VmiaGpuCmdDrawPrimitives;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t primitive_type;
    uint32_t index_count;
    uint32_t index_type;
    uint32_t index_buffer;
    uint64_t index_buffer_offset;
    uint32_t instance_count;
    int32_t base_vertex;
    uint32_t base_instance;
    uint32_t reserved;
} VmiaGpuCmdDrawIndexed;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t src_buffer;
    uint32_t dst_buffer;
    uint64_t src_offset;
    uint64_t dst_offset;
    uint64_t size;
} VmiaGpuCmdBlitCopyBuf;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t buffer;
    uint32_t value;
    uint64_t offset;
    uint64_t length;
} VmiaGpuCmdBlitFillBuf;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t src_texture;
    uint32_t dst_texture;
    uint32_t src_x, src_y, src_z, dst_x, dst_y, dst_z, width, height, depth;
    uint32_t src_level, src_slice, dst_level, dst_slice;
    uint32_t slice_count, level_count; // if > 0, use sliceCount/levelCount whole-texture copy
} VmiaGpuCmdBlitCopyTex;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t buffer;
    uint32_t texture;
    uint64_t buffer_offset;
    uint32_t bytes_per_row;
    uint32_t bytes_per_image;
    uint32_t x, y, z, width, height, depth;
    uint32_t level, slice;
    uint32_t options; // MTLBlitOption
    uint32_t reserved;
} VmiaGpuCmdBlitBufTex;

typedef struct {
    VmiaGpuCmdHeader hdr;
    float r, g, b, a;
} VmiaGpuCmdBlendColor;

typedef struct {
    VmiaGpuCmdHeader hdr;
    uint32_t gx, gy, gz;
    uint32_t tx, ty, tz;
} VmiaGpuCmdDispatch;

typedef struct {
    uint32_t kind;
    uint32_t flags;
    uint64_t size;
    void *backend_obj;
    // Snapshot replay metadata (freed on DESTROY_OBJECT / context_destroy).
    uint64_t param0;
    uint64_t param1;
    uint64_t param2;
    void *desc_data;
    uint32_t desc_size;
    void *pixel_data;
    uint32_t pixel_size;
    uint32_t pixel_bpr;
} KernelGpuObject;

typedef struct KernelGpuContext KernelGpuContext;

typedef struct {
    uint32_t field_id;
    uint32_t byte_offset;
    uint32_t byte_size;
    uint32_t kind; // 0=CONST, 1=BUFFER, 2=TEXTURE, 3=SAMPLER
} VmiaGpuArgBufField;

typedef struct {
    uint32_t encoded_length;
    uint32_t alignment;
    uint32_t field_count;
    uint32_t reserved;
    VmiaGpuArgBufField fields[32];
} VmiaGpuArgBufLayout;

typedef struct {
    uint32_t offset;
    uint32_t data_type; // MTLDataType
    uint32_t array_length;
    uint32_t _pad;
    char name[64];
} VmiaGpuReflMember;

typedef struct {
    uint32_t kind;          // MTLArgumentType: 0=Buffer, 2=Texture, 3=Sampler
    uint32_t index;         // Metal [[buffer(N)]]/[[texture(N)]]/[[sampler(N)]]
    uint32_t data_size;     // bufferDataSize
    uint32_t align;         // bufferAlignment
    uint32_t access;        // MTLArgumentAccess: 0=ReadOnly, 1=ReadWrite, 2=WriteOnly
    uint32_t data_type;     // bufferDataType (MTLDataType)
    uint32_t tex_type;      // MTLTextureType (2=2D, 3=2DArray, 5=Cube, 7=3D)
    uint32_t tex_data_type; // MTLDataType for texture
    uint32_t member_count;  // number of VmiaGpuReflMember immediately following
    uint32_t _pad;
    char name[64];
    char struct_name[64];   // C++/MSL struct type name (e.g. "coreimage::Destination")
} VmiaGpuReflArg;

typedef struct KernelGpuBackend {
    const char *name;
    void *(*context_create)(void);
    void (*context_destroy)(void *ctx);
    void (*get_caps)(void *ctx, VmiaGpuCaps *caps);
    void *(*buffer_create)(void *ctx, void *shared_host_va, uint64_t length, uint32_t options);
    int (*buffer_create_shared)(void *ctx, uint64_t length, uint32_t options, void **out_obj, int *out_fd,
                                uint64_t *out_mapped_size);
    void *(*texture_create)(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *desc, void *shared_pixels_host_va);
    void *(*texture_create_shared)(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *desc, int fd, uint64_t fd_offset,
                                   uint64_t fd_total_size);
    void *(*library_create)(void *ctx, const void *data, size_t size, int is_source);
    void *(*library_create_opts)(void *ctx, const void *data, size_t size, int is_source,
                                 uint32_t language_version, uint32_t compile_flags);
    void *(*stitched_library_create)(void *ctx, const KernelGpuContext *gctx, const void *data, size_t size);
    int (*library_get_functions)(void *ctx, void *lib_obj, char *out_buf, size_t out_cap, size_t *out_len);
    uint32_t (*get_function_type)(void *ctx, void *lib_obj, const char *name);
    int (*function_get_argbuf_layout)(void *ctx, void *fn_obj, uint32_t buf_index, VmiaGpuArgBufLayout *out);
    int (*function_get_reflection)(void *ctx, void *fn_obj, void *out_buf, size_t out_cap, size_t *out_len);
    void *(*function_create)(void *ctx, const KernelGpuContext *gctx, const VmiaGpuFunctionDesc *desc,
                             size_t desc_bytes, uint32_t *out_func_type);
    void *(*render_pipeline_create)(void *ctx, const KernelGpuContext *gctx, const VmiaGpuRenderPipelineDesc *desc);
    void *(*tile_pipeline_create)(void *ctx, const KernelGpuContext *gctx, const VmiaGpuTilePipelineDesc *desc,
                                  VmiaGpuPipelineInfo *out_info);
    void *(*compute_pipeline_create)(void *ctx, const KernelGpuContext *gctx, const VmiaGpuComputePipelineDesc *desc);
    void (*pipeline_get_info)(void *ctx, uint32_t kind, void *pso_obj, VmiaGpuPipelineInfo *out_info);
    void *(*sampler_create)(void *ctx, const VmiaGpuSamplerDesc *desc);
    void *(*depth_stencil_create)(void *ctx, const VmiaGpuDepthStencilDesc *desc);
    void *(*fence_create)(void *ctx);
    void *(*event_create)(void *ctx, int is_shared);
    int (*event_op)(void *ctx, void *event_obj, uint32_t op_kind, uint64_t value, uint64_t timeout_ms, uint64_t *out_val);
    void *(*vft_create)(void *ctx, const KernelGpuContext *gctx, uint32_t pso_handle, uint32_t pso_kind, uint32_t func_count);
    void *(*func_handle_get)(void *ctx, const KernelGpuContext *gctx, uint32_t pso_handle, uint32_t pso_kind, uint32_t fn_handle);
    int (*vft_set_func)(void *ctx, const KernelGpuContext *gctx, uint32_t vft_handle, uint32_t fh_handle, uint32_t index);
    void *(*icb_create)(void *ctx, const VmiaGpuIcbDesc *desc);
    void (*object_destroy)(void *ctx, uint32_t kind, void *backend_obj);
    int (*submit)(void *ctx, const KernelGpuContext *gctx, const void *cmd_bytes, size_t cmd_len, uint64_t *fence_out);
    int (*wait_fence)(void *ctx, uint64_t fence);
    int (*texture_upload)(void *ctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, const void *pixels);
    int (*texture_read)(void *ctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, void *out_pixels);
} KernelGpuBackend;

struct KernelGpuContext {
    const KernelGpuBackend *backend;
    void *backend_ctx;
    KernelGpuObject *objects;
    uint32_t capacity;
    uint32_t next_handle;
    uint64_t next_fence;
    uint64_t last_submitted_fence;
    uint64_t completed_fence;
    KernelGpuTraceRing *trace;
    uint8_t restored_pending;
};

// Callbacks provided by the ABI layer for guest VA translation and zero-copy shared fd mapping.
typedef struct {
    void *ctx;
    void *(*resolve_guest)(void *ctx, uint64_t guest_addr, size_t size);
    int (*resolve_surface_fd)(void *ctx, const VmiaGpuTextureDesc *desc, int *out_fd,
                              uint64_t *out_offset, uint64_t *out_total_size);
    uint64_t (*map_shared_fd)(void *ctx, int fd, uint64_t size);
    void (*close_fd)(void *ctx, int fd);
    uint64_t (*now_ns)(void *ctx);
} KernelGpuResolveOps;

void kernel_gpu_context_init(KernelGpuContext *ctx, const KernelGpuBackend *backend);
void kernel_gpu_context_destroy(KernelGpuContext *ctx);
void kernel_gpu_flush(KernelGpuContext *ctx);
void *kernel_gpu_lookup(const KernelGpuContext *ctx, uint32_t handle, uint32_t expected_kind);
const char *kernel_gpu_op_name(uint32_t op);
size_t kernel_gpu_trace_format(const KernelGpuContext *ctx, uint64_t now_ns, char *buf, size_t cap,
                               size_t max_entries);
int kernel_gpu_dispatch(KernelGpuContext *ctx, uint32_t op,
                        const KernelGpuResolveOps *resolve,
                        const uint64_t *in_scalars, uint32_t in_scalar_count,
                        const void *in_struct, size_t in_struct_size,
                        uint64_t *out_scalars, uint32_t *out_scalar_count,
                        void *out_struct, size_t *out_struct_size);

// Portable software KernelGpuBackend (core/gpu/gpu_soft.c): pure standard C, zero host OS deps.
extern const KernelGpuBackend kernel_gpu_soft_backend;

struct SnapshotWriter;
struct SnapshotReader;
void kernel_gpu_snapshot_save(KernelGpuContext *ctx, struct SnapshotWriter *out);
int kernel_gpu_snapshot_restore(KernelGpuContext *ctx, struct SnapshotReader *in);
int kernel_gpu_ensure_restored(KernelGpuContext *ctx, const KernelGpuBackend *backend,
                               const KernelGpuResolveOps *resolve);

#endif
