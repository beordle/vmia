#include <metal_stdlib>
using namespace metal;

// ---- Shared fullscreen triangle vertex shader ----
struct VOut {
    float4 pos [[position]];
    float2 uv;
    float4 col;
};

vertex VOut vs_fullscreen(uint vid [[vertex_id]]) {
    float2 p = float2((vid == 1) ? 3.0f : -1.0f, (vid == 2) ? 3.0f : -1.0f);
    VOut o;
    o.pos = float4(p, 0.0f, 1.0f);
    // Metal NDC (-1,-1) bottom-left -> texture UV (0,1) bottom-left, (0,0) top-left
    o.uv = float2(p.x * 0.5f + 0.5f, 0.5f - p.y * 0.5f);
    o.col = float4(o.uv, 1.0f - o.uv.x, 1.0f);
    return o;
}

// ---- Test 2: Vertex stage_in with mixed formats + non-zero buffer offset ----
struct StageInV {
    float2 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
    uchar4 norm_u8 [[attribute(2)]];
    half2  h2 [[attribute(3)]];
};

vertex VOut vs_stage_in(StageInV in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(in.h2);
    o.col = float4(in.col.rg, float(in.norm_u8.b) / 255.0f, float(in.norm_u8.a) / 255.0f);
    return o;
}

fragment float4 fs_color_uv(VOut in [[stage_in]]) {
    return float4(in.col.r, in.col.g, in.col.b * 0.5f + in.uv.x * 0.5f, 1.0f);
}

// ---- Test 3: Indexed + instanced draw ----
struct InstV {
    float2 pos;
    float2 pad;
};
struct InstData {
    float2 offset;
    float2 scale;
    float4 color;
};

vertex VOut vs_indexed_inst(const device InstV *verts [[buffer(0)]],
                            const device InstData *insts [[buffer(1)]],
                            uint vid [[vertex_id]],
                            uint iid [[instance_id]]) {
    VOut o;
    float2 p = verts[vid].pos * insts[iid].scale + insts[iid].offset;
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv = p * 0.5f + 0.5f;
    o.col = insts[iid].color;
    return o;
}

fragment float4 fs_solid(VOut in [[stage_in]]) {
    return in.col;
}

// ---- Test 4: Viewport / Scissor / Winding / Culling ----
vertex VOut vs_tri_list(const device float4 *pos_col [[buffer(0)]],
                        uint vid [[vertex_id]]) {
    VOut o;
    float4 v = pos_col[vid * 2u];
    o.pos = float4(v.xyz, 1.0f);
    o.uv = v.xy;
    o.col = pos_col[vid * 2u + 1u];
    return o;
}

// ---- Test 5: Blend modes (uses vs_tri_list + fs_solid) ----

// ---- Test 6: Depth & Stencil (uses vs_tri_list + fs_solid) ----

// ---- Test 7: MRT (2 color attachments) ----
struct MrtOut {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};

fragment MrtOut fs_mrt(VOut in [[stage_in]]) {
    MrtOut o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.25f, 1.0f);
    o.c1 = float4(1.0f - in.uv.x, 0.75f, in.uv.y, 1.0f);
    return o;
}

// ---- Test 8: MSAA 4x resolve (rotated diagonal triangles using vs_tri_list + fs_solid) ----

// ---- Test 9: Texture 2D sampling modes (address modes, linear/nearest, unnormalized, constexpr sampler) ----
struct SampleParams {
    float2 scale;
    float2 bias;
    uint   mode; // 0: external sampler norm, 1: external sampler unnorm, 2: constexpr repeat+linear, 3: constexpr clamp_zero+nearest
};

fragment float4 fs_sample_2d(VOut in [[stage_in]],
                             texture2d<float> tex [[texture(0)]],
                             sampler ext_smp [[sampler(0)]],
                             constant SampleParams &p [[buffer(0)]]) {
    constexpr sampler smp_rep(address::repeat, filter::linear);
    constexpr sampler smp_cz(address::clamp_to_zero, filter::nearest);
    float2 c = in.uv * p.scale + p.bias;
    if (p.mode == 0u) return tex.sample(ext_smp, c);
    if (p.mode == 1u) return tex.sample(ext_smp, c); // unnormalized pixel coords
    if (p.mode == 2u) return tex.sample(smp_rep, c);
    return tex.sample(smp_cz, c);
}

// ---- Test 10: Texture formats & sRGB ----
fragment float4 fs_sample_plain(VOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]],
                                sampler smp [[sampler(0)]]) {
    float4 c = tex.sample(smp, in.uv);
    return float4(c.rgb, 1.0f);
}

fragment float4 fs_sample_r_rg(VOut in [[stage_in]],
                               texture2d<float> tex_r [[texture(0)]],
                               texture2d<float> tex_rg [[texture(1)]],
                               sampler smp [[sampler(0)]]) {
    float r = tex_r.sample(smp, in.uv).r;
    float2 rg = tex_rg.sample(smp, in.uv).rg;
    return float4(r, rg.x, rg.y, 1.0f);
}

// ---- Test 11: Mipmap LOD sampling ----
fragment float4 fs_sample_lod(VOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]],
                              sampler smp [[sampler(0)]]) {
    // 4 quadrants: mip 0, mip 1, mip 2, mip 3
    float lod = (in.uv.x > 0.5f ? 1.0f : 0.0f) + (in.uv.y > 0.5f ? 2.0f : 0.0f);
    float2 local_uv = fract(in.uv * 2.0f);
    return tex.sample(smp, local_uv, level(lod));
}

// ---- Test 12: Texture2DArray + TextureCube ----
fragment float4 fs_sample_array_cube(VOut in [[stage_in]],
                                     texture2d_array<float> arr [[texture(0)]],
                                     texturecube<float> cube [[texture(1)]],
                                     sampler smp [[sampler(0)]]) {
    if (in.uv.y < 0.5f) {
        uint slice = uint(clamp(floor(in.uv.x * 4.0f), 0.0f, 3.0f));
        float2 luv = float2(fract(in.uv.x * 4.0f), in.uv.y * 2.0f);
        return arr.sample(smp, luv, slice);
    } else {
        // Sample 6 faces along X
        uint face = uint(clamp(floor(in.uv.x * 6.0f), 0.0f, 5.0f));
        float2 fuv = float2(fract(in.uv.x * 6.0f), (in.uv.y - 0.5f) * 2.0f) * 2.0f - 1.0f;
        float3 dir;
        if (face == 0u)      dir = float3( 1.0f, -fuv.y, -fuv.x);
        else if (face == 1u) dir = float3(-1.0f, -fuv.y,  fuv.x);
        else if (face == 2u) dir = float3( fuv.x,  1.0f,  fuv.y);
        else if (face == 3u) dir = float3( fuv.x, -1.0f, -fuv.y);
        else if (face == 4u) dir = float3( fuv.x, -fuv.y,  1.0f);
        else                 dir = float3(-fuv.x, -fuv.y, -1.0f);
        return cube.sample(smp, dir);
    }
}

// ---- Test 13: tex.read() + get_width()/get_height() ----
fragment float4 fs_tex_read(VOut in [[stage_in]],
                            texture2d<float> tex [[texture(0)]]) {
    uint w = tex.get_width();
    uint h = tex.get_height();
    uint2 coord = uint2(clamp(uint(in.uv.x * float(w)), 0u, w - 1u),
                        clamp(uint(in.uv.y * float(h)), 0u, h - 1u));
    return tex.read(coord);
}

// ---- Test 14: MSL math builtins + derivatives (dfdx/dfdy) ----
fragment float4 fs_math_builtins(VOut in [[stage_in]]) {
    float x = in.uv.x;
    float y = in.uv.y;
    float r = saturate(sin(x * 6.2831853f) * 0.5f + 0.5f) * 0.5f +
              saturate(pow(max(y, 0.001f), 1.7f)) * 0.5f;
    float g = saturate(smoothstep(0.15f, 0.85f, length(in.uv - 0.5f) * 1.4f)) * 0.5f +
              saturate(fma(fract(x * 4.0f), 0.7f, exp2(-y * 3.0f) * 0.3f)) * 0.5f;
    float3 n = normalize(float3(x - 0.5f, y - 0.5f, 0.5f));
    float3 rf = reflect(float3(0.0f, 0.0f, -1.0f), n);
    float b = saturate(dot(rf, normalize(float3(0.3f, 0.6f, 0.7f))) * 0.5f + 0.5f);
    // Include derivative check in low bits
    float d = saturate((abs(dfdx(x)) + abs(dfdy(y))) * 16.0f);
    return float4(r, g, mix(b, d, 0.25f), 1.0f);
}

// ---- Test 15: half / packed_float3 / setFragmentBytes small struct ----
struct HalfParams {
    packed_float3 bias;
    half          gain;
    uchar4        tint;
};

fragment float4 fs_half_packed(VOut in [[stage_in]],
                               constant HalfParams &hp [[buffer(0)]]) {
    half2 huv = half2(in.uv);
    half4 hc = half4(huv.x, huv.y, half(1.0h) - huv.x * huv.y, half(1.0h));
    hc.rgb = hc.rgb * hp.gain + half3(hp.bias);
    half4 tint = half4(hp.tint) / half(255.0h);
    return float4(float3(saturate(mix(hc.rgb, tint.rgb, half(0.35h)))), 1.0f);
}

// ---- Test 16: Structured CFG (nested if/else, loops with break/continue, switch, discard) ----
fragment float4 fs_control_flow(VOut in [[stage_in]]) {
    // Discard a small diamond in the center
    float2 d = abs(in.uv - 0.5f);
    if (d.x + d.y < 0.15f) {
        discard_fragment();
    }
    int cell = int(floor(in.uv.x * 4.0f)) + int(floor(in.uv.y * 4.0f)) * 4;
    float acc = 0.0f;
    for (int i = 0; i < 8; ++i) {
        if ((i & 1) == 0) continue;
        acc += float(i) * 0.04f;
        if (i > (cell & 7)) break;
    }
    float3 col;
    switch (cell & 3) {
        case 0:  col = float3(acc, 0.2f, 0.8f); break;
        case 1:  col = float3(0.2f, acc, 0.7f); break;
        case 2:  col = float3(0.8f, 0.3f, acc); break;
        default: col = float3(acc, acc * 0.5f, 1.0f - acc); break;
    }
    return float4(saturate(col), 1.0f);
}

// ---- Test 17: Function constants ----
constant bool  kUseInvert [[function_constant(0)]];
constant int   kMode      [[function_constant(1)]];
constant float kScale     [[function_constant(2)]];

fragment float4 fs_func_const(VOut in [[stage_in]]) {
    float2 u = in.uv * kScale;
    float3 c = (kMode == 1) ? float3(u.x, u.y, 0.5f) : float3(u.y, 0.5f, u.x);
    if (kUseInvert) c = 1.0f - c;
    return float4(saturate(c), 1.0f);
}

// ---- Test 18: Compute buffers + threadgroup shared memory + barrier + atomics ----
kernel void cs_reduce_atomic(const device uint *in_buf [[buffer(0)]],
                             device uint *out_buf [[buffer(1)]],
                             device atomic_uint *global_sum [[buffer(2)]],
                             uint gid [[thread_position_in_grid]],
                             uint tid [[thread_position_in_threadgroup]],
                             uint tgid [[threadgroup_position_in_grid]]) {
    threadgroup uint shared[64];
    uint v = in_buf[gid];
    shared[tid] = v;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    // Reverse within threadgroup and accumulate
    uint partner = shared[63u - tid];
    out_buf[gid] = v * 3u + partner + tgid * 7u;
    atomic_fetch_add_explicit(global_sum, v, memory_order_relaxed);
}

// ---- Test 19: Compute 2D image read + write (3x3 box blur) ----
kernel void cs_image_blur(texture2d<float, access::read>  src [[texture(0)]],
                          texture2d<float, access::write> dst [[texture(1)]],
                          uint2 gid [[thread_position_in_grid]]) {
    uint w = src.get_width();
    uint h = src.get_height();
    if (gid.x >= w || gid.y >= h) return;
    float4 sum = float4(0.0f);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            uint2 p = uint2(clamp(int(gid.x) + dx, 0, int(w) - 1),
                            clamp(int(gid.y) + dy, 0, int(h) - 1));
            sum += src.read(p);
        }
    }
    dst.write(sum / 9.0f, gid);
}

// ============================================================================
// Wave 2: Advanced Metal -> Vulkan Differential Tests (Tests 21..32)
// ============================================================================

// ---- Test 21: Texture3D trilinear sampling ----
fragment float4 fs_sample_3d(VOut in [[stage_in]],
                             texture3d<float> tex3d [[texture(0)]],
                             sampler smp [[sampler(0)]]) {
    // 4 Z slices tiled as 2x2 quadrants with fractional Z interpolation
    float z = (in.uv.x > 0.5f ? 0.35f : 0.10f) + (in.uv.y > 0.5f ? 0.45f : 0.0f);
    float2 luv = fract(in.uv * 2.0f);
    return tex3d.sample(smp, float3(luv, z));
}

// ---- Test 22: Shadow map depth2d::sample_compare ----
fragment float4 fs_shadow_compare(VOut in [[stage_in]],
                                  depth2d<float> shadow [[texture(0)]],
                                  sampler cmp_smp [[sampler(0)]]) {
    // Compare reference depth varying along X against the rendered depth ramp
    float ref_d = in.uv.x;
    float lit = shadow.sample_compare(cmp_smp, in.uv, ref_d);
    return float4(lit, in.uv.y, 1.0f - lit, 1.0f);
}

// ---- Test 23: texture2d::gather (all 4 components) ----
fragment float4 fs_tex_gather(VOut in [[stage_in]],
                              texture2d<float> tex [[texture(0)]],
                              sampler smp [[sampler(0)]]) {
    float4 gx = tex.gather(smp, in.uv, int2(0), component::x);
    float4 gy = tex.gather(smp, in.uv, int2(0), component::y);
    float4 gz = tex.gather(smp, in.uv, int2(0), component::z);
    // Combine gather lanes deterministically
    float r = dot(gx, float4(0.25f));
    float g = dot(gy, float4(0.25f));
    float b = dot(gz, float4(0.25f));
    return float4(r, g, b, 1.0f);
}

// ---- Test 24 & 25: HDR Float16 / Float32 render target write + tone-map read ----
fragment float4 fs_hdr_write(VOut in [[stage_in]]) {
    // Values outside [0, 1] including > 1.0 and negative to verify true float RT
    return float4(in.uv.x * 4.0f - 1.0f, in.uv.y * 3.0f, (in.uv.x + in.uv.y) * 2.0f, 1.0f);
}

fragment float4 fs_hdr_tonemap(VOut in [[stage_in]],
                               texture2d<float> hdr [[texture(0)]],
                               sampler smp [[sampler(0)]]) {
    float4 c = hdr.sample(smp, in.uv);
    // Map [-1, 4] -> [0, 1] cleanly so negative and >1 values are both visible
    return float4(saturate((c.r + 1.0f) * 0.2f),
                  saturate(c.g * 0.3333333f),
                  saturate(c.b * 0.25f),
                  1.0f);
}

// ---- Test 26: Indirect compute dispatch ----
kernel void cs_indirect_fill(device uint *out_buf [[buffer(0)]],
                             uint gid [[thread_position_in_grid]]) {
    out_buf[gid] = gid * 17u + 3u;
}

// ---- Test 29: Programmable blending ([[color(0)]] framebuffer fetch) ----
fragment float4 fs_prog_blend(VOut in [[stage_in]],
                              float4 dst [[color(0)]]) {
    // Blend with existing framebuffer color in-shader without fixed-function blend
    float3 tint = float3(in.uv.x, 1.0f - in.uv.y, 0.5f);
    return float4(saturate(dst.rgb * 0.5f + tint * 0.5f), 1.0f);
}

// ---- Test 30: SIMD / Subgroup operations (subgroup-size-independent invariants) ----
kernel void cs_simd_ops(device uint *out_buf [[buffer(0)]],
                        uint gid [[thread_position_in_grid]],
                        uint lane [[thread_index_in_simdgroup]],
                        uint sg_sz [[threads_per_simdgroup]]) {
    uint sum_ones = simd_sum(1u);
    uint min_lane = simd_min(lane);
    uint max_lane = simd_max(lane);
    uint pfx_ones = simd_prefix_exclusive_sum(1u);
    uint shuf_val = simd_shuffle_xor(gid, 1u);
    uint ok = 0u;
    if (sum_ones == sg_sz) ok |= 1u;
    if (min_lane == 0u) ok |= 2u;
    if (max_lane == sg_sz - 1u) ok |= 4u;
    if (pfx_ones == lane) ok |= 8u;
    if (shuf_val == (gid ^ 1u)) ok |= 16u;
    out_buf[gid] = ok;
}

// ---- Test 31: texture2d_ms explicit per-sample read ----
fragment float4 fs_msaa_read(VOut in [[stage_in]],
                             texture2d_ms<float> ms [[texture(0)]]) {
    uint w = ms.get_width();
    uint h = ms.get_height();
    uint ns = ms.get_num_samples();
    uint2 coord = uint2(clamp(uint(in.uv.x * float(w)), 0u, w - 1u),
                        clamp(uint(in.uv.y * float(h)), 0u, h - 1u));
    float4 acc = float4(0.0f);
    for (uint s = 0u; s < ns; ++s) {
        acc += ms.read(coord, s);
    }
    return acc / float(max(ns, 1u));
}

// ---- Test 32: Unsigned integer texture2d<uint> read + RGBA8Uint RT ----
fragment uint4 fs_uint_rt(VOut in [[stage_in]],
                          texture2d<uint> utex [[texture(0)]]) {
    uint w = utex.get_width();
    uint h = utex.get_height();
    uint2 coord = uint2(clamp(uint(in.uv.x * float(w)), 0u, w - 1u),
                        clamp(uint(in.uv.y * float(h)), 0u, h - 1u));
    uint4 v = utex.read(coord);
    return uint4((v.r ^ 0x55u) & 0xFFu, (v.g + 17u) & 0xFFu, (v.b * 3u) & 0xFFu, 255u);
}

// ============================================================================
// Wave 3: Deep Metal -> Vulkan Differential Tests (Tests 33..42)
// ============================================================================

// ---- Test 33: Cascaded Shadow Map depth2d_array::sample_compare ----
fragment float4 fs_csm_compare(VOut in [[stage_in]],
                               depth2d_array<float> csm [[texture(0)]],
                               sampler cmp_smp [[sampler(0)]]) {
    uint slice = (in.uv.y < 0.5f) ? 0u : 1u;
    float2 luv = float2(in.uv.x, fract(in.uv.y * 2.0f));
    float lit = csm.sample_compare(cmp_smp, luv, slice, in.uv.x);
    return float4(lit, float(slice) * 0.5f, 1.0f - lit, 1.0f);
}

// ---- Test 34: Explicit gradient2d() and bias() mip sampling ----
fragment float4 fs_grad_bias(VOut in [[stage_in]],
                             texture2d<float> tex [[texture(0)]],
                             sampler smp [[sampler(0)]]) {
    if (in.uv.x < 0.5f) {
        float2 luv = float2(in.uv.x * 2.0f, in.uv.y);
        // Large explicit gradient forces mip 2
        return tex.sample(smp, luv, gradient2d(float2(0.25f, 0.0f), float2(0.0f, 0.25f)));
    } else {
        float2 luv = float2((in.uv.x - 0.5f) * 2.0f, in.uv.y);
        return tex.sample(smp, luv, bias(2.0f));
    }
}

// ---- Test 36: Dynamic ring-buffer offset (vertex + fragment) ----
struct RingV {
    float2 offset;
    float  scale;
    float  pad;
};
struct RingF {
    float4 tint;
};
vertex VOut vs_ring_off(const device float4 *pos_col [[buffer(0)]],
                        constant RingV &rv [[buffer(1)]],
                        uint vid [[vertex_id]]) {
    VOut o;
    float4 p = pos_col[vid * 2u];
    o.pos = float4(p.xy * rv.scale + rv.offset, p.z, 1.0f);
    o.uv = p.xy * 0.5f + 0.5f;
    o.col = pos_col[vid * 2u + 1u];
    return o;
}
fragment float4 fs_ring_off(VOut in [[stage_in]],
                            constant RingF &rf [[buffer(0)]]) {
    return float4(saturate(in.col.rgb * rf.tint.rgb), 1.0f);
}

// ---- Test 37: [[flat]] + [[front_facing]] + [[position]] (FragCoord) ----
struct FlatOut {
    float4 pos [[position]];
    float3 flat_col [[flat]];
    float2 uv;
};
vertex FlatOut vs_flat_ff(const device float4 *pos_col [[buffer(0)]],
                          uint vid [[vertex_id]]) {
    FlatOut o;
    float4 p = pos_col[vid * 2u];
    o.pos = p;
    o.flat_col = pos_col[vid * 2u + 1u].rgb;
    o.uv = p.xy * 0.5f + 0.5f;
    return o;
}
fragment float4 fs_flat_ff(FlatOut in [[stage_in]],
                           bool is_front [[front_facing]]) {
    float3 base = in.flat_col;
    float checker = ((((uint(in.pos.x) >> 3) ^ (uint(in.pos.y) >> 3)) & 1u) != 0u) ? 0.85f : 0.45f;
    float3 c = is_front ? (base * checker) : (float3(1.0f) - base * checker);
    return float4(saturate(c), 1.0f);
}

// ---- Test 38: In-place texture2d<float, access::read_write> ----
kernel void cs_rw_invert(texture2d<float, access::read_write> img [[texture(0)]],
                         uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= img.get_width() || gid.y >= img.get_height()) return;
    float4 c = img.read(gid);
    img.write(float4(1.0f - c.r, c.b, c.g * 0.5f, 1.0f), gid);
}

// ---- Test 41: Compute atomics (min, max, exchange, compare_exchange_weak) ----
kernel void cs_atomics_all(const device uint *in_vals [[buffer(0)]],
                           device atomic_uint *out_stats [[buffer(1)]],
                           uint gid [[thread_position_in_grid]]) {
    uint v = in_vals[gid];
    atomic_fetch_min_explicit(&out_stats[0], v, memory_order_relaxed);
    atomic_fetch_max_explicit(&out_stats[1], v, memory_order_relaxed);
    atomic_fetch_or_explicit(&out_stats[2], (1u << (v & 31u)), memory_order_relaxed);
    atomic_fetch_and_explicit(&out_stats[3], ~(1u << (v & 7u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&out_stats[4], v, memory_order_relaxed);
    // CAS loop to compute sum of squares into out_stats[5]
    uint expected = atomic_load_explicit(&out_stats[5], memory_order_relaxed);
    for (int iter = 0; iter < 64; ++iter) {
        if (atomic_compare_exchange_weak_explicit(&out_stats[5], &expected, expected + (v & 15u),
                                                  memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
    }
    if (gid == 0u) {
        uint prev = atomic_exchange_explicit(&out_stats[6], 0xCAFEBABEu, memory_order_relaxed);
        atomic_store_explicit(&out_stats[7], prev, memory_order_relaxed);
    }
}

// ---- Test 42: Bit manipulation + bitcast (as_type) ----
kernel void cs_bitops(const device uint *in_u [[buffer(0)]],
                      device uint *out_u [[buffer(1)]],
                      uint gid [[thread_position_in_grid]]) {
    uint x = in_u[gid];
    uint r0 = clz(x);
    uint r1 = ctz(x | 1u);
    uint r2 = popcount(x);
    uint r3 = reverse_bits(x);
    uint r4 = extract_bits(x, 4u, 12u);
    uint r5 = insert_bits(x, 0xABCu, 8u, 12u);
    float f = as_type<float>((x & 0x007FFFFFu) | 0x3F800000u); // [1.0, 2.0)
    uint r6 = as_type<uint>(f * 1.5f);
    out_u[gid] = r0 ^ (r1 << 5) ^ (r2 << 10) ^ r3 ^ r4 ^ r5 ^ r6;
}

// =========================================================================
// WAVE 4 (Tests 43..68, +28 subtests -> 80 total)
// =========================================================================

// ---- Test 43: Point sprite ([[point_size]] + [[point_coord]]) & Line primitives ----
struct PointOut {
    float4 pos [[position]];
    float  psize [[point_size]];
    float4 col;
};
vertex PointOut vs_point_sprite(uint vid [[vertex_id]]) {
    PointOut o;
    float2 pts[4] = { float2(-0.5f, -0.5f), float2(0.5f, -0.5f), float2(-0.5f, 0.5f), float2(0.5f, 0.5f) };
    float4 cols[4] = { float4(1,0,0,1), float4(0,1,0,1), float4(0,0,1,1), float4(1,1,0,1) };
    o.pos = float4(pts[vid & 3u], 0.0f, 1.0f);
    o.psize = 12.0f + float(vid & 3u) * 4.0f;
    o.col = cols[vid & 3u];
    return o;
}
fragment float4 fs_point_sprite(PointOut in [[stage_in]], float2 pcoord [[point_coord]]) {
    float d = length(pcoord - float2(0.5f));
    if (d > 0.45f) discard_fragment();
    return float4(in.col.rgb * (1.0f - d), 1.0f);
}

// ---- Test 44: Triangle strip alternating winding + front_facing ----
vertex VOut vs_tri_strip(uint vid [[vertex_id]]) {
    VOut o;
    float2 pts[6] = {
        float2(-0.8f, -0.6f), float2(-0.8f, 0.6f),
        float2(-0.2f, -0.6f), float2(-0.2f, 0.6f),
        float2( 0.4f, -0.6f), float2( 0.4f, 0.6f)
    };
    o.pos = float4(pts[vid], 0.0f, 1.0f);
    o.uv = float2(float(vid) / 5.0f, 0.5f);
    o.col = float4(float(vid & 1u), 1.0f - float(vid & 1u), float(vid) / 6.0f, 1.0f);
    return o;
}
fragment float4 fs_strip_ff(VOut in [[stage_in]], bool ff [[front_facing]]) {
    return ff ? float4(0.2f, 0.8f, 0.3f + 0.5f * in.uv.x, 1.0f) : float4(0.9f, 0.1f, 0.1f, 1.0f);
}

// ---- Test 45: Multi-buffer vertex step rate (PerVertex + PerInstance rate=2 + Constant) ----
struct StepVIn {
    float2 pos [[attribute(0)]];
    float4 inst_off [[attribute(1)]];
    float4 const_tint [[attribute(2)]];
};
vertex VOut vs_step_rate(StepVIn in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float2 p = in.pos * 0.28f + in.inst_off.xy + float2(float(iid & 1u) * 0.18f, 0.0f);
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv = in.pos * 0.5f + 0.5f;
    o.col = float4(in.inst_off.zw, in.const_tint.b, 1.0f) * in.const_tint;
    return o;
}

// ---- Test 46: Packed vertex formats (Half2, UChar4Norm, Short2Norm, UInt1010102Norm) ----
struct PackedVIn {
    float2 pos [[attribute(0)]];
    float4 col_u8 [[attribute(1)]];
    float2 uv_s16 [[attribute(2)]];
    float4 tint_10 [[attribute(3)]];
};
vertex VOut vs_packed_vfmt(PackedVIn in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = in.uv_s16 * 0.5f + 0.5f;
    o.col = float4(in.col_u8.rgb * 0.5f + in.tint_10.rgb * 0.5f, 1.0f);
    return o;
}

// ---- Test 47: User [[clip_distance]] ----
struct ClipOut {
    float4 pos [[position]];
    float  clip [[clip_distance]][2];
    float4 col;
};
struct ClipIn {
    float4 col;
};
vertex ClipOut vs_clip_dist(uint vid [[vertex_id]]) {
    ClipOut o;
    float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);
    o.pos = float4(p, 0.0f, 1.0f);
    o.clip[0] = p.x + 0.405f;        // clip left of x = -0.405
    o.clip[1] = 0.505f - (p.x + p.y) * 0.5f; // diagonal clip (avoid exact 0.0 pixel center tie)
    o.col = float4(p.x * 0.5f + 0.5f, p.y * 0.5f + 0.5f, 0.7f, 1.0f);
    return o;
}
fragment float4 fs_clip_dist(ClipIn in [[stage_in]]) {
    return saturate(in.col);
}

// ---- Test 48: Fragment [[depth(any)]] override ----
struct FragDepthOut {
    float4 color [[color(0)]];
    float  depth [[depth(any)]];
};
fragment FragDepthOut fs_write_depth(VOut in [[stage_in]]) {
    FragDepthOut o;
    // Write a sloped depth across X: 0.2 .. 0.8
    o.depth = mix(0.2f, 0.8f, in.uv.x);
    o.color = float4(in.uv.x, 0.25f, 1.0f - in.uv.x, 1.0f);
    return o;
}

// ---- Test 49a: Snorm RT write & sample ----
fragment float4 fs_snorm_write(VOut in [[stage_in]]) {
    return float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, sin(in.uv.x * 6.28318f), 1.0f);
}
fragment float4 fs_snorm_vis(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 v = t.sample(s, in.uv);
    return float4(v.xyz * 0.5f + 0.5f, 1.0f);
}

// ---- Test 49b: R16F / RG16F / R32F / RG32F RT sample ----
fragment float4 fs_rg_float_vis(VOut in [[stage_in]],
                                texture2d<float> t0 [[texture(0)]],
                                texture2d<float> t1 [[texture(1)]],
                                sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    return float4(saturate(a.x * 0.25f), saturate(b.x * 0.25f), saturate(b.y * 0.25f), 1.0f);
}

// ---- Test 51: 1D texture and 1D texture array ----
fragment float4 fs_tex_1d(VOut in [[stage_in]],
                          texture1d<float> t1 [[texture(0)]],
                          texture1d_array<float> t1a [[texture(1)]],
                          sampler s [[sampler(0)]]) {
    float4 a = t1.sample(s, in.uv.x);
    uint slice = (in.uv.y < 0.5f) ? 0u : 1u;
    float4 b = t1a.sample(s, in.uv.x, slice);
    uint w = t1.get_width();
    float4 r = t1.read(uint(in.uv.x * float(w - 1u)));
    return float4(a.r * 0.5f + r.r * 0.5f, b.g, b.b, 1.0f);
}

// ---- Test 55: 4-target MRT with independent blend states ----
struct MRT4Out {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment MRT4Out fs_mrt4_blend(VOut in [[stage_in]]) {
    MRT4Out o;
    o.c0 = float4(in.uv.x, 0.2f, 0.8f, 0.5f);
    o.c1 = float4(0.2f, in.uv.y * 0.5f, 0.1f, 1.0f);
    o.c2 = float4(in.uv.x, in.uv.y, 0.9f, 1.0f);
    o.c3 = float4(0.3f, 0.2f, 0.1f, 1.0f);
    return o;
}
fragment float4 fs_combine_2tex(VOut in [[stage_in]],
                                texture2d<float> t0 [[texture(0)]],
                                texture2d<float> t1 [[texture(1)]],
                                sampler s [[sampler(0)]]) {
    return (in.uv.x < 0.5f) ? t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y))
                            : t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y));
}

// ---- Test 56: Dual-source blending ([[color(0), index(0/1)]]) ----
struct DualSrcOut {
    float4 c0 [[color(0), index(0)]];
    float4 c1 [[color(0), index(1)]];
};
fragment DualSrcOut fs_dual_src(VOut in [[stage_in]]) {
    DualSrcOut o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.8f, 1.0f);
    o.c1 = float4(0.25f, 0.5f, 0.75f, 1.0f);
    return o;
}

// ---- Test 58: Screen-space derivatives (dfdx / dfdy / fwidth) ----
fragment float4 fs_derivatives(VOut in [[stage_in]]) {
    float v = sin(in.uv.x * 12.56637f) * cos(in.uv.y * 12.56637f);
    float dx = dfdx(v) * 4.0f + 0.5f;
    float dy = dfdy(v) * 4.0f + 0.5f;
    float fw = fwidth(v) * 3.0f;
    return float4(saturate(dx), saturate(dy), saturate(fw), 1.0f);
}

// ---- Test 59: Matrix operations (float2x2, float3x3, float4x4, transpose, determinant, 3x2) ----
fragment float4 fs_matrix_ops(VOut in [[stage_in]]) {
    float a = in.uv.x * 1.5f;
    float b = in.uv.y * 1.5f;
    float2x2 m2 = float2x2(float2(cos(a), sin(a)), float2(-sin(a), cos(a)));
    float2 v2 = m2 * float2(in.uv.x, in.uv.y);
    float d2 = determinant(m2);
    float3x3 m3 = float3x3(float3(1.0f, 0.2f, 0.0f), float3(-0.1f, 0.9f, 0.3f), float3(0.0f, -0.2f, 1.1f));
    float3 v3 = transpose(m3) * float3(v2.x, v2.y, b);
    float3x2 m32 = float3x2(float2(0.5f, 0.2f), float2(0.1f, 0.6f), float2(0.3f, 0.4f));
    float2 v32 = m32 * float3(in.uv.x, in.uv.y, 0.5f);
    float4x4 m4 = float4x4(float4(1,0,0,0), float4(0,1,0,0), float4(0,0,1,0), float4(0.1f, 0.2f, 0.3f, 1.0f));
    float4 v4 = m4 * float4(v3, 1.0f);
    return float4(saturate(v4.x * 0.5f + 0.25f), saturate(v4.y * 0.5f + v32.x * 0.5f), saturate(d2 * 0.5f + v32.y * 0.5f), 1.0f);
}

// ---- Test 60: Hyperbolic, exp10, log10, fma, rsqrt, fract, fmod, copysign, ldexp ----
fragment float4 fs_hyperbolic_math(VOut in [[stage_in]]) {
    float x = in.uv.x * 0.8f + 0.1f; // [0.1, 0.9]
    float y = in.uv.y * 0.8f + 0.1f;
    float r0 = tanh(sinh(x) * 0.5f) + 0.5f * (cosh(y) - 1.0f);
    float r1 = asinh(x) * 0.4f + acosh(1.0f + y) * 0.3f + atanh(x * 0.5f) * 0.3f;
    float r2 = fract(exp10(x * 0.5f)) * 0.3f + saturate(log10(1.0f + y * 9.0f)) * 0.3f
             + fma(rsqrt(x + 1.0f), 0.25f, fmod(x + y, 0.313f));
    float cs = copysign(0.1f, x - 0.5f);
    float ld = ldexp(0.125f, 2); // 0.5
    return float4(saturate(r0), saturate(r1), saturate(r2 + cs + ld * 0.2f), 1.0f);
}

// ---- Test 61: Signed vs unsigned integer div/mod/shift/abs/clamp/mulhi/mad24 ----
kernel void cs_int_arith(const device int *in_s [[buffer(0)]],
                         device uint *out_u [[buffer(1)]],
                         uint gid [[thread_position_in_grid]]) {
    int s = in_s[gid];
    uint u = as_type<uint>(s);
    int d_s = s / 7;
    int m_s = s % 7;
    uint d_u = u / 7u;
    uint m_u = u % 7u;
    int asr = s >> 3;
    uint lsr = u >> 3u;
    int a_s = abs(s);
    int c_s = clamp(s, -500, 500);
    int mh_s = mulhi(s, 0x1234567);
    uint mh_u = mulhi(u, 0x87654321u);
    int m24 = mad24(s & 0xFFF, 13, 7);
    out_u[gid] = as_type<uint>(d_s ^ (m_s << 4) ^ asr ^ a_s ^ c_s ^ mh_s ^ m24) ^ d_u ^ (m_u << 8) ^ lsr ^ mh_u;
}

// ---- Test 62: Nested loops with continue/break + sparse & dense switch fallthrough ----
fragment float4 fs_nested_cfg(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 16.0f);
    int iy = int(in.uv.y * 16.0f);
    float acc = 0.0f;
    for (int i = 0; i < 6; ++i) {
        if (i == 2) continue;
        for (int j = 0; j < 5; ++j) {
            if (i + j > (ix & 7) + 2) break;
            acc += 0.04f;
        }
    }
    float sw = 0.0f;
    switch (ix) {
        case 0: case 1: sw = 0.1f; break;
        case 3: sw += 0.2f; // fallthrough
        case 4: sw += 0.3f; break;
        case 7: sw = 0.7f; break;
        case 12: sw = 0.9f; break;
        default: sw = 0.45f; break;
    }
    if (iy == 0) return float4(0.1f, 0.2f, 0.3f, 1.0f); // early return
    return float4(saturate(acc), sw, float(iy) / 16.0f, 1.0f);
}

// ---- Test 63: Packed struct UBO alignment (packed_float3, uchar4, short2, array) ----
struct PackedItem {
    packed_float3 rgb;
    uchar4        mask;
    short2        bias;
    float         scale;
};
struct PackedUBO {
    PackedItem items[4];
    float4     global_tint;
};
fragment float4 fs_packed_ubo(VOut in [[stage_in]], constant PackedUBO &u [[buffer(0)]]) {
    uint idx = (uint(in.uv.x * 2.0f) & 1u) + (uint(in.uv.y * 2.0f) & 1u) * 2u;
    PackedItem it = u.items[idx];
    float3 c = float3(it.rgb) * it.scale + float3(float(it.mask.x) / 255.0f, float(it.mask.y) / 255.0f, float(it.mask.z) / 255.0f) * 0.25f;
    c.x += float(it.bias.x) / 1000.0f;
    c.y += float(it.bias.y) / 1000.0f;
    return float4(saturate(c * u.global_tint.rgb), 1.0f);
}

// ---- Test 64: 16x16 Threadgroup tiled matrix multiply ----
kernel void cs_tg_matmul(const device float *A [[buffer(0)]],
                         const device float *B [[buffer(1)]],
                         device uint *C_bits [[buffer(2)]],
                         uint2 gid [[thread_position_in_grid]],
                         uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float As[8][8];
    threadgroup float Bs[8][8];
    const uint N = 16u;
    float sum = 0.0f;
    for (uint t = 0u; t < N; t += 8u) {
        As[lid.y][lid.x] = A[gid.y * N + (t + lid.x)];
        Bs[lid.y][lid.x] = B[(t + lid.y) * N + gid.x];
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint k = 0u; k < 8u; ++k) {
            sum += As[lid.y][k] * Bs[k][lid.x];
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    C_bits[gid.y * N + gid.x] = uint(round(sum * 100.0f));
}

// ---- Test 65: Threadgroup atomics histogram ----
kernel void cs_tg_histogram(const device uint *in_vals [[buffer(0)]],
                            device atomic_uint *out_hist [[buffer(1)]],
                            uint gid [[thread_position_in_grid]],
                            uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint local_h[16];
    if (lid < 16u) {
        atomic_store_explicit(&local_h[lid], 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint bin = in_vals[gid] & 15u;
    atomic_fetch_add_explicit(&local_h[bin], 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        uint c = atomic_load_explicit(&local_h[lid], memory_order_relaxed);
        atomic_fetch_add_explicit(&out_hist[lid], c, memory_order_relaxed);
    }
}

// ---- Test 66: Non-uniform dispatchThreads (53x37 grid with 8x8 TG) ----
kernel void cs_nonuniform_grid(device uint *out_grid [[buffer(0)]],
                               uint2 gid [[thread_position_in_grid]]) {
    if (gid.x < 53u && gid.y < 37u) {
        out_grid[gid.y * 53u + gid.x] = gid.x * 100u + gid.y + 1u;
    }
}

// ---- Test 67: Compute -> Render same-CB sync (vertex buffer + storage texture) ----
kernel void cs_gen_scene(device float4 *verts [[buffer(0)]],
                         texture2d<float, access::write> tex [[texture(0)]],
                         uint2 gid [[thread_position_in_grid]]) {
    if (gid.x < 32u && gid.y < 32u) {
        float2 uv = float2(gid) / 31.0f;
        tex.write(float4(uv.x, uv.y, 1.0f - uv.x * uv.y, 1.0f), gid);
    }
    if (gid.x == 0u && gid.y == 0u) {
        // 3 vertices (pos.xy, uv.xy)
        verts[0] = float4(-0.8f, -0.8f, 0.0f, 0.0f);
        verts[1] = float4( 0.8f, -0.8f, 1.0f, 0.0f);
        verts[2] = float4( 0.0f,  0.8f, 0.5f, 1.0f);
    }
}
vertex VOut vs_from_compute(const device float4 *verts [[buffer(0)]], uint vid [[vertex_id]]) {
    VOut o;
    float4 v = verts[vid];
    o.pos = float4(v.xy, 0.0f, 1.0f);
    o.uv = v.zw;
    o.col = float4(1.0f);
    return o;
}

// =========================================================================
// WAVE 5 (Tests 69..108, +40 subtests -> 120 total)
// =========================================================================

// ---- 69: Render to mip levels ----
fragment float4 fs_const_col(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) {
    return float4(c.rgb * (0.5f + 0.5f * in.uv.x), c.a);
}
fragment float4 fs_sample_mip12(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.5f) ? 1.0f : 2.0f;
    return t.sample(s, float2(fract(in.uv.x * 2.0f), in.uv.y), level(lod));
}

// ---- 70: Render to all 6 cubemap faces & sample ----
fragment float4 fs_sample_cube6(VOut in [[stage_in]], texturecube<float> tc [[texture(0)]], sampler s [[sampler(0)]]) {
    int cell = int(in.uv.x * 3.0f) + int(in.uv.y * 2.0f) * 3;
    float2 lu = float2(fract(in.uv.x * 3.0f), fract(in.uv.y * 2.0f)) * 2.0f - 1.0f;
    float3 dir;
    if (cell == 0) dir = float3( 1.0f, -lu.y, -lu.x);
    else if (cell == 1) dir = float3(-1.0f, -lu.y,  lu.x);
    else if (cell == 2) dir = float3( lu.x,  1.0f,  lu.y);
    else if (cell == 3) dir = float3( lu.x, -1.0f, -lu.y);
    else if (cell == 4) dir = float3( lu.x, -lu.y,  1.0f);
    else dir = float3(-lu.x, -lu.y, -1.0f);
    return tc.sample(s, dir);
}

// ---- 71: Render to 2D array slices 0..3 & sample ----
fragment float4 fs_sample_arr4(VOut in [[stage_in]], texture2d_array<float> ta [[texture(0)]], sampler s [[sampler(0)]]) {
    uint sl = (in.uv.x >= 0.5f ? 1u : 0u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float2 lu = float2(fract(in.uv.x * 2.0f), fract(in.uv.y * 2.0f));
    return ta.sample(s, lu, sl);
}

// ---- 76: Indexed 32-bit with negative baseVertex + baseInstance ----
vertex VOut vs_idx32_base(const device float4 *pos [[buffer(0)]],
                          uint vid [[vertex_id]], uint iid [[instance_id]]) {
    VOut o;
    float4 p = pos[vid];
    o.pos = float4(p.xy + float2(float(iid - 3u) * 0.4f, 0.0f), 0.0f, 1.0f);
    o.uv = p.zw;
    o.col = float4(float(iid) * 0.2f, p.z, p.w, 1.0f);
    return o;
}

// ---- 79: Border color sampling (UVs outside [0,1]) ----
fragment float4 fs_sample_border3(VOut in [[stage_in]],
                                  texture2d<float> t [[texture(0)]],
                                  sampler s0 [[sampler(0)]],
                                  sampler s1 [[sampler(1)]],
                                  sampler s2 [[sampler(2)]]) {
    float2 uv = float2(fract(in.uv.x * 3.0f) * 2.0f - 0.5f, in.uv.y * 2.0f - 0.5f);
    if (in.uv.x < 0.3333f) return t.sample(s0, uv);
    if (in.uv.x < 0.6666f) return t.sample(s1, uv);
    float4 c = t.sample(s2, uv);
    return float4(c.rgb + float3(0.0f, 0.0f, 1.0f - c.a) * 0.5f, 1.0f);
}

// ---- 81: Texture3D compute write ----
kernel void cs_write_tex3d(texture3d<float, access::write> vol [[texture(0)]],
                           uint3 gid [[thread_position_in_grid]]) {
    if (gid.x < 8u && gid.y < 8u && gid.z < 8u) {
        float3 uvw = float3(gid) / 7.0f;
        vol.write(float4(uvw.x, uvw.y, uvw.z, 1.0f), gid);
    }
}

// ---- 82: Texture2D array compute read_write ----
kernel void cs_rw_tex2d_array(texture2d_array<float, access::read_write> ta [[texture(0)]],
                              uint3 gid [[thread_position_in_grid]]) {
    if (gid.x < 16u && gid.y < 16u && gid.z < 4u) {
        float4 cur = ta.read(gid.xy, gid.z);
        float4 nw = float4(1.0f - cur.r, cur.g * 0.5f + float(gid.z) * 0.15f, cur.b, 1.0f);
        ta.write(nw, gid.xy, gid.z);
    }
}

// ---- 83: Signed integer texture read & RGBA8Sint RT ----
fragment int4 fs_sint_rt(VOut in [[stage_in]], texture2d<int> ts [[texture(0)]]) {
    uint2 p = uint2(uint(in.uv.x * 15.0f), uint(in.uv.y * 15.0f));
    int4 v = ts.read(p);
    return int4(clamp(v.x + 10, -120, 120), clamp(-v.y, -120, 120), clamp(v.z / 2, -120, 120), 100);
}

// ---- 84: R32Uint + RG32Uint RT ----
fragment uint4 fs_r32u_write(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 63.0f);
    uint y = uint(in.uv.y * 63.0f);
    return uint4(x * 3u + y * 5u, x ^ (y << 2), 0u, 1u);
}
fragment float4 fs_u32_vis(VOut in [[stage_in]],
                           texture2d<uint> t0 [[texture(0)]],
                           texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(uint(in.uv.x * 63.0f), uint(in.uv.y * 63.0f));
    uint a = t0.read(p).x;
    uint2 b = t1.read(p).xy;
    return float4(float(a & 255u) / 255.0f, float(b.x & 255u) / 255.0f, float(b.y & 255u) / 255.0f, 1.0f);
}

// ---- 87: Dynamic threadgroup memory (setThreadgroupMemoryLength) ----
kernel void cs_dyn_tg_reduce(const device uint *in_v [[buffer(0)]],
                             device uint *out_v [[buffer(1)]],
                             threadgroup uint *smem [[threadgroup(0)]],
                             uint gid [[thread_position_in_grid]],
                             uint lid [[thread_position_in_threadgroup]],
                             uint wid [[threadgroup_position_in_grid]]) {
    smem[lid] = in_v[gid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint s = 16u; s > 0u; s >>= 1u) {
        if (lid < s) smem[lid] += smem[lid + s];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid == 0u) out_v[wid] = smem[0];
}

// ---- 88: Compute setBytes + setBufferOffset ----
struct CompParams { uint mul; uint add; uint mask; uint pad; };
kernel void cs_bytes_offset(constant CompParams &p [[buffer(0)]],
                            const device uint *in_v [[buffer(1)]],
                            device uint *out_v [[buffer(2)]],
                            uint gid [[thread_position_in_grid]]) {
    out_v[gid] = ((in_v[gid] * p.mul) + p.add) & p.mask;
}

// ---- 89: 3D compute dispatch builtins ----
kernel void cs_3d_builtins(device uint *out_v [[buffer(0)]],
                           uint3 gid [[thread_position_in_grid]],
                           uint3 lid [[thread_position_in_threadgroup]],
                           uint3 wid [[threadgroup_position_in_grid]],
                           uint  lidx [[thread_index_in_threadgroup]],
                           uint3 tpg [[threads_per_threadgroup]],
                           uint3 gpg [[threadgroups_per_grid]]) {
    uint flat = gid.z * (gpg.x * tpg.x * gpg.y * tpg.y) + gid.y * (gpg.x * tpg.x) + gid.x;
    out_v[flat] = (gid.x) | (gid.y << 4) | (gid.z << 8) | (wid.x << 12) | (wid.y << 15) | (wid.z << 18) | (lidx << 22) | ((lid.x + lid.y + lid.z) << 26);
}

// ---- 90: int4 / uint4 vector arithmetic in compute ----
kernel void cs_int4_vec_math(const device int4 *in_a [[buffer(0)]],
                             const device int4 *in_b [[buffer(1)]],
                             device uint4 *out_v [[buffer(2)]],
                             uint gid [[thread_position_in_grid]]) {
    int4 a = in_a[gid];
    int4 b = in_b[gid];
    int4 sum = a + b;
    int4 diff = a - b;
    int4 prod = (a & int4(0xFF)) * (b & int4(0xFF));
    int4 asr = a >> int4(2);
    uint4 lsr = as_type<uint4>(a) >> uint4(2);
    int4 cl = clamp(sum, int4(-100), int4(100));
    int4 mn = min(a, b);
    int4 mx = max(a, b);
    bool4 cond = (a > b);
    int4 sel = select(diff, sum, cond);
    uint4 bf = as_type<uint4>(float4(a) * 0.5f);
    out_v[gid] = as_type<uint4>(sum ^ prod ^ asr ^ cl ^ mn ^ mx ^ sel) ^ lsr ^ bf;
}

// ---- 91: half4 load, math, and store ----
kernel void cs_half4_rw(const device half4 *in_h [[buffer(0)]],
                        device half4 *out_h [[buffer(1)]],
                        uint gid [[thread_position_in_grid]]) {
    half4 a = in_h[gid];
    half4 b = saturate(fma(a, half4(1.5h, 0.75h, 2.0h, 0.5h), half4(0.1h, -0.2h, 0.05h, 0.25h)));
    out_h[gid] = b;
}

// ---- 92: All pack/unpack builtins ----
kernel void cs_pack_unpack(const device float4 *in_f [[buffer(0)]],
                           device uint4 *out_u [[buffer(1)]],
                           uint gid [[thread_position_in_grid]]) {
    float4 v = in_f[gid];
    uint p0 = pack_float_to_unorm4x8(saturate(v));
    float4 u0 = unpack_unorm4x8_to_float(p0);
    uint p1 = pack_float_to_snorm4x8(clamp(v * 2.0f - 1.0f, -1.0f, 1.0f));
    float4 u1 = unpack_snorm4x8_to_float(p1);
    uint p2 = pack_float_to_unorm2x16(saturate(v.xy));
    float2 u2 = unpack_unorm2x16_to_float(p2);
    uint p3 = pack_float_to_snorm2x16(clamp(v.zw * 2.0f - 1.0f, -1.0f, 1.0f));
    float2 u3 = unpack_snorm2x16_to_float(p3);
    uint r0 = pack_float_to_unorm4x8(saturate(u0 * 0.5f + u1 * 0.25f + 0.25f));
    uint r1 = pack_float_to_unorm2x16(saturate(u2 * 0.5f + u3 * 0.25f + 0.25f));
    out_u[gid] = uint4(p0 ^ r0, p1 ^ r1, p2, p3);
}

// ---- 93: Sub-word stores (uchar4 / short2) ----
kernel void cs_subword_store(const device uint *in_u [[buffer(0)]],
                             device uchar4 *out_u8 [[buffer(1)]],
                             device short2 *out_s16 [[buffer(2)]],
                             uint gid [[thread_position_in_grid]]) {
    uint v = in_u[gid];
    out_u8[gid] = uchar4(v & 255u, (v >> 8) & 255u, (v >> 16) & 255u, 255u);
    out_s16[gid] = short2(int(v & 0xFFu) - 128, int((v >> 8) & 0xFFu) - 64);
}

// ---- 94: Signed atomic_int min/max/sub ----
kernel void cs_atomic_signed(const device int *in_s [[buffer(0)]],
                             device atomic_int *out_s [[buffer(1)]],
                             uint gid [[thread_position_in_grid]]) {
    int v = in_s[gid];
    atomic_fetch_min_explicit(&out_s[0], v, memory_order_relaxed);
    atomic_fetch_max_explicit(&out_s[1], v, memory_order_relaxed);
    atomic_fetch_sub_explicit(&out_s[2], v, memory_order_relaxed);
}

// ---- 95: Mixed struct array read-modify-write ----
struct Particle {
    float3 pos;
    float  mass;
    uint   flags;
    half2  vel;
};
kernel void cs_particle_rmw(device Particle *ps [[buffer(0)]],
                            uint gid [[thread_position_in_grid]]) {
    Particle p = ps[gid];
    p.pos += float3(float(p.vel.x), float(p.vel.y), 0.25f) * p.mass;
    p.mass = p.mass * 0.5f + 1.0f;
    p.flags ^= (gid * 7u + 3u);
    p.vel = half2(float2(p.vel) * 0.5f + float2(0.25f, -0.25f));
    ps[gid] = p;
}

// ---- 96: Compute pass 2 reading blit-copied buffer ----
kernel void cs_add_const(const device uint *in_v [[buffer(0)]],
                         device uint *out_v [[buffer(1)]],
                         uint gid [[thread_position_in_grid]]) {
    out_v[gid] = in_v[gid] * 3u + 7u;
}

// ---- 97: [[noinline]] helper function ----
__attribute__((noinline)) static float3 helper_shade(float2 uv, float k) {
    float r = sin(uv.x * k) * 0.5f + 0.5f;
    float g = cos(uv.y * k) * 0.5f + 0.5f;
    float b = saturate(uv.x * uv.y * 1.5f);
    return float3(r, g, b);
}
fragment float4 fs_noinline_call(VOut in [[stage_in]]) {
    float3 a = helper_shade(in.uv, 6.28318f);
    float3 b = helper_shade(in.uv.yx, 3.14159f);
    return float4(mix(a, b, 0.35f), 1.0f);
}

// ---- 98: any / all / select / isnan / isinf / isfinite ----
fragment float4 fs_bool_classify(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x, in.uv.y, in.uv.x - 0.5f, in.uv.y - 0.5f);
    bool4 gt = (v > float4(0.25f, 0.25f, 0.0f, 0.0f));
    float r = any(gt) ? 0.8f : 0.2f;
    float g = all(gt) ? 0.9f : 0.1f;
    float4 sel = select(float4(0.1f, 0.2f, 0.3f, 1.0f), float4(0.9f, 0.7f, 0.5f, 1.0f), gt);
    float z = (in.uv.x < 0.01f) ? (0.0f / 0.0f) : (in.uv.y < 0.01f ? (1.0f / 0.0f) : in.uv.x);
    float b = isfinite(z) ? sel.z : (isnan(z) ? 0.95f : (isinf(z) ? 0.55f : 0.0f));
    return float4(r * 0.5f + sel.x * 0.5f, g * 0.5f + sel.y * 0.5f, b, 1.0f);
}

// ---- 99: step / smoothstep / mix / clamp / saturate ----
fragment float4 fs_interp_builtins(VOut in [[stage_in]]) {
    float s = step(0.35f, in.uv.x);
    float sm = smoothstep(0.15f, 0.85f, in.uv.y);
    float4 a = float4(0.1f, 0.8f, 0.2f, 1.0f);
    float4 b = float4(0.9f, 0.2f, 0.7f, 1.0f);
    float4 m1 = mix(a, b, sm);
    float4 m2 = mix(a, b, float4(s, sm, in.uv.x, 1.0f));
    float4 c = clamp(m1 * 0.6f + m2 * 0.5f, float4(0.05f), float4(0.95f));
    return saturate(float4(c.rgb, 1.0f));
}

// ---- 100: normalize / length / distance / cross / reflect / refract / faceforward ----
fragment float4 fs_geom_builtins(VOut in [[stage_in]]) {
    float3 I = normalize(float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, -1.0f));
    float3 N = normalize(float3(0.2f, 0.3f, 1.0f));
    float3 R = reflect(I, N);
    float3 T = refract(I, N, 0.75f);
    float3 C = cross(R, T);
    float3 F = faceforward(N, I, float3(0.0f, 0.0f, 1.0f));
    float d = distance(in.uv, float2(0.5f, 0.5f));
    return float4(saturate(R.x * 0.5f + 0.5f), saturate(C.y * 2.0f + 0.5f), saturate(length(T) * 0.5f + F.z * 0.25f + d * 0.25f), 1.0f);
}

// ---- 101: atan2 / sinpi / cospi / tanpi / sincos ----
fragment float4 fs_trig_pi(VOut in [[stage_in]]) {
    float x = in.uv.x * 2.0f - 1.0f;
    float y = in.uv.y * 2.0f - 1.0f;
    float a2 = atan2(y, x) / 6.2831853f + 0.5f;
    float sp = sinpi(in.uv.x * 2.0f) * 0.5f + 0.5f;
    float cp = cospi(in.uv.y * 2.0f) * 0.5f + 0.5f;
    float tp = saturate(tanpi(in.uv.x * 0.35f) * 0.3f + 0.5f);
    float sc_cos = 0.0f;
    float sc_sin = sincos(in.uv.x * 3.14159f, sc_cos);
    return float4(saturate(a2), saturate(sp * 0.5f + cp * 0.5f), saturate(tp * 0.5f + (sc_sin * sc_cos + 0.5f) * 0.5f), 1.0f);
}

// ---- 102: Dynamic vector extract & insert ----
fragment float4 fs_vec_dyn_idx(VOut in [[stage_in]]) {
    uint i0 = uint(in.uv.x * 4.0f) & 3u;
    uint i1 = uint(in.uv.y * 4.0f) & 3u;
    float4 v = float4(0.15f, 0.45f, 0.75f, 0.95f);
    float pulled = v[i0];
    v[i1] = saturate(pulled * 0.5f + 0.3f);
    return float4(v.rgb, 1.0f);
}

// ---- 103: Local array dynamic read/write ----
fragment float4 fs_local_arr_dyn(VOut in [[stage_in]]) {
    float lut[8];
    for (int i = 0; i < 8; ++i) lut[i] = float(i) / 7.0f;
    int ix = int(in.uv.x * 7.99f) & 7;
    int iy = int(in.uv.y * 7.99f) & 7;
    lut[ix] = saturate(lut[ix] * 0.5f + 0.4f);
    return float4(lut[ix], lut[iy], lut[(ix + iy) & 7], 1.0f);
}

// ---- 104: Module-level constant float4 LUT ----
constant float4 kPalette[8] = {
    float4(0.9f, 0.1f, 0.1f, 1.0f), float4(0.1f, 0.9f, 0.1f, 1.0f),
    float4(0.1f, 0.1f, 0.9f, 1.0f), float4(0.9f, 0.9f, 0.1f, 1.0f),
    float4(0.9f, 0.1f, 0.9f, 1.0f), float4(0.1f, 0.9f, 0.9f, 1.0f),
    float4(0.9f, 0.5f, 0.2f, 1.0f), float4(0.5f, 0.3f, 0.8f, 1.0f),
};
fragment float4 fs_const_lut(VOut in [[stage_in]]) {
    uint idx = (uint(in.uv.x * 4.0f) + uint(in.uv.y * 2.0f) * 4u) & 7u;
    return kPalette[idx];
}

// ---- 105: Deep while loop with multiple continues, break, multi-PHI ----
fragment float4 fs_deep_loop_phi(VOut in [[stage_in]]) {
    int n = int(in.uv.x * 12.0f) + 2;
    int k = 0;
    float a = 0.1f;
    float b = 0.9f;
    while (k < n) {
        k++;
        if ((k & 3) == 1) { a += 0.05f; continue; }
        if ((k & 3) == 2) { b -= 0.04f; continue; }
        if (k > 9) break;
        float tmp = a;
        a = saturate(b * 0.6f + 0.1f);
        b = saturate(tmp * 0.7f + 0.2f);
    }
    return float4(saturate(a), saturate(b), saturate(float(k) / 12.0f), 1.0f);
}

// ---- 106: Multi-type function constants + is_function_constant_defined ----
constant bool  kFCBool [[function_constant(10)]];
constant int   kFCInt  [[function_constant(11)]];
constant float kFCFloat [[function_constant(12)]];
constant uint  kFCUndef [[function_constant(13)]];
fragment float4 fs_fc_multi(VOut in [[stage_in]]) {
    float r = kFCBool ? in.uv.x : (1.0f - in.uv.x);
    float g = saturate(float(kFCInt) * 0.1f + in.uv.y * 0.5f);
    float b = is_function_constant_defined(kFCUndef) ? 0.99f : saturate(kFCFloat);
    return float4(r, g, b, 1.0f);
}


// ============================================================================
// Wave 6 shaders (Tests 109..148, +40 subtests -> 160 total)
// ============================================================================

// ---- 109: Packed/normalized vertex formats ----
struct PackedVInW6 {
    float2 pos   [[attribute(0)]];
    float4 col_u [[attribute(1)]]; // UChar4Normalized
    float4 col_s [[attribute(2)]]; // Char4Normalized
    float2 uv_u  [[attribute(3)]]; // UShort2Normalized
    half2  h_off [[attribute(4)]]; // Half2
};
vertex VOut vs_packed_formats(PackedVInW6 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos + float2(in.h_off) * 0.05f, 0.0f, 1.0f);
    o.uv  = in.uv_u;
    float3 c = saturate(in.col_u.rgb * 0.5f + (in.col_s.rgb * 0.5f + 0.5f) * 0.5f);
    o.col = float4(c, 1.0f);
    return o;
}

// ---- 110: Multi-buffer vertex stride + per-instance stepRate=2 ----
struct MultiBufVIn {
    float2 pos  [[attribute(0)]];
    float4 icol [[attribute(1)]];
    float2 uv   [[attribute(2)]];
};
vertex VOut vs_multi_buf_stride(MultiBufVIn in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float2 ofs = float2((iid & 1u) ? 0.45f : -0.45f, (iid >= 2u) ? 0.45f : -0.45f);
    o.pos = float4(in.pos * 0.38f + ofs, 0.0f, 1.0f);
    o.uv  = in.uv;
    o.col = float4(saturate(in.icol.rgb * (0.6f + 0.4f * in.uv.x)), 1.0f);
    return o;
}

// ---- 111: Pure integer/uint vertex attributes ----
struct IntVIn {
    short2 pos_s [[attribute(0)]];
    uchar4 col_u [[attribute(1)]];
    int2   i_off [[attribute(2)]];
    uint2  u_mul [[attribute(3)]];
};
vertex VOut vs_int_uint_attrs(IntVIn in [[stage_in]]) {
    VOut o;
    float2 p = float2(in.pos_s + short2(in.i_off)) / 100.0f;
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv  = float2(in.u_mul) / 10.0f;
    o.col = float4(float3(in.col_u.rgb) / 255.0f, 1.0f);
    return o;
}

// ---- 112: GPU-populated drawIndexedPrimitives indirect buffer ----
struct DrawIndexedIndirectArgs {
    uint indexCount;
    uint instanceCount;
    uint indexStart;
    int  baseVertex;
    uint baseInstance;
};
kernel void cs_fill_indexed_indirect(device DrawIndexedIndirectArgs *args [[buffer(0)]],
                                     uint tid [[thread_position_in_grid]]) {
    if (tid == 0) {
        args[0].indexCount    = 6;
        args[0].instanceCount = 2;
        args[0].indexStart    = 2;
        args[0].baseVertex    = 1;
        args[0].baseInstance  = 1;
    }
}
vertex VOut vs_indirect_idx(device const float4 *pos [[buffer(0)]],
                            uint vid [[vertex_id]], uint iid [[instance_id]]) {
    VOut o;
    float4 p = pos[vid];
    float ox = (iid == 1u) ? -0.38f : 0.38f;
    o.pos = float4(p.xy * 0.50f + float2(ox, 0.0f), 0.0f, 1.0f);
    o.uv  = p.zw;
    o.col = (iid == 1u) ? float4(0.95f, 0.35f, 0.15f, 1.0f) : float4(0.15f, 0.85f, 0.95f, 1.0f);
    return o;
}

// ---- 113/114/115: Simple pos+col vertex shader ----
struct PosColV {
    float4 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_pos_col_attr(PosColV in [[stage_in]]) {
    VOut o;
    o.pos = in.pos;
    o.uv  = float2(0.0f);
    o.col = in.col;
    return o;
}

// ---- 116: Flat provoking vertex ----
struct FlatVOut {
    float4 pos [[position]];
    float4 fcol [[flat]];
};
vertex FlatVOut vs_flat_provoke(PosColV in [[stage_in]]) {
    FlatVOut o;
    o.pos  = in.pos;
    o.fcol = in.col;
    return o;
}
fragment float4 fs_flat_provoke(FlatVOut in [[stage_in]]) {
    return in.fcol;
}

// ---- 117: R16F / RG16F / R32F / RG32F HDR write & visualize ----
fragment float4 fs_hdr_write_w6(VOut in [[stage_in]]) {
    float r = in.uv.x * 4.0f - 2.0f; // [-2, +2]
    float g = in.uv.y * 6.0f - 3.0f; // [-3, +3]
    return float4(r, g, 0.0f, 1.0f);
}
fragment float4 fs_hdr_vis4(VOut in [[stage_in]],
                            texture2d<float> t_r16  [[texture(0)]],
                            texture2d<float> t_rg16 [[texture(1)]],
                            texture2d<float> t_r32  [[texture(2)]],
                            texture2d<float> t_rg32 [[texture(3)]],
                            sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f);
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) {
        float v = t_r16.sample(s, q).r;
        return float4(saturate((v + 2.0f) * 0.25f), 0.2f, 0.8f, 1.0f);
    } else if (in.uv.x >= 0.5f && in.uv.y < 0.5f) {
        float2 v = t_rg16.sample(s, q).rg;
        return float4(saturate((v.x + 2.0f) * 0.25f), saturate((v.y + 3.0f) / 6.0f), 0.3f, 1.0f);
    } else if (in.uv.x < 0.5f && in.uv.y >= 0.5f) {
        float v = t_r32.sample(s, q).r;
        return float4(saturate((v + 2.0f) * 0.25f), 0.7f, 0.2f, 1.0f);
    } else {
        float2 v = t_rg32.sample(s, q).rg;
        return float4(saturate((v.x + 2.0f) * 0.25f), saturate((v.y + 3.0f) / 6.0f), 0.9f, 1.0f);
    }
}

// ---- 118: Snorm R8 / RG8 / RGBA8 visualize ----
fragment float4 fs_snorm_vis3(VOut in [[stage_in]],
                              texture2d<float> t_r8    [[texture(0)]],
                              texture2d<float> t_rg8   [[texture(1)]],
                              texture2d<float> t_rgba8 [[texture(2)]],
                              sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.333f) {
        float v = t_r8.sample(s, float2(in.uv.x * 3.0f, in.uv.y)).r;
        return float4(saturate(v * 0.5f + 0.5f), 0.1f, 0.1f, 1.0f);
    } else if (in.uv.x < 0.666f) {
        float2 v = t_rg8.sample(s, float2((in.uv.x - 0.333f) * 3.0f, in.uv.y)).rg;
        return float4(saturate(v * 0.5f + 0.5f), 0.2f, 1.0f);
    } else {
        float4 v = t_rgba8.sample(s, float2((in.uv.x - 0.666f) * 3.0f, in.uv.y));
        return float4(saturate(v.rgb * 0.5f + 0.5f), 1.0f);
    }
}

// ---- 119: RGB10A2Unorm + RGB10A2Uint ----
fragment float4 fs_rgb10a2_write(VOut in [[stage_in]]) {
    float a = (in.uv.x < 0.25f) ? 0.0f : ((in.uv.x < 0.5f) ? 0.34f : ((in.uv.x < 0.75f) ? 0.67f : 1.0f));
    return float4(in.uv.x, in.uv.y, 1.0f - in.uv.x * 0.5f, a);
}
fragment float4 fs_rgb10a2_vis(VOut in [[stage_in]],
                               texture2d<float> t_unorm [[texture(0)]],
                               texture2d<uint>  t_uint  [[texture(1)]],
                               sampler s [[sampler(0)]]) {
    if (in.uv.y < 0.5f) {
        float4 c = t_unorm.sample(s, float2(in.uv.x, in.uv.y * 2.0f));
        return float4(c.r, c.g, c.a, 1.0f);
    } else {
        uint2 p = uint2(clamp(uint(in.uv.x * 16.0f), 0u, 15u), clamp(uint((in.uv.y - 0.5f) * 32.0f), 0u, 15u));
        uint4 u = t_uint.read(p);
        return float4(float(u.r) / 1023.0f, float(u.g) / 1023.0f, float(u.b) / 1023.0f, 1.0f);
    }
}

// ---- 120: Unorm16 R16 / RG16 / RGBA16 ----
fragment float4 fs_unorm16_vis3(VOut in [[stage_in]],
                                texture2d<float> t_r16    [[texture(0)]],
                                texture2d<float> t_rg16   [[texture(1)]],
                                texture2d<float> t_rgba16 [[texture(2)]],
                                sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.333f) {
        float v = t_r16.sample(s, float2(in.uv.x * 3.0f, in.uv.y)).r;
        return float4(v, v * 0.5f, 0.25f, 1.0f);
    } else if (in.uv.x < 0.666f) {
        float2 v = t_rg16.sample(s, float2((in.uv.x - 0.333f) * 3.0f, in.uv.y)).rg;
        return float4(v.x, v.y, 0.5f, 1.0f);
    } else {
        float4 v = t_rgba16.sample(s, float2((in.uv.x - 0.666f) * 3.0f, in.uv.y));
        return float4(v.rgb, 1.0f);
    }
}

// ---- 121: texture2d::gather all 4 components ----
fragment float4 fs_tex_gather_w6(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f) * 0.75f + 0.125f;
    float4 g;
    if (in.uv.x < 0.5f && in.uv.y < 0.5f)      g = tex.gather(s, q, int2(0), component::x);
    else if (in.uv.x >= 0.5f && in.uv.y < 0.5f) g = tex.gather(s, q, int2(0), component::y);
    else if (in.uv.x < 0.5f && in.uv.y >= 0.5f) g = tex.gather(s, q, int2(0), component::z);
    else                                         g = tex.gather(s, q, int2(0), component::w);
    return float4(g.x, g.y, (g.z + g.w) * 0.5f, 1.0f);
}

// ---- 122: texture2d::sample with explicit gradient2d ----
fragment float4 fs_sample_grad(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f);
    float scale = (in.uv.x < 0.5f && in.uv.y < 0.5f) ? 0.01f :
                  ((in.uv.x >= 0.5f && in.uv.y < 0.5f) ? 0.06f :
                  ((in.uv.x < 0.5f && in.uv.y >= 0.5f) ? 0.15f : 0.35f));
    float4 c = tex.sample(s, q, gradient2d(float2(scale, 0.0f), float2(0.0f, scale)));
    return float4(c.rgb, 1.0f);
}

// ---- 123: texture2d::sample with constant texel offsets ----
fragment float4 fs_sample_offset(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 c0 = tex.sample(s, in.uv, int2(-1, 0));
    float4 c1 = tex.sample(s, in.uv, int2( 1, 0));
    float4 c2 = tex.sample(s, in.uv, int2( 0,-1));
    float4 c3 = tex.sample(s, in.uv, int2( 0, 1));
    return float4((c0.rgb + c1.rgb + c2.rgb + c3.rgb) * 0.25f, 1.0f);
}

// ---- 124: Texture dimension/mip/array queries in compute ----
kernel void cs_tex_queries(texture2d<float> t2d [[texture(0)]],
                           texture2d_array<float> t2da [[texture(1)]],
                           texture3d<float> t3d [[texture(2)]],
                           device uint *out [[buffer(0)]],
                           uint tid [[thread_position_in_grid]]) {
    if (tid == 0) {
        out[0] = t2d.get_width(0);
        out[1] = t2d.get_height(0);
        out[2] = t2d.get_width(2);
        out[3] = t2d.get_height(2);
        out[4] = t2d.get_num_mip_levels();
        out[5] = t2da.get_width(0);
        out[6] = t2da.get_array_size();
        out[7] = t3d.get_width(0);
        out[8] = t3d.get_height(0);
        out[9] = t3d.get_depth(0);
    }
}

// ---- 125: MirrorClampToEdge / MirrorRepeat / Repeat ----
fragment float4 fs_addr_modes3(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]],
                               sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]], sampler s2 [[sampler(2)]]) {
    float2 uv = float2(in.uv.x * 3.0f - 1.0f, in.uv.y * 3.0f - 1.0f);
    if (in.uv.x < 0.333f) return tex.sample(s0, uv);
    if (in.uv.x < 0.666f) return tex.sample(s1, uv);
    return tex.sample(s2, uv);
}

// ---- 130: Sample depth texture as regular float + depth2d ----
fragment float4 fs_depth_read_vis(VOut in [[stage_in]],
                                  texture2d<float> dtex [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    float d = dtex.sample(s, in.uv).r;
    return float4(saturate(d), saturate(1.0f - d), saturate(d * 0.5f), 1.0f);
}

// ---- 131: 4-target MRT with 4 different pixel formats ----
struct MRT4OutW6 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment MRT4OutW6 fs_mrt4_mixed(VOut in [[stage_in]]) {
    MRT4OutW6 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
    o.c1 = float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.75f, 1.0f);
    o.c2 = float4(in.uv.y * 3.0f, in.uv.x * 3.0f, 0.0f, 1.0f);
    o.c3 = float4(in.uv.x + in.uv.y, 0.0f, 0.0f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_combine(VOut in [[stage_in]],
                                texture2d<float> t0 [[texture(0)]],
                                texture2d<float> t1 [[texture(1)]],
                                texture2d<float> t2 [[texture(2)]],
                                texture2d<float> t3 [[texture(3)]],
                                sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f);
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return t0.sample(s, q);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return float4(saturate(t1.sample(s, q).rgb * 0.5f + 0.5f), 1.0f);
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) return float4(saturate(t2.sample(s, q).rg / 3.0f), 0.4f, 1.0f);
    float v = t3.sample(s, q).r;
    return float4(saturate(v * 0.5f), saturate(1.0f - v * 0.5f), 0.8f, 1.0f);
}

// ---- 132: discard_fragment must not write depth ----
fragment float4 fs_discard_checker(VOut in [[stage_in]]) {
    int cx = int(floor(in.pos.x / 8.0f));
    int cy = int(floor(in.pos.y / 8.0f));
    if (((cx + cy) & 1) == 0) discard_fragment();
    return float4(0.95f, 0.25f, 0.15f, 1.0f);
}

// ---- 133: dispatchThreads non-uniform grid ----
kernel void cs_non_uniform_grid(device uint *out [[buffer(0)]],
                                uint2 gid [[thread_position_in_grid]],
                                uint2 gsz [[threads_per_grid]]) {
    if (gid.x < 37u && gid.y < 19u) {
        out[gid.y * 37u + gid.x] = (gid.x + 1u) + (gid.y + 1u) * 100u + (gsz.x & 0xFFu) * 10000u;
    }
}

// ---- 134: atomic_exchange & CAS float atomic add ----
kernel void cs_atomic_cas_float(device const float *in [[buffer(0)]],
                                device atomic_uint *acc [[buffer(1)]],
                                device atomic_uint *exch [[buffer(2)]],
                                uint tid [[thread_position_in_grid]]) {
    float val = in[tid];
    uint expected = atomic_load_explicit(&acc[0], memory_order_relaxed);
    for (int iter = 0; iter < 64; ++iter) {
        float next_f = as_type<float>(expected) + val;
        uint desired = as_type<uint>(next_f);
        if (atomic_compare_exchange_weak_explicit(&acc[0], &expected, desired,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
    }
    uint prev = atomic_exchange_explicit(&exch[tid & 3u], tid + 100u, memory_order_relaxed);
    atomic_fetch_add_explicit(&acc[1], prev & 1u, memory_order_relaxed);
}

// ---- 135: Threadgroup-scope atomics ----
kernel void cs_tg_atomics(device const uint *in [[buffer(0)]],
                          device uint *out [[buffer(1)]],
                          uint lid [[thread_index_in_threadgroup]]) {
    threadgroup atomic_uint tg_sum;
    threadgroup atomic_uint tg_or;
    threadgroup atomic_uint tg_min;
    threadgroup atomic_uint tg_max;
    if (lid == 0u) {
        atomic_store_explicit(&tg_sum, 0u, memory_order_relaxed);
        atomic_store_explicit(&tg_or,  0u, memory_order_relaxed);
        atomic_store_explicit(&tg_min, 0xFFFFFFFFu, memory_order_relaxed);
        atomic_store_explicit(&tg_max, 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint v = in[lid];
    atomic_fetch_add_explicit(&tg_sum, v, memory_order_relaxed);
    atomic_fetch_or_explicit(&tg_or,   v, memory_order_relaxed);
    atomic_fetch_min_explicit(&tg_min, v, memory_order_relaxed);
    atomic_fetch_max_explicit(&tg_max, v, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        out[0] = atomic_load_explicit(&tg_sum, memory_order_relaxed);
        out[1] = atomic_load_explicit(&tg_or,  memory_order_relaxed);
        out[2] = atomic_load_explicit(&tg_min, memory_order_relaxed);
        out[3] = atomic_load_explicit(&tg_max, memory_order_relaxed);
    }
}

// ---- 136: Bit manipulation builtins ----
kernel void cs_bit_ops_all(device const uint *in [[buffer(0)]],
                           device uint *out [[buffer(1)]],
                           uint tid [[thread_position_in_grid]]) {
    uint x = in[tid];
    uint r0 = clz(x);
    uint r1 = ctz(x);
    uint r2 = popcount(x);
    uint r3 = reverse_bits(x);
    uint r4 = extract_bits(x, 4u, 12u);
    uint r5 = insert_bits(x, 0xA5u, 8u, 8u);
    uint r6 = rotate(x, (tid & 31u));
    out[tid] = r0 ^ (r1 << 5) ^ (r2 << 10) ^ r3 ^ r4 ^ r5 ^ r6;
}

// ---- 137: mulhi / madhi / absdiff / addsat / subsat ----
kernel void cs_int_ext_arith(device const int *a [[buffer(0)]],
                             device const int *b [[buffer(1)]],
                             device uint *out [[buffer(2)]],
                             uint tid [[thread_position_in_grid]]) {
    int sa = a[tid], sb = b[tid];
    uint ua = as_type<uint>(sa), ub = as_type<uint>(sb);
    uint r0 = as_type<uint>(mulhi(sa, sb));
    uint r1 = mulhi(ua, ub);
    uint r2 = madhi(ua, ub, tid * 13u + 7u);
    uint r3 = absdiff(sa, sb);
    uint r4 = as_type<uint>(addsat(sa * 1000000, sb * 1000000));
    uint r5 = as_type<uint>(subsat(sa * 1000000, sb * 1000000));
    out[tid] = r0 ^ r1 ^ r2 ^ r3 ^ r4 ^ r5;
}

// ---- 138: Float classify + ldexp/frexp/modf/rint/round/trunc/fract ----
kernel void cs_float_specials(device const float *in [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint tid [[thread_position_in_grid]]) {
    float x = in[tid];
    uint flags = (isnan(x) ? 1u : 0u) | (isinf(x) ? 2u : 0u) | (isfinite(x) ? 4u : 0u) | (signbit(x) ? 8u : 0u);
    if (!isfinite(x)) {
        out[tid] = flags;
        return;
    }
    int exp_v = 0;
    float mant = frexp(x, exp_v);
    float ld = ldexp(mant, exp_v + 1);
    float ip = 0.0f;
    float fp = modf(x, ip);
    float cs = copysign(abs(x), -x);
    float sum = ld + ip + fp + cs + rint(x) + round(x) + trunc(x) + fract(abs(x));
    out[tid] = flags | (uint(int(round(sum * 16.0f)) & 0xFFFF) << 8);
}

// ---- 139: Matrix ops (float2x2, float3x3, float4x4, transpose, determinant) ----
kernel void cs_matrix_ops(device const float4 *in [[buffer(0)]],
                          device float4 *out [[buffer(1)]],
                          uint tid [[thread_position_in_grid]]) {
    float t = float(tid) * 0.1f + 0.25f;
    float c = cos(t), s = sin(t);
    float2x2 m2 = float2x2(float2(c, s), float2(-s, c));
    float3x3 m3 = float3x3(float3(c, s, 0.1f), float3(-s, c, 0.2f), float3(0.0f, -0.1f, 1.5f));
    float4x4 m4 = float4x4(float4(c, s, 0, 0), float4(-s, c, 0, 0), float4(0, 0, 1.2f, 0), float4(0.1f, -0.2f, 0.3f, 1.0f));
    float4 v = in[tid];
    float4 mv4 = transpose(m4) * (m4 * v);
    float3 mv3 = m3 * v.xyz;
    float2 mv2 = m2 * v.xy;
    float d = determinant(m2) + determinant(m3) + determinant(m4);
    out[tid] = float4(mv4.x + mv3.x, mv4.y + mv2.y, mv4.z + mv3.z, d);
}

// ---- 140: Dense & sparse switch inside loop ----
kernel void cs_switch_cases(device const int *in [[buffer(0)]],
                            device uint *out [[buffer(1)]],
                            uint tid [[thread_position_in_grid]]) {
    int acc = 0;
    for (int i = 0; i < 4; ++i) {
        int k = in[(tid + uint(i)) & 63u];
        switch (k & 7) {
            case 0: acc += 3; break;
            case 1: acc += 7; break;
            case 2: acc -= 5; break;
            case 3: acc ^= 0x13; break;
            case 4: acc += 11; // fallthrough
            case 5: acc += 17; break;
            default: acc += k; break;
        }
        switch (k) {
            case -5:   acc += 101; break;
            case 17:   acc += 202; break;
            case 1000: acc += 303; break;
            default:   acc += 1;   break;
        }
    }
    out[tid] = as_type<uint>(acc);
}

// ---- 141: Packed structs with non-pow2 stride (20 bytes) ----
struct PackedRec {
    packed_float3 pos;   // 12 bytes
    ushort2       tag;   // 4 bytes
    uchar4        rgba;  // 4 bytes -> total 20 bytes
};
kernel void cs_packed_struct20(device PackedRec *recs [[buffer(0)]],
                               uint tid [[thread_position_in_grid]]) {
    PackedRec r = recs[tid];
    float3 p = float3(r.pos) * 1.5f + float3(0.25f, -0.5f, 0.75f);
    r.pos  = packed_float3(p);
    r.tag  = ushort2(r.tag.x + 10u, r.tag.y ^ 0x55u);
    r.rgba = uchar4(r.rgba.b, r.rgba.g, r.rgba.r, 255u);
    recs[tid] = r;
}

// ---- 142: 64-bit integer arithmetic ----
kernel void cs_int64_math(device const ulong *a [[buffer(0)]],
                          device const ulong *b [[buffer(1)]],
                          device ulong *out [[buffer(2)]],
                          uint tid [[thread_position_in_grid]]) {
    ulong ua = a[tid], ub = b[tid];
    long  sa = as_type<long>(ua), sb = as_type<long>(ub);
    ulong r = (ua + ub) ^ (ua - ub) ^ (ua * (ub & 0xFFFFFul));
    r ^= (ua << 7) ^ (ua >> 5) ^ as_type<ulong>(sa >> 3);
    r += (sa > sb) ? 0x100000001ul : 0x200000002ul;
    out[tid] = r;
}

// ---- 145: Screen-space derivatives dfdx / dfdy / fwidth ----
fragment float4 fs_derivatives_w6(VOut in [[stage_in]]) {
    float2 p = in.uv * 8.0f;
    float s = sin(p.x * 1.7f) * cos(p.y * 1.3f);
    float dx = abs(dfdx(s)) * 4.0f;
    float dy = abs(dfdy(s)) * 4.0f;
    float fw = fwidth(p.x * p.x + p.y * p.y) * 0.5f;
    return float4(saturate(dx), saturate(dy), saturate(fw), 1.0f);
}

// ---- 146: Hyperbolic, exp2/log2/exp10/log10/powr/rsqrt ----
fragment float4 fs_hyperbolic_exp(VOut in [[stage_in]]) {
    float x = in.uv.x * 1.5f + 0.1f;
    float y = in.uv.y * 0.8f + 0.1f;
    float r = saturate((sinh(y) + tanh(x) + asinh(x)) * 0.25f);
    float g = saturate((cosh(y) - 1.0f + atanh(y * 0.8f) + acosh(x + 1.0f)) * 0.25f);
    float b = saturate((exp2(y) * 0.2f + log2(x + 1.0f) * 0.2f + log10(x + 1.0f) + powr(x, y) * 0.2f + rsqrt(x) * 0.1f) * 0.4f);
    return float4(r, g, b, 1.0f);
}

// ---- 147: Real-world CoreImage sRGB <-> Linear <-> OKLab + vignette ----
fragment float4 fs_coreimage_oklab(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
    float3 c = tex.sample(s, in.uv).rgb;
    // sRGB -> Linear
    float3 lin = select(pow((c + 0.055f) / 1.055f, 2.4f), c / 12.92f, c <= 0.04045f);
    // Linear -> LMS -> OKLab
    float l = pow(max(0.0f, 0.4122214708f * lin.r + 0.5363325363f * lin.g + 0.0514459929f * lin.b), 1.0f / 3.0f);
    float m = pow(max(0.0f, 0.2119034982f * lin.r + 0.6806995451f * lin.g + 0.1073969566f * lin.b), 1.0f / 3.0f);
    float sv = pow(max(0.0f, 0.0883024619f * lin.r + 0.2817188376f * lin.g + 0.6299787005f * lin.b), 1.0f / 3.0f);
    float L = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * sv;
    float A = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * sv;
    float B = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * sv;
    // Boost chroma slightly & apply vignette
    float2 d = in.uv - 0.5f;
    float vig = saturate(1.0f - dot(d, d) * 1.4f);
    L *= vig; A *= 1.15f; B *= 1.15f;
    // OKLab -> Linear
    float l2 = L + 0.3963377774f * A + 0.2158037573f * B;
    float m2 = L - 0.1055613458f * A - 0.0638541728f * B;
    float s2 = L - 0.0894841775f * A - 1.2914855480f * B;
    l2 = l2 * l2 * l2; m2 = m2 * m2 * m2; s2 = s2 * s2 * s2;
    float3 out_lin = saturate(float3(+4.0767416621f * l2 - 3.3077115913f * m2 + 0.2309699292f * s2,
                                     -1.2684380046f * l2 + 2.6097574011f * m2 - 0.3413193965f * s2,
                                     -0.0041960863f * l2 - 0.7034186147f * m2 + 1.7076147010f * s2));
    float3 srgb = select(1.055f * pow(out_lin, 1.0f / 2.4f) - 0.055f, out_lin * 12.92f, out_lin <= 0.0031308f);
    return float4(saturate(srgb), 1.0f);
}

// ---- 148: Blelloch parallel prefix-sum (exclusive scan) in threadgroup memory ----
kernel void cs_blelloch_scan(device const uint *in [[buffer(0)]],
                             device uint *out [[buffer(1)]],
                             uint lid [[thread_index_in_threadgroup]]) {
    threadgroup uint tmp[64];
    tmp[lid] = in[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    // Up-sweep (reduce)
    for (uint stride = 1u; stride < 64u; stride <<= 1u) {
        uint idx = (lid + 1u) * (stride << 1u) - 1u;
        if (idx < 64u) tmp[idx] += tmp[idx - stride];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid == 0u) tmp[63] = 0u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    // Down-sweep
    for (uint stride = 32u; stride >= 1u; stride >>= 1u) {
        uint idx = (lid + 1u) * (stride << 1u) - 1u;
        if (idx < 64u) {
            uint t = tmp[idx - stride];
            tmp[idx - stride] = tmp[idx];
            tmp[idx] += t;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out[lid] = tmp[lid];
}


// ============================================================================
// Wave 7 shaders (Tests 149..188, +40 subtests -> 200 total)
// ============================================================================

// ---- 149: 1D texture sample + read ----
fragment float4 fs_tex1d_w7(VOut in [[stage_in]],
                            texture1d<float> t1d [[texture(0)]],
                            sampler s_lin [[sampler(0)]],
                            sampler s_near [[sampler(1)]]) {
    if (in.uv.y < 0.333f) return t1d.sample(s_lin, in.uv.x);
    if (in.uv.y < 0.666f) return t1d.sample(s_near, in.uv.x);
    uint idx = clamp(uint(in.uv.x * 16.0f), 0u, 15u);
    return t1d.read(idx);
}

// ---- 150: Cube sample with explicit level(lod) & gradientcube ----
fragment float4 fs_cube_lod_grad_w7(VOut in [[stage_in]],
                                    texturecube<float> tc [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f) * 2.0f - 1.0f;
    float3 dir = normalize(float3(q.x, q.y, 1.0f));
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return tc.sample(s, dir, level(0.0f));
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return tc.sample(s, dir, level(1.0f));
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) return tc.sample(s, dir, level(2.0f));
    return tc.sample(s, dir, gradientcube(float3(0.4f, 0.0f, 0.0f), float3(0.0f, 0.4f, 0.0f)));
}

// ---- 151: 3D texture trilinear mipmap + explicit level(lod) ----
fragment float4 fs_tex3d_trilin_w7(VOut in [[stage_in]],
                                   texture3d<float> t3d [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f);
    if (in.uv.y < 0.5f) {
        float z = (in.uv.x < 0.5f) ? 0.25f : 0.75f;
        return t3d.sample(s, float3(q, z), level(0.0f));
    } else {
        float lod = (in.uv.x < 0.5f) ? 0.5f : 1.5f;
        return t3d.sample(s, float3(q, 0.5f), level(lod));
    }
}

// ---- 152: 2D array sample with explicit level(lod) + dynamic slice ----
fragment float4 fs_2da_lod_w7(VOut in [[stage_in]],
                              texture2d_array<float> ta [[texture(0)]],
                              sampler s [[sampler(0)]]) {
    uint slice = (in.uv.x >= 0.5f ? 1u : 0u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float2 q = fract(in.uv * 2.0f);
    float lod = (q.x < 0.5f) ? 0.0f : 1.0f;
    return ta.sample(s, q, slice, level(lod));
}

// ---- 153: Depth cube shadow map sample_compare ----
fragment float4 fs_depth_cube_cmp_w7(VOut in [[stage_in]],
                                     depthcube<float> dc [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    uint face = clamp(uint(in.uv.x * 6.0f), 0u, 5u);
    float3 dir;
    if (face == 0u) dir = float3( 1, 0, 0);
    else if (face == 1u) dir = float3(-1, 0, 0);
    else if (face == 2u) dir = float3( 0, 1, 0);
    else if (face == 3u) dir = float3( 0,-1, 0);
    else if (face == 4u) dir = float3( 0, 0, 1);
    else                 dir = float3( 0, 0,-1);
    float ref_d = in.uv.y;
    float lit = dc.sample_compare(s, dir, ref_d);
    return float4(lit, float(face) / 5.0f, ref_d, 1.0f);
}

// ---- 154: Depth 2D array cascaded shadow map sample_compare ----
fragment float4 fs_depth_2da_cmp_w7(VOut in [[stage_in]],
                                    depth2d_array<float> da [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    uint slice = clamp(uint(in.uv.x * 4.0f), 0u, 3u);
    float2 uv = float2(fract(in.uv.x * 4.0f), in.uv.y);
    float ref_d = in.uv.y;
    float lit = da.sample_compare(s, uv, slice, ref_d);
    return float4(lit, float(slice) / 3.0f, 1.0f - lit, 1.0f);
}

// ---- 155: Cube viewed as 2D array ----
fragment float4 fs_cube_as_2da_w7(VOut in [[stage_in]],
                                  texture2d_array<float> ta [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    uint slice = clamp(uint(in.uv.x * 6.0f), 0u, 5u);
    float2 uv = float2(fract(in.uv.x * 6.0f), in.uv.y);
    return ta.sample(s, uv, slice);
}

// ---- 156: Format reinterpret view (RGBA8Unorm -> R32Uint) ----
fragment float4 fs_view_r32u_w7(VOut in [[stage_in]],
                                texture2d<uint> tu [[texture(0)]]) {
    uint2 p = uint2(clamp(uint(in.uv.x * 16.0f), 0u, 15u), clamp(uint(in.uv.y * 16.0f), 0u, 15u));
    uint raw = tu.read(p).r;
    float r = float(raw & 0xFFu) / 255.0f;
    float g = float((raw >> 8) & 0xFFu) / 255.0f;
    float b = float((raw >> 16) & 0xFFu) / 255.0f;
    return float4(r, g, b, 1.0f);
}

// ---- 157: Swizzle view visualization ----
fragment float4 fs_swizzle_vis_w7(VOut in [[stage_in]],
                                  texture2d<float> t0 [[texture(0)]],
                                  texture2d<float> t1 [[texture(1)]],
                                  sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f) return t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y));
    return t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y));
}

// ---- 159: No-perspective vs perspective interpolation ----
struct NoPerspVOut {
    float4 pos [[position]];
    float2 uv_persp;
    float2 uv_nopersp [[center_no_perspective]];
};
vertex NoPerspVOut vs_nopersp_w7(uint vid [[vertex_id]]) {
    // 2 triangles forming a foreshortened trapezoid (bottom w=1, top w=4)
    const float4 pts[6] = {
        float4(-0.9f, -0.9f, 0.0f, 1.0f), float4( 0.9f, -0.9f, 0.0f, 1.0f), float4( 0.9f*4.0f,  0.9f*4.0f, 0.0f, 4.0f),
        float4(-0.9f, -0.9f, 0.0f, 1.0f), float4( 0.9f*4.0f,  0.9f*4.0f, 0.0f, 4.0f), float4(-0.9f*4.0f,  0.9f*4.0f, 0.0f, 4.0f),
    };
    const float2 uvs[6] = {
        float2(0,0), float2(1,0), float2(1,1),
        float2(0,0), float2(1,1), float2(0,1),
    };
    NoPerspVOut o;
    o.pos = pts[vid];
    o.uv_persp = uvs[vid];
    o.uv_nopersp = uvs[vid];
    return o;
}
fragment float4 fs_nopersp_w7(NoPerspVOut in [[stage_in]]) {
    return float4(in.uv_persp.y, in.uv_nopersp.y, abs(in.uv_persp.y - in.uv_nopersp.y) * 2.0f, 1.0f);
}

// ---- 160: MSAA sample_id & sample_mask output ----
struct SampleMaskOut {
    float4 col [[color(0)]];
    uint   mask [[sample_mask]];
};
fragment SampleMaskOut fs_msaa_sample_mask_w7(VOut in [[stage_in]], uint sid [[sample_id]]) {
    SampleMaskOut o;
    o.col = float4(float(sid) / 3.0f, in.uv.x, in.uv.y, 1.0f);
    o.mask = (in.uv.x < 0.5f) ? 0x5u : 0xFu;
    return o;
}

// ---- 161: 4 simultaneous clip_distance planes ----
struct Clip4VOut {
    float4 pos [[position]];
    float2 uv;
    float  clip [[clip_distance]] [4];
};
struct Clip4FIn {
    float4 pos [[position]];
    float2 uv;
};
vertex Clip4VOut vs_clip4_w7(uint vid [[vertex_id]]) {
    const float2 pts[6] = {
        float2(-0.9f,-0.9f), float2(0.9f,-0.9f), float2(0.9f,0.9f),
        float2(-0.9f,-0.9f), float2(0.9f, 0.9f), float2(-0.9f,0.9f),
    };
    float2 p = pts[vid];
    Clip4VOut o;
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv  = p * 0.5f + 0.5f;
    o.clip[0] = 1.05f - (p.x + p.y);
    o.clip[1] = 1.05f - (-p.x + p.y);
    o.clip[2] = 1.05f - (p.x - p.y);
    o.clip[3] = 1.05f - (-p.x - p.y);
    return o;
}
fragment float4 fs_clip4_w7(Clip4FIn in [[stage_in]]) {
    return float4(in.uv.x, in.uv.y, 0.7f, 1.0f);
}

// ---- 162: Point sprites with varying point_size & point_coord ----
struct PtVOut {
    float4 pos [[position]];
    float  psize [[point_size]];
    float4 col;
};
vertex PtVOut vs_points4_w7(uint vid [[vertex_id]]) {
    const float2 pts[4] = { float2(-0.5f,-0.5f), float2(0.5f,-0.5f), float2(-0.5f,0.5f), float2(0.5f,0.5f) };
    const float  szs[4] = { 6.0f, 10.0f, 14.0f, 18.0f };
    const float4 cls[4] = { float4(0.95,0.2,0.2,1), float4(0.2,0.95,0.3,1), float4(0.2,0.4,0.95,1), float4(0.95,0.85,0.15,1) };
    PtVOut o;
    o.pos   = float4(pts[vid], 0.0f, 1.0f);
    o.psize = szs[vid];
    o.col   = cls[vid];
    return o;
}
fragment float4 fs_points4_w7(PtVOut in [[stage_in]], float2 pc [[point_coord]]) {
    float d = length(pc - 0.5f);
    if (d > 0.48f) discard_fragment();
    return float4(in.col.rgb * (1.0f - d), 1.0f);
}

// ---- 165: Dynamic vertex/fragment buffer offsets ----
vertex VOut vs_dyn_off_w7(constant float4 *ofs [[buffer(0)]], uint vid [[vertex_id]]) {
    const float2 pts[6] = {
        float2(-0.35f,-0.35f), float2(0.35f,-0.35f), float2(0.35f,0.35f),
        float2(-0.35f,-0.35f), float2(0.35f, 0.35f), float2(-0.35f,0.35f),
    };
    VOut o;
    o.pos = float4(pts[vid] + ofs->xy, 0.0f, 1.0f);
    o.uv  = pts[vid] + 0.5f;
    o.col = float4(1.0f);
    return o;
}
fragment float4 fs_dyn_off_w7(VOut in [[stage_in]], constant float4 *col [[buffer(0)]]) {
    return *col;
}

// ---- 166: 2-MRT independent blend states ----
struct MRT2OutW7 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};
fragment MRT2OutW7 fs_mrt2_blend_w7(VOut in [[stage_in]]) {
    MRT2OutW7 o;
    o.c0 = float4(0.6f, 0.3f, 0.8f, 0.5f);
    o.c1 = float4(0.4f, 0.7f, 0.2f, 0.75f);
    return o;
}

// ---- 167: SIMD prefix scan & reductions (uint + float) ----
kernel void cs_simd_scan_w7(device const uint *in [[buffer(0)]],
                            device uint *out [[buffer(1)]],
                            uint gid [[thread_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]]) {
    uint v = in[gid];
    uint inc = simd_prefix_inclusive_sum(v);
    uint exc = simd_prefix_exclusive_sum(v);
    uint tot = simd_sum(v);
    uint mn  = simd_min(v);
    uint mx  = simd_max(v);
    float fv = float(v) * 0.25f;
    uint finc = uint(simd_prefix_inclusive_sum(fv) * 4.0f + 0.5f);
    out[gid] = (inc ^ (exc << 1) ^ tot ^ (mn << 12) ^ (mx << 18) ^ finc) ^ (lane * 7u);
}

// ---- 168: SIMD shuffles & broadcast ----
kernel void cs_simd_shuf_w7(device const uint *in [[buffer(0)]],
                            device uint *out [[buffer(1)]],
                            uint gid [[thread_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]]) {
    uint v = in[gid];
    uint a = simd_shuffle(v, lane ^ 3u);
    uint b = simd_shuffle_xor(v, 1u);
    uint c = simd_broadcast(v, 0u);
    uint d = simd_shuffle_down(v, 1u);
    uint e = simd_shuffle_up(v, 1u);
    // Mask out edge lanes where down/up are implementation-defined
    uint dm = (lane < 3u) ? d : 0u;
    uint em = (lane > 0u) ? e : 0u;
    out[gid] = a ^ (b << 3) ^ (c << 6) ^ dm ^ (em << 9);
}

// ---- 169: Quad shuffle / broadcast / sum in fragment ----
fragment float4 fs_quad_ops_w7(VOut in [[stage_in]]) {
    float v = in.uv.x * 0.5f + in.uv.y * 0.5f;
    float qx = quad_shuffle_xor(v, 1u);
    float qy = quad_shuffle_xor(v, 2u);
    float qb = quad_broadcast(v, 0u);
    float qs = quad_sum(v) * 0.25f;
    return float4(saturate(qx), saturate(qy), saturate(qb * 0.5f + qs * 0.5f), 1.0f);
}

// ---- 170: Atomic bitwise & sub on device buffer ----
kernel void cs_atomic_bitwise_w7(device atomic_uint *buf [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    atomic_fetch_or_explicit(&buf[0], 1u << (tid & 31u), memory_order_relaxed);
    atomic_fetch_and_explicit(&buf[1], ~(1u << ((tid * 3u) & 31u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&buf[2], (tid * 0x10203u + 1u), memory_order_relaxed);
    atomic_fetch_sub_explicit(&buf[3], (tid + 1u), memory_order_relaxed);
}

// ---- 171: 2D tiled matrix transpose in threadgroup float[16][17] ----
kernel void cs_tg_transpose_w7(device const uint *in [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup uint tile[16][17];
    tile[lid.y][lid.x] = in[lid.y * 16u + lid.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[lid.y * 16u + lid.x] = tile[lid.x][lid.y];
}

// ---- 172: 3 chained dispatches in one compute encoder ----
kernel void cs_chain_step_w7(device const uint *in [[buffer(0)]],
                             device uint *out [[buffer(1)]],
                             constant uint &k [[buffer(2)]],
                             uint tid [[thread_position_in_grid]]) {
    out[tid] = in[(tid + 1u) & 63u] * 3u + k;
}

// ---- 173: Indirect compute dispatch with multiple offsets ----
kernel void cs_ind_add_w7(device uint *out [[buffer(0)]],
                          constant uint &tag [[buffer(1)]],
                          uint tid [[thread_position_in_grid]]) {
    out[tid] += tag + tid;
}

// ---- 174: float3 (16B stride) vs packed_float3 (12B stride) ----
kernel void cs_vec3_stride_w7(device const float3 *a [[buffer(0)]],
                              device const packed_float3 *b [[buffer(1)]],
                              device float3 *out_a [[buffer(2)]],
                              device packed_float3 *out_b [[buffer(3)]],
                              uint tid [[thread_position_in_grid]]) {
    float3 va = a[tid];
    float3 vb = float3(b[tid]);
    out_a[tid] = va + vb * 2.0f;
    out_b[tid] = packed_float3(va * 0.5f - vb);
}

// ---- 175: 16-bit & 8-bit signed/unsigned arithmetic ----
kernel void cs_short_char_math_w7(device const short4 *in_s [[buffer(0)]],
                                  device const uchar4 *in_u [[buffer(1)]],
                                  device short4 *out_s [[buffer(2)]],
                                  device uchar4 *out_u [[buffer(3)]],
                                  uint tid [[thread_position_in_grid]]) {
    short4 s = in_s[tid];
    uchar4 u = in_u[tid];
    short4 sr = short4(short(s.x + s.y), short(s.y - s.z), short(s.z >> 2), short((s.w < 0) ? -s.w : s.w));
    uchar4 ur = uchar4(uchar(u.x + 100u), uchar(u.y ^ 0xA5u), uchar(u.z >> 1), uchar(u.w * 3u));
    out_s[tid] = sr;
    out_u[tid] = ur;
}

// ---- 176: half & half4 transcendental math ----
kernel void cs_half_trig_w7(device const half4 *in [[buffer(0)]],
                            device half4 *out [[buffer(1)]],
                            uint tid [[thread_position_in_grid]]) {
    half4 v = in[tid];
    half4 r;
    r.x = sin(v.x) * half(0.5h) + cos(v.y) * half(0.5h);
    r.y = exp(clamp(v.y, half(-2.0h), half(2.0h))) * half(0.1h);
    r.z = sqrt(abs(v.z) + half(0.25h)) * rsqrt(abs(v.w) + half(1.0h));
    r.w = fma(v.x, v.y, clamp(v.z, half(-1.0h), half(1.0h)));
    out[tid] = r;
}

// ---- 177: Signed & unsigned div/rem edge cases ----
kernel void cs_div_rem_w7(device const int *a [[buffer(0)]],
                          device const int *b [[buffer(1)]],
                          device uint *out [[buffer(2)]],
                          uint tid [[thread_position_in_grid]]) {
    int sa = a[tid], sb = b[tid];
    uint ua = as_type<uint>(sa), ub = as_type<uint>(sb);
    int sd = sa / sb;
    int sr = sa % sb;
    uint ud = ua / (ub | 1u);
    uint ur = ua % (ub | 1u);
    out[tid] = as_type<uint>(sd) ^ (as_type<uint>(sr) << 8) ^ (ud << 16) ^ (ur << 24);
}

// ---- 178: Quake III fast rsqrt + float/half bitcast tricks ----
kernel void cs_bitcast_tricks_w7(device const float *in [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint tid [[thread_position_in_grid]]) {
    float x = in[tid];
    uint i = as_type<uint>(x);
    i = 0x5f3759dfu - (i >> 1);
    float y = as_type<float>(i);
    y = y * (1.5f - 0.5f * x * y * y);
    half h = half(y);
    ushort hb = as_type<ushort>(h);
    half h2 = as_type<half>(ushort(hb ^ 0x0001u));
    out[tid] = as_type<uint>(float(h2)) ^ (uint(hb) << 16);
}

// ---- 179: 3-level nested loops with break/continue + early return ----
kernel void cs_nested_loops_w7(device const int *in [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               uint tid [[thread_position_in_grid]]) {
    int lim = in[tid];
    if (lim < 0) { out[tid] = 0xDEAD0000u | tid; return; }
    int acc = 0;
    for (int i = 0; i < 4; ++i) {
        if (i == 2 && (tid & 1u)) continue;
        for (int j = 0; j < 4; ++j) {
            if (j == 3 && i == 1) break;
            for (int k = 0; k < 3; ++k) {
                if ((i + j + k) > lim) break;
                acc += (i * 11 + j * 5 + k + 1);
            }
        }
    }
    out[tid] = as_type<uint>(acc);
}

// ---- 180: Chain of 3 noinline helpers with thread pointers & structs ----
struct HStateW7 { float a; float b; uint tag; };
__attribute__((noinline))
static void helper_f3_w7(thread HStateW7 &st, float k) {
    st.a = st.a * k + 0.25f;
    st.tag ^= 0x1357u;
}
__attribute__((noinline))
static float helper_f2_w7(thread HStateW7 &st, float x) {
    helper_f3_w7(st, x + 1.0f);
    st.b += st.a * 0.5f;
    return st.a + st.b;
}
__attribute__((noinline))
static uint helper_f1_w7(float x, uint tid) {
    HStateW7 st = { x, x * 0.5f, tid * 17u + 3u };
    float r = helper_f2_w7(st, 0.75f);
    return (uint(int(round(r * 64.0f))) & 0xFFFFu) | ((st.tag & 0xFFFFu) << 16);
}
kernel void cs_noinline_chain_w7(device const float *in [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint tid [[thread_position_in_grid]]) {
    out[tid] = helper_f1_w7(in[tid], tid);
}

// ---- 181: Real-world 3D SDF Raymarching ----
static float sdf_scene_w7(float3 p) {
    float d_sph = length(p - float3(-0.35f, 0.0f, 0.0f)) - 0.55f;
    float3 q = abs(p - float3(0.45f, 0.0f, 0.0f)) - float3(0.4f);
    float d_box = length(max(q, 0.0f)) + min(max(q.x, max(q.y, q.z)), 0.0f);
    float h = saturate(0.5f + 0.5f * (d_box - d_sph) / 0.25f);
    return mix(d_box, d_sph, h) - 0.25f * h * (1.0f - h);
}
fragment float4 fs_raymarch_sdf_w7(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 ro = float3(0.0f, 0.1f, 2.2f);
    float3 rd = normalize(float3(p, -1.6f));
    float t = 0.0f;
    bool hit = false;
    for (int i = 0; i < 32; ++i) {
        float d = sdf_scene_w7(ro + rd * t);
        if (d < 0.002f) { hit = true; break; }
        t += d;
        if (t > 6.0f) break;
    }
    if (!hit) return float4(0.08f, 0.12f, 0.22f + 0.15f * in.uv.y, 1.0f);
    float3 pos = ro + rd * t;
    float2 e = float2(0.003f, 0.0f);
    float3 n = normalize(float3(
        sdf_scene_w7(pos + e.xyy) - sdf_scene_w7(pos - e.xyy),
        sdf_scene_w7(pos + e.yxy) - sdf_scene_w7(pos - e.yxy),
        sdf_scene_w7(pos + e.yyx) - sdf_scene_w7(pos - e.yyx)));
    float3 ldir = normalize(float3(0.6f, 0.8f, 0.5f));
    float diff = max(dot(n, ldir), 0.0f);
    float spec = pow(max(dot(reflect(-ldir, n), -rd), 0.0f), 16.0f);
    float3 col = float3(0.25f, 0.55f, 0.85f) * (0.15f + 0.85f * diff) + float3(0.8f) * spec;
    return float4(saturate(col), 1.0f);
}

// ---- 182: Real-world 2D Voronoi / Worley cellular noise ----
static float2 hash22_w7(int2 p) {
    uint h = uint(p.x * 374761393 + p.y * 668265263);
    h = (h ^ (h >> 13)) * 1274126177u;
    uint h2 = (h ^ (h >> 16)) * 2246822519u;
    return float2(float(h & 0xFFFFu) / 65535.0f, float(h2 & 0xFFFFu) / 65535.0f);
}
fragment float4 fs_voronoi_w7(VOut in [[stage_in]]) {
    float2 x = in.uv * 5.0f;
    int2 n = int2(floor(x));
    float2 f = fract(x);
    float md = 8.0f;
    float2 best_h = float2(0.0f);
    for (int j = -1; j <= 1; ++j) {
        for (int i = -1; i <= 1; ++i) {
            int2 g = int2(i, j);
            float2 o = hash22_w7(n + g);
            float2 r = float2(g) + o - f;
            float d = dot(r, r);
            if (d < md) { md = d; best_h = o; }
        }
    }
    return float4(saturate(sqrt(md)), best_h.x, best_h.y, 1.0f);
}

// ---- 183: Real-world 2-pass separable 9-tap Gaussian blur ----
fragment float4 fs_gauss_sep_w7(VOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]],
                                sampler s [[sampler(0)]],
                                constant float2 &dir [[buffer(0)]]) {
    const float w[5] = { 0.227027f, 0.1945946f, 0.1216216f, 0.054054f, 0.016216f };
    float3 acc = tex.sample(s, in.uv).rgb * w[0];
    for (int i = 1; i <= 4; ++i) {
        float2 ofs = dir * float(i);
        acc += tex.sample(s, in.uv + ofs).rgb * w[i];
        acc += tex.sample(s, in.uv - ofs).rgb * w[i];
    }
    return float4(acc, 1.0f);
}

// ---- 184: Real-world PBR GGX + TBN normal map + ACES tone-mapping ----
fragment float4 fs_pbr_ggx_w7(VOut in [[stage_in]]) {
    float3 T = float3(1, 0, 0), B = float3(0, 1, 0), N = float3(0, 0, 1);
    float3x3 TBN = float3x3(T, B, N);
    float2 a = in.uv * 12.56637f;
    float3 tn = normalize(float3(sin(a.x) * 0.35f, cos(a.y) * 0.35f, 1.0f));
    float3 n = normalize(TBN * tn);
    float3 v = normalize(float3(0.0f, 0.0f, 1.0f));
    float3 l = normalize(float3(in.uv.x - 0.5f, in.uv.y - 0.5f, 0.7f));
    float3 h = normalize(v + l);
    float rough = clamp(in.uv.x, 0.12f, 0.95f);
    float metal = step(0.5f, in.uv.y);
    float3 base = float3(0.85f, 0.45f, 0.22f);
    float3 F0 = mix(float3(0.04f), base, metal);
    float NoH = max(dot(n, h), 0.0f), NoV = max(dot(n, v), 0.001f), NoL = max(dot(n, l), 0.0f), HoV = max(dot(h, v), 0.0f);
    float alpha = rough * rough; float a2 = alpha * alpha;
    float denom = NoH * NoH * (a2 - 1.0f) + 1.0f;
    float D = a2 / (3.14159265f * denom * denom);
    float k = (rough + 1.0f); k = (k * k) * 0.125f;
    float G = (NoV / (NoV * (1.0f - k) + k)) * (NoL / (NoL * (1.0f - k) + k));
    float3 F = F0 + (1.0f - F0) * pow(1.0f - HoV, 5.0f);
    float3 spec = (D * G * F) / max(4.0f * NoV * NoL, 0.001f);
    float3 kd = (1.0f - F) * (1.0f - metal);
    float3 c = (kd * base / 3.14159265f + spec) * NoL * 2.5f + base * 0.04f;
    // ACES filmic
    c = (c * (2.51f * c + 0.03f)) / (c * (2.43f * c + 0.59f) + 0.14f);
    return float4(saturate(c), 1.0f);
}

// ---- 185: Real-world Bitonic Sort 64 in threadgroup memory ----
kernel void cs_bitonic_sort64_w7(device const uint *in [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint lid [[thread_index_in_threadgroup]]) {
    threadgroup uint arr[64];
    arr[lid] = in[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint k = 2u; k <= 64u; k <<= 1u) {
        for (uint j = k >> 1u; j > 0u; j >>= 1u) {
            uint ixj = lid ^ j;
            if (ixj > lid) {
                bool asc = ((lid & k) == 0u);
                uint a = arr[lid], b = arr[ixj];
                if ((asc && a > b) || (!asc && a < b)) {
                    arr[lid] = b;
                    arr[ixj] = a;
                }
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
        }
    }
    out[lid] = arr[lid];
}

// ---- 186: Real-world 16-bin image histogram (tg atomics -> device atomics) ----
kernel void cs_histogram16_w7(texture2d<float> img [[texture(0)]],
                              device atomic_uint *bins [[buffer(0)]],
                              uint2 gid [[thread_position_in_grid]],
                              uint lid [[thread_index_in_threadgroup]]) {
    threadgroup atomic_uint local_bins[16];
    if (lid < 16u) atomic_store_explicit(&local_bins[lid], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (gid.x < 32u && gid.y < 32u) {
        float4 c = img.read(gid);
        float lum = dot(c.rgb, float3(0.299f, 0.587f, 0.114f));
        uint b = min(uint(lum * 16.0f), 15u);
        atomic_fetch_add_explicit(&local_bins[b], 1u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        uint v = atomic_load_explicit(&local_bins[lid], memory_order_relaxed);
        atomic_fetch_add_explicit(&bins[lid], v, memory_order_relaxed);
    }
}

// ---- 187: Blit fill + copy verification ----
kernel void cs_xor_bytes_w7(device const uint *buf [[buffer(0)]],
                            device uint *out [[buffer(1)]],
                            uint tid [[thread_position_in_grid]]) {
    out[tid] = buf[tid] ^ (tid * 0x01010101u);
}

// ---- 188: Render -> Compute (edge detect) -> Render composite ----
kernel void cs_edge_detect_w7(texture2d<float, access::read> src [[texture(0)]],
                              texture2d<float, access::write> dst [[texture(1)]],
                              uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    uint xm = (gid.x > 0u) ? (gid.x - 1u) : 0u;
    uint xp = (gid.x < 63u) ? (gid.x + 1u) : 63u;
    uint ym = (gid.y > 0u) ? (gid.y - 1u) : 0u;
    uint yp = (gid.y < 63u) ? (gid.y + 1u) : 63u;
    float3 gx = src.read(uint2(xp, gid.y)).rgb - src.read(uint2(xm, gid.y)).rgb;
    float3 gy = src.read(uint2(gid.x, yp)).rgb - src.read(uint2(gid.x, ym)).rgb;
    float3 e = saturate(sqrt(gx * gx + gy * gy) * 6.0f);
    dst.write(float4(e, 1.0f), gid);
}
fragment float4 fs_pingpong_comp_w7(VOut in [[stage_in]],
                                    texture2d<float> t_orig [[texture(0)]],
                                    texture2d<float> t_edge [[texture(1)]],
                                    sampler s [[sampler(0)]]) {
    float3 a = t_orig.sample(s, in.uv).rgb;
    float3 e = t_edge.sample(s, in.uv).rgb;
    return float4(saturate(a * 0.5f + e * 0.8f), 1.0f);
}

// ============================================================================
// Wave 8 Shaders (Tests 189 .. 228)
// ============================================================================

// ---- 189: Hyperbolic & inverse trig + sincos ----
fragment float4 fs_math_hyper_w8(VOut in [[stage_in]]) {
    float x = in.uv.x * 1.4f - 0.7f;
    float y = in.uv.y * 1.4f - 0.7f;
    float a = saturate(tanh(x * 2.0f) * 0.5f + 0.5f);
    float b = saturate(asinh(sinh(y)) * 0.5f + 0.5f);
    float c = saturate((acosh(1.0f + abs(x)) + atanh(clamp(y * 0.8f, -0.8f, 0.8f))) * 0.35f + 0.3f);
    float cs = 0.0f;
    float sn = sincos(atan2(y, x + 0.01f), cs);
    float d = saturate(0.5f + 0.25f * sn + 0.25f * cs);
    return float4(a, b, c, d);
}

// ---- 190: pow/powr/exp/exp2/exp10/log/log2/log10/rsqrt/fma ----
fragment float4 fs_math_powlog_w8(VOut in [[stage_in]]) {
    float x = clamp(in.uv.x, 0.05f, 0.95f);
    float y = clamp(in.uv.y, 0.05f, 0.95f);
    float r = saturate(pow(x, 0.7f) * 0.5f + powr(y, 1.3f) * 0.5f);
    float g = saturate(log2(exp2(x * 2.0f)) * 0.4f + log10(exp10(y * 0.8f)) * 0.4f);
    float b = saturate(log(exp(x)) * 0.5f + rsqrt(y + 1.0f) * 0.5f);
    float a = saturate(fma(x, y, 0.25f));
    return float4(r, g, b, a);
}

// ---- 191: Rounding, fmod, modf, copysign, sign ----
fragment float4 fs_math_round_w8(VOut in [[stage_in]]) {
    float x = in.uv.x * 6.0f - 3.0f;
    float y = in.uv.y * 6.0f - 3.0f;
    float ip = 0.0f;
    float fp = modf(x, ip);
    float r = saturate((rint(x) + round(y)) * 0.12f + 0.5f);
    float g = saturate((trunc(x) + ceil(y) + floor(x)) * 0.08f + 0.5f);
    float b = saturate(abs(fmod(x, 1.3f)) * 0.5f + abs(fp) * 0.5f);
    float a = saturate(0.5f + 0.25f * copysign(0.8f, x) + 0.25f * sign(y));
    return float4(r, g, b, a);
}

// ---- 192: Geometry vec ops (cross, reflect, refract, faceforward, distance) ----
fragment float4 fs_geom_ops_w8(VOut in [[stage_in]]) {
    float3 I = normalize(float3(in.uv * 2.0f - 1.0f, -1.0f));
    float3 N = normalize(float3(in.uv.x - 0.5f, in.uv.y - 0.5f, 1.0f));
    float3 Nref = float3(0.0f, 0.0f, -1.0f);
    float3 ff = faceforward(N, I, Nref);
    float3 R = reflect(I, N);
    float3 T = refract(I, N, 0.75f);
    float3 C = cross(R, ff);
    float d = distance(in.uv, float2(0.5f, 0.5f));
    return float4(saturate(R.x * 0.5f + 0.5f),
                  saturate(T.y * 0.5f + 0.5f),
                  saturate(length(C) * 0.5f + d * 0.5f),
                  1.0f);
}

// ---- 193: Matrix ops (float2x2, float3x3, float4x4, transpose, determinant, 3x4) ----
fragment float4 fs_matrix_ops_w8(VOut in [[stage_in]]) {
    float a = in.uv.x * 1.5f;
    float b = in.uv.y * 1.5f;
    float2x2 m2 = float2x2(float2(cos(a), sin(a)), float2(-sin(a), cos(a)));
    float2 v2 = transpose(m2) * (in.uv - 0.5f);
    float det2 = determinant(m2);
    float3x3 m3 = float3x3(float3(1.0f, 0.2f * a, 0.0f),
                           float3(0.0f, 1.0f, 0.2f * b),
                           float3(0.1f, 0.0f, 1.0f));
    float det3 = determinant(m3);
    float4x4 m4 = float4x4(float4(1.0f, 0.0f, 0.0f, 0.0f),
                           float4(0.0f, 1.0f, 0.0f, 0.0f),
                           float4(0.0f, 0.0f, 1.0f, 0.0f),
                           float4(a * 0.2f, b * 0.2f, 0.1f, 1.0f));
    float4 p4 = m4 * float4(v2, 0.5f, 1.0f);
    float3x4 m34 = float3x4(float4(1.0f, 0.0f, 0.0f, 0.1f),
                            float4(0.0f, 1.0f, 0.0f, 0.2f),
                            float4(0.0f, 0.0f, 1.0f, 0.3f));
    float4 r4 = m34 * float3(p4.x, p4.y, det3 * 0.5f);
    return float4(saturate(r4.x + 0.5f), saturate(r4.y + 0.5f), saturate(det2 * 0.5f), saturate(r4.w));
}

// ---- 194: Screen-space derivatives (dfdx, dfdy, fwidth) ----
fragment float4 fs_deriv_w8(VOut in [[stage_in]]) {
    float f = sin(in.uv.x * 12.56637f) * cos(in.uv.y * 12.56637f);
    float dx = abs(dfdx(f)) * 4.0f;
    float dy = abs(dfdy(f)) * 4.0f;
    float fw = fwidth(in.uv.x * 16.0f + in.uv.y * 8.0f) * 2.0f;
    return float4(saturate(dx), saturate(dy), saturate(fw), 1.0f);
}

// ---- 195: Partial-quad discard_fragment ----
fragment float4 fs_discard_quad_w8(VOut in [[stage_in]]) {
    int cx = int(floor(in.uv.x * 8.0f));
    int cy = int(floor(in.uv.y * 8.0f));
    if (((cx + cy) & 1) == 0) {
        discard_fragment();
    }
    return float4(in.uv.x, in.uv.y, 0.75f, 1.0f);
}

// ---- 196: Fragment depth output [[depth(any)]] ----
struct DepthOutW8 {
    float4 color [[color(0)]];
    float depth [[depth(any)]];
};
fragment DepthOutW8 fs_depth_write_w8(VOut in [[stage_in]], constant float4 &params [[buffer(0)]]) {
    DepthOutW8 o;
    o.color = float4(params.rgb, 1.0f);
    // Sloped custom depth controlled by params.w
    o.depth = saturate(params.w + (in.uv.x - 0.5f) * 0.6f);
    return o;
}

// ---- 197: Mixed flat + perspective + noperspective varyings ----
struct MixInterpOutW8 {
    float4 pos [[position]];
    float4 flat_col [[flat]];
    float2 persp_uv [[center_perspective]];
    float2 nopersp_uv [[center_no_perspective]];
};
vertex MixInterpOutW8 vs_mix_interp_w8(uint vid [[vertex_id]]) {
    const float4 pts[6] = {
        float4(-0.9f, -0.9f, 0.1f, 0.5f),
        float4( 0.9f, -0.9f, 0.1f, 0.5f),
        float4( 0.9f,  0.9f, 0.9f, 2.5f),
        float4(-0.9f, -0.9f, 0.1f, 0.5f),
        float4( 0.9f,  0.9f, 0.9f, 2.5f),
        float4(-0.9f,  0.9f, 0.9f, 2.5f),
    };
    const float2 uvs[6] = {
        float2(0,0), float2(1,0), float2(1,1),
        float2(0,0), float2(1,1), float2(0,1),
    };
    const float4 cols[6] = {
        float4(0.9f, 0.2f, 0.1f, 1.0f), float4(0.1f, 0.9f, 0.2f, 1.0f), float4(0.2f, 0.3f, 0.9f, 1.0f),
        float4(0.8f, 0.6f, 0.1f, 1.0f), float4(0.2f, 0.8f, 0.8f, 1.0f), float4(0.7f, 0.2f, 0.9f, 1.0f),
    };
    MixInterpOutW8 o;
    o.pos = pts[vid];
    o.flat_col = cols[vid];
    o.persp_uv = uvs[vid];
    o.nopersp_uv = uvs[vid];
    return o;
}
fragment float4 fs_mix_interp_w8(MixInterpOutW8 in [[stage_in]]) {
    return float4(in.persp_uv.y, in.nopersp_uv.y, in.flat_col.r * 0.5f + in.flat_col.b * 0.5f, 1.0f);
}

// ---- 198: Point sprite with [[point_coord]] & [[point_size]] ----
struct PtSpriteOutW8 {
    float4 pos [[position]];
    float psize [[point_size]];
    float3 col;
};
vertex PtSpriteOutW8 vs_pt_sprite_w8(uint vid [[vertex_id]]) {
    const float2 pos[4] = {
        float2(-0.45f, -0.45f), float2(0.45f, -0.45f),
        float2(-0.45f,  0.45f), float2(0.45f,  0.45f),
    };
    const float3 col[4] = {
        float3(1.0f, 0.2f, 0.2f), float3(0.2f, 1.0f, 0.2f),
        float3(0.2f, 0.4f, 1.0f), float3(1.0f, 0.9f, 0.2f),
    };
    PtSpriteOutW8 o;
    o.pos = float4(pos[vid], 0.0f, 1.0f);
    o.psize = 18.0f + float(vid) * 4.0f;
    o.col = col[vid];
    return o;
}
fragment float4 fs_pt_sprite_w8(PtSpriteOutW8 in [[stage_in]], float2 pc [[point_coord]]) {
    float r = length(pc - 0.5f) * 2.0f;
    if (r > 0.95f) discard_fragment();
    return float4(in.col * (1.0f - r * 0.6f), 1.0f);
}

// ---- 199: 1D array texture sample ----
fragment float4 fs_tex1d_arr_w8(VOut in [[stage_in]],
                                texture1d_array<float> tex [[texture(0)]],
                                sampler s [[sampler(0)]]) {
    uint slice = uint(clamp(floor(in.uv.y * 4.0f), 0.0f, 3.0f));
    return tex.sample(s, in.uv.x, slice);
}

// ---- 200: Gather all 4 components + gather_compare ----
fragment float4 fs_gather_cmp_w8(VOut in [[stage_in]],
                                 texture2d<float> tcol [[texture(0)]],
                                 depth2d<float> tdep [[texture(1)]],
                                 sampler s [[sampler(0)]],
                                 sampler scmp [[sampler(1)]]) {
    float4 g0 = tcol.gather(s, in.uv, int2(0, 0), component::x);
    float4 g1 = tcol.gather(s, in.uv, int2(0, 0), component::y);
    float4 g2 = tcol.gather(s, in.uv, int2(0, 0), component::z);
    float4 gc = tdep.gather_compare(scmp, in.uv, 0.5f);
    return float4(dot(g0, float4(0.25f)), dot(g1, float4(0.25f)), dot(g2, float4(0.25f)), dot(gc, float4(0.25f)));
}

// ---- 201: 3D texture mip LOD + bias ----
fragment float4 fs_tex3d_lod_w8(VOut in [[stage_in]],
                                texture3d<float> t3d [[texture(0)]],
                                sampler s [[sampler(0)]]) {
    float z = in.uv.x * 0.5f + in.uv.y * 0.5f;
    if (in.uv.x < 0.5f) {
        return t3d.sample(s, float3(in.uv.x * 2.0f, in.uv.y, z), level(1.0f));
    }
    return t3d.sample(s, float3((in.uv.x - 0.5f) * 2.0f, in.uv.y, z), bias(0.5f));
}

// ---- 202: Cube texture read + query width/mips ----
fragment float4 fs_cube_query_w8(VOut in [[stage_in]],
                                 texturecube<float> tcube [[texture(0)]],
                                 sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x, p.y, 0.6f));
    float4 c = tcube.sample(s, dir, level(0.0f));
    float w = float(tcube.get_width()) / 32.0f;
    float m = float(tcube.get_num_mip_levels()) / 8.0f;
    return float4(c.rgb * 0.7f + float3(w * 0.3f, m * 0.3f, 0.0f), 1.0f);
}

// ---- 203-206: Generic float texture sample + visualize ----
fragment float4 fs_sample_scale_w8(VOut in [[stage_in]],
                                   texture2d<float> t [[texture(0)]],
                                   sampler s [[sampler(0)]],
                                   constant float4 &scale_bias [[buffer(0)]]) {
    float4 v = t.sample(s, in.uv);
    return saturate(v * scale_bias.x + scale_bias.y);
}
fragment float4 fs_write_hdr_w8(VOut in [[stage_in]]) {
    return float4(in.uv.x * 2.0f, in.uv.y * 1.5f, (in.uv.x + in.uv.y) * 0.5f, 1.0f);
}

// ---- 208: 4-quadrant sampler address modes ----
fragment float4 fs_addr_modes_w8(VOut in [[stage_in]],
                                 texture2d<float> t [[texture(0)]],
                                 sampler s0 [[sampler(0)]],
                                 sampler s1 [[sampler(1)]],
                                 sampler s2 [[sampler(2)]],
                                 sampler s3 [[sampler(3)]]) {
    float2 q = fract(in.uv * 2.0f) * 2.4f - 0.7f;
    if (in.uv.y < 0.5f) {
        return (in.uv.x < 0.5f) ? t.sample(s0, q) : t.sample(s1, q);
    }
    return (in.uv.x < 0.5f) ? t.sample(s2, q) : t.sample(s3, q);
}

// ---- 209: Dual-source blending ----
struct DualSrcOutW8 {
    float4 c0 [[color(0), index(0)]];
    float4 c1 [[color(0), index(1)]];
};
fragment DualSrcOutW8 fs_dual_src_w8(VOut in [[stage_in]]) {
    DualSrcOutW8 o;
    o.c0 = float4(in.uv.x, 0.3f, in.uv.y, 1.0f);
    o.c1 = float4(0.25f, 0.5f, 0.75f, 1.0f);
    return o;
}

// ---- 210-213: Constant color quad ----
fragment float4 fs_const_col_w8(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) {
    return float4(col.rgb * (0.5f + 0.5f * in.uv.x), col.a);
}

// ---- 214: 4-MRT mixed formats (RGBA8, RGBA16F, RG16F, R32U) ----
struct Mrt4MixedOutW8 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float2 c2 [[color(2)]];
    uint   c3 [[color(3)]];
};
fragment Mrt4MixedOutW8 fs_mrt4_mixed_w8(VOut in [[stage_in]]) {
    Mrt4MixedOutW8 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.4f, 1.0f);
    o.c1 = float4(in.uv.y * 1.5f, in.uv.x * 1.2f, 0.8f, 1.0f);
    o.c2 = float2(in.uv.x * 0.9f, in.uv.y * 0.7f);
    o.c3 = uint(in.uv.x * 200.0f) + uint(in.uv.y * 50.0f);
    return o;
}
fragment float4 fs_mrt4_vis_w8(VOut in [[stage_in]],
                               texture2d<float> t0 [[texture(0)]],
                               texture2d<float> t1 [[texture(1)]],
                               texture2d<float> t2 [[texture(2)]],
                               texture2d<uint>  t3 [[texture(3)]],
                               sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv) * 0.5f;
    float2 c = t2.sample(s, in.uv).rg;
    uint2 px = uint2(clamp(in.uv * 64.0f, 0.0f, 63.0f));
    float d = float(t3.read(px).r) / 255.0f;
    return float4(saturate(a.r * 0.5f + b.r * 0.5f),
                  saturate(c.g * 0.5f + b.g * 0.5f),
                  saturate(d), 1.0f);
}

// ---- 215: 4-MRT independent blend ----
struct Mrt4OutW8 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment Mrt4OutW8 fs_mrt4_indep_w8(VOut in [[stage_in]], constant float4 &k [[buffer(0)]]) {
    Mrt4OutW8 o;
    o.c0 = float4(k.r, in.uv.x, 0.2f, 0.5f);
    o.c1 = float4(0.3f, k.g, in.uv.y, 0.6f);
    o.c2 = float4(in.uv.x, 0.4f, k.b, 0.7f);
    o.c3 = float4(k.rgb, 0.8f);
    return o;
}
fragment float4 fs_mrt4_quad_vis_w8(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    texture2d<float> t3 [[texture(3)]],
                                    sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f);
    if (in.uv.y < 0.5f) return (in.uv.x < 0.5f) ? t0.sample(s, q) : t1.sample(s, q);
    return (in.uv.x < 0.5f) ? t2.sample(s, q) : t3.sample(s, q);
}

// ---- 216: Instanced stepRate=2 + baseInstance ----
struct InstStepInW8 {
    float2 pos [[attribute(0)]];
    float2 off [[attribute(1)]];
    float4 col [[attribute(2)]];
};
vertex VOut vs_inst_step_w8(InstStepInW8 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float2 jitter = float2((iid & 1u) ? 0.12f : -0.12f, 0.0f);
    o.pos = float4(in.pos + in.off + jitter, 0.0f, 1.0f);
    o.uv = in.pos * 0.5f + 0.5f;
    o.col = in.col;
    return o;
}

// ---- 217: Indexed u16 + baseVertex + baseInstance ----
struct IdxVtxW8 {
    float2 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_idx_base_w8(IdxVtxW8 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    o.pos = float4(in.pos + float2(float(iid) * 0.05f, 0.0f), 0.0f, 1.0f);
    o.uv = in.pos * 0.5f + 0.5f;
    o.col = in.col;
    return o;
}

// ---- 219: Bitops (popcount, clz, ctz, reverse_bits, extract_bits, insert_bits) ----
kernel void cs_bitops_w8(device const uint *in_buf [[buffer(0)]],
                         device uint *out_buf [[buffer(1)]],
                         uint tid [[thread_position_in_grid]]) {
    uint v = in_buf[tid];
    uint pc = popcount(v);
    uint lz = clz(v);
    uint tz = ctz(v);
    uint rv = reverse_bits(v);
    uint ex = extract_bits(v, 4u, 12u);
    uint ins = insert_bits(v, 0x3Au, 8u, 6u);
    out_buf[tid] = (pc << 24u) ^ (lz << 16u) ^ (tz << 8u) ^ rv ^ ex ^ ins;
}

// ---- 220: mulhi (s/u), mad24, mul24, addsat, subsat ----
kernel void cs_int_hi_sat_w8(device const int *a [[buffer(0)]],
                             device const int *b [[buffer(1)]],
                             device uint *out [[buffer(2)]],
                             uint tid [[thread_position_in_grid]]) {
    int sa = a[tid];
    int sb = b[tid];
    uint ua = as_type<uint>(sa);
    uint ub = as_type<uint>(sb);
    int sh = mulhi(sa, sb);
    uint uh = mulhi(ua, ub);
    int m24 = mul24(sa & 0x7FF, sb & 0x7FF);
    int md24 = mad24(sa & 0x3FF, sb & 0x3FF, int(tid));
    int asat = addsat(sa, sb);
    int ssat = subsat(sa, sb);
    out[tid] = as_type<uint>(sh) ^ uh ^ as_type<uint>(m24) ^ as_type<uint>(md24) ^
               as_type<uint>(asat) ^ as_type<uint>(ssat);
}

// ---- 221: Full pack/unpack unorm/snorm 4x8 & 2x16 ----
kernel void cs_pack_all_w8(device const float4 *in_buf [[buffer(0)]],
                           device uint *out_buf [[buffer(1)]],
                           uint tid [[thread_position_in_grid]]) {
    float4 v = in_buf[tid];
    uint p1 = pack_float_to_unorm4x8(saturate(v));
    float4 u1 = unpack_unorm4x8_to_float(p1);
    uint p2 = pack_float_to_snorm4x8(clamp(v * 2.0f - 1.0f, -1.0f, 1.0f));
    float4 u2 = unpack_snorm4x8_to_float(p2);
    uint p3 = pack_float_to_unorm2x16(saturate(v.xy));
    float2 u3 = unpack_unorm2x16_to_float(p3);
    uint p4 = pack_float_to_snorm2x16(clamp(v.zw * 2.0f - 1.0f, -1.0f, 1.0f));
    float2 u4 = unpack_snorm2x16_to_float(p4);
    uint r = p1 ^ p2 ^ p3 ^ p4 ^
             uint(round(u1.x * 255.0f)) ^
             uint(round((u2.y + 1.0f) * 127.0f)) ^
             uint(round(u3.x * 255.0f)) ^
             uint(round((u4.y + 1.0f) * 127.0f));
    out_buf[tid] = r;
}

// ---- 222: Blelloch workgroup parallel prefix sum (32 elements) ----
kernel void cs_blelloch_scan_w8(device const uint *in_buf [[buffer(0)]],
                                device uint *out_buf [[buffer(1)]],
                                uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uint tmp[32];
    tmp[lid] = in_buf[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint offset = 1u; offset < 32u; offset <<= 1u) {
        uint val = (lid >= offset) ? tmp[lid - offset] : 0u;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        tmp[lid] += val;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out_buf[lid] = tmp[lid];
}

// ---- 223: Tiled 16x16 matrix multiply in threadgroup memory ----
kernel void cs_matmul_tiled_w8(device const float *A [[buffer(0)]],
                               device const float *B [[buffer(1)]],
                               device uint *C [[buffer(2)]],
                               uint2 lid [[thread_position_in_threadgroup]],
                               uint2 gid [[thread_position_in_grid]]) {
    threadgroup float tA[8][8];
    threadgroup float tB[8][8];
    float acc = 0.0f;
    for (uint tile = 0u; tile < 2u; ++tile) {
        tA[lid.y][lid.x] = A[gid.y * 16u + tile * 8u + lid.x];
        tB[lid.y][lid.x] = B[(tile * 8u + lid.y) * 16u + gid.x];
        threadgroup_barrier(mem_flags::mem_threadgroup);
        for (uint k = 0u; k < 8u; ++k) {
            acc += tA[lid.y][k] * tB[k][lid.x];
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    C[gid.y * 16u + gid.x] = uint(round(acc * 16.0f));
}

// ---- 224: Signed atomic min/max with negative values ----
kernel void cs_atomic_sminmax_w8(device const int *in_buf [[buffer(0)]],
                                 device atomic_int *out_buf [[buffer(1)]],
                                 uint tid [[thread_position_in_grid]]) {
    int v = in_buf[tid];
    atomic_fetch_min_explicit(&out_buf[0], v, memory_order_relaxed);
    atomic_fetch_max_explicit(&out_buf[1], v, memory_order_relaxed);
    atomic_fetch_add_explicit(&out_buf[2], v, memory_order_relaxed);
}

// ---- 225: Multi function_constant specialization ----
constant bool  fc_enable_mul_w8 [[function_constant(80)]];
constant int   fc_bias_w8       [[function_constant(81)]];
constant float fc_scale_w8      [[function_constant(82)]];
constant bool  fc_has_scale_w8 = is_function_constant_defined(fc_scale_w8);
kernel void cs_fc_combo_w8(device const uint *in_buf [[buffer(0)]],
                           device uint *out_buf [[buffer(1)]],
                           uint tid [[thread_position_in_grid]]) {
    float v = float(in_buf[tid]);
    if (fc_enable_mul_w8) v *= 3.0f;
    if (fc_has_scale_w8) v *= fc_scale_w8;
    int r = int(round(v)) + fc_bias_w8;
    out_buf[tid] = as_type<uint>(r);
}

// ---- 226: Non-uniform dispatchThreads(37, 19, 1) ----
kernel void cs_nonuniform_grid_w8(device uint *out_buf [[buffer(0)]],
                                  uint2 gid [[thread_position_in_grid]],
                                  uint2 tpg [[threads_per_grid]]) {
    if (gid.x >= tpg.x || gid.y >= tpg.y) return;
    out_buf[gid.y * tpg.x + gid.x] = gid.x * 100u + gid.y + tpg.x * 10000u + tpg.y * 1000000u;
}

// ---- 227: Compute Sobel 3x3 filter on RGBA16Float texture ----
kernel void cs_sobel_f16_w8(texture2d<float, access::read> src [[texture(0)]],
                            texture2d<float, access::write> dst [[texture(1)]],
                            uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    uint xm = (gid.x > 0u) ? (gid.x - 1u) : 0u;
    uint xp = (gid.x < 63u) ? (gid.x + 1u) : 63u;
    uint ym = (gid.y > 0u) ? (gid.y - 1u) : 0u;
    uint yp = (gid.y < 63u) ? (gid.y + 1u) : 63u;
    float tl = src.read(uint2(xm, ym)).r, tc = src.read(uint2(gid.x, ym)).r, tr = src.read(uint2(xp, ym)).r;
    float ml = src.read(uint2(xm, gid.y)).r,                                  mr = src.read(uint2(xp, gid.y)).r;
    float bl = src.read(uint2(xm, yp)).r, bc = src.read(uint2(gid.x, yp)).r, br = src.read(uint2(xp, yp)).r;
    float gx = -tl - 2.0f * ml - bl + tr + 2.0f * mr + br;
    float gy = -tl - 2.0f * tc - tr + bl + 2.0f * bc + br;
    float mag = saturate(sqrt(gx * gx + gy * gy) * 1.5f);
    dst.write(float4(mag, abs(gx) * 0.5f, abs(gy) * 0.5f, 1.0f), gid);
}

// ---- 228: Deferred G-Buffer MRT -> Fullscreen Phong Lighting ----
struct GBufferOutW8 {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
};
fragment GBufferOutW8 fs_gbuf_fill_w8(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    float3 n = (r2 < 0.85f) ? normalize(float3(p.x, p.y, sqrt(max(0.01f, 0.85f - r2)))) : float3(0.0f, 0.0f, 1.0f);
    GBufferOutW8 o;
    o.albedo = (r2 < 0.85f) ? float4(0.85f, 0.35f, 0.2f, 1.0f) : float4(0.15f, 0.25f, 0.45f, 1.0f);
    o.normal = float4(n * 0.5f + 0.5f, (r2 < 0.85f) ? 1.0f : 0.2f);
    return o;
}
fragment float4 fs_deferred_light_w8(VOut in [[stage_in]],
                                     texture2d<float> t_albedo [[texture(0)]],
                                     texture2d<float> t_normal [[texture(1)]],
                                     sampler s [[sampler(0)]]) {
    float3 alb = t_albedo.sample(s, in.uv).rgb;
    float4 nrm = t_normal.sample(s, in.uv);
    float3 N = normalize(nrm.xyz * 2.0f - 1.0f);
    float3 L = normalize(float3(0.6f, 0.7f, 0.8f));
    float3 V = float3(0.0f, 0.0f, 1.0f);
    float3 H = normalize(L + V);
    float diff = max(dot(N, L), 0.0f);
    float spec = pow(max(dot(N, H), 0.0f), 24.0f) * nrm.w;
    float3 col = alb * (0.15f + 0.85f * diff) + float3(0.9f, 0.95f, 1.0f) * spec * 0.6f;
    return float4(saturate(col), 1.0f);
}

// ============================================================================
// Wave 9 Shaders (Tests 229..268)
// ============================================================================

// ---- 229: Fragment switch with fallthrough & default ----
fragment float4 fs_switch_fallthrough_w9(VOut in [[stage_in]]) {
    int bucket = int(in.uv.x * 6.0f);
    int row = int(in.uv.y * 4.0f);
    float r = 0.0f, g = 0.0f, b = 0.0f;
    switch (bucket) {
        case 0:
            r += 0.35f;
            [[fallthrough]];
        case 1:
            r += 0.45f;
            g = 0.2f;
            break;
        case 2:
            g = 0.8f;
            b = 0.15f;
            break;
        case 3:
        case 4:
            b = 0.7f + 0.1f * float(bucket - 3);
            g = 0.3f;
            break;
        default:
            r = 0.9f; g = 0.85f; b = 0.25f;
            break;
    }
    switch (row) {
        case 0: b += 0.15f; break;
        case 1: g += 0.15f; break;
        case 2: r += 0.10f; break;
        default: r *= 0.6f; g *= 0.6f; b *= 0.6f; break;
    }
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 230: Nested loops with break & continue ----
fragment float4 fs_nested_loop_bc_w9(VOut in [[stage_in]]) {
    int nx = 2 + int(in.uv.x * 5.0f);
    int ny = 2 + int(in.uv.y * 5.0f);
    float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f;
    for (int i = 0; i < 8; ++i) {
        if (i >= nx) break;
        if ((i & 1) == 1) {
            acc_b += 0.18f;
            continue;
        }
        for (int j = 0; j < 8; ++j) {
            if (j >= ny) break;
            if (j == 2) continue;
            acc_r += 0.05f * float(i + 1);
            acc_g += 0.04f * float(j + 1);
        }
    }
    return float4(saturate(acc_r), saturate(acc_g), saturate(acc_b), 1.0f);
}

// ---- 231: Helper functions with thread T& pass-by-ref and struct return ----
struct PairW9 {
    float a;
    float b;
};
static inline void mutate_pair_w9(thread PairW9 &p, float k) {
    float na = p.a * 0.75f + p.b * k;
    float nb = p.b * 0.65f + (1.0f - p.a) * 0.35f;
    p.a = saturate(na);
    p.b = saturate(nb);
}
static inline PairW9 combine_pair_w9(PairW9 x, PairW9 y) {
    PairW9 r;
    r.a = saturate(x.a * 0.6f + y.b * 0.4f);
    r.b = saturate(x.b * 0.5f + y.a * 0.5f);
    return r;
}
fragment float4 fs_struct_ref_w9(VOut in [[stage_in]]) {
    PairW9 p0 = { in.uv.x, in.uv.y };
    PairW9 p1 = { 1.0f - in.uv.y, in.uv.x * 0.8f };
    mutate_pair_w9(p0, 0.3f);
    mutate_pair_w9(p1, 0.45f);
    PairW9 outp = combine_pair_w9(p0, p1);
    return float4(outp.a, outp.b, saturate(p0.a * p1.b), 1.0f);
}

// ---- 232: Half vector ops (half2/half3/half4, fma, mix, clamp, dot, length) ----
fragment float4 fs_half_vec_ops_w9(VOut in [[stage_in]]) {
    half2 huv = half2(in.uv);
    half3 a = half3(huv.x, huv.y, half(1.0h) - huv.x * half(0.5h));
    half3 b = half3(half(0.4h), half(0.7h), half(0.25h));
    half3 c = fma(a, b, half3(0.1h, 0.15h, 0.2h));
    half3 m = mix(a, c, clamp(huv.x + huv.y * half(0.5h), half(0.0h), half(1.0h)));
    half d = saturate(dot(m, half3(0.5h, 0.3h, 0.4h)));
    half l = saturate(length(m) * half(0.65h));
    half4 res = half4(saturate(m.x), d, l, half(1.0h));
    return float4(res);
}

// ---- 233: Sub-32-bit int arithmetic in fragment (short/ushort/char/uchar) ----
fragment float4 fs_subword_frag_w9(VOut in [[stage_in]]) {
    short sx = short(int(in.uv.x * 200.0f) - 100);
    short sy = short(int(in.uv.y * 200.0f) - 100);
    short ssum = short(abs(int(sx + sy)));
    ushort ux = ushort(uint(in.uv.x * 255.0f));
    ushort uy = ushort(uint(in.uv.y * 255.0f));
    ushort umix = ushort(((ux ^ uy) + (ux >> 1)) & 0xFFu);
    char cx = char(int(in.uv.x * 120.0f) - 60);
    uchar cu = uchar((int(cx) + 64) & 0xFF);
    return float4(saturate(float(ssum) / 200.0f),
                  saturate(float(umix) / 255.0f),
                  saturate(float(cu) / 128.0f), 1.0f);
}

// ---- 234: Non-square matrix ops (float2x3, float3x2, float3x4, float4x3) ----
fragment float4 fs_nonsq_mat_w9(VOut in [[stage_in]]) {
    float2x3 m23 = float2x3(float3(0.8f, 0.2f, 0.3f),
                            float3(0.1f, 0.9f, 0.4f));
    float3x2 m32 = transpose(m23);
    float3 v3 = m23 * in.uv;
    float2 v2 = m32 * v3;
    float3x4 m34 = float3x4(float4(0.5f, 0.2f, 0.1f, 0.3f),
                            float4(0.1f, 0.6f, 0.2f, 0.1f),
                            float4(0.2f, 0.1f, 0.7f, 0.2f));
    float4 v4 = m34 * float3(v2.x, v2.y, in.uv.x);
    return float4(saturate(v4.x + v4.w * 0.3f),
                  saturate(v4.y + 0.1f),
                  saturate(v4.z + 0.15f), 1.0f);
}

// ---- 235: atan2, ldexp, fract, fmod, copysign ----
fragment float4 fs_atan2_ldexp_w9(VOut in [[stage_in]]) {
    float x = in.uv.x * 2.0f - 1.0f;
    float y = in.uv.y * 2.0f - 1.0f;
    float ang = (atan2(y, x) + 3.14159265f) / 6.2831853f;
    float ld = ldexp(0.15f + in.uv.x * 0.2f, 1 + int(in.uv.y * 2.0f));
    float fr = fract(in.uv.x * 3.5f + in.uv.y * 2.5f);
    float fm = fmod(in.uv.x * 2.7f + 0.3f, 0.65f);
    float cs = copysign(0.35f, x) + 0.5f;
    return float4(saturate(ang), saturate(ld * 0.5f + fm * 0.5f), saturate(fr * 0.5f + cs * 0.5f), 1.0f);
}

// ---- 236: Dynamic component write & local float4[4] array ----
fragment float4 fs_dyn_vec_arr_w9(VOut in [[stage_in]]) {
    float4 arr[4];
    arr[0] = float4(in.uv.x, 0.2f, 0.4f, 1.0f);
    arr[1] = float4(0.3f, in.uv.y, 0.6f, 1.0f);
    arr[2] = float4(0.5f, 0.7f, in.uv.x * in.uv.y, 1.0f);
    arr[3] = float4(1.0f - in.uv.x, 1.0f - in.uv.y, 0.5f, 1.0f);
    int ai = clamp(int(in.uv.x * 4.0f), 0, 3);
    int ci = clamp(int(in.uv.y * 3.0f), 0, 2);
    float4 v = arr[ai];
    v[ci] = saturate(v[ci] * 0.5f + 0.45f);
    return float4(saturate(v.rgb), 1.0f);
}

// ---- 237: discard_fragment() inside a loop ----
fragment float4 fs_discard_loop_w9(VOut in [[stage_in]]) {
    float acc = 0.0f;
    for (int k = 1; k <= 4; ++k) {
        float cx = float(k) * 0.2f;
        float cy = float(k) * 0.2f;
        float dx = in.uv.x - cx;
        float dy = in.uv.y - cy;
        if (dx * dx + dy * dy < 0.006f) {
            discard_fragment();
        }
        acc += 0.2f * (1.0f - saturate(sqrt(dx * dx + dy * dy)));
    }
    return float4(saturate(acc), in.uv.x, in.uv.y, 1.0f);
}

// ---- 238: [[front_facing]] + [[position]] FragCoord ----
struct VPosW9 {
    float4 pos [[position]];
    float2 uv;
};
vertex VPosW9 vs_two_tri_winding_w9(uint vid [[vertex_id]]) {
    // Left triangle: CCW in NDC (front-facing); Right triangle: CW in NDC (back-facing)
    const float2 pts[6] = {
        float2(-0.85f, -0.75f), float2(-0.05f, -0.75f), float2(-0.45f, 0.75f),
        float2( 0.05f, -0.75f), float2( 0.45f,  0.75f), float2( 0.85f, -0.75f),
    };
    const float zs[6] = { 0.2f, 0.5f, 0.8f, 0.8f, 0.2f, 0.5f };
    VPosW9 o;
    o.pos = float4(pts[vid], zs[vid], 1.0f);
    o.uv = pts[vid] * 0.5f + 0.5f;
    return o;
}
fragment float4 fs_front_facing_w9(VPosW9 in [[stage_in]], bool ff [[front_facing]]) {
    float r = ff ? 0.9f : 0.15f;
    float g = saturate(in.pos.z);
    float b = saturate(in.pos.x / 64.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 239: texture2d_array.gather with offset ----
fragment float4 fs_2da_gather_off_w9(VOut in [[stage_in]],
                                     texture2d_array<float> tex [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    uint sl = clamp(uint(in.uv.x * 3.0f), 0u, 2u);
    float4 g = tex.gather(s, in.uv, sl, int2(1, -1));
    return float4(saturate(g.r), saturate(g.g), saturate(g.b * 0.5f + g.a * 0.5f), 1.0f);
}

// ---- 240: texturecube.gather with component::g ----
fragment float4 fs_cube_gather_g_w9(VOut in [[stage_in]],
                                    texturecube<float> tex [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x * 0.55f, p.y * 0.55f, 1.0f));
    float4 gg = tex.gather(s, dir, component::y);
    float4 gb = tex.gather(s, dir, component::z);
    return float4(saturate(gg.x * 0.5f + gg.y * 0.5f),
                  saturate(gg.z * 0.5f + gg.w * 0.5f),
                  saturate(gb.x * 0.5f + gb.z * 0.5f), 1.0f);
}

// ---- 241: texture2d.sample with min_lod_clamp ----
fragment float4 fs_sample_min_lod_w9(VOut in [[stage_in]],
                                     texture2d<float> tex [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float ml = (in.uv.x < 0.5f) ? 0.0f : 2.0f;
    float4 c = tex.sample(s, in.uv, min_lod_clamp(ml));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 242: texture2d.read across explicit mip levels 0..3 ----
fragment float4 fs_read_mip_levels_w9(VOut in [[stage_in]],
                                      texture2d<float> tex [[texture(0)]]) {
    uint lod = clamp(uint(in.uv.x * 4.0f), 0u, 3u);
    uint w = max(tex.get_width(lod), 1u);
    uint h = max(tex.get_height(lod), 1u);
    uint2 px = uint2(clamp(uint(in.uv.x * float(w)), 0u, w - 1u),
                     clamp(uint(in.uv.y * float(h)), 0u, h - 1u));
    float4 c = tex.read(px, lod);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 243: texture2d_array render to 4 slices + read(px, slice, 0) ----
fragment float4 fs_fill_slice_w9(VOut in [[stage_in]], constant float4 &tint [[buffer(0)]]) {
    return float4(saturate(tint.r * in.uv.x + 0.1f),
                  saturate(tint.g * in.uv.y + 0.1f),
                  saturate(tint.b), 1.0f);
}
fragment float4 fs_read_2da_slices_w9(VOut in [[stage_in]],
                                      texture2d_array<float> tex [[texture(0)]]) {
    uint sl = clamp(uint(in.uv.x * 2.0f) + uint(in.uv.y * 2.0f) * 2u, 0u, 3u);
    uint2 px = uint2(clamp(uint(in.uv.x * 32.0f), 0u, 31u),
                     clamp(uint(in.uv.y * 32.0f), 0u, 31u));
    float4 c = tex.read(px, sl, 0);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 244: texture3d.read explicit lod 0 and 1 ----
fragment float4 fs_read_3d_lod_w9(VOut in [[stage_in]],
                                  texture3d<float> tex [[texture(0)]]) {
    uint lod = (in.uv.x >= 0.5f) ? 1u : 0u;
    uint w = max(tex.get_width(lod), 1u);
    uint h = max(tex.get_height(lod), 1u);
    uint d = max(tex.get_depth(lod), 1u);
    uint3 p = uint3(clamp(uint(in.uv.x * float(w)), 0u, w - 1u),
                    clamp(uint(in.uv.y * float(h)), 0u, h - 1u),
                    clamp(uint((in.uv.x + in.uv.y) * 0.5f * float(d)), 0u, d - 1u));
    float4 c = tex.read(p, lod);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 245: RGBA8Sint RT write & read ----
fragment int4 fs_write_rgba8sint_w9(VOut in [[stage_in]]) {
    int r = clamp(int(in.uv.x * 200.0f) - 100, -120, 120);
    int g = clamp(int(in.uv.y * 200.0f) - 100, -120, 120);
    int b = clamp(r - g, -120, 120);
    return int4(r, g, b, 64);
}
fragment float4 fs_read_rgba8sint_w9(VOut in [[stage_in]],
                                     texture2d<int> tex [[texture(0)]]) {
    uint2 px = uint2(clamp(uint(in.uv.x * 64.0f), 0u, 63u),
                     clamp(uint(in.uv.y * 64.0f), 0u, 63u));
    int4 v = tex.read(px);
    return float4(saturate(float(v.r + 128) / 255.0f),
                  saturate(float(v.g + 128) / 255.0f),
                  saturate(float(v.b + 128) / 255.0f), 1.0f);
}

// ---- 246: RG16Uint RT write & read ----
fragment uint2 fs_write_rg16uint_w9(VOut in [[stage_in]]) {
    uint r = uint(in.uv.x * 40000.0f);
    uint g = uint(in.uv.y * 50000.0f);
    return uint2(r, g);
}
fragment float4 fs_read_rg16uint_w9(VOut in [[stage_in]],
                                    texture2d<uint> tex [[texture(0)]]) {
    uint2 px = uint2(clamp(uint(in.uv.x * 64.0f), 0u, 63u),
                     clamp(uint(in.uv.y * 64.0f), 0u, 63u));
    uint4 v = tex.read(px);
    return float4(saturate(float(v.r) / 65535.0f),
                  saturate(float(v.g) / 65535.0f),
                  saturate(float((v.r ^ v.g) & 0xFFu) / 255.0f), 1.0f);
}

// ---- 254: Packed/normalized vertex attribute formats (Short2Norm, UShort2Norm, Half2, UChar4Norm) ----
struct PackedVInW9 {
    float2 pos [[attribute(0)]];
    float2 uv  [[attribute(1)]];
    half2  h2  [[attribute(2)]];
    float4 col [[attribute(3)]];
};
vertex VOut vs_packed_vfmt_w9(PackedVInW9 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = in.uv;
    o.col = float4(saturate(in.col.r * 0.6f + float(in.h2.x) * 0.4f),
                   saturate(in.col.g * 0.6f + float(in.h2.y) * 0.4f),
                   in.col.b, 1.0f);
    return o;
}
fragment float4 fs_vcol_uv_w9(VOut in [[stage_in]]) {
    return float4(saturate(in.col.r), saturate(in.col.g), saturate(in.col.b * 0.5f + in.uv.x * 0.5f), 1.0f);
}

// ---- 255: baseInstance + instance_id ----
vertex VOut vs_base_inst_w9(uint vid [[vertex_id]],
                            uint iid [[instance_id]],
                            uint biid [[base_instance]]) {
    const float2 q[6] = {
        float2(-0.18f, -0.18f), float2(0.18f, -0.18f), float2(0.18f, 0.18f),
        float2(-0.18f, -0.18f), float2(0.18f,  0.18f), float2(-0.18f, 0.18f),
    };
    uint local_i = iid - biid;
    float ox = -0.6f + float(local_i) * 0.4f;
    float oy = (local_i & 1u) ? 0.25f : -0.25f;
    VOut o;
    o.pos = float4(q[vid] + float2(ox, oy), 0.0f, 1.0f);
    o.uv = q[vid] + 0.5f;
    o.col = float4(saturate(float(iid) / 8.0f),
                   saturate(float(biid) / 6.0f),
                   saturate(float(local_i + 1u) / 4.0f), 1.0f);
    return o;
}

// ---- 257: SIMD prefix sum (inclusive/exclusive) + sum/min/max ----
kernel void cs_simd_prefix_w9(device uint *out [[buffer(0)]],
                              uint tid [[thread_position_in_grid]],
                              uint lane [[thread_index_in_simdgroup]],
                              uint sgsz [[threads_per_simdgroup]]) {
    uint v = (lane & 7u) + 1u;
    uint incl = simd_prefix_inclusive_sum(v);
    uint excl = simd_prefix_exclusive_sum(v);
    uint ssum = simd_sum(v);
    uint smin = simd_min(v + 10u);
    uint smax = simd_max(v + 10u);
    // Normalize across SIMD width (4/8/16/32) by recording lane-local & width-invariant checks
    uint ok = ((incl == excl + v) ? 1u : 0u) |
              ((smin == 11u) ? 2u : 0u) |
              ((smax == 10u + min(sgsz, 8u)) ? 4u : 0u) |
              ((ssum >= incl) ? 8u : 0u);
    uint check_val = (tid < 4u) ? (incl * 100u + excl) : ok;
    out[tid] = (ok << 16) | (check_val & 0xFFFFu);
}

// ---- 258: SIMD ballot/any/all/broadcast/broadcast_first/shuffle_xor ----
kernel void cs_simd_vote_broad_w9(device uint *out [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]],
                                  uint lane [[thread_index_in_simdgroup]]) {
    bool pred_all = true;
    bool pred_any = (lane == 0u);
    bool pred_none = false;
    uint a = simd_all(pred_all) ? 1u : 0u;
    uint b = simd_any(pred_any) ? 2u : 0u;
    uint c = simd_any(pred_none) ? 4u : 0u;
    uint bf = simd_broadcast_first(lane + 17u);
    uint b2 = simd_broadcast((lane & 3u) + 5u, 0u);
    uint sx = simd_shuffle_xor((lane & 3u) + 1u, 1u);
    out[tid] = (a | b | c) | (bf << 4) | (b2 << 12) | (sx << 20);
}

// ---- 259: atomic_exchange + CAS loop for atomic float multiply-add ----
kernel void cs_atomic_exch_cas_w9(device atomic_uint *state [[buffer(0)]],
                                  device uint *out [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    // Lane 0..31 each atomically add 1.0f to state[0] via CAS loop (order-independent!)
    uint expected = atomic_load_explicit(&state[0], memory_order_relaxed);
    for (int iter = 0; iter < 64; ++iter) {
        float f = as_type<float>(expected) + 1.0f;
        uint desired = as_type<uint>(f);
        if (atomic_compare_exchange_weak_explicit(&state[0], &expected, desired,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
    }
    // Separate per-slot atomic_exchange test (slot = 1 + tid)
    uint prev = atomic_exchange_explicit(&state[1u + tid], tid * 7u + 3u, memory_order_relaxed);
    out[tid] = prev;
}

// ---- 260: Simultaneous threadgroup atomic_uint + device atomic_uint ----
kernel void cs_atomic_tg_dev_w9(device const uint *in_data [[buffer(0)]],
                                device atomic_uint *global_hist [[buffer(1)]],
                                uint tid [[thread_position_in_grid]],
                                uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint local_hist[8];
    if (lid < 8u) {
        atomic_store_explicit(&local_hist[lid], 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint bin = in_data[tid] & 7u;
    atomic_fetch_add_explicit(&local_hist[bin], 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 8u) {
        uint cnt = atomic_load_explicit(&local_hist[lid], memory_order_relaxed);
        atomic_fetch_add_explicit(&global_hist[lid], cnt, memory_order_relaxed);
    }
}

// ---- 261: 64-bit integer arithmetic & bitwise ops ----
kernel void cs_int64_ops_w9(device const uint *in_u32 [[buffer(0)]],
                            device uint *out_u32 [[buffer(1)]],
                            uint tid [[thread_position_in_grid]]) {
    ulong a = (ulong(in_u32[tid * 2u]) << 17) | ulong(in_u32[tid * 2u + 1u]);
    ulong b = ulong(tid + 13u) * 0x100000003ul;
    ulong c = (a + b) ^ (a >> 5);
    long sa = long(a) - long(b);
    ulong d = (sa < 0) ? ulong(-sa) : ulong(sa);
    ulong res = (c + (d << 2)) & 0xFFFFFFFFFFFFFFFFul;
    out_u32[tid * 2u]     = uint(res & 0xFFFFFFFFul);
    out_u32[tid * 2u + 1] = uint(res >> 32);
}

// ---- 262: Signed & unsigned extract_bits / insert_bits ----
kernel void cs_bitfield_sext_ins_w9(device const uint *in_u32 [[buffer(0)]],
                                    device uint *out_u32 [[buffer(1)]],
                                    uint tid [[thread_position_in_grid]]) {
    uint u = in_u32[tid];
    int s = int(u);
    uint off = (tid * 3u) % 24u;
    uint bits = 1u + (tid % 8u);
    uint eu = extract_bits(u, off, bits);
    int es = extract_bits(s, off, bits);
    uint ins = insert_bits(u, 0x5Au, off, bits);
    out_u32[tid] = (eu ^ uint(es)) + ins;
}

// ---- 263: Float specials (isnan, isinf, isfinite, sign, copysign, fma) ----
kernel void cs_float_specials_w9(device const float *in_f [[buffer(0)]],
                                 device uint *out_u [[buffer(1)]],
                                 uint tid [[thread_position_in_grid]]) {
    float x = in_f[tid];
    uint flags = (isnan(x) ? 1u : 0u) |
                 (isinf(x) ? 2u : 0u) |
                 (isfinite(x) ? 4u : 0u) |
                 (signbit(x) ? 8u : 0u);
    float s = isfinite(x) ? sign(x) : 0.0f;
    float cs = isfinite(x) ? copysign(2.0f, x) : 0.0f;
    float fm = isfinite(x) ? fma(x, 1.5f, 0.25f) : 0.0f;
    int enc = int(round(s * 10.0f + cs * 10.0f + fm * 10.0f));
    out_u[tid] = (flags << 16) | (uint(enc + 32768) & 0xFFFFu);
}

// ---- 264: 8-iteration threadgroup barrier ping-pong ----
kernel void cs_tg_pingpong8_w9(device uint *out_u [[buffer(0)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uint bufA[32];
    threadgroup uint bufB[32];
    bufA[lid] = lid * 3u + 1u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint iter = 0u; iter < 8u; ++iter) {
        if ((iter & 1u) == 0u) {
            bufB[lid] = (bufA[(lid + 1u) & 31u] + bufA[(lid + 31u) & 31u]) & 0xFFFFu;
        } else {
            bufA[lid] = (bufB[(lid + 2u) & 31u] ^ (bufB[lid] + iter)) & 0xFFFFu;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out_u[lid] = bufA[lid];
}

// ---- 265: Indirect compute dispatch chain ----
kernel void cs_indirect_setup_w9(device uint *ind [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        // Offset 16 bytes (4 uints): dispatch (4, 1, 1) threadgroups
        ind[0] = 99u; ind[1] = 99u; ind[2] = 99u; ind[3] = 99u;
        ind[4] = 4u;  ind[5] = 1u;  ind[6] = 1u;
    }
}
kernel void cs_indirect_work_w9(device uint *out_u [[buffer(0)]],
                                uint tid [[thread_position_in_grid]],
                                uint gid [[threadgroup_position_in_grid]]) {
    out_u[tid] = gid * 100u + tid + 1u;
}

// ---- 266: Compute read/write RGBA32Float 3x3 box blur ----
kernel void cs_blur_rgba32f_w9(texture2d<float, access::read> src [[texture(0)]],
                               texture2d<float, access::write> dst [[texture(1)]],
                               uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    float4 sum = float4(0.0f);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            uint2 p = uint2(clamp(int(gid.x) + dx, 0, 63),
                            clamp(int(gid.y) + dy, 0, 63));
            sum += src.read(p);
        }
    }
    dst.write(sum / 9.0f, gid);
}

// ---- 268: E2E 2-pass shadow map + 3x3 PCF scene ----
vertex float4 vs_shadow_depth_w9(uint vid [[vertex_id]]) {
    // Centered occluder quad at z = 0.45 in shadow map space
    const float2 q[6] = {
        float2(-0.45f, -0.45f), float2(0.45f, -0.45f), float2(0.45f, 0.45f),
        float2(-0.45f, -0.45f), float2(0.45f,  0.45f), float2(-0.45f, 0.45f),
    };
    return float4(q[vid], 0.45f, 1.0f);
}
fragment float4 fs_shadow_pcf_w9(VOut in [[stage_in]],
                                 depth2d<float> shadow_map [[texture(0)]],
                                 sampler cmp_s [[sampler(0)]]) {
    // Receiver depth slopes from 0.25 (in front of occluder) to 0.75 (behind occluder)
    float recv_z = 0.25f + in.uv.x * 0.50f;
    float2 texel = float2(1.0f / 64.0f);
    float lit = 0.0f;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            lit += shadow_map.sample_compare(cmp_s, in.uv + float2(dx, dy) * texel, recv_z);
        }
    }
    lit /= 9.0f;
    float3 base = float3(0.25f + 0.65f * in.uv.x, 0.35f + 0.45f * in.uv.y, 0.75f);
    float3 col = base * (0.25f + 0.75f * lit);
    return float4(saturate(col), 1.0f);
}

// ============================================================================
// Wave 10 Shaders (Tests 269..308)
// ============================================================================

// ---- 269: f16 pack/unpack & as_type<uint>(half2) ----
fragment float4 fs_f16_pack_w10(VOut in [[stage_in]]) {
    half2 h = half2(half(in.uv.x), half(in.uv.y));
    uint bits = as_type<uint>(h);
    half2 h2 = as_type<half2>(bits ^ 0x00000000u);
    uint p_u = pack_float_to_unorm2x16(float2(in.uv.x, 1.0f - in.uv.y));
    float2 u_u = unpack_unorm2x16_to_float(p_u);
    uint p_s = pack_float_to_snorm2x16(float2(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f));
    float2 u_s = unpack_snorm2x16_to_float(p_s) * 0.5f + 0.5f;
    return float4(saturate(float(h2.x) * 0.5f + u_u.x * 0.5f),
                  saturate(float(h2.y) * 0.5f + u_u.y * 0.5f),
                  saturate(u_s.x * 0.5f + u_s.y * 0.5f), 1.0f);
}

// ---- 270: sincos, modf, frexp multi-output intrinsics ----
fragment float4 fs_sincos_modf_frexp_w10(VOut in [[stage_in]]) {
    float c_val = 0.0f;
    float s_val = sincos(in.uv.x * 6.2831853f, c_val);
    float ip = 0.0f;
    float fp = modf(in.uv.x * 3.5f + in.uv.y * 2.5f, ip);
    int exp_v = 0;
    float mant = frexp(0.25f + in.uv.y * 7.5f, exp_v);
    return float4(saturate(s_val * 0.5f + 0.5f),
                  saturate(c_val * 0.25f + 0.25f + fp * 0.5f),
                  saturate(mant * 0.5f + float(exp_v + 4) / 16.0f + ip * 0.05f), 1.0f);
}

// ---- 271: Deeply nested UBO struct alignment (float3, packed_float3, half4, uint2, float2x2) ----
struct InnerW10 {
    float3 v3;
    packed_float3 pv3;
    uint2 u2;
};
struct OuterW10 {
    InnerW10 inner;
    half4 h4;
    float2x2 m2;
};
fragment float4 fs_nested_ubo_w10(VOut in [[stage_in]], constant OuterW10 &u [[buffer(0)]]) {
    float2 mv = u.m2 * in.uv;
    float3 c = u.inner.v3 * 0.35f + float3(u.inner.pv3) * 0.35f + float3(u.h4.rgb) * 0.3f;
    float k = float(u.inner.u2.x + u.inner.u2.y) / 255.0f;
    return float4(saturate(c.r + mv.x * 0.2f),
                  saturate(c.g + mv.y * 0.2f),
                  saturate(c.b + k * 0.2f), 1.0f);
}

// ---- 272: 5 distinct early-return paths ----
fragment float4 fs_multi_ret_w10(VOut in [[stage_in]]) {
    if (in.uv.x < 0.2f) return float4(0.9f, 0.15f, 0.2f, 1.0f);
    if (in.uv.x < 0.4f) {
        if (in.uv.y < 0.5f) return float4(0.2f, 0.85f, 0.25f, 1.0f);
        return float4(0.15f, 0.45f, 0.9f, 1.0f);
    }
    int b = int(in.uv.y * 3.0f);
    switch (b) {
        case 0: return float4(0.95f, 0.8f, 0.15f, 1.0f);
        case 1: return float4(0.8f, 0.2f, 0.85f, 1.0f);
        default: break;
    }
    return float4(in.uv.x, in.uv.y, 0.6f, 1.0f);
}

// ---- 273: Vector select, step, smoothstep, clamp on float2/3/4 + int4 ----
fragment float4 fs_select_vec_w10(VOut in [[stage_in]]) {
    float4 a = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 1.0f);
    float4 b = float4(0.2f, 0.8f, 0.4f, 1.0f);
    bool4 mask = bool4(in.uv.x > 0.3f, in.uv.y > 0.4f, (in.uv.x + in.uv.y) > 0.9f, true);
    float4 s = select(a, b, mask);
    float3 st = step(float3(0.25f, 0.5f, 0.75f), float3(in.uv.x, in.uv.y, in.uv.x * in.uv.y));
    float3 sm = smoothstep(float3(0.1f), float3(0.9f), s.rgb);
    return float4(saturate(sm * 0.7f + st * 0.3f), 1.0f);
}

// ---- 274: IEEE-754 float/uint/int bitcast manipulation ----
fragment float4 fs_float_bitcast_w10(VOut in [[stage_in]]) {
    float f = 0.25f + in.uv.x * 3.5f;
    uint u = as_type<uint>(f);
    uint exp_bits = (u >> 23) & 0xFFu;
    uint mant_bits = u & 0x7FFFFFu;
    float recon = as_type<float>((exp_bits << 23) | (mant_bits & 0x7F0000u));
    int si = as_type<int>(in.uv.y - 0.5f);
    float neg = (si < 0) ? 0.2f : 0.8f;
    return float4(saturate(recon / 4.0f), saturate(float(exp_bits - 120u) / 16.0f), neg, 1.0f);
}

// ---- 275: asin, acos, atan, sinh, cosh, tanh ----
fragment float4 fs_inv_hyp_trig_w10(VOut in [[stage_in]]) {
    float x = in.uv.x * 1.8f - 0.9f;
    float y = in.uv.y * 1.8f - 0.9f;
    float r = (asin(x) + 1.5707963f) / 3.14159265f;
    float g = acos(y) / 3.14159265f;
    float b = (tanh(x) + 1.0f) * 0.25f + (atan(y) + 1.5707963f) / 6.2831853f + (sinh(x * 0.5f) / cosh(x * 0.5f) + 1.0f) * 0.1f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 276: powr, rsqrt, exp2, log2, exp10, log10 ----
fragment float4 fs_powr_exp10_w10(VOut in [[stage_in]]) {
    float x = 0.15f + in.uv.x * 0.85f;
    float y = 0.2f + in.uv.y * 1.8f;
    float p = powr(x, y);
    float rs = rsqrt(1.0f + x * 3.0f);
    float e10 = exp10(in.uv.x * 0.5f) * 0.25f;
    float l10 = saturate(log10(1.0f + y * 4.0f));
    float el2 = saturate(exp2(log2(x) * 0.5f));
    return float4(saturate(p), saturate(rs * 0.5f + e10 * 0.5f), saturate(l10 * 0.5f + el2 * 0.5f), 1.0f);
}

// ---- 277: constant address-space 2D LUT ----
constant float4 kLut2D_W10[4][4] = {
    { float4(0.9f,0.1f,0.1f,1), float4(0.1f,0.9f,0.1f,1), float4(0.1f,0.1f,0.9f,1), float4(0.9f,0.9f,0.1f,1) },
    { float4(0.9f,0.1f,0.9f,1), float4(0.1f,0.9f,0.9f,1), float4(0.6f,0.4f,0.2f,1), float4(0.2f,0.6f,0.4f,1) },
    { float4(0.4f,0.2f,0.8f,1), float4(0.8f,0.5f,0.2f,1), float4(0.3f,0.7f,0.7f,1), float4(0.7f,0.3f,0.5f,1) },
    { float4(0.2f,0.2f,0.2f,1), float4(0.5f,0.5f,0.5f,1), float4(0.8f,0.8f,0.8f,1), float4(0.95f,0.4f,0.6f,1) },
};
fragment float4 fs_const_lut2d_w10(VOut in [[stage_in]]) {
    int ix = clamp(int(in.uv.x * 4.0f), 0, 3);
    int iy = clamp(int(in.uv.y * 4.0f), 0, 3);
    return kLut2D_W10[iy][ix];
}

// ---- 278: do-while loop with nested if/else ----
fragment float4 fs_dowhile_w10(VOut in [[stage_in]]) {
    float x = in.uv.x;
    float y = in.uv.y;
    int iter = 0;
    float acc = 0.0f;
    do {
        if (x > y) {
            x = x * 0.7f + 0.1f;
            acc += 0.18f;
        } else {
            y = y * 0.7f + 0.08f;
            acc += 0.11f;
        }
        iter++;
    } while (iter < 6 && acc < 0.85f);
    return float4(saturate(acc), saturate(x), saturate(y), 1.0f);
}

// ---- 279: texture2d.sample with explicit gradient2d(ddx, ddy) ----
fragment float4 fs_sample_grad2d_w10(VOut in [[stage_in]],
                                     texture2d<float> tex [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float scale = (in.uv.x < 0.25f) ? 0.015625f : ((in.uv.x < 0.5f) ? 0.0625f : ((in.uv.x < 0.75f) ? 0.125f : 0.25f));
    float4 c = tex.sample(s, in.uv, gradient2d(float2(scale, 0.0f), float2(0.0f, scale)));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 280: texture2d_array.sample with bias ----
fragment float4 fs_2da_sample_bias_w10(VOut in [[stage_in]],
                                       texture2d_array<float> tex [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint sl = clamp(uint(in.uv.y * 3.0f), 0u, 2u);
    float b = (in.uv.x < 0.5f) ? 0.0f : 2.0f;
    float4 c = tex.sample(s, in.uv, sl, bias(b));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 281: texture3d.sample with explicit fractional level(lod) ----
fragment float4 fs_3d_sample_level_w10(VOut in [[stage_in]],
                                       texture3d<float> tex [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float lod = in.uv.x * 2.0f;
    float3 uvw = float3(in.uv.x, in.uv.y, 0.5f);
    float4 c = tex.sample(s, uvw, level(lod));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 282: texturecube.sample with bias ----
fragment float4 fs_cube_sample_bias_w10(VOut in [[stage_in]],
                                        texturecube<float> tex [[texture(0)]],
                                        sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x * 0.6f, p.y * 0.6f, 1.0f));
    float b = (in.uv.x < 0.5f) ? 0.0f : 2.0f;
    float4 c = tex.sample(s, dir, bias(b));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 283: R16Sint & RG16Sint RT write/read ----
fragment int2 fs_write_rg16sint_w10(VOut in [[stage_in]]) {
    int r = int(in.uv.x * 20000.0f) - 10000;
    int g = int(in.uv.y * 20000.0f) - 10000;
    return int2(r, g);
}
fragment float4 fs_read_rg16sint_w10(VOut in [[stage_in]], texture2d<int> tex [[texture(0)]]) {
    uint2 px = uint2(clamp(uint(in.uv.x * 64.0f), 0u, 63u), clamp(uint(in.uv.y * 64.0f), 0u, 63u));
    int4 v = tex.read(px);
    return float4(saturate(float(v.r + 10000) / 20000.0f),
                  saturate(float(v.g + 10000) / 20000.0f),
                  saturate(float(abs(v.r - v.g)) / 20000.0f), 1.0f);
}

// ---- 284: RGBA16Uint RT write/read ----
fragment uint4 fs_write_rgba16uint_w10(VOut in [[stage_in]]) {
    uint r = uint(in.uv.x * 50000.0f);
    uint g = uint(in.uv.y * 50000.0f);
    uint b = (r ^ g) & 0xFFFFu;
    return uint4(r, g, b, 65535u);
}
fragment float4 fs_read_rgba16uint_w10(VOut in [[stage_in]], texture2d<uint> tex [[texture(0)]]) {
    uint2 px = uint2(clamp(uint(in.uv.x * 64.0f), 0u, 63u), clamp(uint(in.uv.y * 64.0f), 0u, 63u));
    uint4 v = tex.read(px);
    return float4(saturate(float(v.r) / 65535.0f),
                  saturate(float(v.g) / 65535.0f),
                  saturate(float(v.b) / 65535.0f), 1.0f);
}

// ---- 285: RGBA32Sint RT write/read ----
fragment int4 fs_write_rgba32sint_w10(VOut in [[stage_in]]) {
    int r = int(in.uv.x * 200000.0f) - 100000;
    int g = int(in.uv.y * 200000.0f) - 100000;
    int b = (r + g) / 2;
    return int4(r, g, b, 100000);
}
fragment float4 fs_read_rgba32sint_w10(VOut in [[stage_in]], texture2d<int> tex [[texture(0)]]) {
    uint2 px = uint2(clamp(uint(in.uv.x * 64.0f), 0u, 63u), clamp(uint(in.uv.y * 64.0f), 0u, 63u));
    int4 v = tex.read(px);
    return float4(saturate(float(v.r + 100000) / 200000.0f),
                  saturate(float(v.g + 100000) / 200000.0f),
                  saturate(float(v.b + 100000) / 200000.0f), 1.0f);
}

// ---- 288: Read mip 2 of 2DArray ----
fragment float4 fs_read_2da_mip2_w10(VOut in [[stage_in]], texture2d_array<float> tex [[texture(0)]]) {
    uint sl = clamp(uint(in.uv.x * 3.0f), 0u, 2u);
    uint w = max(tex.get_width(2), 1u);
    uint h = max(tex.get_height(2), 1u);
    uint2 px = uint2(clamp(uint(in.uv.x * float(w)), 0u, w - 1u),
                     clamp(uint(in.uv.y * float(h)), 0u, h - 1u));
    float4 c = tex.read(px, sl, 2);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 290: Visualize RGBA including alpha channel ----
fragment float4 fs_vis_rgba_alpha_w10(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 c = tex.sample(s, in.uv);
    return float4(saturate(c.r), saturate(c.g), saturate(c.b * 0.5f + c.a * 0.5f), 1.0f);
}

// ---- 293: Integer vertex attributes (Int2, UInt2, Short4, UShort4) passed [[flat]] ----
struct IntVInW10 {
    float2 pos [[attribute(0)]];
    int2   i2  [[attribute(1)]];
    uint2  u2  [[attribute(2)]];
};
struct IntVOutW10 {
    float4 pos [[position]];
    int2   i2  [[flat]];
    uint2  u2  [[flat]];
};
vertex IntVOutW10 vs_int_flat_w10(IntVInW10 in [[stage_in]]) {
    IntVOutW10 o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.i2 = in.i2;
    o.u2 = in.u2;
    return o;
}
fragment float4 fs_int_flat_w10(IntVOutW10 in [[stage_in]]) {
    float r = saturate(float(in.i2.x + 50) / 100.0f);
    float g = saturate(float(in.i2.y + 50) / 100.0f);
    float b = saturate(float(in.u2.x + in.u2.y) / 200.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 294: drawIndexedPrimitives with BOTH baseVertex AND baseInstance ----
vertex VOut vs_base_vtx_inst_w10(uint vid [[vertex_id]],
                                 uint iid [[instance_id]],
                                 uint biid [[base_instance]],
                                 constant float2 *pts [[buffer(0)]]) {
    uint local_i = iid - biid;
    float2 p = pts[vid] * 0.35f + float2(-0.55f + float(local_i) * 0.55f, 0.0f);
    VOut o;
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv = pts[vid] * 0.5f + 0.5f;
    o.col = float4(saturate(float(iid) / 8.0f), saturate(float(biid) / 8.0f), saturate(float(vid) / 8.0f), 1.0f);
    return o;
}

// ---- 297: SIMD prefix product (inclusive/exclusive) + simd_product ----
kernel void cs_simd_prod_w10(device uint *out [[buffer(0)]],
                             uint tid [[thread_position_in_grid]],
                             uint lane [[thread_index_in_simdgroup]],
                             uint sgsz [[threads_per_simdgroup]]) {
    uint v = ((lane & 3u) == 0u) ? 2u : (((lane & 3u) == 1u) ? 3u : 1u);
    uint incl = simd_prefix_inclusive_product(v);
    uint excl = simd_prefix_exclusive_product(v);
    uint prod = simd_product(v);
    uint ok = ((incl == excl * v) ? 1u : 0u) |
              ((prod >= incl) ? 2u : 0u) |
              ((sgsz >= 4u) ? 4u : 0u);
    uint check_val = (tid < 4u) ? (incl * 100u + excl) : ok;
    out[tid] = (ok << 16) | (check_val & 0xFFFFu);
}

// ---- 298: SIMD bitwise reductions (simd_and, simd_or, simd_xor) ----
kernel void cs_simd_bitwise_w10(device uint *out [[buffer(0)]],
                                uint tid [[thread_position_in_grid]],
                                uint lane [[thread_index_in_simdgroup]]) {
    uint v = 0xAA00u | (1u << (lane & 3u));
    uint r_and = simd_and(v);
    uint r_or  = simd_or(v);
    uint r_xor = simd_xor(0x1100u | (lane & 3u));
    // For any subgroup size that is a multiple of 4 (4, 8, 16, 32):
    // r_and == 0xAA00, r_or == 0xAA0F, r_xor == 0 (since 0^1^2^3 == 0 and 0x1100 XOR'd even times == 0)
    out[tid] = (r_and & 0xFFFFu) | ((r_or & 0xFFu) << 16) | ((r_xor & 0xFFu) << 24);
}

// ---- 299: Unsigned 32-bit atomic_fetch_min / max (> 0x80000000!) ----
kernel void cs_atomic_uminmax_w10(device const uint *in_d [[buffer(0)]],
                                  device atomic_uint *out_mm [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    uint v = in_d[tid];
    atomic_fetch_min_explicit(&out_mm[0], v, memory_order_relaxed);
    atomic_fetch_max_explicit(&out_mm[1], v, memory_order_relaxed);
}

// ---- 300: Device atomic_fetch_and / or / xor ----
kernel void cs_atomic_bitops_w10(device atomic_uint *out_b [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    uint bit = 1u << (tid & 15u);
    atomic_fetch_or_explicit(&out_b[0], bit, memory_order_relaxed);
    if ((tid & 3u) == 0u) {
        atomic_fetch_and_explicit(&out_b[1], ~(1u << (tid & 15u)), memory_order_relaxed);
    }
    atomic_fetch_xor_explicit(&out_b[2], (tid + 1u) * 0x0101u, memory_order_relaxed);
}

// ---- 301: 64-thread threadgroup float tree reduction ----
kernel void cs_tg_f32_reduce_w10(device const float *in_f [[buffer(0)]],
                                 device uint *out_u [[buffer(1)]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    threadgroup float sdata[64];
    sdata[lid] = in_f[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint s = 32u; s > 0u; s >>= 1u) {
        if (lid < s) sdata[lid] += sdata[lid + s];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid == 0u) {
        out_u[0] = uint(round(sdata[0] * 100.0f));
    }
}

// ---- 302: AoS (24B stride) -> SoA across 3 output buffers ----
struct AoSItemW10 {
    uint id;
    uint mask;
    float4 val;
};
kernel void cs_aos_to_soa_w10(device const AoSItemW10 *src [[buffer(0)]],
                              device uint *out_id [[buffer(1)]],
                              device uint *out_mask [[buffer(2)]],
                              device uint *out_sum [[buffer(3)]],
                              uint tid [[thread_position_in_grid]]) {
    AoSItemW10 it = src[tid];
    out_id[tid] = it.id ^ 0x55AAu;
    out_mask[tid] = it.mask + tid;
    out_sum[tid] = uint(round((it.val.x + it.val.y + it.val.z + it.val.w) * 100.0f));
}

// ---- 303: Compute unaligned char / uchar / short / ushort RW ----
kernel void cs_subword_rw_w10(device const uchar *in_u8 [[buffer(0)]],
                              device uchar *out_u8 [[buffer(1)]],
                              device const short *in_s16 [[buffer(2)]],
                              device ushort *out_u16 [[buffer(3)]],
                              uint tid [[thread_position_in_grid]]) {
    for (uint k = 0u; k < 4u; ++k) {
        uchar b = in_u8[tid * 4u + k];
        out_u8[tid * 4u + k] = uchar((uint(b) * 3u + tid + k) & 0xFFu);
    }
    for (uint k = 0u; k < 2u; ++k) {
        short s = in_s16[tid * 2u + k];
        out_u16[tid * 2u + k] = ushort(abs(int(s)) + int(tid + k));
    }
}

// ---- 304: Compute storage write to R32Uint & R32Float textures ----
kernel void cs_write_r32_tex_w10(texture2d<uint, access::write> tu [[texture(0)]],
                                 texture2d<float, access::write> tf [[texture(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    tu.write(uint4((gid.x * 3u + gid.y) & 255u, 0u, 0u, 0u), gid);
    tf.write(float4(float(gid.y) / 63.0f, 0.0f, 0.0f, 1.0f), gid);
}
fragment float4 fs_vis_r32_tex_w10(VOut in [[stage_in]],
                                   texture2d<uint> tu [[texture(0)]],
                                   texture2d<float> tf [[texture(1)]]) {
    uint2 px = uint2(clamp(uint(in.uv.x * 64.0f), 0u, 63u), clamp(uint(in.uv.y * 64.0f), 0u, 63u));
    float r = float(tu.read(px).r) / 255.0f;
    float g = tf.read(px).r;
    return float4(saturate(r), saturate(g), 0.35f, 1.0f);
}

// ---- 305: 4-step chained compute ping-pong ----
kernel void cs_pingpong_step_w10(device const uint *src [[buffer(0)]],
                                 device uint *dst [[buffer(1)]],
                                 constant uint &step_k [[buffer(2)]],
                                 uint tid [[thread_position_in_grid]]) {
    uint a = src[tid];
    uint b = src[(tid + 1u) & 31u];
    dst[tid] = ((a * 3u + b + step_k) ^ (a >> 2)) & 0xFFFFu;
}

// ---- 306: Signed & unsigned integer div / mod edge cases ----
kernel void cs_divmod_edge_w10(device const int *in_a [[buffer(0)]],
                               device const int *in_b [[buffer(1)]],
                               device uint *out_u [[buffer(2)]],
                               uint tid [[thread_position_in_grid]]) {
    int a = in_a[tid];
    int b = in_b[tid];
    int q = a / b;
    int r = a % b;
    uint uq = uint(abs(a)) / uint(abs(b));
    uint ur = uint(abs(a)) % uint(abs(b));
    out_u[tid * 2u]     = uint(q + 1000) * 10000u + uint(r + 1000);
    out_u[tid * 2u + 1] = uq * 10000u + ur;
}

// ---- 307: addsat, subsat, absdiff, hadd, rhadd ----
kernel void cs_sat_hadd_w10(device const uint *in_a [[buffer(0)]],
                            device const uint *in_b [[buffer(1)]],
                            device uint *out_u [[buffer(2)]],
                            uint tid [[thread_position_in_grid]]) {
    uint ua = in_a[tid], ub = in_b[tid];
    int sa = int(ua), sb = int(ub);
    uint r1 = addsat(ua, ub);
    uint r2 = subsat(ua, ub);
    uint r3 = absdiff(sa, sb);
    uint r4 = hadd(ua, ub);
    uint r5 = rhadd(ua, ub);
    out_u[tid] = (r1 ^ r2) + (r3 ^ r4) + r5;
}

// ---- 308: E2E Compute -> Vertex -> Fragment particle renderer ----
struct ParticleW10 {
    float2 center;
    float2 size;
    float4 color;
};
kernel void cs_gen_particles_w10(device ParticleW10 *parts [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    uint gx = tid & 3u;
    uint gy = tid >> 2;
    ParticleW10 p;
    p.center = float2(-0.75f + float(gx) * 0.50f, -0.75f + float(gy) * 0.50f);
    p.size = float2(0.125f, 0.125f);
    p.color = float4(float(gx + 1u) / 4.0f, float(gy + 1u) / 4.0f, 0.85f - float(gx) * 0.18f, 1.0f);
    parts[tid] = p;
}
vertex VOut vs_draw_particles_w10(uint vid [[vertex_id]],
                                  uint iid [[instance_id]],
                                  device const ParticleW10 *parts [[buffer(0)]]) {
    const float2 q[6] = {
        float2(-1,-1), float2(1,-1), float2(1,1),
        float2(-1,-1), float2(1, 1), float2(-1,1),
    };
    ParticleW10 p = parts[iid];
    VOut o;
    o.pos = float4(p.center + q[vid] * p.size, 0.0f, 1.0f);
    o.uv = q[vid] * 0.5f + 0.5f;
    o.col = p.color;
    return o;
}

// ============================================================================
// Wave 11 Shaders (Tests 309..348)
// ============================================================================

// ---- 309: sinpi, cospi, tanpi, asinh, acosh, atanh ----
fragment float4 fs_trig_pi_all_w11(VOut in [[stage_in]]) {
    float x = in.uv.x * 0.85f - 0.425f;
    float y = in.uv.y * 0.85f - 0.425f;
    float r = sinpi(in.uv.x) * 0.5f + cospi(in.uv.y) * 0.25f + 0.25f;
    float g = (asinh(x * 2.0f) + 1.0f) * 0.25f + acosh(1.05f + in.uv.y * 2.0f) * 0.35f;
    float b = (atanh(x * 1.5f) + 1.0f) * 0.3f + saturate(tanpi(y * 0.4f) + 0.5f) * 0.7f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 310: 3x3 matrix determinant & cofactor inverse ----
fragment float4 fs_mat3_inv_w11(VOut in [[stage_in]]) {
    float a = 1.2f + in.uv.x * 0.5f;
    float b = 0.25f;
    float c = 0.15f;
    float d = 0.2f;
    float e = 1.1f + in.uv.y * 0.5f;
    float f = 0.3f;
    float g = 0.1f;
    float h = 0.2f;
    float k = 1.3f;
    float3x3 M = float3x3(float3(a, d, g), float3(b, e, h), float3(c, f, k));
    float det = determinant(M);
    float3x3 adj = float3x3(
        float3(e*k - f*h, -(d*k - f*g), d*h - e*g),
        float3(-(b*k - c*h), a*k - c*g, -(a*h - b*g)),
        float3(b*f - c*e, -(a*f - c*d), a*e - b*d)
    );
    float3x3 invM = transpose(adj) * (1.0f / det);
    float3x3 I = M * invM;
    float err = abs(I[0][0] - 1.0f) + abs(I[1][1] - 1.0f) + abs(I[2][2] - 1.0f) + abs(I[0][1]) + abs(I[1][2]);
    return float4(saturate(det / 4.0f), saturate(invM[0][0]), saturate(1.0f - err * 10.0f), 1.0f);
}

// ---- 311: 3-level noinline helper call chain ----
__attribute__((noinline)) static float3 helper_l3_w11(float3 v, float k) {
    return saturate(v * k + float3(0.1f, 0.2f, 0.3f));
}
__attribute__((noinline)) static float3 helper_l2_w11(float2 uv, float3 bias) {
    float3 t = float3(uv.x, uv.y, uv.x * uv.y) + bias;
    return helper_l3_w11(t, 0.65f);
}
__attribute__((noinline)) static float4 helper_l1_w11(float2 uv) {
    float3 a = helper_l2_w11(uv, float3(0.05f, 0.1f, 0.15f));
    float3 b = helper_l2_w11(1.0f - uv, float3(0.15f, 0.05f, 0.1f));
    return float4(saturate(a * 0.6f + b * 0.4f), 1.0f);
}
fragment float4 fs_noinline_3lvl_w11(VOut in [[stage_in]]) {
    return helper_l1_w11(in.uv);
}

// ---- 312: Deep 8-branch ternary / if-else-if phi chain ----
fragment float4 fs_deep_phi_w11(VOut in [[stage_in]]) {
    int bx = int(in.uv.x * 8.0f);
    float3 col;
    if (bx == 0) col = float3(0.9f, 0.15f, 0.15f);
    else if (bx == 1) col = float3(0.9f, 0.55f, 0.15f);
    else if (bx == 2) col = float3(0.9f, 0.9f, 0.15f);
    else if (bx == 3) col = float3(0.2f, 0.85f, 0.25f);
    else if (bx == 4) col = float3(0.15f, 0.8f, 0.85f);
    else if (bx == 5) col = float3(0.2f, 0.35f, 0.95f);
    else if (bx == 6) col = float3(0.65f, 0.2f, 0.9f);
    else col = float3(0.9f, 0.3f, 0.65f);
    float mod = (in.uv.y < 0.25f) ? 0.4f : ((in.uv.y < 0.5f) ? 0.65f : ((in.uv.y < 0.75f) ? 0.85f : 1.0f));
    return float4(saturate(col * mod), 1.0f);
}

// ---- 313: fma, rsqrt, length_squared, distance_squared, fast::normalize ----
fragment float4 fs_fma_geom_w11(VOut in [[stage_in]]) {
    float3 p = float3(in.uv.x, in.uv.y, 0.5f);
    float3 q = float3(0.3f, 0.7f, 0.2f);
    float ls = length_squared(p);
    float ds = distance_squared(p, q);
    float3 n = fast::normalize(p + float3(0.1f));
    float f = fma(in.uv.x, in.uv.y, rsqrt(ls + 0.25f) * 0.5f);
    return float4(saturate(f), saturate(ds), saturate(n.x * 0.5f + n.y * 0.5f), 1.0f);
}

// ---- 314: half transcendentals ----
fragment float4 fs_half_trans_w11(VOut in [[stage_in]]) {
    half x = half(0.15f + in.uv.x * 0.8f);
    half y = half(0.15f + in.uv.y * 0.8f);
    half r = saturate(sin(x * half(3.14h)) * half(0.5h) + cos(y * half(3.14h)) * half(0.25h) + half(0.25h));
    half g = saturate(exp(x * half(0.5h)) * half(0.4h) + log(y + half(1.0h)) * half(0.5h));
    half b = saturate(pow(x, y) * half(0.5h) + sqrt(x * y) * half(0.3h) + fract(x * half(3.5h)) * half(0.2h));
    return float4(float(r), float(g), float(b), 1.0f);
}

// ---- 315: int4 / uint4 vector arithmetic in fragment ----
fragment float4 fs_int4_vec_frag_w11(VOut in [[stage_in]]) {
    int4 a = int4(int(in.uv.x * 100.0f) - 50, int(in.uv.y * 100.0f) - 50, 20, -15);
    int4 b = int4(15, -25, int(in.uv.x * 40.0f), int(in.uv.y * 40.0f));
    int4 s = abs(clamp(a + b, int4(-40), int4(40)));
    uint4 ua = uint4(uint(in.uv.x * 200.0f), uint(in.uv.y * 200.0f), 120u, 80u);
    uint4 ub = uint4(50u, 70u, 30u, 40u);
    uint4 um = ((ua ^ ub) & uint4(0xFFu)) >> uint4(1u);
    return float4(saturate(float(s.x + s.y) / 80.0f),
                  saturate(float(um.x + um.y) / 255.0f),
                  saturate(float(max(s.z, s.w)) / 40.0f), 1.0f);
}

// ---- 316: bool4 / bool3 / bool2 any, all, logical ops ----
fragment float4 fs_bool_vec_ops_w11(VOut in [[stage_in]]) {
    bool4 b4 = bool4(in.uv.x > 0.25f, in.uv.y > 0.25f, in.uv.x < 0.75f, in.uv.y < 0.75f);
    bool4 nb4 = !b4;
    bool3 b3 = bool3(in.uv.x > 0.5f, in.uv.y > 0.5f, (in.uv.x + in.uv.y) > 1.2f);
    bool2 b2 = bool2(in.uv.x > 0.3f, in.uv.y > 0.6f);
    float r = all(b4) ? 0.9f : (any(nb4) ? 0.35f : 0.1f);
    float g = any(b3) ? 0.8f : 0.2f;
    float b = all(b2) ? 0.85f : (any(b2) ? 0.45f : 0.15f);
    return float4(r, g, b, 1.0f);
}

// ---- 317: [[sample_id]] per-sample MSAA4 shading ----
fragment float4 fs_sample_id_w11(VOut in [[stage_in]], uint sid [[sample_id]]) {
    // 4 samples write (0.2, 0.4, 0.6, 0.8) in R -> resolved average = 0.5!
    float r = 0.2f * float(sid + 1u);
    float g = (sid < 2u) ? 0.2f : 0.8f; // average = 0.5
    float b = (sid == 0u) ? 0.8f : 0.0f; // average = 0.2
    return float4(r, g, b, 1.0f);
}

// ---- 318: [[sample_mask]] output on MSAA4 ----
struct SampleMaskOutW11 {
    float4 color [[color(0)]];
    uint   mask  [[sample_mask]];
};
fragment SampleMaskOutW11 fs_sample_mask_w11(VOut in [[stage_in]]) {
    SampleMaskOutW11 o;
    o.color = float4(0.9f, 0.2f, 0.1f, 1.0f);
    // Left half enables 2 of 4 samples (0x5 -> 50% blend with background); right half enables 3 of 4 (0x7 -> 75%)
    o.mask = (in.uv.x < 0.5f) ? 0x5u : 0x7u;
    return o;
}

// ---- 319: texture2d_array.sample with gradient2d ----
fragment float4 fs_2da_sample_grad_w11(VOut in [[stage_in]],
                                       texture2d_array<float> tex [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint sl = clamp(uint(in.uv.y * 3.0f), 0u, 2u);
    float sc = (in.uv.x < 0.5f) ? 0.015625f : 0.125f;
    float4 c = tex.sample(s, in.uv, sl, gradient2d(float2(sc, 0.0f), float2(0.0f, sc)));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 320: texture3d.sample with gradient3d ----
fragment float4 fs_3d_sample_grad_w11(VOut in [[stage_in]],
                                      texture3d<float> tex [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float sc = (in.uv.x < 0.5f) ? 0.0625f : 0.5f;
    float3 uvw = float3(in.uv.x, in.uv.y, 0.5f);
    float4 c = tex.sample(s, uvw, gradient3d(float3(sc, 0, 0), float3(0, sc, 0)));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 321: texture2d.sample with BOTH bias AND offset ----
fragment float4 fs_sample_off_bias_w11(VOut in [[stage_in]],
                                       texture2d<float> tex [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float b = (in.uv.x < 0.5f) ? 0.0f : 2.0f;
    float4 c = tex.sample(s, in.uv, bias(b), int2(1, -1));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 322: texture1d compute write + fragment read ----
kernel void cs_write_tex1d_w11(texture1d<float, access::write> t1d [[texture(0)]],
                               uint tid [[thread_position_in_grid]]) {
    if (tid >= 64u) return;
    float t = float(tid) / 63.0f;
    t1d.write(float4(t, 1.0f - t, abs(t * 2.0f - 1.0f), 1.0f), tid);
}
fragment float4 fs_read_tex1d_w11(VOut in [[stage_in]], texture1d<float> t1d [[texture(0)]]) {
    uint x = clamp(uint(in.uv.x * 64.0f), 0u, 63u);
    return t1d.read(x);
}

// ---- 324 & 325: Snorm RT write/read ----
fragment float4 fs_write_snorm_w11(VOut in [[stage_in]]) {
    return float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.0f, 1.0f);
}
fragment float4 fs_vis_snorm_w11(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 v = t.sample(s, in.uv);
    return float4(saturate(v.r * 0.5f + 0.5f), saturate(v.g * 0.5f + 0.5f), 0.4f, 1.0f);
}

// ---- 326: Sub-mip & sub-slice texture2d_array view ----
fragment float4 fs_vis_2da_view_w11(VOut in [[stage_in]], texture2d_array<float> tex [[texture(0)]], sampler s [[sampler(0)]]) {
    uint sl = (in.uv.x < 0.5f) ? 0u : 1u;
    float lod = (in.uv.y < 0.5f) ? 0.0f : 1.0f;
    float4 c = tex.sample(s, in.uv, sl, level(lod));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 333: 3-MRT with 3 different writeMasks ----
struct Mrt3W11 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
};
fragment Mrt3W11 fs_mrt3_wmask_w11(VOut in [[stage_in]]) {
    Mrt3W11 o;
    o.c0 = float4(0.9f, 0.8f, 0.99f, 1.0f);
    o.c1 = float4(0.99f, 0.7f, 0.6f, 1.0f);
    o.c2 = float4(0.5f, 0.99f, 0.85f, 1.0f);
    return o;
}
fragment float4 fs_mrt3_combine_w11(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    float4 c = t2.sample(s, in.uv);
    return float4(saturate((a.r + b.r + c.r) / 3.0f),
                  saturate((a.g + b.g + c.g) / 3.0f),
                  saturate((a.b + b.b + c.b) / 3.0f), 1.0f);
}

// ---- 334: Multi-stream vertex buffers (per-vertex, stepRate=1, stepRate=2) ----
struct MultiStreamVInW11 {
    float2 pos   [[attribute(0)]];
    float2 off   [[attribute(1)]];
    float4 col   [[attribute(2)]];
};
vertex VOut vs_multi_stream_w11(MultiStreamVInW11 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos + in.off, 0.0f, 1.0f);
    o.uv = in.pos + 0.5f;
    o.col = in.col;
    return o;
}

// ---- 336: Depth read-only + sample in same pass ----
fragment float4 fs_depth_ro_sample_w11(VOut in [[stage_in]], depth2d<float> dp [[texture(0)]], sampler s [[sampler(0)]]) {
    float d = dp.sample(s, in.uv);
    return float4(saturate(d), saturate(1.0f - d), 0.5f, 1.0f);
}

// ---- 337: simd_shuffle_up / down / shuffle_and_fill_up / down ----
kernel void cs_simd_shuf_ud_w11(device uint *out [[buffer(0)]],
                                uint tid [[thread_position_in_grid]],
                                uint lane [[thread_index_in_simdgroup]]) {
    uint v = (lane & 3u) + 10u;
    uint up = simd_shuffle_up(v, 1u);
    uint dn = simd_shuffle_down(v, 1u);
    // Only check lanes where result is independent of SIMD width (lane 1,2 within each 4-lane group!)
    uint g = lane & 3u;
    uint r_up = (g >= 1u) ? up : 0u;
    uint r_dn = (g <= 2u) ? dn : 0u;
    out[tid] = r_up * 100u + r_dn;
}

// ---- 338: Floating-point SIMD prefix scan + sum/min/max ----
kernel void cs_simd_f32_scan_w11(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]],
                                 uint lane [[thread_index_in_simdgroup]]) {
    float v = float((lane & 3u) + 1u) * 0.5f; // 0.5, 1.0, 1.5, 2.0
    float incl = simd_prefix_inclusive_sum(v);
    float excl = simd_prefix_exclusive_sum(v);
    float smin = simd_min(v);
    float smax = simd_max(v);
    uint ok = ((abs(incl - (excl + v)) < 0.001f) ? 1u : 0u) |
              ((abs(smin - 0.5f) < 0.001f) ? 2u : 0u) |
              ((abs(smax - 2.0f) < 0.001f) ? 4u : 0u);
    uint chk = (tid < 4u) ? (uint(round(incl * 10.0f)) * 100u + uint(round(excl * 10.0f))) : ok;
    out[tid] = (ok << 16) | (chk & 0xFFFFu);
}

// ---- 339: Signed atomic_int add / sub / exchange ----
kernel void cs_atomic_i32_w11(device atomic_int *st [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint tid [[thread_position_in_grid]]) {
    int delta = (tid & 1u) ? -3 : 5;
    atomic_fetch_add_explicit(&st[0], delta, memory_order_relaxed);
    atomic_fetch_sub_explicit(&st[1], delta, memory_order_relaxed);
    int prev = atomic_exchange_explicit(&st[2u + tid], -int(tid) - 1, memory_order_relaxed);
    out[tid] = uint(prev + 1000);
}

// ---- 340: 2D threadgroup float tile[10][10] 5-point Laplace stencil ----
kernel void cs_tg_2d_stencil_w11(device const float *in_f [[buffer(0)]],
                                 device uint *out_u [[buffer(1)]],
                                 uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float tile[10][10];
    // Load interior 8x8 + 1-pixel halo (clamped)
    uint gx = lid.x, gy = lid.y;
    tile[gy + 1][gx + 1] = in_f[gy * 8u + gx];
    if (gx == 0u) tile[gy + 1][0] = in_f[gy * 8u + 0u];
    if (gx == 7u) tile[gy + 1][9] = in_f[gy * 8u + 7u];
    if (gy == 0u) tile[0][gx + 1] = in_f[0u * 8u + gx];
    if (gy == 7u) tile[9][gx + 1] = in_f[7u * 8u + gx];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float avg = (tile[gy + 1][gx + 1] * 4.0f +
                 tile[gy + 1][gx] + tile[gy + 1][gx + 2] +
                 tile[gy][gx + 1] + tile[gy + 2][gx + 1]) / 8.0f;
    out_u[gy * 8u + gx] = uint(round(avg * 1000.0f));
}

// ---- 341: 64-bit comparisons, sext i32->i64, ashr i64, select i64 ----
kernel void cs_int64_cmp_ashr_w11(device const int *in_s [[buffer(0)]],
                                  device uint *out_u [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    long a = long(in_s[tid * 2u]) * 1000000000l;
    long b = long(in_s[tid * 2u + 1u]) * 1000000000l;
    uint flags = ((a < b) ? 1u : 0u) | ((a <= b) ? 2u : 0u) |
                 ((a > b) ? 4u : 0u) | ((a >= b) ? 8u : 0u) |
                 ((a == b) ? 16u : 0u) | ((a != b) ? 32u : 0u);
    long sh = a >> 5;
    long sel = (a < b) ? sh : (b >> 3);
    out_u[tid * 2u]     = flags;
    out_u[tid * 2u + 1] = uint(sel & 0xFFFFFFFFl);
}

// ---- 342: clz, ctz, popcount, reverse_bits on ushort & uchar ----
kernel void cs_subword_bitops_w11(device const uint *in_u [[buffer(0)]],
                                  device uint *out_u [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    ushort u16 = ushort(in_u[tid] & 0xFFFFu);
    uchar  u8  = uchar(in_u[tid] & 0xFFu);
    uint a = uint(clz(u16)) + uint(ctz(u16)) * 32u + uint(popcount(u16)) * 1024u;
    uint b = uint(reverse_bits(u16));
    uint c = uint(clz(u8)) + uint(ctz(u8)) * 16u + uint(popcount(u8)) * 256u + uint(reverse_bits(u8)) * 4096u;
    out_u[tid] = (a ^ b) + c;
}

// ---- 343: rotate on uint, ushort, uchar ----
kernel void cs_rotate_all_w11(device const uint *in_u [[buffer(0)]],
                              device uint *out_u [[buffer(1)]],
                              uint tid [[thread_position_in_grid]]) {
    uint u32 = in_u[tid];
    ushort u16 = ((device const ushort *)in_u)[tid * 2u];
    uchar u8 = ((device const uchar *)in_u)[tid * 4u];
    uint r32 = rotate(u32, tid & 31u);
    uint r16 = uint(rotate(u16, ushort(tid & 15u)));
    uint r8  = uint(rotate(u8, uchar(tid & 7u)));
    out_u[tid] = r32 ^ (r16 << 8) ^ r8;
}

// ---- 344: Compute pack/unpack unorm4x8 & snorm4x8 ----
kernel void cs_pack_4x8_w11(device const float4 *in_v [[buffer(0)]],
                            device uint *out_u [[buffer(1)]],
                            uint tid [[thread_position_in_grid]]) {
    float4 v = in_v[tid];
    uint pu = pack_float_to_unorm4x8(saturate(v));
    float4 uu = unpack_unorm4x8_to_float(pu);
    uint ps = pack_float_to_snorm4x8(clamp(v * 2.0f - 1.0f, -1.0f, 1.0f));
    float4 us = unpack_snorm4x8_to_float(ps);
    uint chk = uint(round((uu.x + uu.y + uu.z + uu.w + us.x + us.y + us.z + us.w + 4.0f) * 100.0f));
    out_u[tid * 2u]     = pu ^ ps;
    out_u[tid * 2u + 1] = chk;
}

// ---- 345: Compute write 3 slices of RGBA16Float 2DArray ----
kernel void cs_write_2da_f16_w11(texture2d_array<float, access::write> arr [[texture(0)]],
                                 uint3 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u || gid.z >= 3u) return;
    float u = float(gid.x) / 31.0f;
    float v = float(gid.y) / 31.0f;
    float4 col = (gid.z == 0u) ? float4(u, v, 0.2f, 1.0f)
               : ((gid.z == 1u) ? float4(0.2f, u, v, 1.0f) : float4(v, 0.3f, u, 1.0f));
    arr.write(col, gid.xy, gid.z);
}

// ---- 346: Compute write RGBA8Unorm texture3d ----
kernel void cs_write_tex3d_w11(texture3d<float, access::write> t3d [[texture(0)]],
                               uint3 gid [[thread_position_in_grid]]) {
    if (gid.x >= 8u || gid.y >= 8u || gid.z >= 8u) return;
    t3d.write(float4(float(gid.x) / 7.0f, float(gid.y) / 7.0f, float(gid.z) / 7.0f, 1.0f), gid);
}
fragment float4 fs_read_tex3d_w11(VOut in [[stage_in]], texture3d<float> t3d [[texture(0)]]) {
    uint x = min(uint(in.uv.x * 8.0f), 7u);
    uint y = min(uint(in.uv.y * 8.0f), 7u);
    uint z = min(uint((in.uv.x * 4.0f + in.uv.y * 4.0f)), 7u);
    return float4(t3d.read(uint3(x, y, z)).rgb, 1.0f);
}

// ---- 347: Compute function constants (bool, int, uint, float + is_defined) ----
constant bool  kFcBool_W11  [[function_constant(20)]];
constant int   kFcInt_W11   [[function_constant(21)]];
constant uint  kFcUint_W11  [[function_constant(22)]];
constant float kFcFloat_W11 [[function_constant(23)]];
constant bool  kHasInt_W11 = is_function_constant_defined(kFcInt_W11);
constant bool  kHasFlt_W11 = is_function_constant_defined(kFcFloat_W11);
kernel void cs_fc_all_w11(device uint *out [[buffer(0)]],
                          uint tid [[thread_position_in_grid]]) {
    uint v = kFcBool_W11 ? kFcUint_W11 : 10u;
    if (kHasInt_W11) v += uint(kFcInt_W11 + 100);
    if (kHasFlt_W11) v += uint(round(kFcFloat_W11 * 10.0f));
    out[tid] = v + tid * 3u;
}

// ---- 348: E2E Compute Raytracer (2 spheres + checkered floor + shadow ray) ----
kernel void cs_raytrace_w11(texture2d<float, access::write> dst [[texture(0)]],
                            uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    float2 uv = (float2(gid) + 0.5f) / 64.0f;
    float2 ndc = uv * 2.0f - 1.0f;
    ndc.y = -ndc.y;
    float3 ro = float3(0.0f, 0.5f, 3.0f);
    float3 rd = normalize(float3(ndc.x, ndc.y, -1.6f));
    float3 L = normalize(float3(0.6f, 0.9f, 0.5f));
    float3 sc0 = float3(-0.65f, 0.35f, 0.0f); float sr0 = 0.65f;
    float3 sc1 = float3( 0.70f, 0.20f, -0.35f); float sr1 = 0.50f;
    float t_hit = 1e9f;
    int hit_id = -1;
    // Sphere 0
    {
        float3 oc = ro - sc0;
        float b = dot(oc, rd);
        float c = dot(oc, oc) - sr0 * sr0;
        float disc = b * b - c;
        if (disc > 0.0f) {
            float t = -b - sqrt(disc);
            if (t > 0.001f && t < t_hit) { t_hit = t; hit_id = 0; }
        }
    }
    // Sphere 1
    {
        float3 oc = ro - sc1;
        float b = dot(oc, rd);
        float c = dot(oc, oc) - sr1 * sr1;
        float disc = b * b - c;
        if (disc > 0.0f) {
            float t = -b - sqrt(disc);
            if (t > 0.001f && t < t_hit) { t_hit = t; hit_id = 1; }
        }
    }
    // Floor plane y = -0.3
    if (rd.y < -0.001f) {
        float t = (-0.3f - ro.y) / rd.y;
        if (t > 0.001f && t < 20.0f && t < t_hit) { t_hit = t; hit_id = 2; }
    }
    float3 col;
    if (hit_id < 0) {
        col = mix(float3(0.15f, 0.25f, 0.45f), float3(0.55f, 0.75f, 0.95f), saturate(uv.y));
    } else {
        float3 p = ro + rd * t_hit;
        float3 n = (hit_id == 0) ? normalize(p - sc0) : ((hit_id == 1) ? normalize(p - sc1) : float3(0.0f, 1.0f, 0.0f));
        float3 alb = (hit_id == 0) ? float3(0.9f, 0.25f, 0.2f)
                   : ((hit_id == 1) ? float3(0.2f, 0.8f, 0.35f)
                                    : ((((int(floor(p.x * 2.0f)) ^ int(floor(p.z * 2.0f))) & 1) != 0)
                                           ? float3(0.85f) : float3(0.25f)));
        // Shadow check against sphere 0
        float shadow = 1.0f;
        if (hit_id == 2) {
            float3 oc = (p + n * 0.002f) - sc0;
            float b = dot(oc, L);
            float c = dot(oc, oc) - sr0 * sr0;
            if (b * b - c > 0.0f && -b - sqrt(b * b - c) > 0.001f) shadow = 0.25f;
        }
        float diff = max(dot(n, L), 0.0f) * shadow;
        col = alb * (0.18f + 0.82f * diff);
    }
    dst.write(float4(saturate(col), 1.0f), gid);
}


// ============================================================================
// Wave 12 Shaders (Tests 349..388)
// ============================================================================

// ---- 349: packed_float3 (12B stride) & packed_half3 (6B stride) SSBO reads ----
struct PackedRecW12 {
    packed_float3 pos;
    packed_half3  col;
};
fragment float4 fs_packed3_ssbo_w12(VOut in [[stage_in]],
                                    device const packed_float3 *p3 [[buffer(0)]],
                                    device const packed_half3  *h3 [[buffer(1)]]) {
    uint ix = min(uint(in.uv.x * 8.0f), 7u);
    uint iy = min(uint(in.uv.y * 8.0f), 7u);
    float3 a = float3(p3[ix]);
    float3 b = float3(h3[iy]);
    return float4(saturate(a * 0.5f + b * 0.5f), 1.0f);
}

// ---- 350: Nested struct with embedded arrays & padding ----
struct NestedItemW12 {
    float2 pts[3];
    uint   tag;
    float  weight;
    float4 tint;
};
fragment float4 fs_nested_struct_arr_w12(VOut in [[stage_in]],
                                         device const NestedItemW12 *items [[buffer(0)]]) {
    uint idx = min(uint(in.uv.x * 4.0f), 3u);
    uint sub = min(uint(in.uv.y * 3.0f), 2u);
    float2 p = items[idx].pts[sub];
    float w = items[idx].weight;
    float3 c = items[idx].tint.rgb * w + float3(p.x, p.y, float(items[idx].tag) * 0.25f) * (1.0f - w);
    return float4(saturate(c), 1.0f);
}

// ---- 351: Switch with fallthrough, negative cases & nested loop ----
fragment float4 fs_switch_neg_fall_w12(VOut in [[stage_in]]) {
    int k = int(floor(in.uv.x * 8.0f)) - 3; // -3..4
    float3 col = float3(0.1f, 0.1f, 0.1f);
    switch (k) {
        case -3:
            col.r += 0.4f;
            [[fallthrough]];
        case -2:
            col.g += 0.5f;
            break;
        case -1:
        case 0:
            for (int i = 0; i < 3; ++i) col.b += 0.22f;
            col.r += (k == 0) ? 0.5f : 0.1f;
            break;
        case 1:
            col = float3(0.9f, 0.8f, 0.1f);
            break;
        case 2:
            col.r = 0.2f;
            [[fallthrough]];
        case 3:
            col.g = 0.85f;
            col.b = 0.6f;
            break;
        default:
            col = float3(0.8f, 0.2f, 0.8f);
            break;
    }
    return float4(saturate(col * (0.4f + 0.6f * in.uv.y)), 1.0f);
}

// ---- 352: Short-circuit && / || with loop mutations + break/continue ----
fragment float4 fs_short_circuit_loop_w12(VOut in [[stage_in]]) {
    int n = int(in.uv.x * 10.0f) + 1;
    int m = int(in.uv.y * 10.0f) + 1;
    int acc = 0;
    int steps = 0;
    for (int i = 0; i < 12; ++i) {
        if ((i & 1) == 0 && i < n) {
            acc += i + 1;
            continue;
        }
        if (i > m || acc > 25) {
            steps = i;
            break;
        }
        acc += 2;
        steps = i + 1;
    }
    return float4(saturate(float(acc) / 35.0f), saturate(float(steps) / 12.0f), saturate(float(n + m) / 22.0f), 1.0f);
}

// ---- 353: isnan, isinf, isfinite, signbit, copysign ----
fragment float4 fs_fp_classify_w12(VOut in [[stage_in]], device const float *vals [[buffer(0)]]) {
    uint ix = min(uint(in.uv.x * 6.0f), 5u);
    float v = vals[ix];
    float r = (isnan(v) ? 0.8f : 0.0f) + (isinf(v) ? 0.4f : 0.0f);
    float g = (isfinite(v) ? 0.7f : 0.1f) + (signbit(v) ? 0.25f : 0.0f);
    float cs = copysign(0.5f, v);
    float b = saturate(cs + 0.5f);
    return float4(saturate(r), saturate(g), b, 1.0f);
}

// ---- 354: half2/half3/half4 dot, length, normalize, cross, mix, fma ----
fragment float4 fs_half_vec_ops_w12(VOut in [[stage_in]]) {
    half3 a = normalize(half3(half(in.uv.x * 2.0f - 1.0f), half(in.uv.y * 2.0f - 1.0f), half(0.75h)));
    half3 b = normalize(half3(half(0.4h), half(-0.6h), half(0.7h)));
    half3 cr = cross(a, b);
    half d = dot(a, b);
    half l = length(cr);
    half3 c = mix(abs(cr), half3(d * 0.5h + 0.5h, l, fma(d, 0.3h, 0.5h)), half(0.4h));
    return float4(saturate(float3(c)), 1.0f);
}

// ---- 355: uint4 & int4 vector div, mod, ashr, lshr, shl, select ----
fragment float4 fs_int4_div_mod_shift_w12(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 80.0f) - 40;
    int iy = int(in.uv.y * 80.0f) - 40;
    int4 sv = int4(ix, iy, ix - iy, ix + iy);
    int4 sd = sv / int4(3, 5, 4, 7);
    int4 sm = sv % int4(5, 7, 6, 4);
    int4 sa = sv >> int4(1, 2, 1, 2);
    uint4 uv4 = uint4(uint(in.uv.x * 200.0f), uint(in.uv.y * 200.0f), 150u, 90u);
    uint4 ud = uv4 / uint4(3u, 5u, 7u, 9u);
    uint4 um = uv4 % uint4(11u, 13u, 17u, 19u);
    uint4 us = (uv4 << uint4(1u, 1u, 2u, 1u)) >> uint4(2u, 2u, 3u, 2u);
    float r = saturate(float(sd.x + sm.y + sa.z + 40) / 80.0f);
    float g = saturate(float(ud.x + um.y + us.z) / 140.0f);
    float b = saturate(float(abs(sd.w) + abs(sa.w)) / 30.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 356: Non-square matrices float2x3, float3x2, float4x2, float2x4 ----
fragment float4 fs_nonsq_mats_w12(VOut in [[stage_in]]) {
    float2x3 M23 = float2x3(float3(0.8f, 0.2f, 0.5f), float3(0.3f, 0.7f, 0.4f));
    float3x2 M32 = transpose(M23);
    float2x2 P22 = M32 * M23;
    float2 v2 = P22 * in.uv;
    float4x2 M42 = float4x2(float2(0.5f, 0.2f), float2(0.1f, 0.6f), float2(0.4f, 0.3f), float2(0.2f, 0.5f));
    float2 r2 = M42 * float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 1.0f - in.uv.y);
    return float4(saturate(v2.x * 0.5f), saturate(v2.y * 0.5f), saturate((r2.x + r2.y) * 0.5f), 1.0f);
}

// ---- 357: discard_fragment inside loop + early return ----
fragment float4 fs_discard_loop_ret_w12(VOut in [[stage_in]]) {
    if (in.uv.x < 0.25f && in.uv.y < 0.25f) {
        return float4(0.9f, 0.8f, 0.1f, 1.0f);
    }
    float2 p = in.uv * 2.0f - 1.0f;
    float acc = 0.0f;
    for (int i = 0; i < 4; ++i) {
        float rad = length(p - float2(float(i - 2) * 0.25f, 0.0f));
        if (rad < 0.18f) discard_fragment();
        acc += rad * 0.2f;
    }
    return float4(saturate(acc), saturate(in.uv.x), saturate(in.uv.y), 1.0f);
}

// ---- 358: flat + center_no_perspective + centroid_perspective + center_perspective ----
struct InterpAllVOutW12 {
    float4 pos [[position]];
    float2 uv_persp    [[center_perspective]];
    float2 uv_nopersp  [[center_no_perspective]];
    float2 uv_centroid [[centroid_perspective]];
    uint   flat_id     [[flat]];
};
vertex InterpAllVOutW12 vs_interp_all_w12(uint vid [[vertex_id]]) {
    const float2 p[6] = {
        float2(-0.85f,-0.85f), float2( 0.85f,-0.85f), float2( 0.85f, 0.85f),
        float2(-0.85f,-0.85f), float2( 0.85f, 0.85f), float2(-0.85f, 0.85f)
    };
    const float w[6]  = { 1.0f, 4.0f, 4.0f, 1.0f, 4.0f, 1.0f };
    const float2 u[6] = {
        float2(0,0), float2(1,0), float2(1,1),
        float2(0,0), float2(1,1), float2(0,1)
    };
    InterpAllVOutW12 o;
    o.pos = float4(p[vid] * w[vid], 0.0f, w[vid]);
    o.uv_persp = u[vid];
    o.uv_nopersp = u[vid];
    o.uv_centroid = u[vid];
    o.flat_id = (vid < 3u) ? 1u : 2u;
    return o;
}
fragment float4 fs_interp_all_w12(InterpAllVOutW12 in [[stage_in]]) {
    float r = in.uv_persp.x;
    float g = in.uv_nopersp.x;
    float b = (in.flat_id == 1u) ? in.uv_centroid.y : (1.0f - in.uv_centroid.y);
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 359: texturecube sample with bias vs level ----
fragment float4 fs_cube_bias_lod_w12(VOut in [[stage_in]],
                                     texturecube<float> cb [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x, p.y, 1.0f));
    float4 c = (in.uv.x < 0.5f) ? cb.sample(s, dir, level(0.0f))
                                : cb.sample(s, dir, level(2.0f));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 360: texture2d_array sample with bias & offset ----
fragment float4 fs_2da_bias_off_w12(VOut in [[stage_in]],
                                    texture2d_array<float> arr [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.y * 2.0f), 1u);
    float b = (in.uv.x < 0.5f) ? 0.0f : 2.0f;
    float4 c = arr.sample(s, in.uv, sl, bias(b), int2(1, -1));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 361: texture3d sample with bias & 3D offset ----
fragment float4 fs_3d_bias_off_w12(VOut in [[stage_in]],
                                   texture3d<float> t3d [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, 0.5f);
    float b = (in.uv.x < 0.5f) ? 0.0f : 2.0f;
    float4 c = t3d.sample(s, uvw, bias(b), int3(1, -1, 0));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 362: texture1d_array sample + read + get_width + get_array_size ----
fragment float4 fs_1da_ops_w12(VOut in [[stage_in]],
                               texture1d_array<float> t1a [[texture(0)]],
                               sampler s [[sampler(0)]]) {
    uint nsl = t1a.get_array_size();
    uint w = t1a.get_width();
    uint sl = min(uint(in.uv.y * float(nsl)), nsl - 1u);
    float4 c = (in.uv.x < 0.5f) ? t1a.sample(s, in.uv.x * 2.0f, sl)
                                : t1a.read(min(uint((in.uv.x - 0.5f) * 2.0f * float(w)), w - 1u), sl);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 365: RGBA32Uint & RGBA32Sint compute write + fragment read ----
kernel void cs_write_u32_s32_tex_w12(texture2d<uint, access::write> tu [[texture(0)]],
                                     texture2d<int,  access::write> ts [[texture(1)]],
                                     uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 16u || gid.y >= 16u) return;
    tu.write(uint4(gid.x * 16u, gid.y * 16u, (gid.x + gid.y) * 8u, 255u), gid);
    ts.write(int4(int(gid.x) - 8, int(gid.y) - 8, int(gid.x) - int(gid.y), 100), gid);
}
fragment float4 fs_read_u32_s32_tex_w12(VOut in [[stage_in]],
                                        texture2d<uint> tu [[texture(0)]],
                                        texture2d<int>  ts [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint4 u = tu.read(p);
    int4  s = ts.read(p);
    float r = saturate(float(u.x) / 255.0f);
    float g = saturate(float(s.x + 8) / 16.0f);
    float b = saturate(float(s.z + 16) / 32.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 366: depth2d.gather_compare with offset ----
fragment float4 fs_depth_gather_cmp_off_w12(VOut in [[stage_in]],
                                            depth2d<float> dp [[texture(0)]],
                                            sampler cs [[sampler(0)]]) {
    float4 g = dp.gather_compare(cs, in.uv, 0.5f, int2(1, -1));
    return float4(saturate(g.x), saturate(g.y), saturate((g.z + g.w) * 0.5f), 1.0f);
}

// ---- 369/370/371: Packed / normalized vertex formats ----
struct VtxPackedNormW12 {
    float2 pos [[attribute(0)]];
    float4 c0  [[attribute(1)]];
    float4 c1  [[attribute(2)]];
};
vertex VOut vs_vtx_norm_w12(VtxPackedNormW12 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate(in.c0.rgb * 0.5f + in.c1.rgb * 0.5f + 0.25f), 1.0f);
    return o;
}

// ---- 379: simd_ballot, simd_all, simd_any ----
kernel void cs_simd_ballot_w12(device uint *out_u [[buffer(0)]],
                               uint tid [[thread_position_in_grid]],
                               uint lane [[thread_index_in_simdgroup]]) {
    bool is_even = ((lane & 1u) == 0u);
    bool is_low  = ((lane & 3u) < 2u);
    simd_vote v_even = simd_ballot(is_even);
    simd_vote v_low  = simd_ballot(is_low);
    uint m_even = uint(simd_vote::vote_t(v_even)) & 0xFu;
    uint m_low  = uint(simd_vote::vote_t(v_low)) & 0xFu;
    uint a_all  = simd_all(tid < 100u) ? 1u : 0u;
    uint a_any  = simd_any(is_even) ? 1u : 0u;
    out_u[tid] = m_even | (m_low << 4) | (a_all << 8) | (a_any << 9);
}

// ---- 380: simd_min / simd_max on float, int, uint (width-invariant over 4-lane groups) ----
kernel void cs_simd_minmax_w12(device uint *out_u [[buffer(0)]],
                               uint tid [[thread_position_in_grid]],
                               uint lane [[thread_index_in_simdgroup]]) {
    uint l4 = lane & 3u;
    float fv = float(l4) * 1.5f - 2.0f; // -2.0, -0.5, 1.0, 2.5
    int   iv = int(l4) * 3 - 5;         // -5, -2, 1, 4
    uint  uv = l4 * 7u + 10u;           // 10, 17, 24, 31
    float fmn = simd_min(fv);
    float fmx = simd_max(fv);
    int   imn = simd_min(iv);
    int   imx = simd_max(iv);
    uint  umn = simd_min(uv);
    uint  umx = simd_max(uv);
    out_u[tid] = uint(int(round(fmn * 2.0f)) + 10)
               | (uint(int(round(fmx * 2.0f)) + 10) << 6)
               | (uint(imn + 20) << 12)
               | (uint(imx + 20) << 18)
               | ((umn + umx) << 24);
}

// ---- 381: Lock-free device atomic CAS loop (float atomic add) ----
kernel void cs_atomic_cas_f32_w12(device atomic_uint *acc [[buffer(0)]],
                                  device uint *out_u [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    float add_val = float(tid + 1u) * 0.5f;
    uint expected = atomic_load_explicit(acc, memory_order_relaxed);
    for (int iter = 0; iter < 256; ++iter) {
        float cur = as_type<float>(expected);
        uint desired = as_type<uint>(cur + add_val);
        if (atomic_compare_exchange_weak_explicit(acc, &expected, desired, memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
    }
    threadgroup_barrier(mem_flags::mem_device);
    if (tid == 0u) {
        float tot = as_type<float>(atomic_load_explicit(acc, memory_order_relaxed));
        out_u[0] = uint(round(tot * 10.0f));
    }
}

// ---- 382: threadgroup atomic CAS + fetch_and/or/xor ----
kernel void cs_atomic_tg_cas_bit_w12(device uint *out_u [[buffer(0)]],
                                     uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint tg_cas;
    threadgroup atomic_uint tg_or;
    threadgroup atomic_uint tg_and;
    threadgroup atomic_uint tg_xor;
    if (lid == 0u) {
        atomic_store_explicit(&tg_cas, 0u, memory_order_relaxed);
        atomic_store_explicit(&tg_or,  0u, memory_order_relaxed);
        atomic_store_explicit(&tg_and, 0xFFFFFFFFu, memory_order_relaxed);
        atomic_store_explicit(&tg_xor, 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint exp_v = atomic_load_explicit(&tg_cas, memory_order_relaxed);
    for (int it = 0; it < 128; ++it) {
        if (atomic_compare_exchange_weak_explicit(&tg_cas, &exp_v, exp_v + (lid + 1u), memory_order_relaxed, memory_order_relaxed)) break;
    }
    atomic_fetch_or_explicit(&tg_or, 1u << (lid & 15u), memory_order_relaxed);
    atomic_fetch_and_explicit(&tg_and, ~(1u << ((lid & 7u) * 2u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&tg_xor, (lid + 1u) * 3u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        out_u[0] = atomic_load_explicit(&tg_cas, memory_order_relaxed);
        out_u[1] = atomic_load_explicit(&tg_or,  memory_order_relaxed);
        out_u[2] = atomic_load_explicit(&tg_and, memory_order_relaxed);
        out_u[3] = atomic_load_explicit(&tg_xor, memory_order_relaxed);
    }
}

// ---- 383: 64-bit ulong/long mul, shl, lshr, ashr, bitops, carry/borrow ----
kernel void cs_int64_mul_shift_w12(device const ulong *in_a [[buffer(0)]],
                                   device const ulong *in_b [[buffer(1)]],
                                   device uint *out_u [[buffer(2)]],
                                   uint tid [[thread_position_in_grid]]) {
    ulong a = in_a[tid];
    ulong b = in_b[tid];
    ulong prod = a * b;
    ulong shl_v = a << (tid & 31u);
    ulong lshr_v = a >> ((tid & 31u) + 1u);
    long  ashr_v = as_type<long>(a) >> ((tid & 15u) + 1u);
    ulong comb = (prod ^ shl_v) + (lshr_v ^ as_type<ulong>(ashr_v)) + (a - b);
    out_u[tid * 2u]     = uint(comb & 0xFFFFFFFFul);
    out_u[tid * 2u + 1] = uint(comb >> 32);
}

// ---- 384: 64-thread parallel tree reduction in threadgroup float[64] ----
kernel void cs_tg_reduce64_w12(device const float *in_f [[buffer(0)]],
                               device uint *out_u [[buffer(1)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    threadgroup float sdata[64];
    sdata[lid] = in_f[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint s = 32u; s > 0u; s >>= 1u) {
        if (lid < s) sdata[lid] += sdata[lid + s];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid == 0u) out_u[0] = uint(round(sdata[0] * 100.0f));
}

// ---- 385: Indirect compute dispatch chain ----
kernel void cs_fill_indirect_w12(device uint *args [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        args[0] = 2u; // threadgroupsPerGrid.x
        args[1] = 2u; // threadgroupsPerGrid.y
        args[2] = 1u; // threadgroupsPerGrid.z
    }
}
kernel void cs_indirect_worker_w12(device uint *out_u [[buffer(0)]],
                                   uint2 gid [[thread_position_in_grid]]) {
    uint idx = gid.y * 8u + gid.x;
    if (idx < 64u) out_u[idx] = gid.x * 13u + gid.y * 29u + 7u;
}

// ---- 386: Unaligned compute buffer offsets (4B, 12B, 20B, 260B) ----
kernel void cs_buf_offset_w12(device const uint *a [[buffer(0)]],
                              device const uint *b [[buffer(1)]],
                              device uint *out_u [[buffer(2)]],
                              uint tid [[thread_position_in_grid]]) {
    out_u[tid] = a[tid] * 3u + b[tid];
}

// ---- 387: 2-pass separable 5-tap Gaussian blur ----
kernel void cs_blur_h_w12(texture2d<float, access::read>  src [[texture(0)]],
                          texture2d<float, access::write> dst [[texture(1)]],
                          uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    const float w[5] = {0.1f, 0.2f, 0.4f, 0.2f, 0.1f};
    float4 acc = float4(0.0f);
    for (int k = -2; k <= 2; ++k) {
        int x = clamp(int(gid.x) + k, 0, 63);
        acc += src.read(uint2(uint(x), gid.y)) * w[k + 2];
    }
    dst.write(float4(saturate(acc.rgb), 1.0f), gid);
}
kernel void cs_blur_v_w12(texture2d<float, access::read>  src [[texture(0)]],
                          texture2d<float, access::write> dst [[texture(1)]],
                          uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    const float w[5] = {0.1f, 0.2f, 0.4f, 0.2f, 0.1f};
    float4 acc = float4(0.0f);
    for (int k = -2; k <= 2; ++k) {
        int y = clamp(int(gid.y) + k, 0, 63);
        acc += src.read(uint2(gid.x, uint(y))) * w[k + 2];
    }
    dst.write(float4(saturate(acc.rgb), 1.0f), gid);
}

// ---- 388: E2E 2-Pass Deferred G-Buffer + Blinn-Phong Lighting ----
struct GBufferOutW12 {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
};
fragment GBufferOutW12 fs_gbuffer_w12(VOut in [[stage_in]]) {
    GBufferOutW12 o;
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    float3 n = (r2 < 0.85f) ? normalize(float3(p.x, p.y, sqrt(max(0.85f - r2, 0.001f))))
                            : float3(0.0f, 0.0f, 1.0f);
    float3 alb = (r2 < 0.85f) ? float3(0.85f, 0.35f, 0.2f)
                              : float3(0.2f + 0.3f * in.uv.x, 0.3f + 0.3f * in.uv.y, 0.55f);
    o.albedo = float4(alb, (r2 < 0.85f) ? 1.0f : 0.25f);
    o.normal = float4(n * 0.5f + 0.5f, 1.0f);
    return o;
}
fragment float4 fs_deferred_light_w12(VOut in [[stage_in]],
                                      texture2d<float> gAlb [[texture(0)]],
                                      texture2d<float> gNrm [[texture(1)]],
                                      depth2d<float>   gDep [[texture(2)]],
                                      sampler s [[sampler(0)]]) {
    float4 alb = gAlb.sample(s, in.uv);
    float3 n = normalize(gNrm.sample(s, in.uv).rgb * 2.0f - 1.0f);
    float  d = gDep.sample(s, in.uv);
    float3 L = normalize(float3(0.6f, 0.7f, 0.8f));
    float3 V = float3(0.0f, 0.0f, 1.0f);
    float3 H = normalize(L + V);
    float diff = max(dot(n, L), 0.0f);
    float spec = pow(max(dot(n, H), 0.0f), 16.0f) * alb.a;
    float3 col = alb.rgb * (0.18f + 0.72f * diff) + float3(0.8f) * spec + float3(0.0f, 0.0f, (1.0f - d) * 0.15f);
    return float4(saturate(col), 1.0f);
}


// ============================================================================
// Wave 13 Shaders (Tests 389..428)
// ============================================================================

// ---- 389: packed_short3 (6B) & packed_char3 (3B) SSBO reads ----
fragment float4 fs_packed_i16_i8_ssbo_w13(VOut in [[stage_in]],
                                          device const packed_short3 *s3 [[buffer(0)]],
                                          device const packed_char3  *c3 [[buffer(1)]]) {
    uint ix = min(uint(in.uv.x * 8.0f), 7u);
    uint iy = min(uint(in.uv.y * 8.0f), 7u);
    int3 a = int3(s3[ix]);
    int3 b = int3(c3[iy]);
    float3 fa = (float3(a) / 1000.0f) * 0.5f + 0.5f;
    float3 fb = (float3(b) / 100.0f) * 0.5f + 0.5f;
    return float4(saturate(fa * 0.5f + fb * 0.5f), 1.0f);
}

// ---- 390: Fragment SSBO store + subsequent read ----
fragment float4 fs_store_ssbo_w13(VOut in [[stage_in]],
                                  device float4 *out_buf [[buffer(0)]]) {
    uint x = min(uint(in.uv.x * 8.0f), 7u);
    uint y = min(uint(in.uv.y * 8.0f), 7u);
    float4 c = float4(float(x) / 7.0f, float(y) / 7.0f, float(x ^ y) / 7.0f, 1.0f);
    out_buf[y * 8u + x] = c;
    return c;
}
fragment float4 fs_read_ssbo_grid_w13(VOut in [[stage_in]],
                                      device const float4 *in_buf [[buffer(0)]]) {
    uint x = min(uint(in.uv.x * 8.0f), 7u);
    uint y = min(uint(in.uv.y * 8.0f), 7u);
    return float4(saturate(in_buf[y * 8u + x].rgb), 1.0f);
}

// ---- 391: Fragment atomic_fetch_add on device counter ----
fragment float4 fs_frag_atomic_w13(VOut in [[stage_in]],
                                   device atomic_uint *cnt [[buffer(0)]]) {
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) {
        atomic_fetch_add_explicit(cnt, 1u, memory_order_relaxed);
    }
    return float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
}

// ---- 392: dfdx, dfdy, fwidth on float2/float3/float4 ----
fragment float4 fs_deriv_vec_w13(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x * in.uv.x, in.uv.y * in.uv.y, in.uv.x * in.uv.y, (in.uv.x + in.uv.y) * 0.5f);
    float4 dx = dfdx(v);
    float4 dy = dfdy(v);
    float4 fw = fwidth(v);
    float3 col = abs(dx.xyz) * 20.0f + abs(dy.yzx) * 20.0f + fw.zxy * 10.0f;
    return float4(saturate(col), 1.0f);
}

// ---- 393: Vector powr, rsqrt, exp2, log2, fma, fract, trunc, rint ----
fragment float4 fs_vec_math_all_w13(VOut in [[stage_in]]) {
    float3 u = float3(in.uv.x * 0.8f + 0.2f, in.uv.y * 0.8f + 0.2f, (in.uv.x + in.uv.y) * 0.4f + 0.2f);
    float3 p = powr(u, float3(1.5f, 2.0f, 0.7f));
    float3 rs = rsqrt(u + 0.5f) * 0.5f;
    float3 el = log2(exp2(u) + 1.0f) * 0.5f;
    float3 fr = fract(u * 3.5f);
    float3 c = fma(p, float3(0.35f), rs * 0.25f + el * 0.25f + fr * 0.15f);
    return float4(saturate(c), 1.0f);
}

// ---- 394: Vector select on float4, int4, uint4, half4 ----
fragment float4 fs_select_vec_all_w13(VOut in [[stage_in]]) {
    float4 a = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 1.0f - in.uv.y);
    float4 b = float4(0.5f, 0.5f, 0.5f, 0.5f);
    float4 fs = select(a, b, a > b);
    int4 ia = int4(int(in.uv.x * 100.0f) - 50, int(in.uv.y * 100.0f) - 50, 10, -20);
    int4 ib = int4(0, 0, 15, -10);
    int4 isel = select(ia, ib, ia < ib);
    half4 ha = half4(half(in.uv.x), half(in.uv.y), 0.3h, 0.7h);
    half4 hb = half4(0.4h, 0.6h, 0.5h, 0.5h);
    half4 hsel = select(ha, hb, ha <= hb);
    float r = saturate((fs.x + float(hsel.x)) * 0.5f);
    float g = saturate(float(isel.x + isel.y + 100) / 200.0f);
    float bl = saturate((fs.z + float(hsel.z)) * 0.5f);
    return float4(r, g, bl, 1.0f);
}

// ---- 395: as_type bitcasts across float/uint/int2/ushort2/uchar4 ----
fragment float4 fs_as_type_all_w13(VOut in [[stage_in]]) {
    float x = in.uv.x * 0.75f + 0.125f;
    uint ux = as_type<uint>(x);
    float negx = as_type<float>(ux ^ 0x80000000u);
    ushort2 us = as_type<ushort2>(x);
    uint pack_u = (uint(in.uv.x * 255.0f) & 0xFFu)
                | ((uint(in.uv.y * 255.0f) & 0xFFu) << 8)
                | (128u << 16) | (255u << 24);
    uchar4 uc = as_type<uchar4>(pack_u);
    float r = saturate(-negx);
    float g = saturate(float(us.y & 0xFFu) / 255.0f);
    float b = saturate((float(uc.x) + float(uc.y)) / 510.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 396: Constant global 2D int LUT & uint2 LUT ----
constant int kIntLut2D_W13[4][4] = {
    { 10, 40, 70, 100 },
    { 30, 80, 120, 160 },
    { 50, 110, 170, 220 },
    { 90, 150, 200, 250 },
};
constant uint2 kU2Lut_W13[4] = {
    uint2(40u, 200u), uint2(100u, 150u), uint2(180u, 90u), uint2(240u, 30u)
};
fragment float4 fs_const_lut_i32_w13(VOut in [[stage_in]]) {
    uint ix = min(uint(in.uv.x * 4.0f), 3u);
    uint iy = min(uint(in.uv.y * 4.0f), 3u);
    int v = kIntLut2D_W13[iy][ix];
    uint2 u = kU2Lut_W13[(ix + iy) & 3u];
    return float4(saturate(float(v) / 255.0f), saturate(float(u.x) / 255.0f), saturate(float(u.y) / 255.0f), 1.0f);
}

// ---- 397: Passing texture2d & sampler to noinline helper ----
__attribute__((noinline)) static float4 sample_helper_w13(texture2d<float> t, sampler s, float2 uv, float bias_v) {
    float4 a = t.sample(s, uv);
    float4 b = t.sample(s, float2(1.0f - uv.x, uv.y));
    return mix(a, b, bias_v);
}
fragment float4 fs_helper_tex_w13(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 c = sample_helper_w13(t, s, in.uv, 0.35f);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 398: Passing device pointer to noinline helper ----
__attribute__((noinline)) static float3 ptr_helper_w13(device const float4 *buf, uint idx) {
    float4 a = buf[idx];
    float4 b = buf[(idx + 1u) & 7u];
    return saturate((a.rgb + b.rgb) * 0.5f);
}
fragment float4 fs_helper_ptr_w13(VOut in [[stage_in]], device const float4 *buf [[buffer(0)]]) {
    uint ix = min(uint(in.uv.x * 8.0f), 7u);
    return float4(ptr_helper_w13(buf, ix), 1.0f);
}

// ---- 399: depth2d.sample_compare with level(0) & offset ----
fragment float4 fs_depth_scmp_off_w13(VOut in [[stage_in]],
                                      depth2d<float> dp [[texture(0)]],
                                      sampler cs [[sampler(0)]]) {
    float a = dp.sample_compare(cs, in.uv, 0.5f, level(0));
    float b = dp.sample_compare(cs, in.uv, 0.5f, int2(1, -1));
    return float4(a, b, 0.3f, 1.0f);
}

// ---- 400: texturecube.sample with gradientcube ----
fragment float4 fs_cube_grad_w13(VOut in [[stage_in]],
                                 texturecube<float> cb [[texture(0)]],
                                 sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x, p.y, 1.0f));
    float g = (in.uv.x < 0.5f) ? 0.02f : 0.45f;
    float4 c = cb.sample(s, dir, gradientcube(float3(g, 0.0f, 0.0f), float3(0.0f, g, 0.0f)));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 401: depth2d_array.sample_compare ----
fragment float4 fs_depth_2da_scmp_w13(VOut in [[stage_in]],
                                      depth2d_array<float> dpa [[texture(0)]],
                                      sampler cs [[sampler(0)]]) {
    uint sl = min(uint(in.uv.y * 3.0f), 2u);
    float v = dpa.sample_compare(cs, in.uv, sl, 0.5f);
    return float4(v, float(sl) * 0.4f, 1.0f - v, 1.0f);
}

// ---- 402: depthcube.sample_compare ----
fragment float4 fs_depth_cube_scmp_w13(VOut in [[stage_in]],
                                       depthcube<float> dpc [[texture(0)]],
                                       sampler cs [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x, p.y, (in.uv.x < 0.5f) ? 1.0f : -1.0f));
    float v = dpc.sample_compare(cs, dir, 0.5f);
    return float4(v, 0.35f, 1.0f - v, 1.0f);
}

// ---- 403: R32Sint & RG32Sint RT write & read ----
fragment int4 fs_write_sint_rt_w13(VOut in [[stage_in]]) {
    int x = int(in.uv.x * 64.0f) - 32;
    int y = int(in.uv.y * 64.0f) - 32;
    return int4(x, y, x - y, 10);
}
fragment float4 fs_read_rg32s_w13(VOut in [[stage_in]],
                                  texture2d<int> tr [[texture(0)]],
                                  texture2d<int> trg [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 64.0f), 63u), min(uint(in.uv.y * 64.0f), 63u));
    int4 a = tr.read(p);
    int4 b = trg.read(p);
    return float4(saturate(float(a.x + 32) / 64.0f), saturate(float(b.y + 32) / 64.0f), saturate(float(b.x + 32) / 64.0f), 1.0f);
}

// ---- 404/405: RGBA16Uint/Sint & RGBA8Uint/Sint RT write & read ----
fragment uint4 fs_write_uint_rt_w13(VOut in [[stage_in]]) {
    uint x = min(uint(in.uv.x * 64.0f), 63u);
    uint y = min(uint(in.uv.y * 64.0f), 63u);
    return uint4(x * 3u, y * 3u, (x + y) * 2u, 200u);
}
fragment float4 fs_read_u_s_pair_w13(VOut in [[stage_in]],
                                     texture2d<uint> tu [[texture(0)]],
                                     texture2d<int>  ts [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 64.0f), 63u), min(uint(in.uv.y * 64.0f), 63u));
    uint4 u = tu.read(p);
    int4  s = ts.read(p);
    return float4(saturate(float(u.x) / 200.0f), saturate(float(s.x + 32) / 64.0f), saturate(float(s.y + 32) / 64.0f), 1.0f);
}

// ---- 406: Texture view format reinterpret (R32Float -> R32Uint) ----
fragment float4 fs_read_r32u_view_w13(VOut in [[stage_in]], texture2d<uint> tu [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint bits = tu.read(p).x;
    float f = as_type<float>(bits);
    return float4(saturate(f), saturate(float((bits >> 23) & 0xFFu) / 255.0f), 0.4f, 1.0f);
}

// ---- 409/410: Integer vertex formats (Int2/Int4/UInt2/UInt4/Short2/Char4) ----
struct IntVtxInW13 {
    float2 pos [[attribute(0)]];
    int4   si  [[attribute(1)]];
    uint4  ui  [[attribute(2)]];
};
vertex VOut vs_int_vtx_w13(IntVtxInW13 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = in.pos * 0.5f + 0.5f;
    float r = saturate(float(in.si.x + 50) / 100.0f);
    float g = saturate(float(in.si.y + 50) / 100.0f);
    float b = saturate(float(in.ui.x + in.ui.y) / 200.0f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 413: Indirect indexed draw args filled by compute ----
kernel void cs_fill_draw_idx_ind_w13(device uint *args [[buffer(0)]],
                                     uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        args[0] = 6u; // indexCount
        args[1] = 2u; // instanceCount
        args[2] = 0u; // indexStart
        args[3] = 0u; // baseVertex
        args[4] = 1u; // baseInstance
    }
}

// ---- 414: 2-MRT blend Min on RT0, Max on RT1 ----
struct Mrt2OutW13 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};
fragment Mrt2OutW13 fs_mrt2_minmax_w13(VOut in [[stage_in]]) {
    Mrt2OutW13 o;
    o.c0 = float4(in.uv.x, 0.8f - in.uv.y * 0.6f, 0.6f, 1.0f);
    o.c1 = float4(in.uv.x, 0.8f - in.uv.y * 0.6f, 0.6f, 1.0f);
    return o;
}

// ---- 419: simd_broadcast (const & first) on float, int, uint, float4 ----
kernel void cs_simd_bcast_all_w13(device uint *out_u [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]],
                                  uint lane [[thread_index_in_simdgroup]]) {
    uint l4 = lane & 3u;
    float fv = float(l4) * 2.5f + 1.0f;
    int   iv = int(l4) * 5 - 7;
    uint  uv = l4 * 11u + 3u;
    float bf = simd_broadcast(fv, ushort(2));
    int   bi = simd_broadcast(iv, ushort(3));
    uint  bu = simd_broadcast_first(uv);
    float4 f4 = float4(fv, fv + 1.0f, fv + 2.0f, fv + 3.0f);
    float4 b4 = simd_broadcast(f4, ushort(1));
    out_u[tid] = uint(int(round(bf * 2.0f)))
               | (uint(bi + 32) << 8)
               | ((bu & 0xFFu) << 16)
               | (uint(int(round(b4.w))) << 24);
}

// ---- 420: quad_broadcast, quad_shuffle_xor, quad_shuffle_up/down, quad_sum ----
kernel void cs_quad_all_w13(device uint *out_u [[buffer(0)]],
                            uint tid [[thread_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]]) {
    uint q = lane & 3u;
    uint v = q * 10u + 5u; // 5, 15, 25, 35
    uint qb = quad_broadcast(v, ushort(2)); // 25
    uint qx = quad_shuffle_xor(v, ushort(1)); // 15, 5, 35, 25
    uint qs = quad_sum(v); // 80
    float fv = float(q) + 1.5f;
    float fqs = quad_sum(fv); // 12.0
    out_u[tid] = (qb & 0xFFu) | ((qx & 0xFFu) << 8) | ((qs & 0xFFu) << 16) | (uint(round(fqs)) << 24);
}

// ---- 421: Device atomic_fetch_min/max on uint & signed int ----
kernel void cs_atomic_minmax_dev_w13(device atomic_uint *u_min [[buffer(0)]],
                                     device atomic_uint *u_max [[buffer(1)]],
                                     device atomic_int  *s_min [[buffer(2)]],
                                     device atomic_int  *s_max [[buffer(3)]],
                                     uint tid [[thread_position_in_grid]]) {
    uint uv = (tid * 37u + 13u) & 255u;
    int  sv = int((tid * 29u + 7u) & 127u) - 64;
    atomic_fetch_min_explicit(u_min, uv, memory_order_relaxed);
    atomic_fetch_max_explicit(u_max, uv, memory_order_relaxed);
    atomic_fetch_min_explicit(s_min, sv, memory_order_relaxed);
    atomic_fetch_max_explicit(s_max, sv, memory_order_relaxed);
}

// ---- 422: Threadgroup atomic min/max/exchange on signed int & uint ----
kernel void cs_atomic_minmax_tg_w13(device uint *out_u [[buffer(0)]],
                                    uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_int  ts_min;
    threadgroup atomic_int  ts_max;
    threadgroup atomic_uint tu_min;
    threadgroup atomic_uint tu_max;
    if (lid == 0u) {
        atomic_store_explicit(&ts_min, 1000, memory_order_relaxed);
        atomic_store_explicit(&ts_max, -1000, memory_order_relaxed);
        atomic_store_explicit(&tu_min, 1000u, memory_order_relaxed);
        atomic_store_explicit(&tu_max, 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    int  sv = int((lid * 19u + 5u) & 63u) - 32;
    uint uv = (lid * 23u + 11u) & 127u;
    atomic_fetch_min_explicit(&ts_min, sv, memory_order_relaxed);
    atomic_fetch_max_explicit(&ts_max, sv, memory_order_relaxed);
    atomic_fetch_min_explicit(&tu_min, uv, memory_order_relaxed);
    atomic_fetch_max_explicit(&tu_max, uv, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        out_u[0] = uint(atomic_load_explicit(&ts_min, memory_order_relaxed) + 100);
        out_u[1] = uint(atomic_load_explicit(&ts_max, memory_order_relaxed) + 100);
        out_u[2] = atomic_load_explicit(&tu_min, memory_order_relaxed);
        out_u[3] = atomic_load_explicit(&tu_max, memory_order_relaxed);
    }
}

// ---- 423: 64-bit long/ulong min, max, clamp, abs, comparisons ----
kernel void cs_int64_minmax_abs_w13(device const long *in_a [[buffer(0)]],
                                    device const long *in_b [[buffer(1)]],
                                    device uint *out_u [[buffer(2)]],
                                    uint tid [[thread_position_in_grid]]) {
    long a = in_a[tid];
    long b = in_b[tid];
    long mn = min(a, b);
    long mx = max(a, b);
    long ab = abs(a);
    ulong umn = min(as_type<ulong>(a), as_type<ulong>(b));
    ulong res = as_type<ulong>(mn) ^ as_type<ulong>(mx) ^ as_type<ulong>(ab) ^ umn;
    out_u[tid * 2u]     = uint(res & 0xFFFFFFFFul);
    out_u[tid * 2u + 1] = uint(res >> 32);
}

// ---- 424: Subword i8/i16 add_sat, sub_sat, hadd, rhadd, abs_diff ----
kernel void cs_subword_sat_w13(device const int *in_a [[buffer(0)]],
                               device const int *in_b [[buffer(1)]],
                               device uint *out_u [[buffer(2)]],
                               uint tid [[thread_position_in_grid]]) {
    short sa = short(in_a[tid]);
    short sb = short(in_b[tid]);
    ushort ua = ushort(in_a[tid] & 0xFFFF);
    ushort ub = ushort(in_b[tid] & 0xFFFF);
    uchar ca = uchar(in_a[tid] & 0xFF);
    uchar cb = uchar(in_b[tid] & 0xFF);
    uint r0 = uint(ushort(addsat(sa, sb)));
    uint r1 = uint(ushort(subsat(sa, sb)));
    uint r2 = uint(hadd(ua, ub));
    uint r3 = uint(rhadd(ca, cb));
    uint r4 = uint(absdiff(ca, cb));
    out_u[tid] = (r0 & 0xFFFFu) ^ ((r1 & 0xFFFFu) << 8) ^ (r2 << 4) ^ (r3 << 16) ^ (r4 << 24);
}

// ---- 425: extract_bits (signed & unsigned) and insert_bits ----
kernel void cs_bitfield_ext_ins_w13(device const uint *in_u [[buffer(0)]],
                                    device uint *out_u [[buffer(1)]],
                                    uint tid [[thread_position_in_grid]]) {
    uint u = in_u[tid];
    int  s = as_type<int>(u);
    uint off = (tid * 3u) & 15u;
    uint cnt = (tid & 7u) + 3u;
    uint eu = extract_bits(u, off, cnt);
    int  es = extract_bits(s, off, cnt);
    uint ins = insert_bits(u, 0xA5A5A5A5u, off, cnt);
    out_u[tid] = eu ^ as_type<uint>(es) ^ ins;
}

// ---- 426: uint4 vector clz, ctz, popcount, reverse_bits ----
kernel void cs_vec_bitops_w13(device const uint4 *in_v [[buffer(0)]],
                              device uint *out_u [[buffer(1)]],
                              uint tid [[thread_position_in_grid]]) {
    uint4 v = in_v[tid];
    uint4 a = clz(v);
    uint4 b = ctz(v);
    uint4 c = popcount(v);
    uint4 d = reverse_bits(v);
    uint4 r = (a + (b << 6u) + (c << 12u)) ^ d;
    out_u[tid] = r.x ^ r.y ^ r.z ^ r.w;
}

// ---- 427: Compute manual MSAA4 resolve via texture2d_ms.read(gid, s) ----
kernel void cs_msaa_read_resolve_w13(texture2d_ms<float> src [[texture(0)]],
                                     texture2d<float, access::write> dst [[texture(1)]],
                                     uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    uint ns = src.get_num_samples();
    float4 acc = float4(0.0f);
    for (uint s = 0u; s < ns; ++s) acc += src.read(gid, s);
    dst.write(float4(saturate((acc / float(ns)).rgb), 1.0f), gid);
}

// ---- 428: E2E Shadow Map + 3x3 PCF ----
fragment float4 fs_shadow_pcf_w13(VOut in [[stage_in]],
                                  depth2d<float> smap [[texture(0)]],
                                  sampler cs [[sampler(0)]]) {
    float2 texel = float2(1.0f / 64.0f);
    float occ = 0.0f;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            occ += smap.sample_compare(cs, in.uv + float2(float(dx), float(dy)) * texel, 0.45f);
        }
    }
    float lit = 0.2f + 0.8f * (occ / 9.0f);
    float3 alb = float3(0.3f + 0.6f * in.uv.x, 0.7f - 0.4f * in.uv.y, 0.4f);
    return float4(saturate(alb * lit), 1.0f);
}


// ============================================================================
// Wave 14 Shaders (Tests 429..468)
// ============================================================================

// ---- 429: Vector rotate, extract_bits, insert_bits in fragment ----
fragment float4 fs_vec_rot_bf_w14(VOut in [[stage_in]]) {
    uint ix = min(uint(in.uv.x * 16.0f), 15u);
    uint iy = min(uint(in.uv.y * 16.0f), 15u);
    uint4 v = uint4(0x12345678u + ix * 0x10101u, 0x9ABCDEF0u ^ (iy * 0x1111u),
                    0x0F0F0F0Fu + ix * 17u, 0xA5A55A5Au + iy * 31u);
    uint4 rot = rotate(v, uint4((ix & 7u) + 1u, (iy & 7u) + 3u, ((ix + iy) & 7u) + 5u, 7u));
    uint4 ext = extract_bits(rot, (ix & 3u) * 4u, 8u);
    uint4 ins = insert_bits(uint4(0x11u, 0x22u, 0x33u, 0x44u), ext, 0u, 8u);
    float3 rgb = float3(ins.xyz & 0xFFu) / 255.0f;
    return float4(saturate(rgb), 1.0f);
}

// ---- 430: half2x2, half3x3, half4x4, half3x2 matrix ops & transpose ----
fragment float4 fs_half_mats_w14(VOut in [[stage_in]]) {
    half2x2 m2 = half2x2(half2(0.8h, 0.2h), half2(-0.3h, 0.9h));
    half2 v2 = transpose(m2) * half2(half(in.uv.x), half(in.uv.y));
    half3x3 m3 = half3x3(half3(0.6h, 0.1h, 0.2h),
                         half3(0.2h, 0.7h, 0.1h),
                         half3(0.1h, 0.2h, 0.8h));
    half3 v3 = m3 * half3(v2.x, v2.y, 0.5h);
    half3x2 m32 = half3x2(half2(0.5h, 0.3h), half2(0.2h, 0.6h), half2(0.3h, 0.1h));
    half2 p2 = m32 * v3;
    half4x4 m4 = half4x4(half4(0.9h, 0.05h, 0.0h, 0.0h),
                         half4(0.05h, 0.85h, 0.05h, 0.0h),
                         half4(0.0h, 0.05h, 0.9h, 0.05h),
                         half4(0.0h, 0.0h, 0.0h, 1.0h));
    half4 r4 = m4 * half4(p2.x, p2.y, v3.z, 1.0h);
    return float4(saturate(float3(r4.xyz)), 1.0f);
}

// ---- 431: max3, min3, median3 on float, float4, int, uint, half ----
fragment float4 fs_minmax_med3_w14(VOut in [[stage_in]]) {
    float a = in.uv.x, b = in.uv.y, c = 0.5f;
    float r = median3(a, b, c) * 0.5f + max3(a, b, c) * 0.25f + min3(a, b, c) * 0.25f;
    float4 v4 = median3(float4(a, b, 1.0f - a, 0.2f),
                        float4(b, 0.5f, a, 0.8f),
                        float4(0.3f, 0.7f, 0.5f, 0.5f));
    int ia = int(a * 200.0f) - 100;
    int ib = int(b * 200.0f) - 100;
    int ic = 15;
    int im = median3(ia, ib, ic) + min3(ia, ib, ic) / 4 + max3(ia, ib, ic) / 4;
    uint ua = uint(a * 200.0f), ub = uint(b * 200.0f), uc = 80u;
    uint um = median3(ua, ub, uc);
    half hm = median3(half(a), half(b), 0.4h);
    float g = saturate((float(im) + 150.0f) / 300.0f) * 0.5f + float(hm) * 0.5f;
    float bl = saturate(float(um) / 200.0f) * 0.5f + (v4.x + v4.y + v4.z) / 6.0f;
    return float4(saturate(r), saturate(g), saturate(bl), 1.0f);
}

// ---- 432: mulhi, mul24, mad24 on signed & unsigned scalar & vector ----
fragment float4 fs_mulhi_24_vec_w14(VOut in [[stage_in]]) {
    uint ix = min(uint(in.uv.x * 16.0f), 15u);
    uint iy = min(uint(in.uv.y * 16.0f), 15u);
    int2 sa = int2(int(ix) * 100000000 - 700000000, int(iy) * 90000000 - 500000000);
    int2 sb = int2(300000000, -400000000);
    int2 shi = mulhi(sa, sb);
    uint2 ua = uint2(ix * 200000000u + 100000000u, iy * 150000000u + 50000000u);
    uint2 ub = uint2(250000000u, 350000000u);
    uint2 uhi = mulhi(ua, ub);
    int2 s24 = mad24(int2(int(ix) - 8, int(iy) - 8), int2(17, -13), int2(100, 120));
    uint2 u24 = mul24(uint2(ix + 1u, iy + 2u), uint2(9u, 7u));
    float r = saturate(float((shi.x + shi.y) & 255) / 255.0f);
    float g = saturate(float((uhi.x ^ uhi.y) & 255u) / 255.0f);
    float b = saturate(float((s24.x + s24.y + int(u24.x + u24.y)) & 255) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 433: short4, ushort4, char4, uchar4 arithmetic & select ----
fragment float4 fs_subword_vec4_w14(VOut in [[stage_in]]) {
    int ix = int(min(uint(in.uv.x * 16.0f), 15u));
    int iy = int(min(uint(in.uv.y * 16.0f), 15u));
    short4 sa = short4(short(ix * 10 - 80), short(iy * 12 - 90), short((ix + iy) * 5 - 70), short(ix - iy));
    short4 sb = short4(15, -20, 30, -10);
    short4 sc = select(sa + sb, sa - sb, sa > sb);
    ushort4 ua = ushort4(ushort(ix * 13), ushort(iy * 11), ushort((ix ^ iy) * 15), 20u);
    ushort4 uc = (ua * ushort4(2u, 3u, 1u, 4u)) >> ushort4(1u, 1u, 0u, 2u);
    char4 ca = char4(char(ix * 7 - 56), char(iy * 6 - 48), char((ix - iy) * 4), 25);
    uchar4 uca = uchar4(uchar(ix * 14), uchar(iy * 14), uchar((ix + iy) * 7), 100);
    float r = saturate((float(sc.x + sc.y) + 200.0f) / 400.0f);
    float g = saturate((float(uc.x + uc.y) + float(ca.x + ca.y) + 128.0f) / 512.0f);
    float b = saturate(float(uca.x + uca.y) / 510.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 434: Unaligned fragment SSBO byte offsets + setFragmentBufferOffset ----
fragment float4 fs_unaligned_buf_w14(VOut in [[stage_in]],
                                     device const float4 *buf [[buffer(0)]]) {
    float4 c0 = buf[0];
    float4 c1 = buf[1];
    return float4(saturate(mix(c0.rgb, c1.rgb, in.uv.x)), 1.0f);
}

// ---- 435: Nested UBO struct with dynamic indexing into float4[], int[], packed_float3[] ----
struct NestedUboW14 {
    float4 colors[4];
    int weights[4];
    packed_float3 tints[4];
};
fragment float4 fs_nested_ubo_dyn_w14(VOut in [[stage_in]],
                                      constant NestedUboW14 &u [[buffer(0)]]) {
    uint ix = min(uint(in.uv.x * 4.0f), 3u);
    uint iy = min(uint(in.uv.y * 4.0f), 3u);
    float4 c = u.colors[ix];
    float w = float(u.weights[iy]) / 100.0f;
    float3 t = float3(u.tints[(ix + iy) & 3u]);
    return float4(saturate(c.rgb * w + t * 0.4f), 1.0f);
}

// ---- 436: noinline helper with thread reference out-params ----
__attribute__((noinline)) static void helper_ref_out_w14(float2 uv, thread float3 &out_rgb, thread int &out_tag) {
    float r = uv.x * 0.8f + 0.1f;
    float g = uv.y * 0.7f + 0.15f;
    float b = (1.0f - uv.x * uv.y) * 0.6f + 0.2f;
    out_rgb = float3(r, g, b);
    out_tag = int(uv.x * 4.0f) + int(uv.y * 4.0f) * 4;
}
fragment float4 fs_helper_ref_out_w14(VOut in [[stage_in]]) {
    float3 rgb = float3(0.0f);
    int tag = 0;
    helper_ref_out_w14(in.uv, rgb, tag);
    float boost = float(tag & 3) * 0.05f;
    return float4(saturate(rgb + float3(boost, -boost * 0.5f, boost * 0.5f)), 1.0f);
}

// ---- 437: Fragment discard with conditional SSBO write ----
fragment float4 fs_discard_ssbo_w14(VOut in [[stage_in]],
                                    device atomic_uint *survive_cnt [[buffer(0)]]) {
    uint bx = uint(in.uv.x * 8.0f);
    uint by = uint(in.uv.y * 8.0f);
    if (((bx + by) & 1u) == 0u) {
        discard_fragment();
    }
    atomic_fetch_add_explicit(survive_cnt, 1u, memory_order_relaxed);
    return float4(in.uv.x, in.uv.y, 0.75f, 1.0f);
}

// ---- 438: Point sprites with [[point_size]] and [[point_coord]] ----
struct PtOutW14 {
    float4 pos [[position]];
    float psize [[point_size]];
    float3 col;
};
vertex PtOutW14 vs_point_sprite_w14(uint vid [[vertex_id]]) {
    const float2 pts[4] = { float2(-0.5f, -0.5f), float2(0.5f, -0.5f),
                            float2(-0.5f,  0.5f), float2(0.5f,  0.5f) };
    const float3 cols[4] = { float3(1.0f, 0.2f, 0.2f), float3(0.2f, 1.0f, 0.2f),
                             float3(0.2f, 0.4f, 1.0f), float3(1.0f, 0.9f, 0.1f) };
    PtOutW14 o;
    o.pos = float4(pts[vid & 3u], 0.0f, 1.0f);
    o.psize = 18.0f;
    o.col = cols[vid & 3u];
    return o;
}
fragment float4 fs_point_sprite_w14(PtOutW14 in [[stage_in]], float2 pc [[point_coord]]) {
    float2 d = pc - float2(0.5f);
    if (dot(d, d) > 0.22f) discard_fragment();
    float shade = saturate(1.0f - length(d) * 1.6f);
    return float4(in.col * (0.4f + 0.6f * shade), 1.0f);
}

// ---- 439: texture2d.gather all 4 components with ConstOffset ----
fragment float4 fs_gather_rgba_off_w14(VOut in [[stage_in]],
                                       texture2d<float> t [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float4 gx = t.gather(s, in.uv, int2(1, 0), component::x);
    float4 gy = t.gather(s, in.uv, int2(0, 1), component::y);
    float4 gz = t.gather(s, in.uv, int2(-1, 0), component::z);
    float4 gw = t.gather(s, in.uv, int2(0, -1), component::w);
    float r = dot(gx, float4(0.25f));
    float g = dot(gy, float4(0.25f));
    float b = dot(gz, float4(0.25f)) * 0.5f + dot(gw, float4(0.25f)) * 0.5f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 440: texture2d_array<uint> compute write + fragment read ----
kernel void cs_write_2da_uint_w14(texture2d_array<uint, access::write> tex [[texture(0)]],
                                  uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u && tid.z < 3u) {
        uint4 v = uint4((tid.x * 16u + tid.z * 40u) & 255u,
                        (tid.y * 16u + tid.z * 60u) & 255u,
                        ((tid.x ^ tid.y) * 15u + tid.z * 30u) & 255u,
                        255u);
        tex.write(v, tid.xy, tid.z);
    }
}
fragment float4 fs_read_2da_uint_w14(VOut in [[stage_in]],
                                     texture2d_array<uint> tex [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    uint4 v = tex.read(p, sl);
    return float4(float3(v.xyz) / 255.0f, 1.0f);
}

// ---- 441: texture3d.sample with gradient3d + ConstOffset ----
fragment float4 fs_3d_grad_off_w14(VOut in [[stage_in]],
                                   texture3d<float> t [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, fract(in.uv.x + in.uv.y));
    float4 c = t.sample(s, uvw, gradient3d(float3(0.02f, 0.0f, 0.0f), float3(0.0f, 0.02f, 0.0f)), int3(1, -1, 0));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 442: texture2d.sample with bias + ConstOffset ----
fragment float4 fs_2d_bias_off_w14(VOut in [[stage_in]],
                                   texture2d<float> t [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    float4 a = t.sample(s, in.uv, bias(1.0f), int2(-1, 1));
    float4 b = t.sample(s, in.uv, bias(0.0f), int2(1, -1));
    return float4(saturate(a.rgb * 0.5f + b.rgb * 0.5f), 1.0f);
}

// ---- 443: texture1d<float> sample + get_width + get_num_mip_levels ----
fragment float4 fs_tex1d_sample_w14(VOut in [[stage_in]],
                                    texture1d<float> t [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, in.uv.x);
    float w_ok = (t.get_width() == 32u) ? 0.25f : 0.0f;
    float m_ok = (t.get_num_mip_levels() >= 1u) ? 0.25f : 0.0f;
    return float4(saturate(c.r), saturate(c.g), saturate(c.b * 0.5f + w_ok + m_ok), 1.0f);
}

// ---- 444: texturecube<float> explicit mip levels 0..3 + get_num_mip_levels ----
fragment float4 fs_cube_mip_lod_w14(VOut in [[stage_in]],
                                    texturecube<float> tc [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x, p.y, 0.6f));
    float lod = floor(in.uv.x * 4.0f);
    float4 c = tc.sample(s, dir, level(lod));
    float m_ok = (tc.get_num_mip_levels() == 4u) ? 0.1f : 0.0f;
    return float4(saturate(c.rgb + float3(0.0f, 0.0f, m_ok)), 1.0f);
}

// ---- 445: RGBA16Float blend + read & tonemap ----
fragment float4 fs_hdr_emit_w14(VOut in [[stage_in]], constant float4 &tint [[buffer(0)]]) {
    return float4(tint.rgb * (0.5f + in.uv.x), tint.a);
}
fragment float4 fs_hdr_tonemap_w14(VOut in [[stage_in]], texture2d<float> hdr [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 64.0f), 63u), min(uint(in.uv.y * 64.0f), 63u));
    float4 v = hdr.read(p);
    float3 tm = v.rgb / (1.0f + v.rgb);
    return float4(saturate(tm), 1.0f);
}

// ---- 446: R16Uint & RG16Sint render targets + fragment read ----
fragment uint fs_write_r16u_w14(VOut in [[stage_in]]) {
    uint ix = uint(in.uv.x * 200.0f);
    uint iy = uint(in.uv.y * 100.0f);
    return (ix + iy * 3u) & 0xFFFFu;
}
fragment int2 fs_write_rg16s_w14(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 200.0f) - 100;
    int iy = int(in.uv.y * 200.0f) - 100;
    return int2(ix * 4, iy * 3);
}
fragment float4 fs_read_r16u_rg16s_w14(VOut in [[stage_in]],
                                       texture2d<uint> tu [[texture(0)]],
                                       texture2d<int> ts [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 64.0f), 63u), min(uint(in.uv.y * 64.0f), 63u));
    uint u = tu.read(p).x;
    int2 s = ts.read(p).xy;
    float r = saturate(float(u) / 500.0f);
    float g = saturate((float(s.x) + 400.0f) / 800.0f);
    float b = saturate((float(s.y) + 300.0f) / 600.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 447 & 448: RG11B10Float & RGB10A2Unorm RT write + sample ----
fragment float4 fs_write_packed_hdr_w14(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.9f + 0.05f, in.uv.y * 0.85f + 0.1f, (1.0f - in.uv.x) * 0.8f + 0.1f, 1.0f);
}
fragment float4 fs_sample_tex2d_w14(VOut in [[stage_in]],
                                    texture2d<float> t [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    return float4(saturate(t.sample(s, in.uv).rgb), 1.0f);
}

// ---- 451: Vertex formats Half2, Half4, UChar4Norm, Short2Norm ----
struct VIn451W14 {
    half2 pos [[attribute(0)]];
    half4 col [[attribute(1)]];
    float4 tint [[attribute(2)]];
    float2 off [[attribute(3)]];
};
vertex VOut vs_fmt_half_norm_w14(VIn451W14 v [[stage_in]]) {
    VOut o;
    o.pos = float4(float2(v.pos), 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float3 off_c = float3(v.off.x * 0.5f + 0.5f, v.off.y * 0.5f + 0.5f, 0.5f);
    o.col = float4(saturate(float3(v.col.rgb) * 0.4f + v.tint.rgb * 0.3f + off_c * 0.3f), 1.0f);
    return o;
}

// ---- 452: Vertex formats UInt1010102Normalized & Int1010102Normalized ----
struct VIn452W14 {
    float2 pos [[attribute(0)]];
    float4 u10 [[attribute(1)]];
    float4 s10 [[attribute(2)]];
};
vertex VOut vs_fmt_1010102_w14(VIn452W14 v [[stage_in]]) {
    VOut o;
    o.pos = float4(v.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(saturate(v.u10.rgb * 0.5f + (v.s10.rgb * 0.5f + 0.5f) * 0.5f), 1.0f);
    return o;
}

// ---- 453: 3 vertex buffers with PerVertex + stepRate=1 + stepRate=2 + baseInstance ----
struct VIn453W14 {
    float2 pos [[attribute(0)]];
    float2 inst_off [[attribute(1)]];
    float4 grp_col [[attribute(2)]];
};
vertex VOut vs_multi_step_w14(VIn453W14 v [[stage_in]]) {
    VOut o;
    o.pos = float4(v.pos * 0.22f + v.inst_off, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(v.grp_col.rgb, 1.0f);
    return o;
}

// ---- 454: Indexed u16 draw with baseVertex > 0, baseInstance > 0, instanceCount=4 ----
struct V454VertW14 {
    float2 pos;
    float2 pad;
    float4 col;
};
vertex VOut vs_idx_base_vi_w14(device const V454VertW14 *verts [[buffer(0)]],
                               device const float4 *inst_offs [[buffer(1)]],
                               uint vid [[vertex_id]],
                               uint iid [[instance_id]]) {
    VOut o;
    float2 off = inst_offs[iid].xy;
    o.pos = float4(verts[vid].pos * 0.22f + off, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(saturate(verts[vid].col.rgb + float3(float(iid) * 0.1f, 0.0f, 0.0f)), 1.0f);
    return o;
}

// ---- 455..458: Simple color passthrough fragment ----
fragment float4 fs_vcol_w14(VOut in [[stage_in]]) {
    return in.col;
}

// ---- 459: simd_prefix_inclusive/exclusive sum & product on float & int ----
kernel void cs_simd_prefix_all_w14(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]],
                                   uint lane [[thread_index_in_simdgroup]]) {
    if (tid < 4u) {
        int iv = int((lane & 3u) + 1u);
        float fv = float((lane & 3u) + 1u) * 0.5f;
        int is_inc = simd_prefix_inclusive_sum(iv);
        int is_exc = simd_prefix_exclusive_sum(iv);
        float fs_inc = simd_prefix_inclusive_sum(fv);
        float fs_exc = simd_prefix_exclusive_sum(fv);
        int ip_inc = simd_prefix_inclusive_product(2);
        int ip_exc = simd_prefix_exclusive_product(2);
        float fp_inc = simd_prefix_inclusive_product(2.0f);
        float fp_exc = simd_prefix_exclusive_product(2.0f);
        out[tid * 8u + 0u] = uint(is_inc);
        out[tid * 8u + 1u] = uint(is_exc);
        out[tid * 8u + 2u] = uint(int(fs_inc * 10.0f + 0.5f));
        out[tid * 8u + 3u] = uint(int(fs_exc * 10.0f + 0.5f));
        out[tid * 8u + 4u] = uint(ip_inc);
        out[tid * 8u + 5u] = uint(ip_exc);
        out[tid * 8u + 6u] = uint(int(fp_inc + 0.5f));
        out[tid * 8u + 7u] = uint(int(fp_exc + 0.5f));
    }
}

// ---- 460: simd_shuffle_rotate_up & simd_shuffle_rotate_down ----
kernel void cs_simd_rot_ud_w14(device uint *out [[buffer(0)]],
                               uint tid [[thread_position_in_grid]],
                               uint lane [[thread_index_in_simdgroup]],
                               uint sz [[threads_per_simdgroup]]) {
    if (tid < 32u) {
        uint uv = lane;
        float fv = float(lane);
        uint ru1 = simd_shuffle_rotate_up(uv, 1u);
        uint rd3 = simd_shuffle_rotate_down(uv, 3u);
        float fu2 = simd_shuffle_rotate_up(fv, 2u);
        float fd5 = simd_shuffle_rotate_down(fv, 5u);
        uint exp_u1 = (lane + sz - (1u % sz)) % sz;
        uint exp_d3 = (lane + 3u) % sz;
        uint exp_u2 = (lane + sz - (2u % sz)) % sz;
        uint exp_d5 = (lane + 5u) % sz;
        out[tid * 4u + 0u] = (ru1 == exp_u1) ? 1u : (1000u + ru1);
        out[tid * 4u + 1u] = (rd3 == exp_d3) ? 1u : (2000u + rd3);
        out[tid * 4u + 2u] = (uint(int(fu2 + 0.5f)) == exp_u2) ? 1u : (3000u + uint(int(fu2 + 0.5f)));
        out[tid * 4u + 3u] = (uint(int(fd5 + 0.5f)) == exp_d5) ? 1u : (4000u + uint(int(fd5 + 0.5f)));
    }
}

// ---- 461: Threadgroup atomic bitwise and/or/xor + exchange + CAS ----
kernel void cs_tg_atomic_bits_w14(device uint *out [[buffer(0)]],
                                  uint tid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint tg_and;
    threadgroup atomic_uint tg_or;
    threadgroup atomic_uint tg_xor;
    threadgroup atomic_uint tg_cas;
    if (tid == 0u) {
        atomic_store_explicit(&tg_and, 0xFFFFFFFFu, memory_order_relaxed);
        atomic_store_explicit(&tg_or,  0u,          memory_order_relaxed);
        atomic_store_explicit(&tg_xor, 0xA5A5A5A5u, memory_order_relaxed);
        atomic_store_explicit(&tg_cas, 0u,          memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (tid < 16u) {
        atomic_fetch_and_explicit(&tg_and, ~(1u << (tid * 2u)), memory_order_relaxed);
        atomic_fetch_or_explicit(&tg_or, 1u << (tid * 2u + 1u), memory_order_relaxed);
        atomic_fetch_xor_explicit(&tg_xor, (tid + 1u) * 0x101u, memory_order_relaxed);
        uint expected = 0u;
        while (!atomic_compare_exchange_weak_explicit(&tg_cas, &expected, expected + (tid + 1u),
                                                      memory_order_relaxed, memory_order_relaxed)) {
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (tid == 0u) {
        out[0] = atomic_load_explicit(&tg_and, memory_order_relaxed);
        out[1] = atomic_load_explicit(&tg_or,  memory_order_relaxed);
        out[2] = atomic_load_explicit(&tg_xor, memory_order_relaxed);
        out[3] = atomic_exchange_explicit(&tg_cas, 999u, memory_order_relaxed);
        out[4] = atomic_load_explicit(&tg_cas, memory_order_relaxed);
    }
}

// ---- 462: 64-bit ulong clz, ctz, popcount, reverse_bits, rotate ----
kernel void cs_int64_bitops_w14(device const ulong *in_u [[buffer(0)]],
                                device uint *out [[buffer(1)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        ulong v = in_u[tid];
        ulong c_lz = clz(v);
        ulong c_tz = ctz(v);
        ulong c_pop = popcount(v);
        ulong rev = reverse_bits(v);
        ulong rot = rotate(v, ulong((tid & 31u) + 5u));
        out[tid * 6u + 0u] = uint(c_lz);
        out[tid * 6u + 1u] = uint(c_tz);
        out[tid * 6u + 2u] = uint(c_pop);
        out[tid * 6u + 3u] = uint(rev & 0xFFFFFFFFul);
        out[tid * 6u + 4u] = uint(rev >> 32);
        out[tid * 6u + 5u] = uint((rot ^ (rot >> 32)) & 0xFFFFFFFFul);
    }
}

// ---- 463: 64-bit signed & unsigned div & rem ----
kernel void cs_int64_divrem_w14(device const long *in_s [[buffer(0)]],
                                device const ulong *in_u [[buffer(1)]],
                                device uint *out [[buffer(2)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        long sa = in_s[tid * 2u + 0u];
        long sb = in_s[tid * 2u + 1u];
        long sq = sa / sb;
        long sr = sa % sb;
        ulong ua = in_u[tid * 2u + 0u];
        ulong ub = in_u[tid * 2u + 1u];
        ulong uq = ua / ub;
        ulong ur = ua % ub;
        out[tid * 8u + 0u] = uint(ulong(sq) & 0xFFFFFFFFul);
        out[tid * 8u + 1u] = uint(ulong(sq) >> 32);
        out[tid * 8u + 2u] = uint(ulong(sr) & 0xFFFFFFFFul);
        out[tid * 8u + 3u] = uint(ulong(sr) >> 32);
        out[tid * 8u + 4u] = uint(uq & 0xFFFFFFFFul);
        out[tid * 8u + 5u] = uint(uq >> 32);
        out[tid * 8u + 6u] = uint(ur & 0xFFFFFFFFul);
        out[tid * 8u + 7u] = uint(ur >> 32);
    }
}

// ---- 464: Vector addsat, subsat, hadd, rhadd, absdiff on int4/uint4/short4/ushort4 ----
kernel void cs_vec_sat_hadd_w14(device const int4 *in_s [[buffer(0)]],
                                device const uint4 *in_u [[buffer(1)]],
                                device uint *out [[buffer(2)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        int4 sa = in_s[tid * 2u + 0u];
        int4 sb = in_s[tid * 2u + 1u];
        uint4 ua = in_u[tid * 2u + 0u];
        uint4 ub = in_u[tid * 2u + 1u];
        int4 s_add = addsat(sa, sb);
        int4 s_sub = subsat(sa, sb);
        int4 s_ha  = hadd(sa, sb);
        int4 s_rha = rhadd(sa, sb);
        uint4 u_add = addsat(ua, ub);
        uint4 u_sub = subsat(ua, ub);
        uint4 u_ha  = hadd(ua, ub);
        uint4 u_ad  = absdiff(sa, sb);
        out[tid * 8u + 0u] = uint(s_add.x ^ s_add.y ^ s_add.z ^ s_add.w);
        out[tid * 8u + 1u] = uint(s_sub.x ^ s_sub.y ^ s_sub.z ^ s_sub.w);
        out[tid * 8u + 2u] = uint(s_ha.x  ^ s_ha.y  ^ s_ha.z  ^ s_ha.w);
        out[tid * 8u + 3u] = uint(s_rha.x ^ s_rha.y ^ s_rha.z ^ s_rha.w);
        out[tid * 8u + 4u] = u_add.x ^ u_add.y ^ u_add.z ^ u_add.w;
        out[tid * 8u + 5u] = u_sub.x ^ u_sub.y ^ u_sub.z ^ u_sub.w;
        out[tid * 8u + 6u] = u_ha.x  ^ u_ha.y  ^ u_ha.z  ^ u_ha.w;
        out[tid * 8u + 7u] = u_ad.x  ^ u_ad.y  ^ u_ad.z  ^ u_ad.w;
    }
}

// ---- 465: Mixed-alignment struct read/modify/write ----
struct MixAlignW14 {
    uchar tag;
    short s;
    half h;
    float3 v;
    uint2 pair;
    ulong big;
};
kernel void cs_mix_align_w14(device MixAlignW14 *arr [[buffer(0)]],
                             device uint *out [[buffer(1)]],
                             uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        MixAlignW14 m = arr[tid];
        uint t_hash = uint(m.tag) + uint(int(m.s) + 1000) * 7u + uint(int(float(m.h) * 16.0f));
        uint v_hash = uint(int((m.v.x + m.v.y + m.v.z) * 100.0f));
        uint p_hash = m.pair.x ^ (m.pair.y * 3u);
        uint b_hash = uint((m.big ^ (m.big >> 32)) & 0xFFFFFFFFul);
        out[tid * 4u + 0u] = t_hash;
        out[tid * 4u + 1u] = v_hash;
        out[tid * 4u + 2u] = p_hash;
        out[tid * 4u + 3u] = b_hash;
    }
}

// ---- 466: 4-dispatch compute barrier chain ----
kernel void cs_chain1_gen_w14(device uint *buf [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    if (tid < 64u) buf[tid] = (tid + 1u) * 3u;
}
kernel void cs_chain2_shift_w14(device const uint *in_b [[buffer(0)]], device uint *out_b [[buffer(1)]], uint tid [[thread_position_in_grid]]) {
    if (tid < 64u) out_b[tid] = in_b[tid] + in_b[(tid + 1u) & 63u];
}
kernel void cs_chain3_scale_w14(device uint *buf [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    if (tid < 64u) buf[tid] = (buf[tid] * 5u) ^ (tid * 17u);
}
kernel void cs_chain4_fold_w14(device const uint *in_b [[buffer(0)]], device uint *out_b [[buffer(1)]], uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) out_b[tid] = in_b[tid] + in_b[tid + 32u];
}

// ---- 467: Compute 3x3 box filter read tex0 -> write tex1 ----
kernel void cs_box3x3_w14(texture2d<float> src [[texture(0)]],
                          texture2d<float, access::write> dst [[texture(1)]],
                          uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 64u && tid.y < 64u) {
        float4 acc = float4(0.0f);
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                uint2 p = uint2(clamp(int(tid.x) + dx, 0, 63), clamp(int(tid.y) + dy, 0, 63));
                acc += src.read(p);
            }
        }
        dst.write(float4((acc / 9.0f).rgb, 1.0f), tid);
    }
}

// ---- 468: E2E 3-pass MRT deferred lighting + compute vignette ----
struct GBufferOutW14 {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
};
fragment GBufferOutW14 fs_gbuf_pbr_w14(VOut in [[stage_in]]) {
    GBufferOutW14 o;
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    float nz = sqrt(max(0.05f, 1.0f - min(r2, 0.95f)));
    float3 n = normalize(float3(p.x, p.y, nz));
    o.albedo = float4(saturate(in.uv.x * 0.8f + 0.15f), saturate(in.uv.y * 0.7f + 0.2f), 0.45f, 1.0f);
    o.normal = float4(n * 0.5f + 0.5f, 1.0f);
    return o;
}
fragment float4 fs_deferred_lit_w14(VOut in [[stage_in]],
                                    texture2d<float> alb [[texture(0)]],
                                    texture2d<float> nrm [[texture(1)]],
                                    sampler s [[sampler(0)]]) {
    float3 a = alb.sample(s, in.uv).rgb;
    float3 n = normalize(nrm.sample(s, in.uv).rgb * 2.0f - 1.0f);
    float3 l = normalize(float3(0.5f, 0.6f, 0.8f));
    float3 h = normalize(l + float3(0.0f, 0.0f, 1.0f));
    float diff = max(dot(n, l), 0.0f);
    float spec = pow(max(dot(n, h), 0.0f), 16.0f) * 0.4f;
    return float4(saturate(a * (0.15f + 0.85f * diff) + float3(spec)), 1.0f);
}
kernel void cs_vignette_w14(texture2d<float> src [[texture(0)]],
                            texture2d<float, access::write> dst [[texture(1)]],
                            uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 64u && tid.y < 64u) {
        float2 uv = (float2(tid) + 0.5f) / 64.0f;
        float2 d = uv - float2(0.5f);
        float vig = saturate(1.0f - dot(d, d) * 1.4f);
        float4 c = src.read(tid);
        dst.write(float4(saturate(c.rgb * vig), 1.0f), tid);
    }
}


// ============================================================================
// Wave 15 Shaders (Tests 469..508)
// ============================================================================

// ---- 469: Vector atan2, fmod, copysign, fma ----
fragment float4 fs_vec_atan2_fmod_w15(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float2 a2 = atan2(float2(p.y, p.x), float2(p.x + 0.01f, p.y - 0.01f));
    float4 fm = fmod(float4(in.uv.x * 5.3f, in.uv.y * 4.7f, (in.uv.x + in.uv.y) * 3.1f, 2.5f),
                     float4(1.2f, 1.3f, 1.1f, 0.9f));
    float4 cs = copysign(float4(0.3f, 0.4f, 0.25f, 0.5f), float4(p.x, -p.y, p.x - p.y * 1.13f + 0.07f, 1.0f));
    float4 res = fma(fm, float4(0.35f), cs * 0.5f + float4(a2.x / 6.283185f + 0.5f, a2.y / 6.283185f + 0.5f, 0.2f, 0.0f));
    return float4(saturate(res.xyz), 1.0f);
}

// ---- 470: Vector ldexp, frexp, modf, sincos ----
fragment float4 fs_vec_frexp_modf_w15(VOut in [[stage_in]]) {
    float2 v = float2(in.uv.x * 6.0f + 0.5f, in.uv.y * 5.0f + 0.25f);
    int2 ex;
    float2 mant = frexp(v, ex);
    float2 re = ldexp(mant, ex);
    float2 ip;
    float2 fp = modf(re, ip);
    float2 c2;
    float2 s2 = sincos(in.uv * 3.14159f, c2);
    float r = saturate(fp.x * 0.5f + (s2.x * 0.5f + 0.5f) * 0.5f);
    float g = saturate(fp.y * 0.5f + (c2.y * 0.5f + 0.5f) * 0.5f);
    float b = saturate((ip.x + ip.y) / 12.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 471: half2/half3/half4 clamp, mix, step, smoothstep, saturate ----
fragment float4 fs_half_interp_w15(VOut in [[stage_in]]) {
    half2 uv = half2(half(in.uv.x), half(in.uv.y));
    half3 a = clamp(half3(uv.x * 1.4h - 0.2h, uv.y * 1.3h - 0.1h, (uv.x + uv.y) * 0.7h), half3(0.1h), half3(0.9h));
    half3 st = step(half3(0.35h, 0.5h, 0.65h), a);
    half3 sm = smoothstep(half3(0.15h), half3(0.85h), a);
    half4 m = mix(half4(st, 1.0h), half4(sm, 1.0h), half4(0.65h));
    return float4(float3(saturate(m.xyz)), 1.0f);
}

// ---- 472: pack/unpack unorm2x16, snorm2x16, unorm4x8, snorm4x8 ----
fragment float4 fs_pack_norm_all_w15(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    uint u16 = pack_float_to_unorm2x16(in.uv);
    float2 du16 = unpack_unorm2x16_to_float(u16);
    uint s16 = pack_float_to_snorm2x16(p);
    float2 ds16 = unpack_snorm2x16_to_float(s16) * 0.5f + 0.5f;
    uint u8 = pack_float_to_unorm4x8(float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 0.5f));
    float4 du8 = unpack_unorm4x8_to_float(u8);
    uint s8 = pack_float_to_snorm4x8(float4(p.x, p.y, -p.x, 0.25f));
    float4 ds8 = unpack_snorm4x8_to_float(s8) * 0.5f + 0.5f;
    float3 rgb = (float3(du16, du8.z) + float3(ds16, ds8.z) + du8.xyz + ds8.xyz) * 0.25f;
    return float4(saturate(rgb), 1.0f);
}

// ---- 473: int2/int4/uint2/uint4 clamp, min, max, abs ----
fragment float4 fs_int_vec_minmax_w15(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 200.0f) - 100;
    int iy = int(in.uv.y * 200.0f) - 100;
    int4 sa = int4(ix, iy, ix - iy, ix + iy);
    int4 sc = clamp(abs(sa), int4(10, 15, 5, 20), int4(90, 85, 95, 120));
    int2 smn = min(sa.xy, int2(-20, 30));
    int2 smx = max(sa.zw, int2(10, -40));
    uint4 ua = uint4(uint(in.uv.x * 200.0f), uint(in.uv.y * 200.0f), 120u, 40u);
    uint4 uc = clamp(ua, uint4(20u), uint4(180u));
    uint2 um = min(uc.xy, uc.zw) + max(uint2(10u, 20u), uc.xy) / 2u;
    float r = saturate(float(sc.x + sc.y) / 180.0f);
    float g = saturate(float(smx.x - smn.x + 150) / 300.0f);
    float b = saturate(float(um.x + um.y) / 400.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 474: switch nested inside for loop with continue & break ----
fragment float4 fs_switch_in_loop_w15(VOut in [[stage_in]]) {
    int seed = int(in.uv.x * 8.0f) + int(in.uv.y * 8.0f) * 3;
    float3 acc = float3(0.0f);
    for (int i = 0; i < 6; ++i) {
        int k = (seed + i) & 3;
        switch (k) {
            case 0:
                acc.x += 0.25f;
                continue;
            case 1:
                acc.y += 0.2f;
                // intentional fallthrough
            case 2:
                acc.z += 0.15f;
                break;
            default:
                acc += float3(0.1f, 0.1f, 0.05f);
                break;
        }
        if (i == 4 && (seed & 1) == 0) break;
    }
    return float4(saturate(acc), 1.0f);
}

// ---- 475: thread local array of structs with dynamic write + readback ----
struct LocalItemW15 {
    float3 col;
    int weight;
};
fragment float4 fs_local_struct_arr_w15(VOut in [[stage_in]]) {
    LocalItemW15 items[4];
    for (int i = 0; i < 4; ++i) {
        items[i].col = float3(float(i) * 0.25f + in.uv.x * 0.2f,
                              float(3 - i) * 0.25f + in.uv.y * 0.2f,
                              0.2f + float(i & 1) * 0.4f);
        items[i].weight = (i + 1) * 20;
    }
    uint idx = min(uint(in.uv.x * 4.0f), 3u);
    uint idx2 = min(uint(in.uv.y * 4.0f), 3u);
    items[idx].col.x += 0.15f;
    float w = float(items[idx2].weight) / 100.0f;
    return float4(saturate(items[idx].col * w), 1.0f);
}

// ---- 476: packed half4 & uchar4/char4 SSBO read in fragment ----
struct PackH4C4W15 {
    half4 h;
    uchar4 u;
    char4 s;
};
fragment float4 fs_ssbo_h4_c4_w15(VOut in [[stage_in]],
                                  device const PackH4C4W15 *arr [[buffer(0)]]) {
    uint idx = min(uint(in.uv.x * 8.0f), 7u);
    PackH4C4W15 p = arr[idx];
    float3 a = float3(p.h.xyz);
    float3 b = float3(p.u.xyz) / 255.0f;
    float3 c = (float3(p.s.xyz) / 127.0f) * 0.5f + 0.5f;
    return float4(saturate(a * 0.4f + b * 0.3f + c * 0.3f), 1.0f);
}

// ---- 477: Mixed [[flat]] int4, uint2, float3 + smooth float2 stage_in ----
struct VOut477W15 {
    float4 pos [[position]];
    float2 uv;
    int4 fi [[flat]];
    uint2 fu [[flat]];
    float3 fc [[flat]];
};
vertex VOut477W15 vs_flat_mix_w15(uint vid [[vertex_id]]) {
    const float2 pos[6] = { {-1,-1}, {1,-1}, {1,1}, {-1,-1}, {1,1}, {-1,1} };
    const float2 uv[6]  = { {0,0}, {1,0}, {1,1}, {0,0}, {1,1}, {0,1} };
    VOut477W15 o;
    o.pos = float4(pos[vid], 0.0f, 1.0f);
    o.uv = uv[vid];
    o.fi = int4(-40, 80, -20, 60);
    o.fu = uint2(120u, 200u);
    o.fc = float3(0.25f, 0.5f, 0.75f);
    return o;
}
fragment float4 fs_flat_mix_w15(VOut477W15 in [[stage_in]]) {
    float r = saturate((float(in.fi.x + in.fi.y) + 50.0f) / 200.0f + in.uv.x * 0.3f);
    float g = saturate(float(in.fu.x) / 255.0f * 0.5f + in.fc.y * 0.5f);
    float b = saturate(float(in.fu.y) / 255.0f * 0.4f + in.fc.z * 0.4f + in.uv.y * 0.2f);
    return float4(r, g, b, 1.0f);
}

// ---- 478: Fragment [[depth(any)]] write with LessEqual depth test ----
struct FragDepthOutW15 {
    float4 col [[color(0)]];
    float depth [[depth(any)]];
};
fragment FragDepthOutW15 fs_write_depth_w15(VOut in [[stage_in]]) {
    FragDepthOutW15 o;
    o.col = float4(in.uv.x, 1.0f - in.uv.y, 0.8f, 1.0f);
    o.depth = in.uv.x; // left half < 0.5 beats base z=0.5, right half > 0.5 loses
    return o;
}

// ---- 479: texture2d_array<int> compute write + fragment read ----
kernel void cs_write_2da_sint_w15(texture2d_array<int, access::write> tex [[texture(0)]],
                                  uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u && tid.z < 3u) {
        int4 v = int4(int(tid.x) * 12 - 100 + int(tid.z) * 10,
                      int(tid.y) * 12 - 100 - int(tid.z) * 10,
                      (int(tid.x) - int(tid.y)) * 7,
                      120);
        tex.write(v, tid.xy, tid.z);
    }
}
fragment float4 fs_read_2da_sint_w15(VOut in [[stage_in]],
                                     texture2d_array<int> tex [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    int4 v = tex.read(p, sl);
    return float4(saturate((float3(v.xyz) + 128.0f) / 255.0f), 1.0f);
}

// ---- 480: texture3d<uint> compute write + fragment read ----
kernel void cs_write_3d_uint_w15(texture3d<uint, access::write> tex [[texture(0)]],
                                 uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 8u && tid.y < 8u && tid.z < 8u) {
        uint4 v = uint4(tid.x * 32u, tid.y * 32u, tid.z * 32u, 255u);
        tex.write(v, tid);
    }
}
fragment float4 fs_read_3d_uint_w15(VOut in [[stage_in]],
                                    texture3d<uint> tex [[texture(0)]]) {
    uint3 p = uint3(min(uint(in.uv.x * 8.0f), 7u),
                    min(uint(in.uv.y * 8.0f), 7u),
                    min(uint((in.uv.x + in.uv.y) * 4.0f), 7u));
    uint4 v = tex.read(p);
    return float4(float3(v.xyz) / 255.0f, 1.0f);
}

// ---- 481: texture1d_array<float> sample + get_array_size ----
fragment float4 fs_sample_1da_w15(VOut in [[stage_in]],
                                  texture1d_array<float> t [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.y * 4.0f), 3u);
    float4 c = t.sample(s, in.uv.x, sl);
    float a_ok = (t.get_array_size() == 4u) ? 0.15f : 0.0f;
    return float4(saturate(c.rgb + float3(0.0f, 0.0f, a_ok)), 1.0f);
}

// ---- 482: depth2d.gather_compare with ConstOffset & varying ref ----
fragment float4 fs_gather_cmp_off_w15(VOut in [[stage_in]],
                                      depth2d<float> dp [[texture(0)]],
                                      sampler cs [[sampler(0)]]) {
    float4 g0 = dp.gather_compare(cs, in.uv, in.uv.x, int2(1, -1));
    float4 g1 = dp.gather_compare(cs, in.uv, 0.5f, int2(-1, 1));
    return float4(dot(g0, float4(0.25f)), dot(g1, float4(0.25f)), 0.35f, 1.0f);
}

// ---- 483: texturecube<float> sample with bias + explicit level ----
fragment float4 fs_cube_bias_lvl_w15(VOut in [[stage_in]],
                                     texturecube<float> tc [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 d = normalize(float3(p.x, p.y, (in.uv.x < 0.5f) ? 0.7f : -0.7f));
    float4 a = tc.sample(s, d, bias(1.0f));
    float4 b = tc.sample(s, d, level(2.0f));
    return float4(saturate(a.rgb * 0.5f + b.rgb * 0.5f), 1.0f);
}

// ---- 484: RG16Float & R32Float RT write + sample ----
fragment float2 fs_write_rg16f_w15(VOut in [[stage_in]]) {
    return float2(in.uv.x * 1.5f, in.uv.y * 1.2f);
}
fragment float fs_write_r32f_w15(VOut in [[stage_in]]) {
    return (in.uv.x + in.uv.y) * 0.75f;
}
fragment float4 fs_sample_rg16f_r32f_w15(VOut in [[stage_in]],
                                         texture2d<float> trg [[texture(0)]],
                                         texture2d<float> tr  [[texture(1)]],
                                         sampler s [[sampler(0)]]) {
    float2 rg = trg.sample(s, in.uv).xy;
    float  r  = tr.sample(s, in.uv).x;
    return float4(saturate(rg.x / 1.5f), saturate(rg.y / 1.2f), saturate(r / 1.5f), 1.0f);
}

// ---- 485: RGBA8Snorm sample + read ----
fragment float4 fs_snorm_sample_read_w15(VOut in [[stage_in]],
                                         texture2d<float> t [[texture(0)]],
                                         sampler s [[sampler(0)]]) {
    float4 sa = t.sample(s, in.uv) * 0.5f + 0.5f;
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    float4 rd = t.read(p) * 0.5f + 0.5f;
    return float4(saturate(sa.rgb * 0.5f + rd.rgb * 0.5f), 1.0f);
}

// ---- 488: Address modes MirrorRepeat, Repeat, ClampToEdge, ClampToZero ----
fragment float4 fs_addr_quad_w15(VOut in [[stage_in]],
                                 texture2d<float> t [[texture(0)]],
                                 sampler s0 [[sampler(0)]],
                                 sampler s1 [[sampler(1)]],
                                 sampler s2 [[sampler(2)]],
                                 sampler s3 [[sampler(3)]]) {
    float2 q = fract(in.uv * 2.0f) * 3.0f - 1.0f; // [-1, 2]
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return float4(t.sample(s0, q).rgb, 1.0f);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return float4(t.sample(s1, q).rgb, 1.0f);
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) return float4(t.sample(s2, q).rgb, 1.0f);
    return float4(t.sample(s3, q).rgb, 1.0f);
}

// ---- 491: Vertex formats Short4, UShort4, Short4Norm, UShort4Norm ----
struct VIn491W15 {
    float2 pos [[attribute(0)]];
    short4 s4 [[attribute(1)]];
    ushort4 u4 [[attribute(2)]];
    float4 sn4 [[attribute(3)]];
    float4 un4 [[attribute(4)]];
};
vertex VOut vs_fmt_short4_w15(VIn491W15 v [[stage_in]]) {
    VOut o;
    o.pos = float4(v.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float3 a = (float3(v.s4.xyz) + 100.0f) / 200.0f;
    float3 b = float3(v.u4.xyz) / 200.0f;
    float3 c = v.sn4.xyz * 0.5f + 0.5f;
    float3 d = v.un4.xyz;
    o.col = float4(saturate((a + b + c + d) * 0.25f), 1.0f);
    return o;
}

// ---- 492: Vertex formats Float, Float2, Float3 tightly packed ----
struct VIn492W15 {
    float2 pos [[attribute(0)]];
    float  r   [[attribute(1)]];
    float3 gb  [[attribute(2)]];
};
vertex VOut vs_fmt_f123_w15(VIn492W15 v [[stage_in]]) {
    VOut o;
    o.pos = float4(v.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(saturate(float3(v.r, v.gb.x, v.gb.y + v.gb.z * 0.2f)), 1.0f);
    return o;
}

// ---- 499: simd_all, simd_any, simd_ballot mixed predicates ----
kernel void cs_simd_vote_mix_w15(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]],
                                 uint lane [[thread_index_in_simdgroup]]) {
    if (tid < 4u) {
        bool p_all = (lane < 4u);
        bool p_any = (lane == 2u);
        bool p_none = (lane > 100u);
        bool p_odd = ((lane & 1u) != 0u);
        simd_vote::vote_t b_odd = uint64_t(simd_ballot(p_odd));
        out[tid * 4u + 0u] = simd_all(p_all) ? 1u : 0u;
        out[tid * 4u + 1u] = (simd_any(p_any) ? 2u : 0u) | (simd_any(p_none) ? 4u : 0u);
        out[tid * 4u + 2u] = simd_all(p_odd) ? 1u : 0u;
        out[tid * 4u + 3u] = uint(b_odd & 0xFu);
    }
}

// ---- 500: simd_min, simd_max, simd_sum on float, int, uint ----
kernel void cs_simd_reduce_all_w15(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]],
                                   uint lane [[thread_index_in_simdgroup]]) {
    if (tid < 4u) {
        int iv = int(lane) * 10 - 15; // -15, -5, 5, 15
        uint uv = lane * 7u + 3u;     // 3, 10, 17, 24
        float fv = float(lane) * 2.5f - 3.0f; // -3.0, -0.5, 2.0, 4.5
        out[tid * 9u + 0u] = uint(simd_min(iv) + 100);
        out[tid * 9u + 1u] = uint(simd_max(iv) + 100);
        out[tid * 9u + 2u] = uint(simd_sum(iv) + 100);
        out[tid * 9u + 3u] = simd_min(uv);
        out[tid * 9u + 4u] = simd_max(uv);
        out[tid * 9u + 5u] = simd_sum(uv);
        out[tid * 9u + 6u] = uint(int(simd_min(fv) * 10.0f) + 100);
        out[tid * 9u + 7u] = uint(int(simd_max(fv) * 10.0f) + 100);
        out[tid * 9u + 8u] = uint(int(simd_sum(fv) * 10.0f) + 100);
    }
}

// ---- 501: Device atomic sub, and, or, xor, exchange ----
kernel void cs_dev_atomic_ops_w15(device atomic_uint *buf [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        atomic_fetch_sub_explicit(&buf[0], tid + 1u, memory_order_relaxed);
        atomic_fetch_and_explicit(&buf[1], ~(1u << (tid * 2u)), memory_order_relaxed);
        atomic_fetch_or_explicit(&buf[2], 1u << (tid * 2u), memory_order_relaxed);
        atomic_fetch_xor_explicit(&buf[3], (tid + 1u) * 0x111u, memory_order_relaxed);
        if (tid == 7u) atomic_exchange_explicit(&buf[4], 0xCAFEBABEu, memory_order_relaxed);
    }
}

// ---- 502: 64-bit bitwise & shifts (0, 1, 31, 32, 33, 63) ----
kernel void cs_int64_bit_shift_w15(device const ulong *in_u [[buffer(0)]],
                                   device uint *out [[buffer(1)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        const uint shs[8] = { 0u, 1u, 15u, 31u, 32u, 33u, 48u, 63u };
        ulong a = in_u[tid * 2u + 0u];
        ulong b = in_u[tid * 2u + 1u];
        ulong bw = (a & b) ^ (~a | b);
        ulong sl = a << shs[tid];
        ulong sr = a >> shs[tid];
        long  sa = long(a) >> shs[tid];
        out[tid * 8u + 0u] = uint(bw & 0xFFFFFFFFul);
        out[tid * 8u + 1u] = uint(bw >> 32);
        out[tid * 8u + 2u] = uint(sl & 0xFFFFFFFFul);
        out[tid * 8u + 3u] = uint(sl >> 32);
        out[tid * 8u + 4u] = uint(sr & 0xFFFFFFFFul);
        out[tid * 8u + 5u] = uint(sr >> 32);
        out[tid * 8u + 6u] = uint(ulong(sa) & 0xFFFFFFFFul);
        out[tid * 8u + 7u] = uint(ulong(sa) >> 32);
    }
}

// ---- 503: 64-bit add, sub, mul, cmp, select across 32-bit boundary ----
kernel void cs_int64_arith_cmp_w15(device const long *in_s [[buffer(0)]],
                                   device uint *out [[buffer(1)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        long a = in_s[tid * 2u + 0u];
        long b = in_s[tid * 2u + 1u];
        long s = a + b;
        long d = a - b;
        long m = a * b;
        uint flags = (a < b ? 1u : 0u) | (a <= b ? 2u : 0u) | (a > b ? 4u : 0u) |
                     (a >= b ? 8u : 0u) | (a == b ? 16u : 0u) | (a != b ? 32u : 0u) |
                     (ulong(a) < ulong(b) ? 64u : 0u);
        long sel = (a < b) ? s : d;
        out[tid * 6u + 0u] = uint(ulong(s) & 0xFFFFFFFFul);
        out[tid * 6u + 1u] = uint(ulong(s) >> 32);
        out[tid * 6u + 2u] = uint(ulong(m) & 0xFFFFFFFFul);
        out[tid * 6u + 3u] = uint(ulong(m) >> 32);
        out[tid * 6u + 4u] = flags;
        out[tid * 6u + 5u] = uint(ulong(sel) & 0xFFFFFFFFul);
    }
}

// ---- 504: int2, int3, uint2, uint3 div, rem, shifts ----
kernel void cs_vec23_div_shift_w15(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        int2 sa = int2(int(tid) * 37 - 250, int(tid) * 53 - 400);
        int2 sb = int2(7, -11);
        int2 sq = sa / sb;
        int2 sr = sa % sb;
        int3 s3 = int3(sa.x, sa.y, int(tid) * 19 - 150) >> int3(1, 2, 3);
        uint3 u3 = uint3(tid * 100u + 7u, tid * 73u + 19u, tid * 41u + 5u) / uint3(9u, 13u, 7u);
        uint2 ur = uint2(tid * 97u + 11u, tid * 61u + 23u) % uint2(17u, 19u);
        out[tid * 6u + 0u] = uint(sq.x ^ sq.y);
        out[tid * 6u + 1u] = uint(sr.x ^ sr.y);
        out[tid * 6u + 2u] = uint(s3.x ^ s3.y ^ s3.z);
        out[tid * 6u + 3u] = u3.x ^ u3.y ^ u3.z;
        out[tid * 6u + 4u] = ur.x;
        out[tid * 6u + 5u] = ur.y;
    }
}

// ---- 505: Vector short4/ushort4/char4/uchar4 addsat, subsat, hadd, rhadd, absdiff ----
kernel void cs_subword_vec_sat_w15(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        short4 sa = short4(short(30000 - int(tid) * 2000), short(-30000 + int(tid) * 1500), short(1000 + int(tid) * 500), -500);
        short4 sb = short4(5000, -6000, 1234, -2000);
        short4 s_add = addsat(sa, sb);
        short4 s_sub = subsat(sa, sb);
        short4 s_ha  = hadd(sa, sb);
        short4 s_rha = rhadd(sa, sb);
        ushort4 u_ad = absdiff(sa, sb);
        uchar4 ua = uchar4(uchar(240u - tid * 10u), uchar(10u + tid * 5u), 200, 50);
        uchar4 ub = uchar4(30, 40, 100, 100);
        uchar4 u_add = addsat(ua, ub);
        uchar4 u_sub = subsat(ua, ub);
        uchar4 u_ha  = hadd(ua, ub);
        out[tid * 8u + 0u] = uint(int(s_add.x) ^ int(s_add.y) ^ int(s_add.z) ^ int(s_add.w));
        out[tid * 8u + 1u] = uint(int(s_sub.x) ^ int(s_sub.y) ^ int(s_sub.z) ^ int(s_sub.w));
        out[tid * 8u + 2u] = uint(int(s_ha.x)  ^ int(s_ha.y)  ^ int(s_ha.z)  ^ int(s_ha.w));
        out[tid * 8u + 3u] = uint(int(s_rha.x) ^ int(s_rha.y) ^ int(s_rha.z) ^ int(s_rha.w));
        out[tid * 8u + 4u] = uint(u_ad.x) ^ uint(u_ad.y) ^ uint(u_ad.z) ^ uint(u_ad.w);
        out[tid * 8u + 5u] = uint(u_add.x) | (uint(u_add.y) << 8) | (uint(u_add.z) << 16) | (uint(u_add.w) << 24);
        out[tid * 8u + 6u] = uint(u_sub.x) | (uint(u_sub.y) << 8) | (uint(u_sub.z) << 16) | (uint(u_sub.w) << 24);
        out[tid * 8u + 7u] = uint(u_ha.x)  | (uint(u_ha.y) << 8)  | (uint(u_ha.z) << 16)  | (uint(u_ha.w) << 24);
    }
}

// ---- 506: 2D threadgroup shared tile[10][10] halo blur ----
kernel void cs_tg_2d_blur_w15(texture2d<float> src [[texture(0)]],
                              texture2d<float, access::write> dst [[texture(1)]],
                              uint2 gid [[thread_position_in_grid]],
                              uint2 lid [[thread_position_in_threadgroup]],
                              uint2 tgid [[threadgroup_position_in_grid]]) {
    threadgroup float4 tile[10][10];
    int2 base = int2(tgid * 8u) - int2(1, 1);
    uint flat = lid.y * 8u + lid.x;
    for (uint idx = flat; idx < 100u; idx += 64u) {
        uint ty = idx / 10u;
        uint tx = idx % 10u;
        uint2 sp = uint2(clamp(base.x + int(tx), 0, 63), clamp(base.y + int(ty), 0, 63));
        tile[ty][tx] = src.read(sp);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (gid.x < 64u && gid.y < 64u) {
        float4 acc = tile[lid.y + 1u][lid.x + 1u] * 4.0f
                   + tile[lid.y][lid.x + 1u] + tile[lid.y + 2u][lid.x + 1u]
                   + tile[lid.y + 1u][lid.x] + tile[lid.y + 1u][lid.x + 2u];
        dst.write(float4((acc / 8.0f).rgb, 1.0f), gid);
    }
}

// ---- 507: Compute indirect dispatch args written by compute ----
kernel void cs_gen_ind_args_w15(device uint *args [[buffer(0)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        args[0] = 4u; // threadgroupsPerGrid.x
        args[1] = 1u;
        args[2] = 1u;
    }
}
kernel void cs_ind_worker_w15(device uint *out [[buffer(0)]],
                              uint tid [[thread_position_in_grid]]) {
    out[tid] = (tid + 1u) * 29u ^ 0x5A5Au;
}

// ---- 508: E2E compute-generated quads -> alpha-blended render -> compute gamma ----
struct QuadVertW15 {
    float4 pos;
    float4 col;
};
kernel void cs_gen_quads_w15(device QuadVertW15 *verts [[buffer(0)]],
                             uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        uint gx = tid & 3u;
        uint gy = tid >> 2u;
        float x0 = -0.875f + float(gx) * 0.4375f;
        float y0 = -0.875f + float(gy) * 0.4375f;
        float x1 = x0 + 0.375f;
        float y1 = y0 + 0.375f;
        float4 c = float4(float(gx + 1u) * 0.22f, float(gy + 1u) * 0.22f, 0.7f - float(gx) * 0.15f, 0.75f);
        uint b = tid * 6u;
        verts[b+0] = { float4(x0, y0, 0, 1), c };
        verts[b+1] = { float4(x1, y0, 0, 1), c };
        verts[b+2] = { float4(x1, y1, 0, 1), c };
        verts[b+3] = { float4(x0, y0, 0, 1), c };
        verts[b+4] = { float4(x1, y1, 0, 1), c };
        verts[b+5] = { float4(x0, y1, 0, 1), c };
    }
}
kernel void cs_gamma_post_w15(texture2d<float> src [[texture(0)]],
                              texture2d<float, access::write> dst [[texture(1)]],
                              uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 64u && tid.y < 64u) {
        float4 c = src.read(tid);
        float3 g = pow(max(c.rgb, float3(0.0f)), float3(0.8f));
        dst.write(float4(saturate(g), 1.0f), tid);
    }
}

// ============================================================================
// Wave 16 Shaders (Tests 509..548)
// ============================================================================

// ---- 509: Vector trig (sin, cos, tan, asin, acos, atan) ----
fragment float4 fs_vec_trig_all_w16(VOut in [[stage_in]]) {
    float2 a = in.uv * 1.4f - 0.7f;
    float3 b = float3(in.uv.x * 0.8f - 0.4f, in.uv.y * 0.8f - 0.4f, (in.uv.x - in.uv.y) * 0.4f);
    float2 sc = sin(a) * 0.5f + cos(a) * 0.5f;
    float2 tn = clamp(tan(a * 0.6f), float2(-1.0f), float2(1.0f));
    float3 inv = asin(b) * 0.2f + acos(b) * 0.2f + atan(b) * 0.3f;
    return float4(saturate(sc.x * 0.3f + inv.x + 0.3f),
                  saturate(sc.y * 0.3f + inv.y + 0.3f),
                  saturate(tn.x * 0.25f + tn.y * 0.25f + inv.z + 0.3f),
                  1.0f);
}

// ---- 510: Vector hyperbolic (sinh, cosh, tanh, asinh, acosh, atanh) ----
fragment float4 fs_vec_hyperbolic_w16(VOut in [[stage_in]]) {
    float2 p = in.uv * 1.2f - 0.6f;
    float2 s = sinh(p);
    float2 c = cosh(p);
    float2 t = tanh(p);
    float2 as_ = asinh(p);
    float2 ac_ = acosh(float2(1.1f + in.uv.x * 2.0f, 1.1f + in.uv.y * 2.0f));
    float2 at_ = atanh(p * 0.8f);
    return float4(saturate((s.x + t.x + as_.x) * 0.2f + 0.5f),
                  saturate((c.y + ac_.y) * 0.2f),
                  saturate((at_.x + at_.y + t.y) * 0.2f + 0.5f),
                  1.0f);
}

// ---- 511: Vector exp/exp2/log/log2/pow/powr/sqrt/rsqrt ----
fragment float4 fs_vec_exp_log_pow_w16(VOut in [[stage_in]]) {
    float2 v = float2(0.25f + in.uv.x * 1.5f, 0.25f + in.uv.y * 1.5f);
    float2 e = exp(v * 0.5f) * 0.2f + exp2(v * 0.5f) * 0.2f;
    float2 l = log(v) * 0.2f + log2(v) * 0.15f;
    float3 p3 = pow(float3(v.x, v.y, 0.5f * (v.x + v.y)), float3(1.3f, 0.7f, 1.8f));
    float2 pr = powr(v, float2(0.8f, 1.2f));
    float2 sr = sqrt(v) * 0.25f + rsqrt(v) * 0.2f;
    return float4(saturate(e.x + l.x + p3.x * 0.2f),
                  saturate(e.y + l.y + pr.y * 0.2f),
                  saturate(sr.x + sr.y * 0.5f + p3.z * 0.15f),
                  1.0f);
}

// ---- 512: Vector floor/ceil/round/rint/trunc/fract ----
fragment float4 fs_vec_rounding_w16(VOut in [[stage_in]]) {
    // Avoid exact integers and exact .5 midpoints at pixel centers
    float4 x = float4(in.uv.x * 4.3f - 2.13f, in.uv.y * 4.7f - 2.37f,
                      (in.uv.x + in.uv.y) * 2.9f - 2.81f, (in.uv.x - in.uv.y) * 3.1f + 0.17f);
    float4 fl = floor(x);
    float4 cl = ceil(x);
    float4 rd = round(x);
    float4 ri = rint(x);
    float4 tr = trunc(x);
    float4 fr = fract(x);
    float4 acc = (fl + cl + rd + ri + tr) * 0.04f + fr * 0.25f + 0.4f;
    return float4(saturate(acc.rgb), 1.0f);
}

// ---- 513: Half4 arithmetic + transcendentals ----
fragment float4 fs_half_vec_math_w16(VOut in [[stage_in]]) {
    half2 uv = half2(in.uv);
    half4 a = half4(uv.x * 1.5h + 0.2h, uv.y * 1.5h + 0.2h, (uv.x + uv.y) * 0.8h + 0.1h, 0.5h);
    half4 b = half4(0.7h, 1.1h, 0.9h, 1.3h);
    half4 m = fma(a, b, half4(0.1h, -0.05h, 0.15h, 0.0h));
    half4 d = m / (b + half4(0.5h));
    half2 tr = sin(a.xy * 2.0h) * 0.25h + cos(a.xy * 2.0h) * 0.25h;
    half2 el = exp(a.xy * 0.3h) * 0.15h + log(a.xy + half2(0.5h)) * 0.15h;
    half2 sr = sqrt(a.xy) * 0.2h + rsqrt(a.xy + half2(0.2h)) * 0.15h;
    float3 out = float3(d.x + tr.x + el.x, d.y + tr.y + sr.x, d.z + el.y + sr.y);
    return float4(saturate(out), 1.0f);
}

// ---- 514: Non-square matrices float2x3 / float3x2 / float4x3 / float3x4 ----
fragment float4 fs_nonsquare_mat_w16(VOut in [[stage_in]]) {
    float2x3 m23 = float2x3(float3(0.6f, 0.2f, 0.1f), float3(0.1f, 0.7f, 0.3f));
    float3x2 m32 = float3x2(float2(0.8f, 0.1f), float2(0.2f, 0.5f), float2(0.3f, 0.6f));
    float2x2 prod = m32 * m23;
    float2 v2 = prod * in.uv;
    float3x2 t32 = transpose(m23);
    float2 vt = t32 * float3(in.uv.x, in.uv.y, 0.5f);
    float4x3 m43 = float4x3(float3(0.4f, 0.1f, 0.2f), float3(0.1f, 0.5f, 0.1f),
                            float3(0.2f, 0.2f, 0.6f), float3(0.1f, 0.1f, 0.1f));
    float3 v3 = m43 * float4(in.uv.x, in.uv.y, v2.x, 1.0f);
    return float4(saturate(v3 + float3(vt.x, vt.y, v2.y) * 0.35f), 1.0f);
}

// ---- 515: Fragment vector uint4/int4 bit ops ----
fragment float4 fs_frag_vec_bitops_w16(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    uint4 u = uint4(x * 0x10203u + 0xA5u, y * 0x30201u + 0x5Au, (x ^ y) * 0x705u + 1u, (x + y) * 17u + 3u);
    uint4 c = clz(u) + ctz(u) + popcount(u);
    uint4 r = rotate(u, uint4(3u, 7u, 11u, 15u));
    uint4 rv = reverse_bits(u);
    uint4 eb = extract_bits(u, 4u, 8u);
    uint4 ib = insert_bits(u, eb, 3u, 8u);
    uint4 mixv = (c ^ (r >> 24u) ^ (rv >> 24u) ^ (ib & 0xFFu)) & 0xFFu;
    return float4(float3(mixv.xyz) / 255.0f, 1.0f);
}

// ---- 516: Nested loops with break & continue ----
fragment float4 fs_nested_loop_bc_w16(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 8.0f);
    int iy = int(in.uv.y * 8.0f);
    float4 acc = float4(0.0f);
    int total = 0;
    for (int i = 0; i < 6; ++i) {
        if (i == ix % 5) continue;
        for (int j = 0; j < 6; ++j) {
            if (j == 2) continue;
            if (i + j > ix + iy + 3) break;
            acc += float4(float(i + 1) * 0.04f, float(j + 1) * 0.04f, float((i ^ j) & 3) * 0.05f, 0.0f);
            total += 1;
        }
        if (total > 14) break;
    }
    return float4(saturate(acc.rgb), 1.0f);
}

// ---- 517: Constant struct LUT dynamically indexed ----
struct ConstLutEntryW16 {
    float4 color;
    float weight;
    uint tag;
    float2 pad;
};
constant ConstLutEntryW16 kLutW16[8] = {
    { float4(0.9f, 0.1f, 0.1f, 1.0f), 0.8f, 1u, float2(0.1f, 0.2f) },
    { float4(0.1f, 0.9f, 0.2f, 1.0f), 0.7f, 2u, float2(0.2f, 0.3f) },
    { float4(0.2f, 0.2f, 0.9f, 1.0f), 0.9f, 3u, float2(0.3f, 0.1f) },
    { float4(0.9f, 0.8f, 0.1f, 1.0f), 0.6f, 4u, float2(0.1f, 0.4f) },
    { float4(0.8f, 0.1f, 0.8f, 1.0f), 0.85f, 5u, float2(0.4f, 0.2f) },
    { float4(0.1f, 0.8f, 0.9f, 1.0f), 0.75f, 6u, float2(0.2f, 0.1f) },
    { float4(0.6f, 0.5f, 0.4f, 1.0f), 0.95f, 7u, float2(0.3f, 0.3f) },
    { float4(0.3f, 0.7f, 0.5f, 1.0f), 0.65f, 8u, float2(0.1f, 0.1f) },
};
fragment float4 fs_const_struct_lut_w16(VOut in [[stage_in]]) {
    uint idx0 = min(uint(in.uv.x * 8.0f), 7u);
    uint idx1 = min(uint(in.uv.y * 8.0f), 7u);
    ConstLutEntryW16 a = kLutW16[idx0];
    ConstLutEntryW16 b = kLutW16[idx1];
    float3 rgb = a.color.rgb * a.weight * 0.5f + b.color.rgb * b.weight * 0.5f + float3(float(a.tag ^ b.tag) * 0.02f);
    return float4(saturate(rgb), 1.0f);
}

// ---- 518: Point primitive [[point_size]] + [[point_coord]] ----
struct PtOutW16 {
    float4 pos [[position]];
    float psize [[point_size]];
    float3 col;
};
vertex PtOutW16 vs_points_w16(uint vid [[vertex_id]]) {
    uint gx = vid % 4u;
    uint gy = vid / 4u;
    PtOutW16 o;
    o.pos = float4((float(gx) + 0.5f) * 0.5f - 1.0f, (float(gy) + 0.5f) * 0.5f - 1.0f, 0.0f, 1.0f);
    o.psize = 10.0f;
    o.col = float3(float(gx + 1u) * 0.22f, float(gy + 1u) * 0.22f, 0.6f);
    return o;
}
fragment float4 fs_points_w16(PtOutW16 in [[stage_in]], float2 pcoord [[point_coord]]) {
    float2 d = pcoord - float2(0.5f);
    float r = length(d);
    return float4(saturate(in.col * (1.0f - r) + float3(pcoord.x * 0.3f, pcoord.y * 0.3f, 0.1f)), 1.0f);
}

// ---- 519: texture2d_array sample with level(lod) & gradient2d ----
fragment float4 fs_sample_2da_lod_grad_w16(VOut in [[stage_in]],
                                           texture2d_array<float> tex [[texture(0)]],
                                           sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    if (in.uv.y < 0.5f) {
        float lod = (in.uv.y < 0.25f) ? 0.0f : 2.0f;
        return float4(tex.sample(s, in.uv, sl, level(lod)).rgb, 1.0f);
    } else {
        float2 gx = float2(0.12f, 0.0f);
        float2 gy = float2(0.0f, 0.12f);
        return float4(tex.sample(s, in.uv, sl, gradient2d(gx, gy)).rgb, 1.0f);
    }
}

// ---- 520: texture3d sample with level(lod) & bias(b) ----
fragment float4 fs_sample_3d_lod_bias_w16(VOut in [[stage_in]],
                                          texture3d<float> tex [[texture(0)]],
                                          sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, fract(in.uv.x + in.uv.y));
    if (in.uv.x < 0.5f) {
        float lod = (in.uv.y < 0.5f) ? 0.0f : 2.0f;
        return float4(tex.sample(s, uvw, level(lod)).rgb, 1.0f);
    } else {
        return float4(tex.sample(s, uvw, bias(1.0f)).rgb, 1.0f);
    }
}

// ---- 521: RGBA16Sint + RGBA16Uint compute write + fragment read ----
kernel void cs_write_i16_u16_w16(texture2d<int, access::write> ts [[texture(0)]],
                                 texture2d<uint, access::write> tu [[texture(1)]],
                                 uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 32u && tid.y < 32u) {
        int4 sv = int4(int(tid.x) * 800 - 12000, int(tid.y) * 800 - 12000, (int(tid.x) - int(tid.y)) * 500, 10000);
        uint4 uv = uint4(tid.x * 1500u + 1000u, tid.y * 1500u + 2000u, (tid.x + tid.y) * 900u, 60000u);
        ts.write(sv, tid);
        tu.write(uv, tid);
    }
}
fragment float4 fs_read_i16_u16_w16(VOut in [[stage_in]],
                                    texture2d<int> ts [[texture(0)]],
                                    texture2d<uint> tu [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    int4 sv = ts.read(p);
    uint4 uv = tu.read(p);
    float3 cs = (float3(sv.xyz) + 16000.0f) / 32000.0f;
    float3 cu = float3(uv.xyz) / 65535.0f;
    return float4(saturate(cs * 0.5f + cu * 0.5f), 1.0f);
}

// ---- 522 / 523: Sample two float textures (R16Unorm+RG16Unorm or R16Float+RG32Float) ----
fragment float4 fs_write_r16f_w16(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.7f + in.uv.y * 0.3f, 0.0f, 0.0f, 1.0f);
}
fragment float4 fs_write_rg32f_w16(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.8f + 0.1f, in.uv.y * 0.8f + 0.1f, 0.0f, 1.0f);
}
fragment float4 fs_sample_pair_r_rg_w16(VOut in [[stage_in]],
                                        texture2d<float> t0 [[texture(0)]],
                                        texture2d<float> t1 [[texture(1)]],
                                        sampler s [[sampler(0)]]) {
    float r0 = t0.sample(s, in.uv).r;
    float2 rg1 = t1.sample(s, in.uv).rg;
    return float4(saturate(float3(r0, rg1.x, rg1.y)), 1.0f);
}

// ---- 524: Depth32Float sample + read directly ----
struct DepthVertW16 {
    float4 pos [[position]];
};
vertex DepthVertW16 vs_depth_slope_w16(uint vid [[vertex_id]]) {
    float2 p[6] = { float2(-1,-1), float2(1,-1), float2(1,1), float2(-1,-1), float2(1,1), float2(-1,1) };
    float z[6]  = { 0.15f, 0.85f, 0.95f, 0.15f, 0.95f, 0.25f };
    DepthVertW16 o;
    o.pos = float4(p[vid], z[vid], 1.0f);
    return o;
}
fragment float4 fs_read_sample_depth_w16(VOut in [[stage_in]],
                                         depth2d<float> dtex [[texture(0)]],
                                         sampler s [[sampler(0)]]) {
    float ds = dtex.sample(s, in.uv);
    uint2 p = min(uint2(in.uv * 64.0f), uint2(63u));
    float dr = dtex.read(p);
    return float4(saturate(float3(ds, dr, 0.5f * (ds + dr))), 1.0f);
}

// ---- 525: texture2d_array query get_width/get_height/get_num_mip_levels/get_array_size ----
fragment float4 fs_query_2da_w16(VOut in [[stage_in]],
                                 texture2d_array<float> tex [[texture(0)]]) {
    uint w0 = tex.get_width(0);
    uint h0 = tex.get_height(0);
    uint w2 = tex.get_width(2);
    uint mips = tex.get_num_mip_levels();
    uint arr = tex.get_array_size();
    return float4(float(w0) / 64.0f, float(h0 + w2) / 64.0f, float(mips * 10u + arr) / 64.0f, 1.0f);
}

// ---- 526: Sample 3 swizzled texture views in 3 vertical bands ----
fragment float4 fs_sample_3views_w16(VOut in [[stage_in]],
                                     texture2d<float> t0 [[texture(0)]],
                                     texture2d<float> t1 [[texture(1)]],
                                     texture2d<float> t2 [[texture(2)]],
                                     sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.333f) return float4(t0.sample(s, in.uv).rgb, 1.0f);
    if (in.uv.x < 0.666f) return float4(t1.sample(s, in.uv).rgb, 1.0f);
    return float4(t2.sample(s, in.uv).rgb, 1.0f);
}

// ---- 527: ClampToBorderColor (TransparentBlack / OpaqueBlack / OpaqueWhite) ----
fragment float4 fs_border_colors_w16(VOut in [[stage_in]],
                                     texture2d<float> tex [[texture(0)]],
                                     sampler s0 [[sampler(0)]],
                                     sampler s1 [[sampler(1)]],
                                     sampler s2 [[sampler(2)]]) {
    float2 uv = in.uv * 2.0f - 0.5f; // [-0.5, 1.5] so outer ring hits border color
    float4 c;
    if (in.uv.x < 0.333f) c = tex.sample(s0, uv);
    else if (in.uv.x < 0.666f) c = tex.sample(s1, uv);
    else c = tex.sample(s2, uv);
    return float4(saturate(c.rgb * 0.7f + float3(0.0f, 0.0f, c.a * 0.3f)), 1.0f);
}

// ---- 528: lodMinClamp / lodMaxClamp ----
fragment float4 fs_lod_clamp_w16(VOut in [[stage_in]],
                                 texture2d<float> tex [[texture(0)]],
                                 sampler s0 [[sampler(0)]],
                                 sampler s1 [[sampler(1)]]) {
    float lod = in.uv.y * 4.0f;
    float4 c = (in.uv.x < 0.5f) ? tex.sample(s0, in.uv, level(lod))
                                : tex.sample(s1, in.uv, level(lod));
    return float4(c.rgb, 1.0f);
}

// ---- 531: Read filled buffer bytes in compute ----
kernel void cs_read_filled_buf_w16(device const uint *src [[buffer(0)]],
                                   device uint *dst [[buffer(1)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 64u) dst[tid] = src[tid];
}

// ---- 533 / 534: Vertex attribute formats (uchar4n/char4n/ushort2n & half2/half4/uint1010102n) ----
struct VInFmtAW16 {
    float2 pos [[attribute(0)]];
    float4 c_unorm [[attribute(1)]];
    float4 c_snorm [[attribute(2)]];
    float2 u_unorm [[attribute(3)]];
};
vertex VOut vs_vfmt_a_w16(VInFmtAW16 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = in.u_unorm;
    o.col = float4(saturate(in.c_unorm.rgb * 0.5f + (in.c_snorm.rgb * 0.5f + 0.5f) * 0.5f), 1.0f);
    return o;
}
struct VInFmtBW16 {
    half2 pos [[attribute(0)]];
    half4 col [[attribute(1)]];
    float4 p10 [[attribute(2)]];
};
vertex VOut vs_vfmt_b_w16(VInFmtBW16 in [[stage_in]]) {
    VOut o;
    o.pos = float4(float2(in.pos), 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(saturate(float3(in.col.rgb) * 0.5f + in.p10.rgb * 0.5f), 1.0f);
    return o;
}
fragment float4 fs_vcol_w16(VOut in [[stage_in]]) { return in.col; }

// ---- 535: Indexed UInt16 + baseVertex + baseInstance ----
struct VInIdxW16 {
    float2 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_idx_base_w16(VInIdxW16 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float ox = float(iid % 2u) * 0.9f - 0.45f;
    float oy = float((iid / 2u) % 2u) * 0.9f - 0.45f;
    o.pos = float4(in.pos * 0.4f + float2(ox, oy), 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(saturate(in.col.rgb + float3(float(iid) * 0.1f, 0.0f, 0.0f)), 1.0f);
    return o;
}

// ---- 536: Multi-buffer stepRate=2 + baseInstance ----
struct VInStepW16 {
    float2 pos [[attribute(0)]];
    float4 inst_col [[attribute(1)]];
};
vertex VOut vs_step_rate_w16(VInStepW16 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    uint col_i = iid % 3u;
    uint row_i = iid / 3u;
    float ox = -0.66f + float(col_i) * 0.66f;
    float oy = -0.45f + float(row_i) * 0.9f;
    o.pos = float4(in.pos * 0.25f + float2(ox, oy), 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = in.inst_col;
    return o;
}

// ---- 540: 3-target MRT (RGBA8Unorm + RGBA16Float + R32Float) ----
struct Mrt3OutW16 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float c2 [[color(2)]];
};
fragment Mrt3OutW16 fs_mrt3_write_w16(VOut in [[stage_in]]) {
    Mrt3OutW16 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.25f, 1.0f);
    o.c1 = float4(1.0f - in.uv.x, 0.5f, in.uv.y * 0.8f, 1.0f);
    o.c2 = (in.uv.x + in.uv.y) * 0.5f;
    return o;
}
fragment float4 fs_mrt3_combine_w16(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    sampler s [[sampler(0)]]) {
    float3 a = t0.sample(s, in.uv).rgb;
    float3 b = t1.sample(s, in.uv).rgb;
    float c = t2.sample(s, in.uv).r;
    return float4(saturate(a * 0.4f + b * 0.4f + float3(c * 0.2f)), 1.0f);
}

// ---- 541: device atomic_int min/max/cmpxchg ----
kernel void cs_atomic_i32_w16(device atomic_int *acc [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) {
        int v = int(tid) * 17 - 250;
        atomic_fetch_min_explicit(&acc[0], v, memory_order_relaxed);
        atomic_fetch_max_explicit(&acc[1], v, memory_order_relaxed);
        if (tid == 5u) {
            int expected = 100;
            bool ok = atomic_compare_exchange_weak_explicit(&acc[2], &expected, 777, memory_order_relaxed, memory_order_relaxed);
            out[0] = ok ? 1u : 0u;
            out[1] = uint(expected);
            int expected2 = 999;
            bool ok2 = atomic_compare_exchange_weak_explicit(&acc[2], &expected2, 888, memory_order_relaxed, memory_order_relaxed);
            out[2] = ok2 ? 1u : 0u;
            out[3] = uint(expected2);
        }
    }
}

// ---- 542: threadgroup atomic_uint + atomic_int ----
kernel void cs_tg_atomic_mix_w16(device uint *out [[buffer(0)]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint ua[4];
    threadgroup atomic_int ia[2];
    if (lid == 0u) {
        atomic_store_explicit(&ua[0], 0u, memory_order_relaxed);
        atomic_store_explicit(&ua[1], 0u, memory_order_relaxed);
        atomic_store_explicit(&ua[2], 0xFFFFFFFFu, memory_order_relaxed);
        atomic_store_explicit(&ua[3], 0u, memory_order_relaxed);
        atomic_store_explicit(&ia[0], 10000, memory_order_relaxed);
        atomic_store_explicit(&ia[1], -10000, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        atomic_fetch_add_explicit(&ua[0], lid + 1u, memory_order_relaxed);
        atomic_fetch_or_explicit(&ua[1], 1u << lid, memory_order_relaxed);
        atomic_fetch_and_explicit(&ua[2], ~(1u << (lid * 2u)), memory_order_relaxed);
        atomic_fetch_xor_explicit(&ua[3], (lid + 1u) * 3u, memory_order_relaxed);
        int sv = int(lid) * 23 - 150;
        atomic_fetch_min_explicit(&ia[0], sv, memory_order_relaxed);
        atomic_fetch_max_explicit(&ia[1], sv, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        out[0] = atomic_load_explicit(&ua[0], memory_order_relaxed);
        out[1] = atomic_load_explicit(&ua[1], memory_order_relaxed);
        out[2] = atomic_load_explicit(&ua[2], memory_order_relaxed);
        out[3] = atomic_load_explicit(&ua[3], memory_order_relaxed);
        out[4] = uint(atomic_load_explicit(&ia[0], memory_order_relaxed));
        out[5] = uint(atomic_load_explicit(&ia[1], memory_order_relaxed));
    }
}

// ---- 543: simd_prefix_inclusive_sum & simd_prefix_exclusive_sum (int & float) ----
kernel void cs_simd_prefix_w16(device uint *out [[buffer(0)]],
                               uint tid [[thread_position_in_grid]]) {
    int iv = int(tid & 3u) * 3 - 2;
    float fv = float(tid & 3u) * 1.5f + 0.5f;
    int inc_i = simd_prefix_inclusive_sum(iv);
    int exc_i = simd_prefix_exclusive_sum(iv);
    float inc_f = simd_prefix_inclusive_sum(fv);
    float exc_f = simd_prefix_exclusive_sum(fv);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(inc_i);
        out[tid * 4u + 1u] = uint(exc_i);
        out[tid * 4u + 2u] = uint(int(round(inc_f * 10.0f)));
        out[tid * 4u + 3u] = uint(int(round(exc_f * 10.0f)));
    }
}

// ---- 544: simd_shuffle_xor & simd_broadcast ----
kernel void cs_simd_xor_bcast_w16(device uint *out [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]]) {
    uint u = (tid & 3u) * 100u + 7u;
    float f = float(tid & 3u) * 2.25f + 1.0f;
    uint x1 = simd_shuffle_xor(u, 1u);
    uint x2 = simd_shuffle_xor(u, 2u);
    uint bc = simd_broadcast(u, 0u);
    float fx = simd_shuffle_xor(f, 3u);
    if (tid < 4u) {
        out[tid * 4u + 0u] = x1;
        out[tid * 4u + 1u] = x2;
        out[tid * 4u + 2u] = bc;
        out[tid * 4u + 3u] = uint(int(round(fx * 100.0f)));
    }
}

// ---- 545: 64-bit signed & unsigned div / rem ----
kernel void cs_int64_div_rem_w16(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        uint64_t ua = (uint64_t(tid + 1u) << 34) | (uint64_t(tid * 12345u + 77u));
        uint64_t ub = uint64_t(tid + 3u) * 1000003ULL;
        uint64_t uq = ua / ub;
        uint64_t ur = ua % ub;
        int64_t sa = (tid & 1u) ? -int64_t(ua) : int64_t(ua);
        int64_t sb = (tid & 2u) ? -int64_t(ub) : int64_t(ub);
        int64_t sq = sa / sb;
        int64_t sr = sa % sb;
        out[tid * 8u + 0u] = uint(uq & 0xFFFFFFFFULL);
        out[tid * 8u + 1u] = uint(uq >> 32);
        out[tid * 8u + 2u] = uint(ur & 0xFFFFFFFFULL);
        out[tid * 8u + 3u] = uint(ur >> 32);
        out[tid * 8u + 4u] = uint(uint64_t(sq) & 0xFFFFFFFFULL);
        out[tid * 8u + 5u] = uint(uint64_t(sq) >> 32);
        out[tid * 8u + 6u] = uint(uint64_t(sr) & 0xFFFFFFFFULL);
        out[tid * 8u + 7u] = uint(uint64_t(sr) >> 32);
    }
}

// ---- 546: 64-bit clz / ctz / popcount / reverse_bits / rotate ----
kernel void cs_int64_bitops_w16(device uint *out [[buffer(0)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        uint64_t vals[8] = {
            0ULL,
            ~0ULL,
            1ULL,
            1ULL << 63,
            0x0000000080000001ULL,
            0x123456789ABCDEF0ULL,
            0x00FF000000000000ULL,
            0x000000000000FF00ULL
        };
        uint64_t v = vals[tid];
        uint64_t c1 = clz(v);
        uint64_t c2 = ctz(v);
        uint64_t pc = popcount(v);
        uint64_t rv = reverse_bits(v);
        uint64_t rt = rotate(v, uint64_t(tid * 7u + 5u));
        out[tid * 8u + 0u] = uint(c1);
        out[tid * 8u + 1u] = uint(c2);
        out[tid * 8u + 2u] = uint(pc);
        out[tid * 8u + 3u] = uint(rv & 0xFFFFFFFFULL);
        out[tid * 8u + 4u] = uint(rv >> 32);
        out[tid * 8u + 5u] = uint(rt & 0xFFFFFFFFULL);
        out[tid * 8u + 6u] = uint(rt >> 32);
        out[tid * 8u + 7u] = uint((c1 ^ c2 ^ pc) & 0xFFFFFFFFULL);
    }
}

// ---- 547: Packed struct SSBO (packed_float3, packed_half4, packed_short2, packed_uchar4) ----
struct PackedItemW16 {
    packed_float3 pos;
    packed_half4 h4;
    packed_short2 s2;
    packed_uchar4 u4;
};
kernel void cs_packed_struct_w16(device const PackedItemW16 *in [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        PackedItemW16 it = in[tid];
        float3 p = float3(it.pos);
        float4 h = float4(it.h4);
        int2 s = int2(it.s2);
        uint4 u = uint4(it.u4);
        int r0 = int(round((p.x + p.y + p.z) * 100.0f));
        int r1 = int(round((h.x + h.y + h.z + h.w) * 100.0f));
        int r2 = s.x * 3 + s.y;
        uint r3 = u.x + (u.y << 8) + (u.z << 16) + (u.w << 24);
        out[tid * 4u + 0u] = uint(r0);
        out[tid * 4u + 1u] = uint(r1);
        out[tid * 4u + 2u] = uint(r2);
        out[tid * 4u + 3u] = r3;
    }
}

// ---- 548: E2E Shadow map depth pass + 4-tap PCF sample_compare ----
vertex DepthVertW16 vs_shadow_occluder_w16(uint vid [[vertex_id]]) {
    float2 p[6] = { float2(-0.5f,-0.5f), float2(0.5f,-0.5f), float2(0.5f,0.5f),
                    float2(-0.5f,-0.5f), float2(0.5f,0.5f), float2(-0.5f,0.5f) };
    DepthVertW16 o;
    o.pos = float4(p[vid], 0.35f, 1.0f);
    return o;
}
fragment float4 fs_shadow_pcf_w16(VOut in [[stage_in]],
                                  depth2d<float> smap [[texture(0)]],
                                  sampler scmp [[sampler(0)]]) {
    float z = 0.55f;
    float s0 = smap.sample_compare(scmp, in.uv, z, int2(-1, -1));
    float s1 = smap.sample_compare(scmp, in.uv, z, int2( 1, -1));
    float s2 = smap.sample_compare(scmp, in.uv, z, int2(-1,  1));
    float s3 = smap.sample_compare(scmp, in.uv, z, int2( 1,  1));
    float vis = 0.25f * (s0 + s1 + s2 + s3);
    float3 base = float3(0.3f + in.uv.x * 0.5f, 0.3f + in.uv.y * 0.5f, 0.7f);
    return float4(saturate(base * (0.25f + 0.75f * vis)), 1.0f);
}

// ============================================================================
// Wave 17 Shaders (Tests 549..588) -> 600 Total Milestone
// ============================================================================

// ---- 549: Geometric vector ops (dot, cross, normalize, length, distance, reflect, refract, faceforward) ----
fragment float4 fs_geo_vec_all_w17(VOut in [[stage_in]]) {
    float3 a = normalize(float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.7f));
    float3 b = normalize(float3(0.4f, -0.6f, 0.8f));
    float3 c = cross(a, b);
    float d = dot(a, b);
    float l = length(c) + length_squared(a) * 0.25f;
    float dist = distance(a, b) + distance_squared(a, b) * 0.1f;
    float3 rf = reflect(a, b);
    float3 rr = refract(a, b, 0.75f);
    float3 ff = faceforward(b, a, float3(0.0f, 0.0f, 1.0f));
    float3 col = float3(d * 0.3f + l * 0.3f + 0.3f,
                        (rf.x + rr.y + ff.z) * 0.25f + 0.5f,
                        dist * 0.25f + abs(c.z) * 0.4f);
    return float4(saturate(col), 1.0f);
}

// ---- 550: Relational vector ops (isnan, isinf, isfinite, isnormal, signbit, select, any, all) ----
fragment float4 fs_rel_vec_all_w17(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x - 0.5f, in.uv.y - 0.5f, in.uv.x * 2.0f + 0.1f, -0.25f);
    bool4 b_fin = isfinite(v);
    bool4 b_norm = isnormal(v + float4(0.01f));
    bool4 b_sb = signbit(v);
    float4 sel = select(float4(0.2f, 0.3f, 0.4f, 1.0f), float4(0.8f, 0.7f, 0.6f, 1.0f), b_sb);
    float f_all = all(b_fin) ? 0.2f : 0.0f;
    float f_any = any(b_sb) ? 0.15f : 0.0f;
    float f_nrm = all(b_norm) ? 0.1f : 0.0f;
    return float4(saturate(sel.rgb * 0.6f + float3(f_all, f_any, f_nrm)), 1.0f);
}

// ---- 551: Derivatives dfdx / dfdy / fwidth ----
fragment float4 fs_deriv_w17(VOut in [[stage_in]]) {
    float3 f = float3(in.uv.x * in.uv.x * 8.0f,
                      in.uv.y * in.uv.y * 8.0f,
                      (in.uv.x + in.uv.y) * 4.0f);
    float3 dx = dfdx(f) * 4.0f;
    float3 dy = dfdy(f) * 4.0f;
    float3 fw = fwidth(f) * 2.0f;
    return float4(saturate(float3(dx.x + fw.x, dy.y + fw.y, (dx.z + dy.z + fw.z) * 0.5f)), 1.0f);
}

// ---- 552: Half matrices half2x2, half3x3, transpose ----
fragment float4 fs_half_mat_w17(VOut in [[stage_in]]) {
    half2 uv = half2(in.uv);
    half2x2 m2 = half2x2(half2(0.8h, 0.2h), half2(-0.2h, 0.9h));
    half2 v2 = transpose(m2) * uv;
    half3x3 m3 = half3x3(half3(0.6h, 0.1h, 0.2h),
                         half3(0.1h, 0.7h, 0.1h),
                         half3(0.2h, 0.1h, 0.6h));
    half3 v3 = m3 * half3(v2.x, v2.y, 0.5h);
    return float4(saturate(float3(v3)), 1.0f);
}

// ---- 553: Function constants (bool, uint, float, float4, is_function_constant_defined) ----
constant bool kFcEnableW17 [[function_constant(70)]];
constant uint kFcModeW17 [[function_constant(71)]];
constant float kFcScaleW17 [[function_constant(72)]];
constant float4 kFcTintW17 [[function_constant(73)]];
constant bool kFcHasTintW17 = is_function_constant_defined(kFcTintW17);
fragment float4 fs_func_const_w17(VOut in [[stage_in]]) {
    float3 c = float3(in.uv.x, in.uv.y, 0.4f);
    if (kFcEnableW17) c *= kFcScaleW17;
    if (kFcModeW17 == 2u) c = c.bgr;
    if (kFcHasTintW17) c = c * 0.5f + kFcTintW17.rgb * 0.5f;
    return float4(saturate(c), 1.0f);
}

// ---- 554: Early return + discard_fragment in nested branches ----
fragment float4 fs_early_ret_discard_w17(VOut in [[stage_in]]) {
    if (in.uv.x < 0.25f) {
        if (in.uv.y < 0.25f) discard_fragment();
        return float4(0.9f, 0.2f, 0.2f, 1.0f);
    }
    for (int i = 0; i < 4; ++i) {
        if (in.uv.x > 0.75f && in.uv.y > 0.75f && i == 2) discard_fragment();
        if (in.uv.y < 0.5f && i == 1) return float4(0.2f, 0.8f, 0.3f, 1.0f);
    }
    return float4(in.uv.x * 0.5f, in.uv.y * 0.5f, 0.8f, 1.0f);
}

// ---- 555: as_type bitcasts (float/uint/ushort2/half2/uchar4) ----
fragment float4 fs_as_type_all_w17(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    float f = 0.25f + in.uv.x * 0.5f;
    uint fu = as_type<uint>(f);
    float f2 = as_type<float>((fu & 0xFFFF0000u) | 0x4000u);
    uchar4 uc = uchar4(uchar(x * 3u + 10u), uchar(y * 3u + 20u), uchar((x ^ y) * 4u), 255u);
    uint ucp = as_type<uint>(uc);
    uchar4 uc2 = as_type<uchar4>(ucp);
    ushort2 us = as_type<ushort2>(ucp);
    half2 h2 = half2(half(in.uv.x), half(in.uv.y));
    uint hp = as_type<uint>(h2);
    half2 h2b = as_type<half2>(hp);
    float3 out = float3(f2 * 0.5f + float(uc2.x) / 510.0f,
                        float(us.x & 0xFFu) / 255.0f * 0.5f + float(h2b.y) * 0.5f,
                        float(uc2.z) / 255.0f * 0.5f + float(h2b.x) * 0.5f);
    return float4(saturate(out), 1.0f);
}

// ---- 556: Half4 & float4 fma + saturate + copysign ----
fragment float4 fs_fma_copysign_half_w17(VOut in [[stage_in]]) {
    half4 a = half4(half(in.uv.x), half(in.uv.y), half(in.uv.x * 0.5f), 0.5h);
    half4 b = half4(0.6h, 0.8h, 0.7h, 0.5h);
    half4 c = half4(0.1h, 0.05h, 0.15h, 0.2h);
    half4 r = saturate(fma(a, b, c));
    float4 cs = copysign(float4(0.2f, 0.25f, 0.15f, 0.0f),
                         float4(in.uv.x - 0.51f, in.uv.y - 0.49f, in.uv.x - in.uv.y * 1.13f + 0.07f, 1.0f));
    return float4(saturate(float3(r.rgb) * 0.6f + cs.rgb + 0.25f), 1.0f);
}

// ---- 557: Local 2D array float m[4][4] dynamically indexed ----
fragment float4 fs_local_2d_arr_w17(VOut in [[stage_in]]) {
    float m[4][4];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            m[r][c] = float(r * 4 + c + 1) / 17.0f;
        }
    }
    int ix = min(int(in.uv.x * 4.0f), 3);
    int iy = min(int(in.uv.y * 4.0f), 3);
    float v0 = m[iy][ix];
    float v1 = m[ix][3 - iy];
    float v2 = m[3 - iy][3 - ix];
    return float4(v0, v1, v2, 1.0f);
}

// ---- 558: Fragment shader reading & writing device SSBO + color RT ----
struct FragSsboInW17 {
    float4 col;
    float weight;
    float3 pad;
};
fragment float4 fs_ssbo_rw_w17(VOut in [[stage_in]],
                               device const FragSsboInW17 *inbuf [[buffer(0)]],
                               device uint *outbuf [[buffer(1)]]) {
    uint px = min(uint(in.pos.x), 63u);
    uint py = min(uint(in.pos.y), 63u);
    uint idx = (px + py) & 7u;
    FragSsboInW17 it = inbuf[idx];
    if (py == 0u && px < 16u) {
        outbuf[px] = uint(round(it.col.r * 255.0f)) + (uint(round(it.weight * 100.0f)) << 16);
    }
    return float4(saturate(it.col.rgb * it.weight), 1.0f);
}

// ---- 559: texture1d compute write + fragment read & sample ----
kernel void cs_write_1d_w17(texture1d<float, access::write> tex [[texture(0)]],
                            uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) {
        float t = float(tid) / 31.0f;
        tex.write(float4(t, 1.0f - t, 0.5f * t + 0.25f, 1.0f), tid);
    }
}
fragment float4 fs_read_sample_1d_w17(VOut in [[stage_in]],
                                      texture1d<float> tex [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    if (in.uv.y < 0.5f) {
        return float4(tex.sample(s, in.uv.x).rgb, 1.0f);
    } else {
        uint ix = min(uint(in.uv.x * 32.0f), 31u);
        return float4(tex.read(ix).rgb, 1.0f);
    }
}

// ---- 560: texture2d sample with ConstOffset (plain, level, gradient2d) ----
fragment float4 fs_sample_2d_offsets_w17(VOut in [[stage_in]],
                                         texture2d<float> tex [[texture(0)]],
                                         sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.333f) {
        return float4(tex.sample(s, in.uv, int2(-3, 2)).rgb, 1.0f);
    } else if (in.uv.x < 0.666f) {
        return float4(tex.sample(s, in.uv, level(1.0f), int2(2, -1)).rgb, 1.0f);
    } else {
        return float4(tex.sample(s, in.uv, gradient2d(float2(0.05f, 0.0f), float2(0.0f, 0.05f)), int2(1, 1)).rgb, 1.0f);
    }
}

// ---- 561: texture2d gather all 4 components (x, y, z, w) ----
fragment float4 fs_gather_all_comp_w17(VOut in [[stage_in]],
                                       texture2d<float> tex [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float4 gx = tex.gather(s, in.uv, int2(0, 0), component::x);
    float4 gy = tex.gather(s, in.uv, int2(0, 0), component::y);
    float4 gz = tex.gather(s, in.uv, int2(0, 0), component::z);
    float4 gw = tex.gather(s, in.uv, int2(0, 0), component::w);
    float r = 0.25f * (gx.x + gx.y + gx.z + gx.w);
    float g = 0.25f * (gy.x + gy.y + gy.z + gy.w);
    float b = 0.25f * (gz.x + gz.y + gz.z + gz.w) * 0.7f + 0.25f * (gw.x + gw.y + gw.z + gw.w) * 0.3f;
    return float4(saturate(float3(r, g, b)), 1.0f);
}

// ---- 562: texturecube_array sample with level(lod) ----
fragment float4 fs_sample_cube_arr_w17(VOut in [[stage_in]],
                                       texturecube_array<float> tex [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint cube_idx = (in.uv.x < 0.5f) ? 0u : 1u;
    float2 p = float2(fract(in.uv.x * 2.0f) * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f);
    float3 dir = normalize(float3(p.x, p.y, 0.75f));
    float lod = (in.uv.y < 0.5f) ? 0.0f : 1.0f;
    return float4(tex.sample(s, dir, cube_idx, level(lod)).rgb, 1.0f);
}

// ---- 563 / 564: Render & sample RGB10A2Unorm / RG11B10Float ----
fragment float4 fs_grad_color_w17(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.9f + 0.05f, in.uv.y * 0.9f + 0.05f, (1.0f - in.uv.x) * 0.8f + 0.1f, 0.75f);
}
fragment float4 fs_sample_plain_w17(VOut in [[stage_in]],
                                    texture2d<float> tex [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    return float4(tex.sample(s, in.uv).rgb, 1.0f);
}

// ---- 565: RGBA32Sint + RGBA32Uint compute write + fragment read ----
kernel void cs_write_i32_u32_w17(texture2d<int, access::write> ts [[texture(0)]],
                                 texture2d<uint, access::write> tu [[texture(1)]],
                                 uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u) {
        int4 sv = int4(int(tid.x) * 100000000 - 800000000,
                       int(tid.y) * 100000000 - 800000000,
                       (int(tid.x) - int(tid.y)) * 50000000, 123456789);
        uint4 uv = uint4(2147483648u + tid.x * 100000000u,
                         2147483648u + tid.y * 100000000u,
                         (tid.x + tid.y) * 100000000u, 4000000000u);
        ts.write(sv, tid);
        tu.write(uv, tid);
    }
}
fragment float4 fs_read_i32_u32_w17(VOut in [[stage_in]],
                                    texture2d<int> ts [[texture(0)]],
                                    texture2d<uint> tu [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 16.0f), uint2(15u));
    int4 sv = ts.read(p);
    uint4 uv = tu.read(p);
    float3 cs = (float3(sv.xyz) + 1.0e9f) / 2.0e9f;
    float3 cu = float3(uv.xyz) / 4.294967295e9f;
    return float4(saturate(cs * 0.5f + cu * 0.5f), 1.0f);
}

// ---- 566: Custom MSAA4 resolve via texture2d_ms::read + get_num_samples ----
fragment float4 fs_msaa_resolve_w17(VOut in [[stage_in]],
                                    texture2d_ms<float> mstex [[texture(0)]]) {
    uint2 p = min(uint2(in.pos.xy), uint2(63u));
    uint ns = mstex.get_num_samples();
    float4 acc = float4(0.0f);
    for (uint s = 0u; s < ns; ++s) acc += mstex.read(p, s);
    return float4(saturate(acc.rgb / float(max(ns, 1u))), 1.0f);
}

// ---- 567: Reinterpret RGBA8Unorm as RGBA8Uint texture view ----
fragment float4 fs_read_u8_view_w17(VOut in [[stage_in]],
                                    texture2d<uint> tex [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 16.0f), uint2(15u));
    uint4 v = tex.read(p);
    return float4(float3(v.xyz) / 255.0f, 1.0f);
}

// ---- 568: Unnormalized coordinates sampler ----
fragment float4 fs_sample_unnorm_w17(VOut in [[stage_in]],
                                     texture2d<float> tex [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float2 px = in.uv * 32.0f;
    return float4(tex.sample(s, px).rgb, 1.0f);
}

// ---- 573: Unnormalized integer vertex attributes (Int4, UInt4, Short2) ----
struct VInIntW17 {
    short2 pos [[attribute(0)]];
    int4 sc [[attribute(1)]];
    uint4 uc [[attribute(2)]];
};
vertex VOut vs_vfmt_int_w17(VInIntW17 in [[stage_in]]) {
    VOut o;
    o.pos = float4(float(in.pos.x) / 1000.0f, float(in.pos.y) / 1000.0f, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float3 cs = (float3(in.sc.xyz) + 100.0f) / 200.0f;
    float3 cu = float3(in.uc.xyz) / 255.0f;
    o.col = float4(saturate(cs * 0.5f + cu * 0.5f), 1.0f);
    return o;
}

// ---- 576: Depth bias coplanar quad ----
struct VInZ17 {
    float3 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_pos3_col_w17(VInZ17 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 1.0f);
    o.uv = float2(0.0f);
    o.col = in.col;
    return o;
}

// ---- 577: 2-target MRT with per-target blend states ----
struct Mrt2OutW17 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};
fragment Mrt2OutW17 fs_mrt2_blend_w17(VOut in [[stage_in]]) {
    Mrt2OutW17 o;
    o.c0 = float4(in.uv.x * 0.4f, in.uv.y * 0.4f, 0.2f, 0.5f);
    o.c1 = float4(0.8f, 0.2f, in.uv.x * 0.8f, 0.5f);
    return o;
}
fragment float4 fs_mrt2_combine_w17(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    sampler s [[sampler(0)]]) {
    float3 a = t0.sample(s, in.uv).rgb;
    float3 b = t1.sample(s, in.uv).rgb;
    return float4(saturate(a * 0.5f + b * 0.5f), 1.0f);
}

// ---- 581: atomic_exchange_explicit (device & threadgroup) ----
kernel void cs_atomic_xchg_w17(device atomic_uint *dev_a [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint tg_a;
    if (lid == 0u) atomic_store_explicit(&tg_a, 100u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        uint old_d = atomic_exchange_explicit(&dev_a[0], 4242u, memory_order_relaxed);
        uint old_t = atomic_exchange_explicit(&tg_a, 9999u, memory_order_relaxed);
        out[0] = old_d;
        out[1] = atomic_load_explicit(&dev_a[0], memory_order_relaxed);
        out[2] = old_t;
        out[3] = atomic_load_explicit(&tg_a, memory_order_relaxed);
    }
}

// ---- 582: 16x16 tiled matrix transpose in threadgroup float tile[16][17] ----
kernel void cs_tg_transpose_w17(device const uint *in [[buffer(0)]],
                                device uint *out [[buffer(1)]],
                                uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup uint tile[16][17];
    if (lid.x < 16u && lid.y < 16u) {
        tile[lid.y][lid.x] = in[lid.y * 16u + lid.x];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid.x < 16u && lid.y < 16u) {
        out[lid.y * 16u + lid.x] = tile[lid.x][lid.y];
    }
}

// ---- 583: simd_shuffle_up / down / rotate_up / rotate_down (float & int) ----
kernel void cs_simd_shift_f_i_w17(device uint *out [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]]) {
    int iv = int(tid & 3u) * 10 - 15;
    float fv = float(tid & 3u) * 1.25f + 0.5f;
    int su = simd_shuffle_up(iv, 1u);
    int sd = simd_shuffle_down(iv, 1u);
    float ru = simd_shuffle_rotate_up(fv, 1u);
    float rd = simd_shuffle_rotate_down(fv, 1u);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(tid >= 1u ? su : 999);
        out[tid * 4u + 1u] = uint(tid <= 2u ? sd : 999);
        out[tid * 4u + 2u] = uint(int(round(ru * 100.0f)));
        out[tid * 4u + 3u] = uint(int(round(rd * 100.0f)));
    }
}

// ---- 584: simd_product / simd_and / simd_or / simd_xor ----
kernel void cs_simd_prod_bit_w17(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    bool act = (tid < 4u);
    int iv = act ? (int(tid) + 2) : 1; // 2*3*4*5 = 120
    float fv = act ? (1.0f + float(tid) * 0.5f) : 1.0f; // 1.0*1.5*2.0*2.5 = 7.5
    uint bv_and = act ? ((1u << tid) | 0xF0u) : 0xFFFFFFFFu;
    uint bv_orx = act ? ((1u << tid) | 0xF0u) : 0u;
    int pi = simd_product(iv);
    float pf = simd_product(fv);
    uint ba = simd_and(bv_and);
    uint bo = simd_or(bv_orx);
    uint bx = simd_xor(bv_orx);
    if (tid == 0u) {
        out[0] = uint(pi);
        out[1] = uint(int(round(pf * 100.0f)));
        out[2] = ba;
        out[3] = bo;
        out[4] = bx;
    }
}

// ---- 585: 64-bit int <-> float and int32/uint32 conversions ----
kernel void cs_int64_casts_w17(device uint *out [[buffer(0)]],
                               uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        int64_t s64 = int64_t(tid) * 1000000LL - 3500000LL;
        uint64_t u64 = uint64_t(tid) * 1000000ULL + 500000ULL;
        float fs = float(s64);
        float fu = float(u64);
        int64_t s_back = int64_t(fs * 0.5f);
        uint64_t u_back = uint64_t(fu * 0.5f);
        int32_t s32 = int32_t(tid) * -12345 + 60000;
        int64_t sext = int64_t(s32);
        out[tid * 4u + 0u] = uint(int32_t(s_back));
        out[tid * 4u + 1u] = uint(uint32_t(u_back));
        out[tid * 4u + 2u] = uint(uint64_t(sext) & 0xFFFFFFFFULL);
        out[tid * 4u + 3u] = uint(uint64_t(sext) >> 32);
    }
}

// ---- 586: Vector int4/uint4 mulhi / mul24 / mad24 ----
kernel void cs_vec_mulhi_24_w17(device uint *out [[buffer(0)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        int4 a = int4(int(tid) * 100000000 - 300000000, 500000000, -700000000, int(tid) * 12345678);
        int4 b = int4(200000000, -300000000, 400000000, -100000000);
        int4 mh = mulhi(a, b);
        uint4 ua = uint4(tid * 100000000u + 1000000000u, 3000000000u, 2000000000u, 0x80000001u);
        uint4 ub = uint4(2000000000u, 3000000000u, 1500000000u, 4u);
        uint4 umh = mulhi(ua, ub);
        int4 m24 = mul24(int4(int(tid) + 10, -20, 300, -400), int4(50, 60, -70, 80));
        uint4 md24 = mad24(uint4(tid + 1u, 2u, 3u, 4u), uint4(100u, 200u, 300u, 400u), uint4(7u, 8u, 9u, 10u));
        out[tid * 4u + 0u] = uint(mh.x ^ mh.y ^ mh.z ^ mh.w);
        out[tid * 4u + 1u] = umh.x ^ umh.y ^ umh.z ^ umh.w;
        out[tid * 4u + 2u] = uint(m24.x ^ m24.y ^ m24.z ^ m24.w);
        out[tid * 4u + 3u] = md24.x ^ md24.y ^ md24.z ^ md24.w;
    }
}

// ---- 587: Compute kernel with 6 separate device buffers ----
kernel void cs_multi_6buf_w17(device const uint *b0 [[buffer(0)]],
                              device const uint *b1 [[buffer(1)]],
                              device const uint *b2 [[buffer(2)]],
                              device const uint *b3 [[buffer(3)]],
                              device const uint *b4 [[buffer(4)]],
                              device uint *b5 [[buffer(5)]],
                              uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) {
        b5[tid] = (b0[tid] + b1[tid] * 3u) ^ (b2[tid] * 5u + b3[tid] * 7u) + b4[tid];
    }
}

// ---- 588: E2E Deferred G-Buffer (Albedo + Normal + Depth) -> Lighting pass ----
struct GBufferOutW17 {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
};
fragment GBufferOutW17 fs_gbuf_write_w17(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    float z = sqrt(max(0.01f, 1.0f - min(r2, 0.99f)));
    float3 n = normalize(float3(p.x, p.y, z));
    GBufferOutW17 o;
    o.albedo = float4(0.3f + in.uv.x * 0.6f, 0.2f + in.uv.y * 0.6f, 0.8f - in.uv.x * 0.4f, 1.0f);
    o.normal = float4(n * 0.5f + 0.5f, 1.0f);
    return o;
}
fragment float4 fs_deferred_lit_w17(VOut in [[stage_in]],
                                    texture2d<float> g_albedo [[texture(0)]],
                                    texture2d<float> g_normal [[texture(1)]],
                                    depth2d<float> g_depth [[texture(2)]],
                                    sampler s [[sampler(0)]]) {
    float3 alb = g_albedo.sample(s, in.uv).rgb;
    float3 n = normalize(g_normal.sample(s, in.uv).xyz * 2.0f - 1.0f);
    float d = g_depth.sample(s, in.uv);
    float3 ldir = normalize(float3(0.4f, 0.6f, 0.7f));
    float ndl = max(dot(n, ldir), 0.0f);
    float3 lit = alb * (0.2f + 0.8f * ndl) * (1.2f - 0.4f * d);
    return float4(saturate(lit), 1.0f);
}

// ============================================================================
// Wave 18 Shaders (Tests 589..628) -> 640 Total
// ============================================================================

// ---- 589: precise:: math intrinsics (non-fast variants) ----
fragment float4 fs_precise_math_w18(VOut in [[stage_in]]) {
    float2 a = in.uv * 1.4f + 0.2f;
    float s = precise::sin(a.x);
    float c = precise::cos(a.y);
    float e = precise::exp(a.x * 0.4f);
    float l = precise::log(a.y + 0.5f);
    float q = precise::sqrt(a.x + a.y);
    float f = precise::fma(s, c, l * 0.2f);
    float d = precise::divide(q, e + 1.0f);
    return float4(saturate(float3(f * 0.5f + 0.5f, d, (s + c) * 0.25f + 0.5f)), 1.0f);
}

// ---- 590: sincos (float3/float4) + sinpi/cospi/tanpi ----
fragment float4 fs_sincos_pi_w18(VOut in [[stage_in]]) {
    float3 a3 = float3(in.uv.x * 2.0f, in.uv.y * 2.0f, (in.uv.x + in.uv.y) * 1.5f);
    float3 c3;
    float3 s3 = sincos(a3, c3);
    float2 sp = sinpi(in.uv * 0.8f);
    float2 cp = cospi(in.uv * 0.8f);
    float tp = clamp(tanpi(in.uv.x * 0.35f), -1.0f, 1.0f);
    float3 col = (s3 * 0.2f + c3 * 0.2f + 0.4f) + float3(sp.x * 0.15f, cp.y * 0.15f, tp * 0.15f);
    return float4(saturate(col), 1.0f);
}

// ---- 591: half4 relational, select, clamp, min, max, abs, sign ----
fragment float4 fs_half4_rel_sel_w18(VOut in [[stage_in]]) {
    half4 a = half4(half(in.uv.x * 2.0f - 1.0f), half(in.uv.y * 2.0f - 1.0f),
                    half(in.uv.x - 0.37f), half(0.5h));
    half4 b = half4(0.13h, -0.21h, 0.0h, 0.5h);
    bool4 lt = (a < b);
    bool4 ge = (a >= b);
    half4 sel = select(clamp(abs(a), 0.1h, 0.9h), max(a, b) * 0.5h + 0.5h, lt);
    half4 mn = min(sel, half4(0.85h));
    float bonus = (any(lt) ? 0.1f : 0.0f) + (all(ge) ? 0.1f : 0.0f);
    return float4(saturate(float3(mn.rgb) + bonus), 1.0f);
}

// ---- 592: Fragment signed/unsigned int2/int3/int4 div & rem ----
fragment float4 fs_int_vec_div_rem_w18(VOut in [[stage_in]]) {
    int x = int(in.uv.x * 64.0f) - 32;
    int y = int(in.uv.y * 64.0f) - 32;
    int3 num = int3(x * 7 + 5, y * 9 - 11, (x - y) * 5);
    int3 den = int3(5, -7, 6);
    int3 q = num / den;
    int3 r = num % den;
    uint2 un = uint2(uint(x + 40) * 13u, uint(y + 40) * 17u);
    uint2 ud = uint2(7u, 9u);
    uint2 uq = un / ud;
    uint2 ur = un % ud;
    float3 col = float3(float(q.x + r.x + 50) / 100.0f,
                        float(q.y + r.y + 50) / 100.0f,
                        float(uq.x + ur.y) / 120.0f);
    return float4(saturate(col), 1.0f);
}

// ---- 593: Sparse switch with fallthrough & default ----
fragment float4 fs_sparse_switch_w18(VOut in [[stage_in]]) {
    uint bucket = min(uint(in.uv.x * 6.0f), 5u);
    uint keys[6] = { 0u, 7u, 42u, 100u, 255u, 999u };
    uint k = keys[bucket];
    float3 c = float3(0.1f);
    switch (k) {
        case 0u:
            c = float3(0.9f, 0.2f, 0.2f);
            break;
        case 7u:
        case 42u:
            c = float3(0.2f, 0.85f, 0.3f);
            if (k == 42u) c.b = 0.8f;
            break;
        case 100u:
            c = float3(0.2f, 0.3f, 0.9f);
            break;
        case 255u:
            c = float3(0.9f, 0.8f, 0.2f);
            break;
        default:
            c = float3(0.7f, 0.3f, 0.8f);
            break;
    }
    return float4(c, 1.0f);
}

// ---- 594: Two [[noinline]] helper functions with out-ref & struct return ----
struct HelperResW18 {
    float3 rgb;
    float w;
};
static __attribute__((noinline)) void helper_inner_w18(float2 uv, thread float3 &out_v) {
    out_v = float3(uv.x * 0.8f + 0.1f, uv.y * 0.8f + 0.1f, (1.0f - uv.x) * 0.7f);
}
static __attribute__((noinline)) HelperResW18 helper_outer_w18(float2 uv) {
    float3 tmp;
    helper_inner_w18(uv, tmp);
    HelperResW18 r;
    r.rgb = tmp * 0.75f + float3(0.1f, 0.05f, 0.15f);
    r.w = 0.9f;
    return r;
}
fragment float4 fs_noinline_helpers_w18(VOut in [[stage_in]]) {
    HelperResW18 r = helper_outer_w18(in.uv);
    return float4(saturate(r.rgb * r.w), 1.0f);
}

// ---- 595: Interpolation qualifiers (centroid, noperspective, flat) ----
struct VInterpOutW18 {
    float4 pos [[position]];
    float2 uv_c [[centroid_perspective]];
    float2 uv_np [[center_no_perspective]];
    uint tag [[flat]];
};
vertex VInterpOutW18 vs_interp_qual_w18(uint vid [[vertex_id]]) {
    float2 p[6] = { float2(-1,-1), float2(1,-1), float2(1,1), float2(-1,-1), float2(1,1), float2(-1,1) };
    float2 u[6] = { float2(0,0), float2(1,0), float2(1,1), float2(0,0), float2(1,1), float2(0,1) };
    VInterpOutW18 o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv_c = u[vid];
    o.uv_np = u[vid];
    o.tag = 3u;
    return o;
}
fragment float4 fs_interp_qual_w18(VInterpOutW18 in [[stage_in]]) {
    return float4(in.uv_c.x, in.uv_np.y, float(in.tag) * 0.25f, 1.0f);
}

// ---- 596: [[front_facing]] two-sided shading ----
vertex VOut vs_two_sided_w18(uint vid [[vertex_id]]) {
    // Left tri CCW (front), Right tri CW (back)
    float2 p[6] = {
        float2(-0.9f, -0.8f), float2(-0.1f, -0.8f), float2(-0.5f, 0.8f),
        float2( 0.1f, -0.8f), float2( 0.5f,  0.8f), float2( 0.9f,-0.8f),
    };
    VOut o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv = p[vid] * 0.5f + 0.5f;
    o.col = float4(1.0f);
    return o;
}
fragment float4 fs_front_facing_w18(VOut in [[stage_in]], bool ff [[front_facing]]) {
    return ff ? float4(0.2f, 0.85f, 0.3f, 1.0f) : float4(0.9f, 0.25f, 0.2f, 1.0f);
}

// ---- 597: Local float4[8] array dynamically written & read ----
fragment float4 fs_local_vec4_arr_w18(VOut in [[stage_in]]) {
    float4 arr[8];
    for (int i = 0; i < 8; ++i) {
        float t = float(i) / 7.0f;
        arr[i] = float4(t, 1.0f - t, 0.5f * t + 0.25f, 1.0f);
    }
    uint i0 = min(uint(in.uv.x * 8.0f), 7u);
    uint i1 = min(uint(in.uv.y * 8.0f), 7u);
    return float4(saturate(arr[i0].rgb * 0.5f + arr[i1].bgr * 0.5f), 1.0f);
}

// ---- 598: Constant int4[8] + half4[8] LUTs ----
constant int4 kInt4LutW18[8] = {
    int4(10, -20, 30, 40), int4(-50, 60, -70, 80), int4(90, 10, -20, 30), int4(-10, 40, 50, -60),
    int4(25, 35, 45, 55), int4(-80, 20, 70, 10), int4(60, -40, 20, 80), int4(15, 75, -35, 45),
};
constant half4 kHalf4LutW18[8] = {
    half4(0.9h, 0.1h, 0.2h, 1.0h), half4(0.1h, 0.8h, 0.3h, 1.0h),
    half4(0.2h, 0.3h, 0.9h, 1.0h), half4(0.8h, 0.7h, 0.1h, 1.0h),
    half4(0.7h, 0.2h, 0.8h, 1.0h), half4(0.2h, 0.8h, 0.7h, 1.0h),
    half4(0.5h, 0.5h, 0.5h, 1.0h), half4(0.3h, 0.6h, 0.4h, 1.0h),
};
fragment float4 fs_const_int4_half4_lut_w18(VOut in [[stage_in]]) {
    uint i0 = min(uint(in.uv.x * 8.0f), 7u);
    uint i1 = min(uint(in.uv.y * 8.0f), 7u);
    float3 ci = (float3(kInt4LutW18[i0].xyz) + 100.0f) / 200.0f;
    float3 ch = float3(kHalf4LutW18[i1].rgb);
    return float4(saturate(ci * 0.5f + ch * 0.5f), 1.0f);
}

// ---- 599: texture1d_array compute write + fragment read & sample ----
kernel void cs_write_1da_w18(texture1d_array<float, access::write> tex [[texture(0)]],
                             uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 3u) {
        float t = float(tid.x) / 15.0f;
        float4 c = float4(tid.y == 0u ? t : 0.2f, tid.y == 1u ? t : 0.2f, tid.y == 2u ? t : 0.2f, 1.0f);
        tex.write(c, tid.x, tid.y);
    }
}
fragment float4 fs_read_sample_1da_w18(VOut in [[stage_in]],
                                       texture1d_array<float> tex [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.y * 3.0f), 2u);
    if (in.uv.x < 0.5f) {
        return float4(tex.sample(s, in.uv.x * 2.0f, sl).rgb, 1.0f);
    } else {
        uint ix = min(uint((in.uv.x - 0.5f) * 32.0f), 15u);
        return float4(tex.read(ix, sl).rgb, 1.0f);
    }
}

// ---- 600: texture2d_array gather with offset & component ----
fragment float4 fs_gather_2da_off_w18(VOut in [[stage_in]],
                                      texture2d_array<float> tex [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float4 gx = tex.gather(s, in.uv, sl, int2(1, -1), component::x);
    float4 gy = tex.gather(s, in.uv, sl, int2(0,  0), component::y);
    return float4(0.25f * (gx.x + gx.y + gx.z + gx.w),
                  0.25f * (gy.x + gy.y + gy.z + gy.w),
                  float(sl) * 0.35f + 0.1f, 1.0f);
}

// ---- 601: depth2d_array cascaded shadow map sample_compare ----
fragment float4 fs_depth_2da_cmp_w18(VOut in [[stage_in]],
                                     depth2d_array<float> dtex [[texture(0)]],
                                     sampler scmp [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float ref_z = 0.5f;
    float v = dtex.sample_compare(scmp, in.uv, sl, ref_z);
    return float4(v * 0.8f + 0.1f, float(sl) * 0.3f + 0.1f, 0.5f, 1.0f);
}

// ---- 602: texture3d<int> (RGBA8Sint) compute write + fragment read ----
kernel void cs_write_3d_sint_w18(texture3d<int, access::write> tex [[texture(0)]],
                                 uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 8u && tid.y < 8u && tid.z < 4u) {
        int4 v = int4(int(tid.x) * 24 - 90, int(tid.y) * 24 - 90, int(tid.z) * 50 - 75, 100);
        tex.write(v, tid);
    }
}
fragment float4 fs_read_3d_sint_w18(VOut in [[stage_in]],
                                    texture3d<int> tex [[texture(0)]]) {
    uint3 p = uint3(min(uint(in.uv.x * 8.0f), 7u),
                    min(uint(in.uv.y * 8.0f), 7u),
                    min(uint((in.uv.x + in.uv.y) * 2.0f), 3u));
    int4 v = tex.read(p);
    return float4(saturate((float3(v.xyz) + 128.0f) / 255.0f), 1.0f);
}

// ---- 604: R8Snorm + RG8Snorm textures sampled ----
fragment float4 fs_sample_snorm_pair_w18(VOut in [[stage_in]],
                                         texture2d<float> t0 [[texture(0)]],
                                         texture2d<float> t1 [[texture(1)]],
                                         sampler s [[sampler(0)]]) {
    float r0 = t0.sample(s, in.uv).r * 0.5f + 0.5f;
    float2 rg1 = t1.sample(s, in.uv).rg * 0.5f + 0.5f;
    return float4(saturate(float3(r0, rg1.x, rg1.y)), 1.0f);
}

// ---- 608: Query 3D & Cube dimensions & mip counts ----
fragment float4 fs_query_3d_cube_w18(VOut in [[stage_in]],
                                     texture3d<float> t3d [[texture(0)]],
                                     texturecube<float> tcb [[texture(1)]]) {
    uint w3 = t3d.get_width(0);
    uint h3 = t3d.get_height(0);
    uint d3 = t3d.get_depth(0);
    uint m3 = t3d.get_num_mip_levels();
    uint wc = tcb.get_width(0);
    uint mc = tcb.get_num_mip_levels();
    return float4(float(w3 + d3) / 32.0f, float(h3 + wc) / 32.0f, float(m3 * 4u + mc) / 32.0f, 1.0f);
}

// ---- 613 / 614: Unnormalized 16-bit & 8-bit integer vertex attributes ----
struct VInS16W18 {
    float2 pos [[attribute(0)]];
    short4 sc [[attribute(1)]];
    ushort4 uc [[attribute(2)]];
};
vertex VOut vs_vfmt_s16_w18(VInS16W18 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float3 cs = (float3(in.sc.xyz) + 1000.0f) / 2000.0f;
    float3 cu = float3(in.uc.xyz) / 2000.0f;
    o.col = float4(saturate(cs * 0.5f + cu * 0.5f), 1.0f);
    return o;
}
struct VInS8W18 {
    float2 pos [[attribute(0)]];
    char4 sc [[attribute(1)]];
    uchar4 uc [[attribute(2)]];
};
vertex VOut vs_vfmt_s8_w18(VInS8W18 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float3 cs = (float3(in.sc.xyz) + 128.0f) / 255.0f;
    float3 cu = float3(in.uc.xyz) / 255.0f;
    o.col = float4(saturate(cs * 0.5f + cu * 0.5f), 1.0f);
    return o;
}

// ---- 615: [[clip_distance]] [2] ----
struct VClipOutW18 {
    float4 pos [[position]];
    float2 uv;
    float clip_d [[clip_distance]] [2];
};
vertex VClipOutW18 vs_clip2_w18(uint vid [[vertex_id]]) {
    float2 p[6] = { float2(-1,-1), float2(1,-1), float2(1,1), float2(-1,-1), float2(1,1), float2(-1,1) };
    VClipOutW18 o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv = p[vid] * 0.5f + 0.5f;
    o.clip_d[0] = p[vid].x + p[vid].y + 0.4f;
    o.clip_d[1] = 0.6f - p[vid].x + p[vid].y;
    return o;
}
struct VClipInW18 {
    float2 uv;
};
fragment float4 fs_clip2_w18(VClipInW18 in [[stage_in]]) {
    return float4(in.uv.x, in.uv.y, 0.6f, 1.0f);
}

// ---- 616: Compute writes MTLDrawIndexedPrimitivesIndirectArguments ----
kernel void cs_gen_idx_indirect_w18(device uint *args [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        args[0] = 6u; // indexCount
        args[1] = 2u; // instanceCount
        args[2] = 0u; // indexStart
        args[3] = 2u; // baseVertex
        args[4] = 1u; // baseInstance
    }
}

// ---- 621: device atomic_uint min / max / cmpxchg (> 2^31) ----
kernel void cs_atomic_u32_minmax_w18(device atomic_uint *acc [[buffer(0)]],
                                     device uint *out [[buffer(1)]],
                                     uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) {
        uint v = 0x7FFFFFF0u + tid * 100u;
        atomic_fetch_min_explicit(&acc[0], v, memory_order_relaxed);
        atomic_fetch_max_explicit(&acc[1], v, memory_order_relaxed);
        if (tid == 3u) {
            uint exp1 = 0x80000001u;
            bool ok1 = atomic_compare_exchange_weak_explicit(&acc[2], &exp1, 0xCAFEBABEu, memory_order_relaxed, memory_order_relaxed);
            out[0] = ok1 ? 1u : 0u;
            out[1] = exp1;
            uint exp2 = 0x12345678u;
            bool ok2 = atomic_compare_exchange_weak_explicit(&acc[2], &exp2, 0xDEADBEEFu, memory_order_relaxed, memory_order_relaxed);
            out[2] = ok2 ? 1u : 0u;
            out[3] = exp2;
        }
    }
}

// ---- 622: Threadgroup parallel prefix sum across 32 threads ----
kernel void cs_tg_scan32_w18(device const uint *in [[buffer(0)]],
                             device uint *out [[buffer(1)]],
                             uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uint sdata[32];
    sdata[lid] = in[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint offset = 1u; offset < 32u; offset <<= 1u) {
        uint v = (lid >= offset) ? sdata[lid - offset] : 0u;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        sdata[lid] += v;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out[lid] = sdata[lid];
}

// ---- 623: simd_prefix_inclusive_product & exclusive_product ----
kernel void cs_simd_prefix_prod_w18(device uint *out [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]]) {
    int iv = (tid < 4u) ? (int(tid) + 2) : 1;
    float fv = (tid < 4u) ? (1.0f + float(tid) * 0.5f) : 1.0f;
    int inc_i = simd_prefix_inclusive_product(iv);
    int exc_i = simd_prefix_exclusive_product(iv);
    float inc_f = simd_prefix_inclusive_product(fv);
    float exc_f = simd_prefix_exclusive_product(fv);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(inc_i);
        out[tid * 4u + 1u] = uint(exc_i);
        out[tid * 4u + 2u] = uint(int(round(inc_f * 100.0f)));
        out[tid * 4u + 3u] = uint(int(round(exc_f * 100.0f)));
    }
}

// ---- 624: quad_shuffle_xor / up / down / quad_broadcast ----
kernel void cs_quad_ops_w18(device uint *out [[buffer(0)]],
                            uint tid [[thread_position_in_grid]]) {
    uint u = (tid & 3u) * 10u + 5u;
    float f = float(tid & 3u) * 1.5f + 0.25f;
    uint qx = quad_shuffle_xor(u, 1u);
    uint qu = quad_shuffle_up(u, 1u);
    uint qd = quad_shuffle_down(u, 1u);
    float qb = quad_broadcast(f, 2u);
    if (tid < 4u) {
        out[tid * 4u + 0u] = qx;
        out[tid * 4u + 1u] = (tid >= 1u) ? qu : 999u;
        out[tid * 4u + 2u] = (tid <= 2u) ? qd : 999u;
        out[tid * 4u + 3u] = uint(int(round(qb * 100.0f)));
    }
}

// ---- 625: 64-bit min / max / abs / clamp (int64_t & uint64_t) ----
kernel void cs_int64_minmax_abs_w18(device uint *out [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        int64_t sa = (int64_t(tid) - 4LL) * 3000000000LL;
        int64_t sb = (int64_t(3 - int(tid))) * 2000000000LL;
        int64_t smin = min(sa, sb);
        int64_t smax = max(sa, sb);
        int64_t sabs = abs(sa);
        int64_t scl = clamp(sa, -5000000000LL, 5000000000LL);
        uint64_t ua = uint64_t(tid + 1u) * 5000000000ULL;
        uint64_t ub = uint64_t(9u - tid) * 4000000000ULL;
        uint64_t umin = min(ua, ub);
        uint64_t umax = max(ua, ub);
        out[tid * 8u + 0u] = uint(uint64_t(smin) & 0xFFFFFFFFULL);
        out[tid * 8u + 1u] = uint(uint64_t(smin) >> 32);
        out[tid * 8u + 2u] = uint(uint64_t(smax) & 0xFFFFFFFFULL);
        out[tid * 8u + 3u] = uint(uint64_t(smax) >> 32);
        out[tid * 8u + 4u] = uint(uint64_t(sabs) & 0xFFFFFFFFULL);
        out[tid * 8u + 5u] = uint(uint64_t(scl) >> 32);
        out[tid * 8u + 6u] = uint(umin & 0xFFFFFFFFULL);
        out[tid * 8u + 7u] = uint(umax >> 32);
    }
}

// ---- 626: device int64_t* / uint64_t* SSBO load/store ----
kernel void cs_int64_ssbo_rw_w18(device const int64_t *in [[buffer(0)]],
                                 device uint64_t *out [[buffer(1)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        int64_t v = in[tid];
        out[tid] = uint64_t(v * 3LL + 0x100000005LL);
    }
}

// ---- 627: setBytes + non-zero buffer offset in compute ----
struct ParamsW18 {
    uint mul;
    uint add;
    uint xorv;
    uint pad;
};
kernel void cs_setbytes_offset_w18(constant ParamsW18 &p [[buffer(0)]],
                                   device const uint *in [[buffer(1)]],
                                   device uint *out [[buffer(2)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) {
        out[tid] = (in[tid] * p.mul + p.add) ^ p.xorv;
    }
}

// ---- 628: E2E HDR Bloom (RGBA16Float scene -> bright+blur compute -> tone-map composite) ----
fragment float4 fs_hdr_scene_w18(VOut in [[stage_in]]) {
    float2 d = in.uv - float2(0.5f, 0.5f);
    float r = length(d);
    float3 base = float3(0.2f + in.uv.x * 0.4f, 0.2f + in.uv.y * 0.4f, 0.5f);
    if (r < 0.22f) base += float3(3.5f, 2.5f, 1.0f);
    return float4(base, 1.0f);
}
kernel void cs_bloom_blur_w18(texture2d<float> hdr [[texture(0)]],
                              texture2d<float, access::write> bloom [[texture(1)]],
                              uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 64u && tid.y < 64u) {
        float3 acc = float3(0.0f);
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                uint2 p = uint2(clamp(int(tid.x) + dx, 0, 63), clamp(int(tid.y) + dy, 0, 63));
                float3 c = hdr.read(p).rgb;
                acc += max(c - float3(1.0f), float3(0.0f));
            }
        }
        bloom.write(float4(acc / 25.0f, 1.0f), tid);
    }
}
fragment float4 fs_tonemap_comp_w18(VOut in [[stage_in]],
                                    texture2d<float> hdr [[texture(0)]],
                                    texture2d<float> bloom [[texture(1)]],
                                    sampler s [[sampler(0)]]) {
    float3 c = hdr.sample(s, in.uv).rgb + bloom.sample(s, in.uv).rgb * 0.6f;
    float3 tm = c / (c + float3(1.0f)); // Reinhard tone mapping
    return float4(saturate(tm), 1.0f);
}

// ============================================================================
// Wave 19 Shaders (Tests 629..668) -> 680 Total
// ============================================================================

// ---- 629: frexp / ldexp / modf on scalar & float4 ----
fragment float4 fs_frexp_ldexp_modf_w19(VOut in [[stage_in]]) {
    float4 x = float4(in.uv.x * 7.3f + 0.25f, in.uv.y * 5.9f + 0.13f,
                      (in.uv.x + in.uv.y) * 3.7f + 0.41f, 2.75f);
    int4 e4;
    float4 m4 = frexp(x, e4);
    float4 r4 = ldexp(m4, e4 - int4(1));
    float4 ip4;
    float4 fr4 = modf(r4, ip4);
    int es;
    float ms = frexp(x.x + x.y, es);
    float ls = ldexp(ms, es - 2);
    float ips;
    float frs = modf(ls, ips);
    float3 col = float3(
        saturate(fr4.x * 0.5f + float(e4.x) * 0.1f + frs * 0.2f),
        saturate(fr4.y * 0.5f + ip4.y * 0.12f + m4.z * 0.25f),
        saturate(fr4.z * 0.4f + ip4.x * 0.08f + ips * 0.15f)
    );
    return float4(col, 1.0f);
}

// ---- 630: hadd / rhadd / absdiff / addsat / subsat on int4 & uint4 ----
fragment float4 fs_hadd_sat_w19(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f);
    int iy = int(in.uv.y * 64.0f);
    int4 a = int4(ix * 40000000 - 1200000000, iy * 40000000 - 1200000000,
                  (ix - iy) * 30000000, 1500000000);
    int4 b = int4(900000000, -1100000000, 1000000000, 1000000000);
    int4 ha = hadd(a, b);
    int4 rha = rhadd(a, b);
    uint4 ad = absdiff(a, b);
    int4 asat = addsat(a, b);
    int4 ssat = subsat(a, b);
    uint4 ua = uint4(uint(ix) * 0x04000001u, uint(iy) * 0x04000003u, 0xF0000000u, 0x10000000u);
    uint4 ub = uint4(0x80000005u, 0xC0000007u, 0x30000000u, 0x20000000u);
    uint4 uha = hadd(ua, ub);
    uint4 urha = rhadd(ua, ub);
    uint4 uas = addsat(ua, ub);
    uint4 uss = subsat(ua, ub);
    uint r = ((uint(ha.x) ^ uint(rha.y) ^ ad.z ^ uint(asat.w)) >> 24) & 0xFFu;
    uint g = ((uint(ssat.x) ^ uha.y ^ urha.z ^ uas.w) >> 24) & 0xFFu;
    uint bl = ((uss.x ^ uss.z ^ uas.x ^ uint(asat.y)) >> 24) & 0xFFu;
    return float4(float(r) / 255.0f, float(g) / 255.0f, float(bl) / 255.0f, 1.0f);
}

// ---- 631: 16-bit ushort4 / short4 bitops (clz, ctz, popcount, reverse_bits, rotate) ----
fragment float4 fs_u16_bitops_w19(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    ushort4 u = ushort4(ushort(x * 731u + 17u), ushort(y * 523u + 9u),
                        ushort((x ^ y) * 257u + 3u), ushort((x + y) * 997u + 1u));
    ushort4 c1 = clz(u);
    ushort4 c2 = ctz(u);
    ushort4 pc = popcount(u);
    ushort4 rv = reverse_bits(u);
    ushort4 rt = rotate(u, ushort4(3, 5, 7, 11));
    uint r = ((uint(c1.x) * 13u + uint(c2.y) * 17u + uint(rv.z >> 8)) & 0xFFu);
    uint g = ((uint(pc.x) * 15u + uint(rt.y >> 8) + uint(c1.w) * 9u) & 0xFFu);
    uint b = ((uint(rv.x >> 8) ^ uint(rt.z & 0xFFu) ^ uint(pc.w * 11u)) & 0xFFu);
    return float4(float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f, 1.0f);
}

// ---- 632: Signed int4 extract_bits & insert_bits with dynamic offset/count ----
fragment float4 fs_bitfield_signed_w19(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    int4 sv = int4(int(x * 0x1234567u) ^ int(0xA5A55A5Au),
                   int(y * 0x7654321u) ^ int(0xF0F00F0Fu),
                   int((x + y) * 0x1020304u) - 0x40000000,
                   int((x ^ y) * 0x3355779u) + 0x12345678);
    uint off = (x & 7u) + 2u;
    uint cnt = (y & 7u) + 4u;
    int4 ex = extract_bits(sv, off, cnt);
    int4 ins = insert_bits(sv, ex, (off + 5u) & 15u, cnt);
    uint r = (uint(ex.x + ex.y) ^ uint(ins.z >> 16)) & 0xFFu;
    uint g = (uint(ex.z - ex.w) ^ uint(ins.x >> 8)) & 0xFFu;
    uint b = (uint(ins.y ^ ins.w) >> 12) & 0xFFu;
    return float4(float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f, 1.0f);
}

// ---- 633: pack/unpack unorm4x8, snorm4x8, unorm2x16, snorm2x16 ----
fragment float4 fs_pack_unpack_all_w19(VOut in [[stage_in]]) {
    float4 u4 = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 0.5f * (in.uv.x + in.uv.y));
    float4 s4 = u4 * 2.0f - 1.0f;
    uint p_u48 = pack_float_to_unorm4x8(u4);
    uint p_s48 = pack_float_to_snorm4x8(s4);
    uint p_u216 = pack_float_to_unorm2x16(u4.xy);
    uint p_s216 = pack_float_to_snorm2x16(s4.zw);
    float4 d_u48 = unpack_unorm4x8_to_float(p_u48);
    float4 d_s48 = unpack_snorm4x8_to_float(p_s48) * 0.5f + 0.5f;
    float2 d_u216 = unpack_unorm2x16_to_float(p_u216);
    float2 d_s216 = unpack_snorm2x16_to_float(p_s216) * 0.5f + 0.5f;
    float3 col = float3(
        0.5f * d_u48.x + 0.25f * d_s48.y + 0.25f * d_u216.x,
        0.5f * d_u48.y + 0.25f * d_s48.z + 0.25f * d_u216.y,
        0.5f * d_u48.z + 0.25f * d_s216.x + 0.25f * d_s216.y
    );
    return float4(saturate(col), 1.0f);
}

// ---- 634: max3 / min3 / median3 on int4, uint4, half4, float4 ----
fragment float4 fs_min3_max3_med3_w19(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f) - 32;
    int iy = int(in.uv.y * 64.0f) - 32;
    int4 ia = int4(ix, iy, ix + iy, ix - iy);
    int4 ib = int4(iy * 2, -ix, 10, -15);
    int4 ic = int4(0, 12, -ix, iy);
    int4 imed = median3(ia, ib, ic);
    int4 imax = max3(ia, ib, ic);
    int4 imin = min3(ia, ib, ic);
    half4 ha = half4(half(in.uv.x), half(in.uv.y), 0.4h, 0.7h);
    half4 hb = half4(0.5h, half(1.0f - in.uv.x), half(in.uv.y), 0.2h);
    half4 hc = half4(half(in.uv.y), 0.3h, half(in.uv.x), 0.9h);
    half4 hmed = median3(ha, hb, hc);
    float3 col = float3(
        saturate(float(imed.x + imax.y + 64) / 128.0f * 0.5f + float(hmed.x) * 0.5f),
        saturate(float(imed.z - imin.w + 64) / 128.0f * 0.5f + float(hmed.y) * 0.5f),
        saturate(float(imax.z + imin.x + 64) / 128.0f * 0.5f + float(hmed.z) * 0.5f)
    );
    return float4(col, 1.0f);
}

// ---- 635: log10 / exp10 / fmod / step / smoothstep on float4 & half4 ----
fragment float4 fs_log10_exp10_fmod_w19(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x * 3.0f + 0.5f, in.uv.y * 3.0f + 0.5f,
                      (in.uv.x + in.uv.y) * 2.0f + 0.3f, 1.5f);
    float4 l10 = log10(v);
    float4 e10 = exp10(l10 * 0.4f);
    float4 fm = fmod(v * 2.3f + 0.17f, float4(1.3f, 1.7f, 1.1f, 0.9f));
    float4 sm = smoothstep(float4(0.15f), float4(0.85f), float4(in.uv.x, in.uv.y, in.uv.x * in.uv.y, 0.5f));
    float4 st = step(float4(0.37f, 0.61f, 0.53f, 0.5f), float4(in.uv.x, in.uv.y, 0.5f * (in.uv.x + in.uv.y), 0.6f));
    float3 col = float3(
        saturate(e10.x * 0.3f + fm.x * 0.3f + sm.x * 0.3f + st.x * 0.1f),
        saturate(e10.y * 0.3f + fm.y * 0.25f + sm.y * 0.3f + st.y * 0.1f),
        saturate(e10.z * 0.3f + fm.z * 0.3f + sm.z * 0.25f + st.z * 0.15f)
    );
    return float4(col, 1.0f);
}

// ---- 636: 4x4 matrix determinant, transpose, multiply & dynamic column indexing ----
fragment float4 fs_mat4_ops_w19(VOut in [[stage_in]]) {
    float a = 0.25f + in.uv.x * 0.5f;
    float b = 0.25f + in.uv.y * 0.5f;
    float4x4 m1 = float4x4(
        float4(1.0f,  0.2f * a, 0.1f,     0.0f),
        float4(-0.1f, 0.9f,     0.2f * b, 0.0f),
        float4(0.15f, -0.15f,   0.85f,    0.0f),
        float4(a * 0.2f, b * 0.2f, 0.1f,  1.0f)
    );
    float4x4 m2 = transpose(m1);
    float4x4 prod = m1 * m2;
    float d = determinant(m1);
    uint col_i = min(uint(in.uv.x * 4.0f), 3u);
    float4 c = prod[col_i];
    float4 v = prod * float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
    return float4(saturate(v.rgb * 0.4f + abs(c.rgb) * 0.3f + float3(d * 0.25f)), 1.0f);
}

// ---- 637: Non-inlined helpers returning struct & taking thread struct reference ----
struct HelperStateW19 {
    float3 acc;
    uint iter;
};
__attribute__((noinline))
static HelperStateW19 make_state_w19(float2 uv) {
    HelperStateW19 s;
    s.acc = float3(uv.x * 0.5f + 0.1f, uv.y * 0.5f + 0.1f, 0.2f);
    s.iter = 1u;
    return s;
}
__attribute__((noinline))
static void step_state_w19(thread HelperStateW19 &s, float k) {
    s.acc = float3(s.acc.y * 0.7f + k * 0.3f,
                   s.acc.z * 0.6f + s.acc.x * 0.4f,
                   s.acc.x * 0.5f + k * 0.4f);
    s.iter += 1u;
}
fragment float4 fs_struct_ref_helper_w19(VOut in [[stage_in]]) {
    HelperStateW19 st = make_state_w19(in.uv);
    step_state_w19(st, in.uv.x);
    step_state_w19(st, in.uv.y);
    return float4(saturate(st.acc + float3(float(st.iter) * 0.05f)), 1.0f);
}

// ---- 638: Nested struct + array inside constant buffer ----
struct InnerW19 {
    float4 tint;
    float scale;
    uint mode;
    float2 bias;
};
struct OuterW19 {
    InnerW19 items[4];
    float4 global_offset;
};
fragment float4 fs_nested_cbuf_w19(VOut in [[stage_in]],
                                   constant OuterW19 &u [[buffer(0)]]) {
    uint idx = min(uint(in.uv.x * 4.0f), 3u);
    InnerW19 it = u.items[idx];
    float3 c = it.tint.rgb * it.scale + float3(it.bias.x, it.bias.y, float(it.mode) * 0.1f) + u.global_offset.rgb;
    return float4(saturate(c * (0.5f + 0.5f * in.uv.y)), 1.0f);
}

// ---- 639: depthcube sample_compare across 6 faces ----
fragment float4 fs_depth_cube_cmp_w19(VOut in [[stage_in]],
                                      depthcube<float> dcube [[texture(0)]],
                                      sampler scmp [[sampler(0)]]) {
    uint cell = min(uint(in.uv.x * 3.0f), 2u) + (in.uv.y >= 0.5f ? 3u : 0u);
    float2 lc = float2(fract(in.uv.x * 3.0f) * 2.0f - 1.0f, fract(in.uv.y * 2.0f) * 2.0f - 1.0f) * 0.6f;
    float3 dir;
    if (cell == 0u)      dir = float3( 1.0f, lc.y, -lc.x);
    else if (cell == 1u) dir = float3(-1.0f, lc.y,  lc.x);
    else if (cell == 2u) dir = float3( lc.x,  1.0f, -lc.y);
    else if (cell == 3u) dir = float3( lc.x, -1.0f,  lc.y);
    else if (cell == 4u) dir = float3( lc.x, lc.y,  1.0f);
    else                 dir = float3(-lc.x, lc.y, -1.0f);
    float refz = 0.5f;
    float c = dcube.sample_compare(scmp, dir, refz);
    return float4(c * 0.8f + 0.1f, float(cell) / 6.0f, (1.0f - c) * 0.7f + 0.1f, 1.0f);
}

// ---- 640: texturecube gather (component::x & component::y) ----
fragment float4 fs_cube_gather_w19(VOut in [[stage_in]],
                                   texturecube<float> tcube [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    uint cell = min(uint(in.uv.x * 3.0f), 2u) + (in.uv.y >= 0.5f ? 3u : 0u);
    float2 lc = float2(fract(in.uv.x * 3.0f) * 2.0f - 1.0f, fract(in.uv.y * 2.0f) * 2.0f - 1.0f) * 0.5f;
    float3 dir;
    if (cell == 0u)      dir = float3( 1.0f, lc.y, -lc.x);
    else if (cell == 1u) dir = float3(-1.0f, lc.y,  lc.x);
    else if (cell == 2u) dir = float3( lc.x,  1.0f, -lc.y);
    else if (cell == 3u) dir = float3( lc.x, -1.0f,  lc.y);
    else if (cell == 4u) dir = float3( lc.x, lc.y,  1.0f);
    else                 dir = float3(-lc.x, lc.y, -1.0f);
    float4 gx = tcube.gather(s, dir, component::x);
    float4 gy = tcube.gather(s, dir, component::y);
    float r = 0.25f * (gx.x + gx.y + gx.z + gx.w);
    float g = 0.25f * (gy.x + gy.y + gy.z + gy.w);
    return float4(saturate(float3(r, g, float(cell) / 6.0f)), 1.0f);
}

// ---- 641: depth2d gather_compare with offset ----
fragment float4 fs_depth_2d_gather_cmp_w19(VOut in [[stage_in]],
                                           depth2d<float> dtex [[texture(0)]],
                                           sampler scmp [[sampler(0)]]) {
    float refz = 0.55f;
    float4 g0 = dtex.gather_compare(scmp, in.uv, refz);
    float4 g1 = dtex.gather_compare(scmp, in.uv, refz, int2(1, -1));
    float v0 = 0.25f * (g0.x + g0.y + g0.z + g0.w);
    float v1 = 0.25f * (g1.x + g1.y + g1.z + g1.w);
    return float4(v0, v1, 0.5f * (v0 + v1), 1.0f);
}

// ---- 642: texture3d sample with explicit level(lod) & int3 ConstOffset ----
fragment float4 fs_sample_3d_lod_off_w19(VOut in [[stage_in]],
                                         texture3d<float> t3d [[texture(0)]],
                                         sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, fract(in.uv.x * 0.7f + in.uv.y * 0.5f));
    float lod = (in.uv.x < 0.5f) ? 0.0f : 1.0f;
    float4 c = t3d.sample(s, uvw, level(lod), int3(1, -1, 0));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 643: texture1d_array sample with repeat/mirror sampler ----
fragment float4 fs_sample_1da_w19(VOut in [[stage_in]],
                                  texture1d_array<float> t1da [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.y * 4.0f), 3u);
    float4 c = t1da.sample(s, in.uv.x * 2.5f - 0.25f, sl);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 644: texture2d<uint/int, access::read_write> in-place compute RMW ----
kernel void cs_rw_tex_uint_sint_w19(texture2d<uint, access::read_write> tu [[texture(0)]],
                                    texture2d<int, access::read_write> ts [[texture(1)]],
                                    uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 32u && tid.y < 32u) {
        uint4 uv = tu.read(tid);
        tu.write(uint4(uv.x + tid.x * 3u + 5u, 0u, 0u, 0u), tid);
        int4 sv = ts.read(tid);
        ts.write(int4(sv.x - int(tid.x) * 4, sv.y + int(tid.y) * 5, 0, 0), tid);
    }
}
fragment float4 fs_read_rw_uint_sint_w19(VOut in [[stage_in]],
                                         texture2d<uint> tu [[texture(0)]],
                                         texture2d<int> ts [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint u = tu.read(p).x;
    int2 s = ts.read(p).xy;
    return float4(saturate(float(u & 255u) / 255.0f),
                  saturate(float(s.x + 256) / 512.0f),
                  saturate(float(s.y + 256) / 512.0f), 1.0f);
}

// ---- 645: texture2d_array<uint> write in compute + read in fragment ----
kernel void cs_write_2da_uint_w19(texture2d_array<uint, access::write> t [[texture(0)]],
                                  uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u && tid.z < 4u) {
        uint4 v = uint4(tid.x * 15u + tid.z * 5u, tid.y * 15u + tid.z * 10u,
                        (tid.x ^ tid.y) * 10u + tid.z * 25u, 255u);
        t.write(v, tid.xy, tid.z);
    }
}
fragment float4 fs_read_2da_uint_w19(VOut in [[stage_in]],
                                     texture2d_array<uint> t [[texture(0)]]) {
    uint sl = min(uint(in.uv.x * 2.0f), 1u) + (in.uv.y >= 0.5f ? 2u : 0u);
    uint2 p = min(uint2(fract(in.uv * 2.0f) * 16.0f), uint2(15u));
    uint4 v = t.read(p, sl);
    return float4(float3(v.xyz) / 255.0f, 1.0f);
}

// ---- 646 / 647: RGBA16Unorm/RG16Unorm RT + RGBA16Snorm/RG16Snorm sample ----
fragment float4 fs_write_16u_rt_w19(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.9f + 0.05f, in.uv.y * 0.9f + 0.05f, (1.0f - in.uv.x) * 0.8f + 0.1f, 1.0f);
}
fragment float4 fs_sample_two_norm16_w19(VOut in [[stage_in]],
                                         texture2d<float> t0 [[texture(0)]],
                                         texture2d<float> t1 [[texture(1)]],
                                         sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float2 b = t1.sample(s, in.uv).rg;
    return float4(saturate(a.rgb * 0.5f + float3(b.x, b.y, 0.5f * (b.x + b.y)) * 0.5f), 1.0f);
}
fragment float4 fs_sample_two_snorm16_w19(VOut in [[stage_in]],
                                          texture2d<float> t0 [[texture(0)]],
                                          texture2d<float> t1 [[texture(1)]],
                                          sampler s [[sampler(0)]]) {
    float3 a = t0.sample(s, in.uv).rgb * 0.5f + 0.5f;
    float2 b = t1.sample(s, in.uv).rg * 0.5f + 0.5f;
    return float4(saturate(a * 0.5f + float3(b.x, b.y, 0.5f * (b.x + b.y)) * 0.5f), 1.0f);
}

// ---- 648: RGB10A2Uint + R16Uint + R16Sint read ----
fragment float4 fs_read_int_fmts_w19(VOut in [[stage_in]],
                                     texture2d<uint> t10 [[texture(0)]],
                                     texture2d<uint> tu16 [[texture(1)]],
                                     texture2d<int> ts16 [[texture(2)]]) {
    uint2 p = min(uint2(in.uv * 16.0f), uint2(15u));
    uint4 a = t10.read(p);
    uint u = tu16.read(p).x;
    int s = ts16.read(p).x;
    float r = saturate(float(a.x) / 1023.0f * 0.5f + float(u) / 65535.0f * 0.5f);
    float g = saturate(float(a.y) / 1023.0f * 0.5f + (float(s) + 32768.0f) / 65535.0f * 0.5f);
    float b = saturate(float(a.z) / 1023.0f * 0.7f + float(a.w) / 3.0f * 0.3f);
    return float4(r, g, b, 1.0f);
}

// ---- 649 / 651: Buffer readback compute ----
kernel void cs_copy_u32_buf_w19(device const uint *src [[buffer(0)]],
                                device uint *dst [[buffer(1)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid < 64u) dst[tid] = src[tid];
}

// ---- 650: Sample 2D array slices ----
fragment float4 fs_sample_2da_4slices_w19(VOut in [[stage_in]],
                                          texture2d_array<float> t [[texture(0)]],
                                          sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 2.0f), 1u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float2 uv = fract(in.uv * 2.0f);
    return float4(t.sample(s, uv, sl).rgb, 1.0f);
}

// ---- 652: Texture queries on texture1d, texture1d_array, depth2d_array, depthcube ----
fragment float4 fs_query_dims_all_w19(VOut in [[stage_in]],
                                      texture1d<float> t1d [[texture(0)]],
                                      texture1d_array<float> t1da [[texture(1)]],
                                      depth2d_array<float> d2da [[texture(2)]],
                                      depthcube<float> dcb [[texture(3)]]) {
    uint a = t1d.get_width();
    uint b = t1da.get_width() + t1da.get_array_size();
    uint c = d2da.get_width(0) + d2da.get_height(0) + d2da.get_array_size() + d2da.get_num_mip_levels();
    uint d = dcb.get_width(0) + dcb.get_height(0) + dcb.get_num_mip_levels();
    return float4(saturate(float(a) / 64.0f),
                  saturate(float(b) / 64.0f),
                  saturate(float(c + d) / 128.0f), 1.0f);
}

// ---- 653: Vertex format Int1010102Normalized & UInt1010102Normalized ----
struct VIn1010102W19 {
    float2 pos [[attribute(0)]];
    float4 sn [[attribute(1)]];
    float4 un [[attribute(2)]];
};
vertex VOut vs_vfmt_1010102_w19(VIn1010102W19 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(saturate((in.sn.rgb * 0.5f + 0.5f) * 0.5f + in.un.rgb * 0.5f), 1.0f);
    return o;
}

// ---- 654: Vertex format Short2Normalized, UShort4Normalized, Half3 ----
struct VInMixedNormW19 {
    float2 pos [[attribute(0)]];
    float4 u4n [[attribute(1)]];
    half3 h3 [[attribute(2)]];
};
vertex VOut vs_vfmt_mixed_norm_w19(VInMixedNormW19 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(saturate(in.u4n.rgb * 0.5f + float3(in.h3) * 0.5f), 1.0f);
    return o;
}

// ---- 655 / 656 / 657 / 659 / 660: Simple colored vertex + point size ----
struct VInPosColW19 {
    float3 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_pos3_col_w19(VInPosColW19 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 1.0f);
    o.uv = float2(0.0f);
    o.col = in.col;
    return o;
}
struct VPtOutW19 {
    float4 pos [[position]];
    float psize [[point_size]];
    float4 col;
};
vertex VPtOutW19 vs_pt_col_w19(VInPosColW19 in [[stage_in]]) {
    VPtOutW19 o;
    o.pos = float4(in.pos, 1.0f);
    o.psize = 5.0f;
    o.col = in.col;
    return o;
}
fragment float4 fs_pt_col_w19(VPtOutW19 in [[stage_in]]) {
    return in.col;
}

// ---- 658: 2-MRT with distinct writeMask per attachment ----
struct Mrt2OutW19 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};
fragment Mrt2OutW19 fs_mrt2_mask_w19(VOut in [[stage_in]]) {
    Mrt2OutW19 o;
    o.c0 = float4(in.uv.x, 0.9f, in.uv.y, 1.0f);
    o.c1 = float4(0.9f, in.uv.x, 0.9f, 0.5f + 0.5f * in.uv.y);
    return o;
}
fragment float4 fs_mrt2_combine_w19(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    return float4(saturate(a.rgb * 0.5f + float3(b.r, b.g, b.a) * 0.5f), 1.0f);
}

// ---- 660: Read back depth texture ----
fragment float4 fs_depth_vis_w19(VOut in [[stage_in]],
                                 depth2d<float> dtex [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 64.0f), uint2(63u));
    float d = dtex.read(p);
    return float4(d, d * 0.5f, 1.0f - d, 1.0f);
}

// ---- 661: device atomic_uint sub, and, or, xor, exchange ----
kernel void cs_atomic_u32_ops_w19(device atomic_uint *acc [[buffer(0)]],
                                  device uint *out [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        atomic_fetch_sub_explicit(&acc[0], tid + 1u, memory_order_relaxed);
        atomic_fetch_and_explicit(&acc[1], ~(1u << (tid * 2u)), memory_order_relaxed);
        atomic_fetch_or_explicit(&acc[2], 1u << tid, memory_order_relaxed);
        atomic_fetch_xor_explicit(&acc[3], (tid + 1u) * 0x11u, memory_order_relaxed);
        if (tid == 7u) {
            out[0] = atomic_exchange_explicit(&acc[4], 0xCAFEBABEu, memory_order_relaxed);
            out[1] = atomic_load_explicit(&acc[4], memory_order_relaxed);
        }
    }
}

// ---- 662: threadgroup atomic_uint 16-bin histogram ----
kernel void cs_tg_hist_w19(device const uint *in [[buffer(0)]],
                           device uint *out [[buffer(1)]],
                           uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint bins[16];
    if (lid < 16u) {
        atomic_store_explicit(&bins[lid], 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 64u) {
        uint b = in[lid] & 15u;
        atomic_fetch_add_explicit(&bins[b], 1u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        out[lid] = atomic_load_explicit(&bins[lid], memory_order_relaxed);
    }
}

// ---- 663: simd_shuffle_rotate_up & simd_shuffle_rotate_down ----
kernel void cs_simd_rot_w19(device uint *out [[buffer(0)]],
                            uint tid [[thread_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]],
                            uint sgsz [[threads_per_simdgroup]]) {
    // Use values that are invariant across subgroup sizes >= 4 for lanes 0..3
    // by testing rotate_up(1) on lanes 1..3 and rotate_down(1) on lanes 0..2
    uint u = (lane + 1u) * 10u;
    float f = float(lane + 1u) * 1.5f;
    uint ru = simd_shuffle_rotate_up(u, 1u);
    uint rd = simd_shuffle_rotate_down(u, 1u);
    float fru = simd_shuffle_rotate_up(f, 1u);
    float frd = simd_shuffle_rotate_down(f, 1u);
    if (tid < 4u && sgsz >= 4u) {
        // For lane 0, rotate_up wraps from sgsz-1 (subgroup-size dependent), so normalize lane 0 to 0
        out[tid * 4u + 0u] = (lane > 0u) ? ru : 0u;
        out[tid * 4u + 1u] = (lane < 3u) ? rd : 0u;
        out[tid * 4u + 2u] = (lane > 0u) ? uint(int(round(fru * 10.0f))) : 0u;
        out[tid * 4u + 3u] = (lane < 3u) ? uint(int(round(frd * 10.0f))) : 0u;
    }
}

// ---- 664: simd_ballot, simd_all, simd_any, simd_broadcast_first, simd_broadcast ----
kernel void cs_simd_vote_w19(device uint *out [[buffer(0)]],
                             uint tid [[thread_position_in_grid]]) {
    bool pred = ((tid & 3u) == 1u) || ((tid & 3u) == 3u);
    bool b_all = simd_all(tid < 64u);
    bool b_any = simd_any(pred);
    uint64_t bal = uint64_t(simd_ballot(pred));
    uint v = (tid & 3u) * 100u + 7u;
    uint bf = simd_broadcast_first(v);
    uint b2 = simd_broadcast(v, 2u);
    if (tid < 4u) {
        out[tid * 4u + 0u] = (b_all ? 1u : 0u) | (b_any ? 2u : 0u);
        out[tid * 4u + 1u] = uint(bal & 0xFu);
        out[tid * 4u + 2u] = bf;
        out[tid * 4u + 3u] = b2;
    }
}

// ---- 665: quad_sum, quad_broadcast, quad_shuffle_xor on float & int ----
kernel void cs_quad_sum_f32_i32_w19(device uint *out [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]]) {
    uint q = tid & 3u;
    int iv = int(q) * 5 - 3;
    float fv = float(q) * 1.25f + 0.5f;
    int qs_i = quad_sum(iv);
    float qs_f = quad_sum(fv);
    int qb_i = quad_broadcast(iv, 2u);
    float qx_f = quad_shuffle_xor(fv, 3u);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(qs_i);
        out[tid * 4u + 1u] = uint(int(round(qs_f * 100.0f)));
        out[tid * 4u + 2u] = uint(qb_i);
        out[tid * 4u + 3u] = uint(int(round(qx_f * 100.0f)));
    }
}

// ---- 666: 64-bit bitwise (&, |, ^, ~) and shifts (<<, >> logical & arithmetic across 32-bit boundary) ----
kernel void cs_int64_bit_shift_w19(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        uint64_t a = (uint64_t(0x80000001u + tid * 0x11111111u) << 32) | uint64_t(0x12345678u + tid * 99u);
        uint64_t b = (uint64_t(0x0F0F0F0Fu) << 32) | uint64_t(0xF0F0F0F0u);
        uint sh = tid * 5u + 3u; // 3, 8, 13, 18, 23, 28, 33, 38 (crosses 32!)
        uint64_t bw = ((a & b) ^ (~a | b));
        uint64_t sl = a << sh;
        uint64_t sr_u = a >> sh;
        int64_t sr_s = int64_t(a) >> sh;
        out[tid * 8u + 0u] = uint(bw & 0xFFFFFFFFULL);
        out[tid * 8u + 1u] = uint(bw >> 32);
        out[tid * 8u + 2u] = uint(sl & 0xFFFFFFFFULL);
        out[tid * 8u + 3u] = uint(sl >> 32);
        out[tid * 8u + 4u] = uint(sr_u & 0xFFFFFFFFULL);
        out[tid * 8u + 5u] = uint(sr_u >> 32);
        out[tid * 8u + 6u] = uint(uint64_t(sr_s) & 0xFFFFFFFFULL);
        out[tid * 8u + 7u] = uint(uint64_t(sr_s) >> 32);
    }
}

// ---- 667: 64-bit multiplication & signed/unsigned comparisons in branches ----
kernel void cs_int64_mul_cmp_w19(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        int64_t sa = (int64_t(tid) - 4LL) * 0x100000003LL + 17LL;
        int64_t sb = (int64_t(tid) - 2LL) * 0x20000001LL - 5LL;
        int64_t prod = sa * sb;
        uint64_t ua = uint64_t(sa);
        uint64_t ub = uint64_t(sb);
        uint flags = 0u;
        if (sa < sb) flags |= 1u;
        if (sa <= sb) flags |= 2u;
        if (sa > sb) flags |= 4u;
        if (sa == sb) flags |= 8u;
        if (ua < ub) flags |= 16u;
        if (ua > ub) flags |= 32u;
        if (prod < 0LL) flags |= 64u;
        out[tid * 4u + 0u] = uint(uint64_t(prod) & 0xFFFFFFFFULL);
        out[tid * 4u + 1u] = uint(uint64_t(prod) >> 32);
        out[tid * 4u + 2u] = flags;
        out[tid * 4u + 3u] = (sa != sb) ? 1u : 0u;
    }
}

// ---- 668: E2E compute mipmap downsample chain + explicit level() sample ----
fragment float4 fs_proc_scene_w19(VOut in [[stage_in]]) {
    uint cx = uint(in.uv.x * 8.0f);
    uint cy = uint(in.uv.y * 8.0f);
    float chk = ((cx ^ cy) & 1u) ? 0.85f : 0.2f;
    return float4(chk * (0.3f + 0.7f * in.uv.x), chk * (0.3f + 0.7f * in.uv.y), 1.0f - chk * 0.5f, 1.0f);
}
kernel void cs_downsample_2x2_w19(texture2d<float> src [[texture(0)]],
                                  texture2d<float, access::write> dst [[texture(1)]],
                                  uint2 tid [[thread_position_in_grid]]) {
    uint w = dst.get_width();
    uint h = dst.get_height();
    if (tid.x < w && tid.y < h) {
        uint2 p = tid * 2u;
        float4 c = 0.25f * (src.read(p + uint2(0, 0)) + src.read(p + uint2(1, 0)) +
                            src.read(p + uint2(0, 1)) + src.read(p + uint2(1, 1)));
        dst.write(c, tid);
    }
}
fragment float4 fs_sample_3mips_w19(VOut in [[stage_in]],
                                    texture2d<float> tex [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.333f) ? 0.0f : ((in.uv.x < 0.666f) ? 1.0f : 2.0f);
    return float4(tex.sample(s, in.uv, level(lod)).rgb, 1.0f);
}

// ============================================================================
// Wave 20 Shaders (Tests 669..708) -> 720 Total
// ============================================================================

// ---- 669: 8-bit uchar4 & char4 arithmetic, bitwise, shift, min/max/clamp ----
fragment float4 fs_u8_s8_vec_w20(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    uchar4 ua = uchar4(uchar(x * 3u + 10u), uchar(y * 3u + 20u), uchar((x + y) * 2u), uchar(x ^ y));
    uchar4 ub = uchar4(uchar(45u), uchar(90u), uchar(120u), uchar(17u));
    uchar4 uadd = ua + ub;
    uchar4 uxor = (ua ^ ub) | uchar4(3u);
    uchar4 ucl = clamp(uadd, uchar4(20u), uchar4(220u));
    char4 sa = char4(char(int(x) * 3 - 96), char(int(y) * 3 - 96), char(int(x) - int(y)), char(-40));
    char4 sb = char4(char(25), char(-35), char(15), char(60));
    char4 smn = min(sa, sb);
    char4 smx = max(sa, sb);
    char4 ssh = smn >> char4(2);
    float r = float(ucl.x) / 255.0f * 0.5f + float(uxor.y) / 255.0f * 0.5f;
    float g = (float(int(smx.x) + 128) / 255.0f) * 0.5f + (float(int(ssh.y) + 128) / 255.0f) * 0.5f;
    float b = float(ucl.z) / 255.0f * 0.5f + (float(int(smn.z) + 128) / 255.0f) * 0.5f;
    return float4(saturate(float3(r, g, b)), 1.0f);
}

// ---- 670: 16-bit signed short4 arithmetic, arithmetic shift, abs, min/max/clamp ----
fragment float4 fs_s16_vec_w20(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f) - 32;
    int iy = int(in.uv.y * 64.0f) - 32;
    short4 a = short4(short(ix * 400), short(iy * 400), short((ix + iy) * 200), short(-12345));
    short4 b = short4(short(5000), short(-6000), short(3000), short(7000));
    short4 sum = a + b;
    short4 dif = a - b;
    short4 sh = dif >> short4(3);
    short4 ab = abs(a);
    short4 cl = clamp(sum, short4(-8000), short4(8000));
    float r = saturate(float(int(cl.x) + 8000) / 16000.0f);
    float g = saturate(float(int(sh.y) + 4000) / 8000.0f);
    float b_c = saturate(float(int(ab.z)) / 16000.0f);
    return float4(r, g, b_c, 1.0f);
}

// ---- 671: half4 transcendentals (sin, cos, tan, exp2, log2, pow, sqrt, rsqrt, atan2) ----
fragment float4 fs_half4_trans_w20(VOut in [[stage_in]]) {
    half4 x = half4(half(in.uv.x * 1.2f + 0.15f), half(in.uv.y * 1.2f + 0.15f),
                    half((in.uv.x + in.uv.y) * 0.6f + 0.2f), 0.75h);
    half4 sc = sin(x) * 0.25h + cos(x) * 0.25h + half4(0.5h);
    half4 el = exp2(x * 0.5h) * 0.2h + log2(x + half4(0.5h)) * 0.2h;
    half4 sr = sqrt(x) * 0.3h + rsqrt(x + half4(0.25h)) * 0.15h;
    half2 at = atan2(x.xy, half2(0.8h, 0.9h)) * 0.3h + half2(0.2h);
    float3 col = float3(float(sc.x * 0.4h + el.x + at.x * 0.2h),
                        float(sc.y * 0.4h + sr.y + at.y * 0.2h),
                        float(el.z + sr.z));
    return float4(saturate(col), 1.0f);
}

// ---- 672: signed int4 abs/min/max/clamp + short4 hadd/rhadd + uchar4 absdiff ----
fragment float4 fs_int_vec_abs_hadd_w20(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f) - 32;
    int iy = int(in.uv.y * 64.0f) - 32;
    int4 a = int4(ix * 5, iy * 5, (ix - iy) * 3, -40);
    int4 b = int4(-20, 30, -15, 25);
    int4 ab = abs(a);
    int4 cl = clamp(a + b, int4(-100), int4(100));
    short4 sa = short4(short(ix * 100), short(iy * 100), short(ix * 50), short(-2000));
    short4 sb = short4(short(1500), short(-1500), short(500), short(3000));
    short4 sh = hadd(sa, sb);
    short4 srh = rhadd(sa, sb);
    uchar4 ua = uchar4(uchar(in.uv.x * 200.0f), uchar(in.uv.y * 200.0f), 120u, 40u);
    uchar4 ub = uchar4(100u, 80u, uchar(in.uv.x * 240.0f), uchar(in.uv.y * 240.0f));
    uchar4 ad = absdiff(ua, ub);
    float r = saturate(float(ab.x) / 200.0f * 0.5f + float(cl.y + 100) / 200.0f * 0.5f);
    float g = saturate(float(int(sh.x) + 4000) / 8000.0f * 0.5f + float(int(srh.y) + 4000) / 8000.0f * 0.5f);
    float bl = saturate(float(ad.x + ad.z) / 400.0f);
    return float4(r, g, bl, 1.0f);
}

// ---- 673: fast:: math namespace (fast::normalize, length, distance, sin, cos, exp, log, powr) ----
fragment float4 fs_fast_math_w20(VOut in [[stage_in]]) {
    float3 a = float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.75f);
    float3 n = fast::normalize(a);
    float l = fast::length(a);
    float d = fast::distance(n, float3(0.3f, -0.4f, 0.8f));
    float2 sc = fast::sin(in.uv * 3.0f) * 0.25f + fast::cos(in.uv * 3.0f) * 0.25f + 0.5f;
    float el = fast::exp(in.uv.x * 0.5f) * 0.2f + fast::log(in.uv.y + 1.0f) * 0.3f;
    float pr = fast::powr(in.uv.x + 0.2f, 1.4f) * 0.3f;
    return float4(saturate(float3(sc.x * 0.5f + el * 0.5f, sc.y * 0.5f + pr, (l + d) * 0.25f)), 1.0f);
}

// ---- 674: pack_half_to_* & unpack_*_to_half ----
fragment float4 fs_pack_unpack_half_w20(VOut in [[stage_in]]) {
    half4 u4 = half4(half(in.uv.x), half(in.uv.y), half(1.0f - in.uv.x), 0.5h);
    half4 s4 = u4 * 2.0h - 1.0h;
    uint p1 = pack_half_to_unorm4x8(u4);
    uint p2 = pack_half_to_snorm4x8(s4);
    uint p3 = pack_half_to_unorm2x16(u4.xy);
    uint p4 = pack_half_to_snorm2x16(s4.zw);
    half4 d1 = unpack_unorm4x8_to_half(p1);
    half4 d2 = unpack_snorm4x8_to_half(p2) * 0.5h + 0.5h;
    half2 d3 = unpack_unorm2x16_to_half(p3);
    half2 d4 = unpack_snorm2x16_to_half(p4) * 0.5h + 0.5h;
    float3 col = float3(
        float(d1.x * 0.5h + d2.y * 0.25h + d3.x * 0.25h),
        float(d1.y * 0.5h + d2.z * 0.25h + d3.y * 0.25h),
        float(d1.z * 0.5h + d4.x * 0.25h + d4.y * 0.25h)
    );
    return float4(saturate(col), 1.0f);
}

// ---- 675: half non-square matrices (half2x3, half3x2, half4x3) ----
fragment float4 fs_half_nonsquare_mat_w20(VOut in [[stage_in]]) {
    half2 uv = half2(in.uv);
    half2x3 m23 = half2x3(half3(0.7h, 0.2h, 0.1h), half3(0.1h, 0.6h, 0.4h));
    half3x2 m32 = transpose(m23);
    half2x2 prod = m32 * m23;
    half2 v2 = prod * uv;
    half4x3 m43 = half4x3(half3(0.5h, 0.1h, 0.2h), half3(0.1h, 0.5h, 0.1h),
                          half3(0.2h, 0.2h, 0.5h), half3(0.1h, 0.1h, 0.1h));
    half3 v3 = m43 * half4(uv.x, uv.y, v2.x, 1.0h);
    return float4(saturate(float3(v3) + float3(float(v2.y) * 0.2f)), 1.0f);
}

// ---- 676: while + do-while + switch inside loop with break/continue ----
fragment float4 fs_complex_cfg_w20(VOut in [[stage_in]]) {
    int n = int(in.uv.x * 8.0f) + 1;
    int m = int(in.uv.y * 6.0f);
    float3 acc = float3(0.0f);
    int i = 0;
    while (i < n) {
        i += 1;
        if (i == 3) continue;
        switch ((i + m) & 3) {
            case 0: acc.x += 0.12f; break;
            case 1: acc.y += 0.14f; break;
            case 2: acc.z += 0.16f; break;
            default: acc += float3(0.05f, 0.04f, 0.06f); break;
        }
        if (acc.x + acc.y > 0.7f) break;
    }
    int k = 0;
    do {
        acc.z += 0.03f;
        k += 1;
    } while (k < (m & 3));
    return float4(saturate(acc), 1.0f);
}

// ---- 677: Local array of structs in thread memory dynamically indexed ----
struct LocalElemW20 {
    float2 val;
    float weight;
    uint tag;
};
fragment float4 fs_local_struct_arr_w20(VOut in [[stage_in]]) {
    LocalElemW20 arr[4];
    for (uint i = 0u; i < 4u; ++i) {
        arr[i].val = float2(float(i + 1u) * 0.2f, float(4u - i) * 0.2f);
        arr[i].weight = 0.5f + float(i) * 0.15f;
        arr[i].tag = i * 3u + 1u;
    }
    uint idx = min(uint(in.uv.x * 4.0f), 3u);
    uint idx2 = min(uint(in.uv.y * 4.0f), 3u);
    arr[idx].val.x += in.uv.y * 0.25f;
    LocalElemW20 e = arr[idx2];
    return float4(saturate(float3(e.val.x * e.weight, e.val.y * e.weight, float(e.tag) / 12.0f)), 1.0f);
}

// ---- 678: Fragment [[depth(any)]] custom depth output ----
struct FragDepthOutW20 {
    float4 color [[color(0)]];
    float depth [[depth(any)]];
};
fragment FragDepthOutW20 fs_write_depth_w20(VOut in [[stage_in]]) {
    FragDepthOutW20 o;
    o.color = float4(0.9f, 0.25f, 0.2f, 1.0f);
    o.depth = in.uv.x * 0.8f + 0.1f; // linear depth ramp 0.1 .. 0.9
    return o;
}

// ---- 679: texturecube sample with bias & gradientcube ----
fragment float4 fs_cube_bias_grad_w20(VOut in [[stage_in]],
                                      texturecube<float> tcube [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float2 p = (in.uv * 2.0f - 1.0f) * 0.45f;
    float3 dir = normalize(float3(p.x, p.y, 1.0f));
    if (in.uv.x < 0.5f) {
        return float4(tcube.sample(s, dir, bias(2.0f)).rgb, 1.0f);
    } else {
        float3 ddx = float3(0.18f, 0.0f, 0.0f);
        float3 ddy = float3(0.0f, 0.18f, 0.0f);
        return float4(tcube.sample(s, dir, gradientcube(ddx, ddy)).rgb, 1.0f);
    }
}

// ---- 680: texturecube write in compute + sample all 6 faces in fragment ----
kernel void cs_write_cube_w20(texturecube<float, access::write> tcube [[texture(0)]],
                              uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u && tid.z < 6u) {
        float r = (float(tid.x) / 15.0f) * 0.7f + 0.15f;
        float g = (float(tid.y) / 15.0f) * 0.7f + 0.15f;
        float b = float(tid.z) / 5.0f;
        tcube.write(float4(r, g, b, 1.0f), tid.xy, tid.z);
    }
}
fragment float4 fs_sample_cube_6faces_w20(VOut in [[stage_in]],
                                          texturecube<float> tcube [[texture(0)]],
                                          sampler s [[sampler(0)]]) {
    uint cell = min(uint(in.uv.x * 3.0f), 2u) + (in.uv.y >= 0.5f ? 3u : 0u);
    float2 lc = float2(fract(in.uv.x * 3.0f) * 2.0f - 1.0f, fract(in.uv.y * 2.0f) * 2.0f - 1.0f) * 0.7f;
    float3 dir;
    if (cell == 0u)      dir = float3( 1.0f, lc.y, -lc.x);
    else if (cell == 1u) dir = float3(-1.0f, lc.y,  lc.x);
    else if (cell == 2u) dir = float3( lc.x,  1.0f, -lc.y);
    else if (cell == 3u) dir = float3( lc.x, -1.0f,  lc.y);
    else if (cell == 4u) dir = float3( lc.x, lc.y,  1.0f);
    else                 dir = float3(-lc.x, lc.y, -1.0f);
    return float4(tcube.sample(s, dir).rgb, 1.0f);
}

// ---- 681: texture2d_array sample with bias+offset and level+offset ----
fragment float4 fs_sample_2da_bias_off_w20(VOut in [[stage_in]],
                                           texture2d_array<float> tex [[texture(0)]],
                                           sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    if (in.uv.y < 0.5f) {
        return float4(tex.sample(s, in.uv, sl, bias(1.0f), int2(1, -1)).rgb, 1.0f);
    } else {
        return float4(tex.sample(s, in.uv, sl, level(1.0f), int2(-1, 1)).rgb, 1.0f);
    }
}

// ---- 682: texture2d_ms<float> get_num_samples() + read(coord, sample) ----
fragment float4 fs_msaa_read_w20(VOut in [[stage_in]],
                                 texture2d_ms<float> ms [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 64.0f), uint2(63u));
    uint ns = ms.get_num_samples();
    float3 acc = float3(0.0f);
    for (uint s = 0u; s < ns; ++s) {
        acc += ms.read(p, s).rgb;
    }
    return float4(saturate(acc / max(float(ns), 1.0f)), 1.0f);
}

// ---- 683: texture3d sample with gradient3d ----
fragment float4 fs_sample_3d_grad_w20(VOut in [[stage_in]],
                                      texture3d<float> t3d [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, fract(in.uv.x + in.uv.y));
    float3 dx = (in.uv.x < 0.5f) ? float3(0.02f, 0.0f, 0.0f) : float3(0.35f, 0.0f, 0.0f);
    float3 dy = (in.uv.x < 0.5f) ? float3(0.0f, 0.02f, 0.0f) : float3(0.0f, 0.35f, 0.0f);
    return float4(t3d.sample(s, uvw, gradient3d(dx, dy)).rgb, 1.0f);
}

// ---- 684: Format-reinterpreted texture view (R32Uint -> R32Float) ----
fragment float4 fs_sample_r32f_view_w20(VOut in [[stage_in]],
                                        texture2d<float> tf [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 16.0f), uint2(15u));
    float v = tf.read(p).r;
    return float4(saturate(v), saturate(v * 0.5f), saturate(1.0f - v), 1.0f);
}

// ---- 686: RGBA8Snorm render target + sample ----
fragment float4 fs_write_snorm8_w20(VOut in [[stage_in]]) {
    return float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, (in.uv.x - in.uv.y), 1.0f);
}
fragment float4 fs_sample_snorm8_w20(VOut in [[stage_in]],
                                     texture2d<float> t [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float3 v = t.sample(s, in.uv).rgb * 0.5f + 0.5f;
    return float4(saturate(v), 1.0f);
}

// ---- 687: Integer render targets (R32Sint & RG16Sint) + fragment read ----
fragment int4 fs_write_r32s_w20(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 32.0f) - 16;
    int iy = int(in.uv.y * 32.0f) - 16;
    return int4(ix * 1000 + iy * 50, 0, 0, 1);
}
fragment int4 fs_write_rg16s_w20(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 32.0f) - 16;
    int iy = int(in.uv.y * 32.0f) - 16;
    return int4(ix * 600, iy * 600, 0, 1);
}
fragment float4 fs_read_int_rts_w20(VOut in [[stage_in]],
                                    texture2d<int> t0 [[texture(0)]],
                                    texture2d<int> t1 [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    int r0 = t0.read(p).x;
    int2 rg1 = t1.read(p).xy;
    return float4(saturate(float(r0 + 20000) / 40000.0f),
                  saturate(float(rg1.x + 12000) / 24000.0f),
                  saturate(float(rg1.y + 12000) / 24000.0f), 1.0f);
}

// ---- 688: HDR RGBA16Float blend + tone map ----
fragment float4 fs_hdr_tonemap_w20(VOut in [[stage_in]],
                                   texture2d<float> hdr [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    float3 c = hdr.sample(s, in.uv).rgb;
    return float4(saturate(c / (c + float3(1.0f))), 1.0f);
}

// ---- 690 / 691: Sample mip 1 of 2D texture & sample 3D texture ----
fragment float4 fs_sample_mip1_w20(VOut in [[stage_in]],
                                   texture2d<float> t [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    return float4(t.sample(s, in.uv, level(1.0f)).rgb, 1.0f);
}
fragment float4 fs_sample_3d_z_w20(VOut in [[stage_in]],
                                   texture3d<float> t [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    float z = (in.uv.x < 0.5f) ? 0.375f : 0.625f;
    return float4(t.sample(s, float3(in.uv.x, in.uv.y, z)).rgb, 1.0f);
}
fragment float4 fs_sample_2da_mip2_w20(VOut in [[stage_in]],
                                       texture2d_array<float> t [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 2.0f), 1u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float2 uv = fract(in.uv * 2.0f);
    return float4(t.sample(s, uv, sl, level(2.0f)).rgb, 1.0f);
}

// ---- 693: Vertex formats UChar2Normalized, Char2Normalized, Int2, UInt2 ----
struct VInFmtW20 {
    float2 pos [[attribute(0)]];
    float2 u2n [[attribute(1)]];
    float2 c2n [[attribute(2)]];
    int2 i2 [[attribute(3)]];
    uint2 u2 [[attribute(4)]];
};
vertex VOut vs_vfmt_w20(VInFmtW20 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float r = saturate(in.u2n.x * 0.5f + (in.c2n.x * 0.5f + 0.5f) * 0.5f);
    float g = saturate(in.u2n.y * 0.5f + float(in.i2.x + 100) / 200.0f * 0.5f);
    float b = saturate(float(in.u2.x) / 255.0f * 0.5f + float(in.u2.y) / 255.0f * 0.5f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 694: Float3 + UChar4Normalized interleaved ----
struct VInF3U4W20 {
    float3 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_f3_u4_w20(VInF3U4W20 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 1.0f);
    o.uv = float2(0.0f);
    o.col = in.col;
    return o;
}

// ---- 695: Indirect non-indexed instanced draw with vertexStart & baseInstance ----
vertex VOut vs_indirect_inst_w20(uint vid [[vertex_id]], uint iid [[instance_id]]) {
    float2 q[6] = { float2(-0.18f,-0.18f), float2(0.18f,-0.18f), float2(0.18f,0.18f),
                    float2(-0.18f,-0.18f), float2(0.18f,0.18f), float2(-0.18f,0.18f) };
    uint lv = vid % 6u;
    float ox = -0.6f + float(iid % 4u) * 0.4f;
    float oy = -0.3f + float((iid / 4u) % 2u) * 0.6f;
    VOut o;
    o.pos = float4(q[lv] + float2(ox, oy), 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(float(iid % 4u) * 0.25f + 0.2f, float(vid / 6u) * 0.3f + 0.2f, 0.7f, 1.0f);
    return o;
}

// ---- 696: Two vertex buffers (VB0 per-vertex, VB1 per-instance) ----
struct VIn2VBW20 {
    float2 pos [[attribute(0)]];
    float4 inst_off_col [[attribute(1)]];
};
vertex VOut vs_two_vb_w20(VIn2VBW20 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos * 0.25f + in.inst_off_col.xy, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = float4(in.inst_off_col.zw, 0.6f, 1.0f);
    return o;
}

// ---- 700: 4-MRT mixed formats (RGBA8Unorm, RGBA16Float, RG16Float, R32Float) ----
struct Mrt4OutW20 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float2 c2 [[color(2)]];
    float c3 [[color(3)]];
};
fragment Mrt4OutW20 fs_mrt4_write_w20(VOut in [[stage_in]]) {
    Mrt4OutW20 o;
    o.c0 = float4(in.uv.x, 0.3f, 0.2f, 1.0f);
    o.c1 = float4(0.2f, in.uv.y * 1.5f, 0.4f, 1.0f);
    o.c2 = float2(1.0f - in.uv.x, 1.0f - in.uv.y);
    o.c3 = 0.5f * (in.uv.x + in.uv.y);
    return o;
}
fragment float4 fs_mrt4_combine_w20(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    texture2d<float> t3 [[texture(3)]],
                                    sampler s [[sampler(0)]]) {
    float3 a = t0.sample(s, in.uv).rgb;
    float3 b = t1.sample(s, in.uv).rgb * 0.5f;
    float2 c = t2.sample(s, in.uv).rg;
    float d = t3.sample(s, in.uv).r;
    return float4(saturate(a * 0.3f + b * 0.3f + float3(c.x, c.y, d) * 0.4f), 1.0f);
}

// ---- 701: Signed device atomic_int add/sub/exchange/cmpxchg ----
kernel void cs_atomic_i32_all_w20(device atomic_int *acc [[buffer(0)]],
                                  device uint *out [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        int delta = int(tid) * 3 - 20;
        atomic_fetch_add_explicit(&acc[0], delta, memory_order_relaxed);
        atomic_fetch_sub_explicit(&acc[1], delta, memory_order_relaxed);
        if (tid == 3u) {
            out[0] = uint(atomic_exchange_explicit(&acc[2], -9876, memory_order_relaxed));
            int exp_ok = -50;
            bool ok = atomic_compare_exchange_weak_explicit(&acc[3], &exp_ok, -1234, memory_order_relaxed, memory_order_relaxed);
            out[1] = ok ? 1u : 0u;
            out[2] = uint(exp_ok);
        }
    }
}

// ---- 702: 2D threadgroup shared tile 3x3 stencil convolution ----
kernel void cs_tg_2d_conv_w20(device const float *in [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float tile[10][10];
    // Load 8x8 interior + 1-cell border (clamped)
    if (lid.x < 8u && lid.y < 8u) {
        tile[lid.y + 1u][lid.x + 1u] = in[lid.y * 8u + lid.x];
        if (lid.x == 0u) tile[lid.y + 1u][0] = in[lid.y * 8u];
        if (lid.x == 7u) tile[lid.y + 1u][9] = in[lid.y * 8u + 7u];
        if (lid.y == 0u) tile[0][lid.x + 1u] = in[lid.x];
        if (lid.y == 7u) tile[9][lid.x + 1u] = in[7u * 8u + lid.x];
        if (lid.x == 0u && lid.y == 0u) tile[0][0] = in[0];
        if (lid.x == 7u && lid.y == 0u) tile[0][9] = in[7];
        if (lid.x == 0u && lid.y == 7u) tile[9][0] = in[56];
        if (lid.x == 7u && lid.y == 7u) tile[9][9] = in[63];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid.x < 8u && lid.y < 8u) {
        float acc = 0.0f;
        for (uint dy = 0u; dy < 3u; ++dy)
            for (uint dx = 0u; dx < 3u; ++dx)
                acc += tile[lid.y + dy][lid.x + dx];
        out[lid.y * 8u + lid.x] = uint(int(round(acc * 100.0f)));
    }
}

// ---- 703: simd_min / simd_max on float, int, uint (subgroup-size invariant) ----
kernel void cs_simd_minmax_w20(device uint *out [[buffer(0)]],
                               uint tid [[thread_position_in_grid]]) {
    float fv_min = (tid < 4u) ? (float(tid) * 2.5f - 3.0f) : 1000.0f;
    float fv_max = (tid < 4u) ? (float(tid) * 2.5f - 3.0f) : -1000.0f;
    int iv_min = (tid < 4u) ? (int(tid) * 11 - 20) : 100000;
    int iv_max = (tid < 4u) ? (int(tid) * 11 - 20) : -100000;
    uint uv_min = (tid < 4u) ? (tid * 30u + 50u) : 0xFFFFFFFFu;
    uint uv_max = (tid < 4u) ? (tid * 30u + 50u) : 0u;
    float r_fmin = simd_min(fv_min);
    float r_fmax = simd_max(fv_max);
    int r_imin = simd_min(iv_min);
    int r_imax = simd_max(iv_max);
    uint r_umin = simd_min(uv_min);
    uint r_umax = simd_max(uv_max);
    if (tid == 0u) {
        out[0] = uint(int(round(r_fmin * 100.0f)));
        out[1] = uint(int(round(r_fmax * 100.0f)));
        out[2] = uint(r_imin);
        out[3] = uint(r_imax);
        out[4] = r_umin;
        out[5] = r_umax;
    }
}

// ---- 704: simd_prefix_inclusive_product & exclusive_product on int & float ----
kernel void cs_simd_prefix_prod_w20(device uint *out [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]]) {
    int iv = (tid < 4u) ? (int(tid) + 2) : 1;
    float fv = (tid < 4u) ? (float(tid) * 0.5f + 1.0f) : 1.0f;
    int ip = simd_prefix_inclusive_product(iv);
    int ep = simd_prefix_exclusive_product(iv);
    float fp = simd_prefix_inclusive_product(fv);
    float fep = simd_prefix_exclusive_product(fv);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(ip);
        out[tid * 4u + 1u] = uint(ep);
        out[tid * 4u + 2u] = uint(int(round(fp * 100.0f)));
        out[tid * 4u + 3u] = uint(int(round(fep * 100.0f)));
    }
}

// ---- 705: 64-bit add / sub / neg / abs with carry/borrow across 32-bit boundary ----
kernel void cs_int64_add_sub_w20(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        uint64_t a = (uint64_t(tid + 1u) << 32) | 0xFFFFFFF0ULL;
        uint64_t b = (uint64_t(tid) << 32) | (0x20ULL + uint64_t(tid) * 7ULL);
        uint64_t sum = a + b;
        uint64_t dif = b - a;
        int64_t neg_a = -int64_t(a);
        int64_t ab_neg = abs(neg_a);
        out[tid * 8u + 0u] = uint(sum & 0xFFFFFFFFULL);
        out[tid * 8u + 1u] = uint(sum >> 32);
        out[tid * 8u + 2u] = uint(dif & 0xFFFFFFFFULL);
        out[tid * 8u + 3u] = uint(dif >> 32);
        out[tid * 8u + 4u] = uint(uint64_t(neg_a) & 0xFFFFFFFFULL);
        out[tid * 8u + 5u] = uint(uint64_t(neg_a) >> 32);
        out[tid * 8u + 6u] = uint(uint64_t(ab_neg) & 0xFFFFFFFFULL);
        out[tid * 8u + 7u] = uint(uint64_t(ab_neg) >> 32);
    }
}

// ---- 706: 64-bit casts (trunc/sext/zext) + select(i64, i64, bool) ----
kernel void cs_int64_casts_sel_w20(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        int s32 = int(tid) * 100000 - 400000;
        uint u32 = tid * 0x30000001u + 0x80000005u;
        short s16 = short(int(tid) * 4000 - 16000);
        int64_t from_s32 = int64_t(s32);
        uint64_t from_u32 = uint64_t(u32);
        int64_t from_s16 = int64_t(s16);
        int64_t chosen = ((tid & 1u) != 0u) ? (from_s32 + from_s16) : int64_t(from_u32);
        out[tid * 4u + 0u] = uint(uint64_t(chosen) & 0xFFFFFFFFULL);
        out[tid * 4u + 1u] = uint(uint64_t(chosen) >> 32);
        out[tid * 4u + 2u] = uint(uint32_t(chosen));
        out[tid * 4u + 3u] = uint(int32_t(from_s16));
    }
}

// ---- 707: Indirect 2D compute dispatch ----
kernel void cs_indirect_2d_w20(device uint *out [[buffer(0)]],
                               uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 8u && tid.y < 8u) {
        out[tid.y * 8u + tid.x] = (tid.y << 8) | tid.x | 0xA0000u;
    }
}

// ---- 708: E2E compute particle update -> vertex point-sprite render ----
struct ParticleW20 {
    float2 pos;
    float2 vel;
    float4 col;
};
kernel void cs_update_particles_w20(device ParticleW20 *ps [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        ParticleW20 p = ps[tid];
        p.pos += p.vel * 0.25f;
        p.col.rgb = saturate(p.col.rgb + float3(0.05f * float(tid & 3u), 0.04f, 0.08f));
        ps[tid] = p;
    }
}
struct VPartOutW20 {
    float4 pos [[position]];
    float psize [[point_size]];
    float4 col;
};
vertex VPartOutW20 vs_draw_particles_w20(device const ParticleW20 *ps [[buffer(0)]],
                                         uint vid [[vertex_id]]) {
    ParticleW20 p = ps[vid];
    VPartOutW20 o;
    o.pos = float4(p.pos, 0.0f, 1.0f);
    o.psize = 8.0f;
    o.col = p.col;
    return o;
}
fragment float4 fs_draw_particles_w20(VPartOutW20 in [[stage_in]],
                                      float2 pc [[point_coord]]) {
    float r = length(pc - float2(0.5f));
    return float4(saturate(in.col.rgb * (1.0f - r * 1.2f)), 1.0f);
}

// ============================================================================
// Wave 21 Shaders (Tests 709..748) -> 760 Total
// ============================================================================

// ---- 709: 8-bit uchar4 bitops (clz, ctz, popcount, reverse_bits, rotate) ----
fragment float4 fs_u8_bitops_w21(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    uchar4 u = uchar4(uchar(x * 3u + 5u), uchar(y * 3u + 11u), uchar((x ^ y) * 4u + 1u), uchar((x + y) * 2u + 7u));
    uchar4 c1 = clz(u);
    uchar4 c2 = ctz(u);
    uchar4 pc = popcount(u);
    uchar4 rv = reverse_bits(u);
    uchar4 rt = rotate(u, uchar4(1u, 3u, 5u, 7u));
    uint r = (uint(c1.x) * 20u + uint(c2.y) * 20u + uint(rv.z)) & 0xFFu;
    uint g = (uint(pc.x) * 25u + uint(rt.y) + uint(c1.w) * 15u) & 0xFFu;
    uint b = (uint(rv.x) ^ uint(rt.z) ^ (uint(pc.w) * 29u)) & 0xFFu;
    return float4(float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f, 1.0f);
}

// ---- 710: 16-bit ushort4 & short4 mul/div/rem/min/max/clamp ----
fragment float4 fs_u16_s16_div_clamp_w21(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    ushort4 ua = ushort4(ushort(x * 700u + 500u), ushort(y * 700u + 1000u), ushort((x + y) * 400u + 200u), ushort(50000u));
    ushort4 ub = ushort4(ushort(37u), ushort(53u), ushort(29u), ushort(113u));
    ushort4 uq = ua / ub;
    ushort4 ur = ua % ub;
    ushort4 ucl = clamp(ua, ushort4(4000u), ushort4(40000u));
    short4 sa = short4(short(int(x) * 400 - 12000), short(int(y) * 400 - 12000), short((int(x) - int(y)) * 300), short(-9000));
    short4 sb = short4(short(31), short(-23), short(19), short(-17));
    short4 sq = sa / sb;
    short4 sr = sa % sb;
    float r = saturate(float(uq.x) / 1400.0f * 0.5f + float(ucl.y) / 40000.0f * 0.5f);
    float g = saturate(float(ur.z) / 30.0f * 0.5f + float(int(sq.x) + 500) / 1000.0f * 0.5f);
    float b = saturate(float(int(sr.y) + 30) / 60.0f * 0.5f + float(int(sq.w) + 600) / 1200.0f * 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 711: half4 modf / fmod / fract / floor / ceil / round / trunc / step / smoothstep ----
fragment float4 fs_half4_round_step_w21(VOut in [[stage_in]]) {
    half4 x = half4(half(in.uv.x * 3.7f + 0.13f), half(in.uv.y * 3.9f + 0.19f),
                    half((in.uv.x + in.uv.y) * 2.1f + 0.27f), 1.63h);
    half4 ip;
    half4 mf = modf(x, ip);
    half4 fm = fmod(x, half4(1.3h, 1.5h, 1.1h, 0.9h));
    half4 fr = fract(x);
    half4 fl = floor(x);
    half4 cl = ceil(x);
    half4 sm = smoothstep(half4(0.2h), half4(0.8h), half4(half(in.uv.x), half(in.uv.y), half(in.uv.x * in.uv.y), 0.5h));
    half4 st = step(half4(0.35h, 0.65h, 0.5h, 0.4h), half4(half(in.uv.x), half(in.uv.y), half(0.5f * (in.uv.x + in.uv.y)), 0.6h));
    float3 col = float3(
        saturate(float(mf.x * 0.3h + fm.x * 0.25h + sm.x * 0.3h + st.x * 0.15h)),
        saturate(float(fr.y * 0.3h + (fl.y + cl.y) * 0.05h + sm.y * 0.3h)),
        saturate(float(ip.z * 0.15h + fm.z * 0.3h + st.y * 0.25h + 0.1h))
    );
    return float4(col, 1.0f);
}

// ---- 712: int2 / uint2 / int3 / uint3 non-vec4 integer vector ops ----
fragment float4 fs_int2_int3_vec_w21(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f) - 32;
    int iy = int(in.uv.y * 64.0f) - 32;
    int2 i2a = int2(ix * 7, iy * 5);
    int2 i2b = int2(-100, 80);
    int2 i2r = clamp(abs(i2a + i2b), int2(10), int2(250));
    uint2 u2a = uint2(uint(ix + 32) * 13u + 1u, uint(iy + 32) * 17u + 3u);
    uint2 u2r = rotate(u2a, uint2(3u, 5u)) & 0xFFu;
    int3 i3a = int3(ix * 3, iy * 4, (ix - iy) * 2);
    int3 i3b = int3(20, -30, 15);
    int3 i3r = max(min(i3a, i3b + 60), i3b - 60);
    uint3 u3a = uint3(uint(ix + 32) + 1u, uint(iy + 32) + 2u, uint((ix ^ iy) & 63) + 3u);
    uint3 u3r = (popcount(u3a) * 20u + clz(u3a) * 5u) & 0xFFu;
    float r = saturate(float(i2r.x) / 255.0f * 0.5f + float(u2r.y) / 255.0f * 0.5f);
    float g = saturate(float(i3r.x + 128) / 255.0f * 0.5f + float(u3r.y) / 255.0f * 0.5f);
    float b = saturate(float(i3r.z + 128) / 255.0f * 0.5f + float(u3r.z) / 255.0f * 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 713: NaN / Inf detection via isnan, isinf, isfinite, select ----
fragment float4 fs_nan_inf_sel_w21(VOut in [[stage_in]], constant float &zero_v [[buffer(0)]]) {
    float nan_v = zero_v / zero_v;
    float inf_v = 1.0f / zero_v;
    float4 v = float4(in.uv.x < 0.33f ? nan_v : in.uv.x,
                      in.uv.y < 0.33f ? inf_v : in.uv.y,
                      (in.uv.x + in.uv.y) * 0.5f, 1.0f);
    bool4 bn = isnan(v);
    bool4 bi = isinf(v);
    bool4 bf = isfinite(v);
    float4 clean = select(float4(0.85f, 0.25f, 0.5f, 1.0f), v, bf);
    float r = bn.x ? 0.9f : clean.x;
    float g = bi.y ? 0.8f : clean.y;
    float b = (any(bn) || any(bi)) ? 0.75f : clean.z;
    return float4(saturate(float3(r, g, b)), 1.0f);
}

// ---- 714: Deep 4-level noinline helper call chain ----
__attribute__((noinline))
static float3 helper_l4_w21(float3 v, int2 k) {
    return float3(v.x * 0.8f + float(k.x) * 0.05f, v.y * 0.7f + float(k.y) * 0.05f, v.z * 0.9f);
}
__attribute__((noinline))
static void helper_l3_w21(thread float3 &v, int2 k) {
    v = helper_l4_w21(v + float3(0.1f, 0.05f, 0.02f), k);
}
__attribute__((noinline))
static float3 helper_l2_w21(float2 uv, int2 k) {
    float3 v = float3(uv.x, uv.y, 0.5f * (uv.x + uv.y));
    helper_l3_w21(v, k);
    return v;
}
__attribute__((noinline))
static float4 helper_l1_w21(float2 uv) {
    int2 k = int2(int(uv.x * 4.0f), int(uv.y * 4.0f));
    float3 c = helper_l2_w21(uv, k);
    return float4(saturate(c), 1.0f);
}
fragment float4 fs_deep_noinline_w21(VOut in [[stage_in]]) {
    return helper_l1_w21(in.uv);
}

// ---- 715: Local int[6] dynamic read/write & bubble sort ----
fragment float4 fs_local_int_sort_w21(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 16.0f);
    int iy = int(in.uv.y * 16.0f);
    int a[6];
    a[0] = (ix * 7 + 3) % 31;
    a[1] = (iy * 11 + 5) % 31;
    a[2] = ((ix + iy) * 5 + 2) % 31;
    a[3] = ((ix ^ iy) * 9 + 1) % 31;
    a[4] = (30 - ix) % 31;
    a[5] = (30 - iy) % 31;
    for (int i = 0; i < 5; ++i) {
        for (int j = 0; j < 5 - i; ++j) {
            if (a[j] > a[j + 1]) {
                int tmp = a[j];
                a[j] = a[j + 1];
                a[j + 1] = tmp;
            }
        }
    }
    return float4(float(a[0]) / 31.0f, float(a[2]) / 31.0f, float(a[5]) / 31.0f, 1.0f);
}

// ---- 716: Constant float2x2[4] & half4[4] LUTs dynamically indexed ----
constant float2x2 kMat2LutW21[4] = {
    float2x2(float2(0.8f, 0.2f), float2(-0.2f, 0.8f)),
    float2x2(float2(0.5f, 0.5f), float2(-0.5f, 0.5f)),
    float2x2(float2(0.9f, 0.1f), float2( 0.1f, 0.9f)),
    float2x2(float2(0.6f, 0.3f), float2( 0.3f, 0.6f)),
};
constant half4 kHalfLutW21[4] = {
    half4(0.9h, 0.2h, 0.1h, 1.0h),
    half4(0.2h, 0.9h, 0.3h, 1.0h),
    half4(0.1h, 0.3h, 0.9h, 1.0h),
    half4(0.8h, 0.7h, 0.2h, 1.0h),
};
fragment float4 fs_const_mat_half_lut_w21(VOut in [[stage_in]]) {
    uint i0 = min(uint(in.uv.x * 4.0f), 3u);
    uint i1 = min(uint(in.uv.y * 4.0f), 3u);
    float2 p = kMat2LutW21[i0] * in.uv;
    float3 c = float3(kHalfLutW21[i1].rgb);
    return float4(saturate(c * 0.5f + float3(p.x, p.y, 0.5f) * 0.5f), 1.0f);
}

// ---- 717: 4x MSAA [[sample_id]] & [[sample_mask]] output ----
struct FragSampleMaskOutW21 {
    float4 color [[color(0)]];
    uint smask [[sample_mask]];
};
fragment FragSampleMaskOutW21 fs_sample_id_mask_w21(VOut in [[stage_in]], uint sid [[sample_id]]) {
    FragSampleMaskOutW21 o;
    o.color = float4(in.uv.x * 0.8f + 0.1f, in.uv.y * 0.8f + 0.1f, float(sid) * 0.25f + 0.1f, 1.0f);
    // Left half enables all 4 samples (0xF); right half enables only samples 0 & 2 (0x5)
    o.smask = (in.uv.x < 0.5f) ? 0xFu : 0x5u;
    return o;
}

// ---- 718: 4 distinct constexpr inline samplers in one fragment shader ----
fragment float4 fs_4_constexpr_samplers_w21(VOut in [[stage_in]],
                                            texture2d<float> tex [[texture(0)]]) {
    constexpr sampler s0(filter::nearest, address::clamp_to_edge);
    constexpr sampler s1(filter::linear,  address::repeat);
    constexpr sampler s2(filter::linear,  address::mirrored_repeat);
    constexpr sampler s3(filter::nearest, address::clamp_to_zero);
    float2 uv = in.uv * 2.0f - 0.5f;
    float4 c;
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) c = tex.sample(s0, uv);
    else if (in.uv.x >= 0.5f && in.uv.y < 0.5f) c = tex.sample(s1, uv);
    else if (in.uv.x < 0.5f && in.uv.y >= 0.5f) c = tex.sample(s2, uv);
    else c = tex.sample(s3, uv);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 719: texture1d sample with 3 address modes (Repeat, MirrorRepeat, ClampToZero) ----
fragment float4 fs_sample_1d_3modes_w21(VOut in [[stage_in]],
                                        texture1d<float> t1d [[texture(0)]],
                                        sampler s0 [[sampler(0)]],
                                        sampler s1 [[sampler(1)]],
                                        sampler s2 [[sampler(2)]]) {
    float u = in.uv.x * 2.4f - 0.7f;
    float4 c;
    if (in.uv.y < 0.333f) c = t1d.sample(s0, u);
    else if (in.uv.y < 0.666f) c = t1d.sample(s1, u);
    else c = t1d.sample(s2, u);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 720: texture2d sample with min_lod_clamp ----
fragment float4 fs_sample_min_lod_w21(VOut in [[stage_in]],
                                      texture2d<float> tex [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float mlod = (in.uv.x < 0.5f) ? 0.0f : 2.0f;
    return float4(tex.sample(s, in.uv, min_lod_clamp(mlod)).rgb, 1.0f);
}

// ---- 721: texture2d_array<int, access::read_write> in-place compute RMW ----
kernel void cs_rw_2da_sint_w21(texture2d_array<int, access::read_write> t [[texture(0)]],
                               uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u && tid.z < 4u) {
        int4 v = t.read(tid.xy, tid.z);
        t.write(int4(v.x + int(tid.x) * 4 - 20, 0, 0, 0), tid.xy, tid.z);
    }
}
fragment float4 fs_read_2da_sint_w21(VOut in [[stage_in]],
                                     texture2d_array<int> t [[texture(0)]]) {
    uint sl = min(uint(in.uv.x * 2.0f), 1u) + (in.uv.y >= 0.5f ? 2u : 0u);
    uint2 p = min(uint2(fract(in.uv * 2.0f) * 16.0f), uint2(15u));
    int v = t.read(p, sl).x;
    float c = saturate(float(v + 200) / 400.0f);
    return float4(c, 1.0f - c, float(sl) / 3.0f, 1.0f);
}

// ---- 722: texture3d<uint, access::read_write> in-place compute RMW ----
kernel void cs_rw_3d_uint_w21(texture3d<uint, access::read_write> t [[texture(0)]],
                              uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 8u && tid.y < 8u && tid.z < 8u) {
        uint4 v = t.read(tid);
        t.write(uint4(v.x + tid.x * 5u + tid.z * 12u, 0u, 0u, 0u), tid);
    }
}
fragment float4 fs_read_3d_uint_w21(VOut in [[stage_in]],
                                    texture3d<uint> t [[texture(0)]]) {
    uint z = min(uint(in.uv.x * 8.0f), 7u);
    uint2 p = min(uint2(in.uv * 8.0f), uint2(7u));
    uint v = t.read(uint3(p.x, p.y, z)).x;
    return float4(saturate(float(v) / 255.0f), float(z) / 7.0f, 0.5f, 1.0f);
}

// ---- 723: texturecube<float>::read(coord, face) ----
fragment float4 fs_read_cube_w21(VOut in [[stage_in]],
                                 texturecube<float> tc [[texture(0)]]) {
    uint face = min(uint(in.uv.x * 3.0f), 2u) + (in.uv.y >= 0.5f ? 3u : 0u);
    uint2 p = min(uint2(fract(float2(in.uv.x * 3.0f, in.uv.y * 2.0f)) * 16.0f), uint2(15u));
    return float4(tc.read(p, face).rgb, 1.0f);
}

// ---- 726: R32Uint & RG16Uint unsigned integer render targets ----
fragment uint4 fs_write_r32u_w21(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 32.0f);
    uint y = uint(in.uv.y * 32.0f);
    return uint4(x * 1000u + y * 50u, 0u, 0u, 1u);
}
fragment uint4 fs_write_rg16u_w21(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 32.0f);
    uint y = uint(in.uv.y * 32.0f);
    return uint4(x * 1800u, y * 1800u, 0u, 1u);
}
fragment float4 fs_read_uint_rts_w21(VOut in [[stage_in]],
                                     texture2d<uint> t0 [[texture(0)]],
                                     texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint r0 = t0.read(p).x;
    uint2 rg1 = t1.read(p).xy;
    return float4(saturate(float(r0) / 34000.0f),
                  saturate(float(rg1.x) / 60000.0f),
                  saturate(float(rg1.y) / 60000.0f), 1.0f);
}

// ---- 727: RGBA8Uint & RGBA8Sint render targets ----
fragment uint4 fs_write_rgba8u_w21(VOut in [[stage_in]]) {
    return uint4(uint(in.uv.x * 240.0f), uint(in.uv.y * 240.0f), 120u, 255u);
}
fragment int4 fs_write_rgba8s_w21(VOut in [[stage_in]]) {
    return int4(int(in.uv.x * 200.0f) - 100, int(in.uv.y * 200.0f) - 100, 40, 127);
}
fragment float4 fs_read_rgba8_int_rts_w21(VOut in [[stage_in]],
                                          texture2d<uint> tu [[texture(0)]],
                                          texture2d<int> ts [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint4 u = tu.read(p);
    int4 s = ts.read(p);
    float3 cu = float3(u.xyz) / 255.0f;
    float3 cs = (float3(s.xyz) + 128.0f) / 255.0f;
    return float4(saturate(cu * 0.5f + cs * 0.5f), 1.0f);
}

// ---- 728: Depth16Unorm sample + sample_compare ----
fragment float4 fs_depth16_sample_cmp_w21(VOut in [[stage_in]],
                                          depth2d<float> dtex [[texture(0)]],
                                          sampler s_lin [[sampler(0)]],
                                          sampler s_cmp [[sampler(1)]]) {
    float d = dtex.sample(s_lin, in.uv);
    float c = dtex.sample_compare(s_cmp, in.uv, 0.5f);
    return float4(saturate(d), c * 0.8f, saturate(1.0f - d), 1.0f);
}

// ---- 732: Texture queries on texture2d_ms, texture3d, texturecube_array ----
fragment float4 fs_query_ms_3d_ca_w21(VOut in [[stage_in]],
                                      texture2d_ms<float> ms [[texture(0)]],
                                      texture3d<float> t3d [[texture(1)]],
                                      texturecube_array<float> tca [[texture(2)]]) {
    uint a = ms.get_width() + ms.get_num_samples();
    uint b = t3d.get_width(0) + t3d.get_height(0) + t3d.get_depth(0) + t3d.get_num_mip_levels();
    uint c = tca.get_width(0) + tca.get_array_size() + tca.get_num_mip_levels();
    return float4(saturate(float(a) / 80.0f),
                  saturate(float(b) / 64.0f),
                  saturate(float(c) / 32.0f), 1.0f);
}

// ---- 733: Vertex raw integer attributes (UShort2, Short2, UChar2, Char2) ----
struct VInInt16_8W21 {
    float2 pos [[attribute(0)]];
    ushort2 us2 [[attribute(1)]];
    short2 s2 [[attribute(2)]];
    uchar2 uc2 [[attribute(3)]];
    char2 c2 [[attribute(4)]];
};
vertex VOut vs_vfmt_int16_8_w21(VInInt16_8W21 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float r = saturate(float(in.us2.x) / 65535.0f * 0.5f + float(int(in.s2.x) + 32768) / 65535.0f * 0.5f);
    float g = saturate(float(in.uc2.x) / 255.0f * 0.5f + float(int(in.c2.x) + 128) / 255.0f * 0.5f);
    float b = saturate(float(in.uc2.y) / 255.0f * 0.5f + float(in.us2.y) / 65535.0f * 0.5f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 736: Vertex-stage texture fetch (heightmap / color lookup) ----
vertex VOut vs_tex_fetch_w21(uint vid [[vertex_id]],
                             texture2d<float> hmap [[texture(0)]],
                             sampler s [[sampler(0)]]) {
    float2 q[6] = { float2(-0.8f,-0.8f), float2(0.8f,-0.8f), float2(0.8f,0.8f),
                    float2(-0.8f,-0.8f), float2(0.8f,0.8f), float2(-0.8f,0.8f) };
    float2 uv = q[vid] * 0.5f + 0.5f;
    float4 c = hmap.sample(s, uv, level(0.0f));
    VOut o;
    o.pos = float4(q[vid], 0.0f, 1.0f);
    o.uv = uv;
    o.col = float4(c.rgb * (0.7f + 0.3f * c.r), 1.0f);
    return o;
}

// ---- 741: threadgroup atomic_int min/max/exchange/cmpxchg ----
kernel void cs_tg_atomic_i32_w21(device uint *out [[buffer(0)]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_int ia[4];
    if (lid == 0u) {
        atomic_store_explicit(&ia[0], 10000, memory_order_relaxed);
        atomic_store_explicit(&ia[1], -10000, memory_order_relaxed);
        atomic_store_explicit(&ia[2], -77, memory_order_relaxed);
        atomic_store_explicit(&ia[3], -200, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        int sv = int(lid) * 31 - 240;
        atomic_fetch_min_explicit(&ia[0], sv, memory_order_relaxed);
        atomic_fetch_max_explicit(&ia[1], sv, memory_order_relaxed);
        if (lid == 5u) {
            out[4] = uint(atomic_exchange_explicit(&ia[2], -999, memory_order_relaxed));
            int exp_v = -200;
            bool ok = atomic_compare_exchange_weak_explicit(&ia[3], &exp_v, -555, memory_order_relaxed, memory_order_relaxed);
            out[5] = ok ? 1u : 0u;
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        out[0] = uint(atomic_load_explicit(&ia[0], memory_order_relaxed));
        out[1] = uint(atomic_load_explicit(&ia[1], memory_order_relaxed));
        out[2] = uint(atomic_load_explicit(&ia[2], memory_order_relaxed));
        out[3] = uint(atomic_load_explicit(&ia[3], memory_order_relaxed));
    }
}

// ---- 742: Dynamic threadgroup memory parameter [[threadgroup(0)]] ----
kernel void cs_dyn_tg_param_w21(device const float *in [[buffer(0)]],
                                device uint *out [[buffer(1)]],
                                threadgroup float *smem [[threadgroup(0)]],
                                uint lid [[thread_position_in_threadgroup]]) {
    if (lid < 32u) smem[lid] = in[lid] * 2.0f + 1.0f;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 32u) {
        float v = smem[lid] + smem[31u - lid];
        out[lid] = uint(int(round(v * 100.0f)));
    }
}

// ---- 743: simd_shuffle arbitrary lane index (int, uint, float) ----
kernel void cs_simd_shuffle_arb_w21(device uint *out [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]],
                                    uint lane [[thread_index_in_simdgroup]]) {
    uint target = (lane & ~3u) | ((3u - (lane & 3u)));
    int iv = int(lane & 3u) * 10 - 15;
    uint uv = (lane & 3u) * 100u + 7u;
    float fv = float(lane & 3u) * 1.5f + 0.25f;
    int si = simd_shuffle(iv, target);
    uint su = simd_shuffle(uv, target);
    float sf = simd_shuffle(fv, target);
    if (tid < 4u) {
        out[tid * 3u + 0u] = uint(si);
        out[tid * 3u + 1u] = su;
        out[tid * 3u + 2u] = uint(int(round(sf * 100.0f)));
    }
}

// ---- 744: simd_sum & simd_product on float & int (subgroup-size invariant) ----
kernel void cs_simd_sum_prod_w21(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    float f_s = (tid < 4u) ? (float(tid) * 1.5f + 0.5f) : 0.0f;
    int i_s = (tid < 4u) ? (int(tid) * 7 - 5) : 0;
    float f_p = (tid < 4u) ? (float(tid) * 0.5f + 1.0f) : 1.0f;
    int i_p = (tid < 4u) ? (int(tid) + 2) : 1;
    float rs_f = simd_sum(f_s);
    int rs_i = simd_sum(i_s);
    float rp_f = simd_product(f_p);
    int rp_i = simd_product(i_p);
    if (tid == 0u) {
        out[0] = uint(int(round(rs_f * 100.0f)));
        out[1] = uint(rs_i);
        out[2] = uint(int(round(rp_f * 100.0f)));
        out[3] = uint(rp_i);
    }
}

// ---- 745: SSBO struct with int64_t + uint64_t + float2 + uint ----
struct Item64W21 {
    int64_t s64;
    uint64_t u64;
    float2 f2;
    uint tag;
    uint pad;
};
kernel void cs_struct_i64_ssbo_w21(device const Item64W21 *in [[buffer(0)]],
                                   device uint *out [[buffer(1)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        Item64W21 it = in[tid];
        int64_t a = it.s64 * 2LL - 100LL;
        uint64_t b = it.u64 + 0x100000001ULL;
        out[tid * 6u + 0u] = uint(uint64_t(a) & 0xFFFFFFFFULL);
        out[tid * 6u + 1u] = uint(uint64_t(a) >> 32);
        out[tid * 6u + 2u] = uint(b & 0xFFFFFFFFULL);
        out[tid * 6u + 3u] = uint(b >> 32);
        out[tid * 6u + 4u] = uint(int(round((it.f2.x + it.f2.y) * 100.0f)));
        out[tid * 6u + 5u] = it.tag ^ 0x55AAu;
    }
}

// ---- 746: 3D compute grid builtins with non-uniform workgroup size ----
kernel void cs_grid_3d_nonunif_w21(device uint *out [[buffer(0)]],
                                   uint3 gid [[thread_position_in_grid]],
                                   uint3 tgid [[threadgroup_position_in_grid]],
                                   uint3 lid [[thread_position_in_threadgroup]],
                                   uint3 gsz [[threads_per_grid]]) {
    uint idx = (gid.z * gsz.y + gid.y) * gsz.x + gid.x;
    if (idx < 64u) {
        out[idx] = (gid.x) | (gid.y << 4) | (gid.z << 8) | (tgid.x << 12) | (lid.y << 16) | (gsz.x << 20);
    }
}

// ---- 747: Compute kernel sampling texture2d with sampler + writing output texture ----
kernel void cs_sample_and_write_w21(texture2d<float> src [[texture(0)]],
                                    texture2d<float, access::write> dst [[texture(1)]],
                                    sampler s [[sampler(0)]],
                                    uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 64u && tid.y < 64u) {
        float2 uv = (float2(tid) + 0.5f) / 64.0f;
        float4 c = src.sample(s, uv, level(0.0f));
        dst.write(float4(c.bgr, 1.0f), tid);
    }
}

// ---- 748: E2E procedural normal map + tangent-space Phong lighting ----
fragment float4 fs_gen_normal_map_w21(VOut in [[stage_in]]) {
    float2 d = in.uv * 2.0f - 1.0f;
    float3 n = normalize(float3(sin(d.x * 3.14159f) * 0.5f, cos(d.y * 3.14159f) * 0.5f, 1.0f));
    return float4(n * 0.5f + 0.5f, 1.0f);
}
fragment float4 fs_normal_lit_w21(VOut in [[stage_in]],
                                  texture2d<float> nmap [[texture(0)]],
                                  texture2d<float> albedo [[texture(1)]],
                                  sampler s [[sampler(0)]]) {
    float3 n = normalize(nmap.sample(s, in.uv).rgb * 2.0f - 1.0f);
    float3 alb = albedo.sample(s, in.uv).rgb;
    float3 L = normalize(float3(0.5f, 0.6f, 0.8f));
    float3 V = float3(0.0f, 0.0f, 1.0f);
    float3 H = normalize(L + V);
    float diff = max(dot(n, L), 0.0f);
    float spec = pow(max(dot(n, H), 0.0f), 16.0f);
    return float4(saturate(alb * (0.2f + 0.8f * diff) + float3(spec * 0.5f)), 1.0f);
}


// ============================================================================
// Wave 22 Shaders (749..788 -> 800 TOTAL MILESTONE)
// ============================================================================

// ---- 749: half2 & half3 arithmetic, dot, length, normalize, cross, reflect, clamp, mix, fma ----
fragment float4 fs_half2_half3_ops_w22(VOut in [[stage_in]]) {
    half2 a2 = half2(half(in.uv.x * 1.6f - 0.8f), half(in.uv.y * 1.6f - 0.8f));
    half2 b2 = half2(0.6h, -0.4h);
    half2 c2 = fma(a2, half2(0.75h, 1.25h), b2);
    half d2 = dot(a2, b2);
    half l2 = length(c2);
    half2 m2 = mix(a2, b2, half2(0.35h, 0.65h));
    half3 a3 = normalize(half3(half(in.uv.x * 2.0f - 1.0f), half(in.uv.y * 2.0f - 1.0f), 0.75h));
    half3 b3 = normalize(half3(0.3h, -0.5h, 0.8h));
    half3 cr = cross(a3, b3);
    half3 rf = reflect(a3, b3);
    float r = saturate(float(d2 * 0.4h + l2 * 0.3h + m2.x * 0.3h + 0.35h));
    float g = saturate(float(cr.x * 0.3h + cr.y * 0.3h + cr.z * 0.3h + 0.5h));
    float b = saturate(float(rf.x * 0.25h + rf.y * 0.25h + clamp(rf.z, -0.8h, 0.8h) * 0.25h + 0.5h));
    return float4(r, g, b, 1.0f);
}

// ---- 750: char2, uchar2, short3, ushort3 non-vec4 narrow integer vector ops ----
fragment float4 fs_narrow_vec2_vec3_w22(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f);
    int iy = int(in.uv.y * 64.0f);
    char2 c2a = char2(char(ix * 2 - 64), char(iy * 2 - 64));
    char2 c2b = char2(char(25), char(-35));
    char2 c2r = clamp(abs(c2a + c2b), char2(char(5)), char2(char(110)));
    uchar2 u2a = uchar2(uchar(ix * 3 + 10), uchar(iy * 3 + 20));
    uchar2 u2b = uchar2(uchar(90), uchar(140));
    uchar2 u2r = max(min(u2a, u2b), uchar2(uchar(30)));
    short3 s3a = short3(short(ix * 30 - 900), short(iy * 30 - 900), short((ix - iy) * 20));
    short3 s3b = short3(short(200), short(-250), short(150));
    short3 s3r = clamp(s3a - s3b, short3(short(-500)), short3(short(500)));
    ushort3 us3a = ushort3(ushort(ix * 400 + 100), ushort(iy * 400 + 200), ushort((ix + iy) * 250));
    ushort3 us3r = clamp(us3a, ushort3(ushort(2000)), ushort3(ushort(22000)));
    float r = saturate(float(int(c2r.x) + int(c2r.y)) / 220.0f * 0.5f + float(u2r.x) / 255.0f * 0.5f);
    float g = saturate(float(int(s3r.x) + 500) / 1000.0f * 0.5f + float(int(s3r.z) + 500) / 1000.0f * 0.5f);
    float b = saturate(float(us3r.x) / 25000.0f * 0.5f + float(us3r.z) / 25000.0f * 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 751: Non-square float matrices (2x3, 3x2, 3x4, 4x3) transpose & mul ----
fragment float4 fs_nonsquare_fmat_w22(VOut in [[stage_in]]) {
    float u = in.uv.x, v = in.uv.y;
    float2x3 m23 = float2x3(float3(u, 0.25f, v), float3(0.5f, v, 1.0f - u));
    float3x2 m32 = transpose(m23);
    float2x2 p22 = m32 * m23; // (3x2) * (2x3) = 2x2
    float3x4 m34 = float3x4(float4(u, 0.2f, 0.4f, 0.1f),
                            float4(0.3f, v, 0.2f, 0.5f),
                            float4(0.1f, 0.4f, 1.0f - u, 0.3f));
    float4x3 m43 = transpose(m34);
    float3x3 p33 = m43 * m34; // (4x3) * (3x4) = 3x3
    float2 v2 = p22 * float2(0.7f, 0.6f);
    float3 v3 = p33 * float3(0.4f, 0.5f, 0.3f);
    return float4(saturate(v2.x * 0.5f), saturate(v2.y * 0.5f + v3.x * 0.3f), saturate(v3.y * 0.4f + v3.z * 0.4f), 1.0f);
}

// ---- 752: half & half4 atan2, pow, exp2, log2, rsqrt, sin, cos, tan ----
fragment float4 fs_half_trans_edge_w22(VOut in [[stage_in]]) {
    half4 x = half4(half(in.uv.x * 1.5f + 0.25f), half(in.uv.y * 1.5f + 0.25f),
                    half((in.uv.x + in.uv.y) * 0.75f + 0.3f), 1.25h);
    half4 y = half4(half(in.uv.y * 1.2f + 0.3f), half(in.uv.x * 1.2f + 0.3f), 0.8h, 0.6h);
    half4 a = atan2(y, x);
    half4 p = pow(x, half4(1.3h, 0.8h, 1.1h, 0.7h));
    half4 e = exp2(half4(half(in.uv.x - 0.5f), half(in.uv.y - 0.5f), 0.25h, -0.25h));
    half4 l = log2(x + half4(0.5h));
    half4 rs = rsqrt(x);
    half s = sin(half(in.uv.x * 3.0f));
    half c = cos(half(in.uv.y * 3.0f));
    half t = tan(half(in.uv.x * 0.7f));
    float r = saturate(float(a.x * 0.25h + p.y * 0.2h + rs.z * 0.25h + 0.2h));
    float g = saturate(float(e.x * 0.3h + l.y * 0.25h + s * 0.15h + 0.3h));
    float b = saturate(float(c * 0.2h + t * 0.25h + p.w * 0.2h + 0.3h));
    return float4(r, g, b, 1.0f);
}

// ---- 753: Narrow integer clz, ctz, popcount, reverse_bits (ushort, uchar, ushort2) ----
fragment float4 fs_narrow_bitcnt_w22(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    ushort u16 = ushort((x * 521u + y * 37u + 1u) & 0xFFFFu);
    uchar u8 = uchar(((x * 7u + y * 13u + 1u) & 0xFFu));
    ushort2 u16v = ushort2(u16, ushort(((y * 419u + x * 19u + 3u) & 0xFFFFu)));
    uint c1 = uint(clz(u16)) + uint(ctz(u16));
    uint c2 = uint(popcount(u8)) + uint(clz(u8)) + uint(ctz(u8));
    ushort rb16 = reverse_bits(u16);
    uchar rb8 = reverse_bits(u8);
    ushort2 pv2 = popcount(u16v) + clz(u16v);
    float r = saturate(float(c1) / 32.0f * 0.5f + float(rb16 >> 8) / 255.0f * 0.5f);
    float g = saturate(float(c2) / 24.0f * 0.5f + float(rb8) / 255.0f * 0.5f);
    float b = saturate(float(pv2.x + pv2.y) / 48.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 754: as_type round-trips (half2<->uint, half2<->ushort2, uchar4<->uint) ----
fragment float4 fs_astype_roundtrip_w22(VOut in [[stage_in]]) {
    half2 h2 = half2(half(in.uv.x * 2.0f + 0.25f), half(in.uv.y * 2.0f + 0.25f));
    uint u_h2 = as_type<uint>(h2);
    half2 h2_rt = as_type<half2>(u_h2);
    ushort2 s2 = as_type<ushort2>(h2);
    ushort2 s2_mod = ushort2(s2.x, s2.y ^ ushort(0x8000u)); // flip sign bit of .y
    half2 h2_neg = as_type<half2>(s2_mod);
    uint pack_u = (uint(in.uv.x * 240.0f) & 0xFFu) |
                  ((uint(in.uv.y * 240.0f) & 0xFFu) << 8) |
                  ((uint((in.uv.x + in.uv.y) * 120.0f) & 0xFFu) << 16) |
                  (0xAAu << 24);
    uchar4 b4 = as_type<uchar4>(pack_u);
    uint pack_rt = as_type<uint>(uchar4(b4.z, b4.y, b4.x, b4.w));
    float r = saturate(float(h2_rt.x) * 0.4f);
    float g = saturate(float(-h2_neg.y) * 0.4f);
    float b = saturate(float((pack_rt & 0xFFu) + ((pack_rt >> 16) & 0xFFu)) / 510.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 755: Nested switch inside for loop with negative cases, fallthrough, continue ----
fragment float4 fs_nested_switch_loop_w22(VOut in [[stage_in]]) {
    int base = int(in.uv.x * 8.0f) - 3;
    int step = int(in.uv.y * 6.0f);
    int acc = 0;
    for (int i = 0; i < 6; ++i) {
        int k = ((base + i + step) % 6) - 2;
        switch (k) {
            case -2: acc += 11; break;
            case -1: acc += 5; // fallthrough
            case 0:  acc += 7; break;
            case 1:  if ((i & 1) == 0) continue; acc += 19; break;
            case 2:  acc += 23; break;
            default: acc += 3; break;
        }
        acc += i;
    }
    return float4(saturate(float(acc & 63) / 63.0f),
                  saturate(float((acc >> 2) & 63) / 63.0f),
                  saturate(float(acc) / 140.0f), 1.0f);
}

// ---- 756: Local & constant struct containing fixed arrays with dynamic indexing ----
struct NestedArrCfgW22 {
    float w[4];
    int idx[4];
    float2 bias[2];
};
fragment float4 fs_struct_nested_arr_w22(VOut in [[stage_in]],
                                         constant NestedArrCfgW22 &cfg [[buffer(0)]]) {
    NestedArrCfgW22 loc = cfg;
    uint ix = min(uint(in.uv.x * 4.0f), 3u);
    uint iy = min(uint(in.uv.y * 4.0f), 3u);
    loc.w[ix] = loc.w[ix] * 1.25f + 0.1f;
    int mapped = loc.idx[iy] & 3;
    float2 b = loc.bias[(ix + iy) & 1u];
    float r = saturate(loc.w[ix] * 0.5f + b.x);
    float g = saturate(loc.w[uint(mapped)] * 0.5f + b.y);
    float bl = saturate(float(loc.idx[ix] + loc.idx[iy]) / 8.0f);
    return float4(r, g, bl, 1.0f);
}

// ---- 757: discard_fragment inside nested loop & helper function ----
static float eval_or_discard_w22(float2 uv) {
    float s = 0.0f;
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            float2 c = float2(float(x) * 0.35f + 0.15f, float(y) * 0.35f + 0.15f);
            float d = length(uv - c);
            if (d < 0.09f) discard_fragment();
            s += d;
        }
    }
    return s;
}
fragment float4 fs_discard_nested_loop_w22(VOut in [[stage_in]]) {
    float s = eval_or_discard_w22(in.uv);
    return float4(saturate(in.uv.x), saturate(in.uv.y), saturate(s / 5.0f), 1.0f);
}

// ---- 758: Vector derivatives dfdx, dfdy, fwidth on float2/float3/float4 ----
fragment float4 fs_vec_derivatives_w22(VOut in [[stage_in]]) {
    float2 u = in.uv;
    float2 v2 = float2(u.x * u.x * 8.0f, u.y * u.y * 8.0f);
    float3 v3 = float3(u.x * 6.0f, u.y * 6.0f, (u.x * u.y) * 10.0f);
    float4 v4 = float4(v2, v3.z, (u.x - u.y) * 5.0f);
    float2 dx2 = abs(dfdx(v2)) * 20.0f;
    float3 dy3 = abs(dfdy(v3)) * 20.0f;
    float4 fw4 = fwidth(v4) * 12.0f;
    return float4(saturate(dx2.x * 0.5f + fw4.x * 0.5f),
                  saturate(dy3.y * 0.5f + dy3.z * 0.5f),
                  saturate(fw4.z * 0.5f + fw4.w * 0.5f), 1.0f);
}

// ---- 759: Function constants (bool, int, uint, half) + is_function_constant_defined ----
constant bool  fc_en_w22   [[function_constant(200)]];
constant int   fc_off_w22  [[function_constant(201)]];
constant uint  fc_mul_w22  [[function_constant(202)]];
constant half  fc_gain_w22 [[function_constant(203)]];
constant bool  fc_has_gain_w22 = is_function_constant_defined(fc_gain_w22);
fragment float4 fs_fc_combo_w22(VOut in [[stage_in]]) {
    float r = fc_en_w22 ? in.uv.x : (1.0f - in.uv.x);
    float g = saturate(in.uv.y + float(fc_off_w22) * 0.1f);
    float b = saturate(float(fc_mul_w22) * 0.12f * (fc_has_gain_w22 ? float(fc_gain_w22) : 1.0f));
    return float4(r, g, b, 1.0f);
}

// ---- 760: 4 separate constant buffers with dynamic setFragmentBufferOffset ----
fragment float4 fs_4_cbufs_w22(VOut in [[stage_in]],
                               constant float4 &c0 [[buffer(0)]],
                               constant float4 &c1 [[buffer(1)]],
                               constant float4 &c2 [[buffer(2)]],
                               constant float4 &c3 [[buffer(3)]]) {
    float4 m = (in.uv.x < 0.5f)
                   ? ((in.uv.y < 0.5f) ? c0 : c1)
                   : ((in.uv.y < 0.5f) ? c2 : c3);
    return float4(saturate(m.rgb * (0.6f + 0.4f * in.uv.x)), 1.0f);
}

// ---- 761: texturecube_array sample with level(lod) & gradientcube ----
fragment float4 fs_cube_arr_lod_grad_w22(VOut in [[stage_in]],
                                         texturecube_array<float> tca [[texture(0)]],
                                         sampler s [[sampler(0)]]) {
    uint slice = (in.uv.y >= 0.5f) ? 1u : 0u;
    float2 f = fract(float2(in.uv.x * 2.0f, in.uv.y * 2.0f)) * 2.0f - 1.0f;
    float3 dir = (in.uv.x < 0.5f) ? float3(1.0f, f.y * 0.6f, f.x * 0.6f)
                                  : float3(f.x * 0.6f, 1.0f, f.y * 0.6f);
    float4 c_lod = tca.sample(s, dir, slice, level(1.0f));
    float4 c_grd = tca.sample(s, dir, slice, gradientcube(float3(0.15f, 0.0f, 0.0f), float3(0.0f, 0.15f, 0.0f)));
    return float4(saturate(c_lod.rgb * 0.5f + c_grd.rgb * 0.5f), 1.0f);
}

// ---- 762: texture2d_array sample with gradient2d & min_lod_clamp ----
fragment float4 fs_2da_grad_minlod_w22(VOut in [[stage_in]],
                                       texture2d_array<float> ta [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint slice = min(uint(in.uv.x * 2.0f), 1u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float2 uv = fract(in.uv * 2.0f);
    float4 g = ta.sample(s, uv, slice, gradient2d(float2(0.08f, 0.0f), float2(0.0f, 0.08f)));
    float4 m = ta.sample(s, uv, slice, min_lod_clamp(1.0f));
    return float4(saturate(g.rgb * 0.5f + m.rgb * 0.5f), 1.0f);
}

// ---- 763: texture3d sample with bias + repeat & mirrored_repeat ----
fragment float4 fs_3d_bias_addr_w22(VOut in [[stage_in]],
                                    texture3d<float> t3d [[texture(0)]],
                                    sampler s_rep [[sampler(0)]],
                                    sampler s_mir [[sampler(1)]]) {
    float3 uvw = float3(in.uv.x * 2.5f, in.uv.y * 2.5f, (in.uv.x + in.uv.y) * 1.25f);
    float4 c = (in.uv.x < 0.5f) ? t3d.sample(s_rep, uvw, bias(1.0f))
                                : t3d.sample(s_mir, uvw, level(0.5f));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 764: texture2d gather with all 4 components & non-zero int2 offset ----
fragment float4 fs_gather_off_rgba_w22(VOut in [[stage_in]],
                                       texture2d<float> t [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float4 gx = t.gather(s, in.uv, int2(1, -1), component::x);
    float4 gy = t.gather(s, in.uv, int2(-1, 1), component::y);
    float4 gz = t.gather(s, in.uv, int2(1, 1), component::z);
    float4 gw = t.gather(s, in.uv, int2(0, -1), component::w);
    return float4(saturate((gx.x + gx.y + gx.z + gx.w) * 0.25f),
                  saturate((gy.x + gy.y + gy.z + gy.w) * 0.25f),
                  saturate((gz.x + gz.y + gw.z + gw.w) * 0.25f), 1.0f);
}

// ---- 765: depth2d_array sample + read ----
fragment float4 fs_depth_2da_read_sample_w22(VOut in [[stage_in]],
                                             depth2d_array<float> da [[texture(0)]],
                                             sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float2 uv = float2(fract(in.uv.x * 3.0f), in.uv.y);
    float ds = da.sample(s, uv, sl);
    uint2 p = min(uint2(uv * 32.0f), uint2(31u));
    float dr = da.read(p, sl);
    return float4(saturate(ds), saturate(dr), saturate(abs(ds - dr) * 4.0f + 0.1f * float(sl)), 1.0f);
}

// ---- 766: 3-MRT RGBA16Float blend + read ----
struct MRT3OutW22 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
};
fragment MRT3OutW22 fs_mrt3_f16_w22(VOut in [[stage_in]]) {
    MRT3OutW22 o;
    o.c0 = float4(in.uv.x * 0.6f, in.uv.y * 0.4f, 0.2f, 0.5f);
    o.c1 = float4(0.3f, in.uv.x * 0.5f, in.uv.y * 0.6f, 0.5f);
    o.c2 = float4(in.uv.y * 0.7f, 0.35f, in.uv.x * 0.5f, 1.0f);
    return o;
}
fragment float4 fs_mrt3_combine_w22(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    sampler s [[sampler(0)]]) {
    float3 c0 = t0.sample(s, in.uv).rgb;
    float3 c1 = t1.sample(s, in.uv).rgb;
    float3 c2 = t2.sample(s, in.uv).rgb;
    return float4(saturate(c0 * 0.35f + c1 * 0.35f + c2 * 0.35f), 1.0f);
}

// ---- 767 & 768: R16/RG16 Unorm & Snorm sample ----
fragment float4 fs_r16_rg16_pair_w22(VOut in [[stage_in]],
                                     texture2d<float> tr [[texture(0)]],
                                     texture2d<float> trg [[texture(1)]],
                                     sampler s [[sampler(0)]]) {
    float r = tr.sample(s, in.uv).r;
    float2 rg = trg.sample(s, in.uv).rg;
    return float4(saturate(r * 0.5f + 0.5f), saturate(rg.x * 0.5f + 0.5f), saturate(rg.y * 0.5f + 0.5f), 1.0f);
}
fragment float4 fs_write_rg16u_rt_w22(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.85f + 0.05f, in.uv.y * 0.85f + 0.05f, 0.0f, 1.0f);
}

// ---- 773: Vertex raw integer 4-comp formats (UChar4, Char4, UShort4, Short4) ----
struct VInInt4W22 {
    float2 pos [[attribute(0)]];
    uchar4 uc4 [[attribute(1)]];
    char4  c4  [[attribute(2)]];
    ushort4 us4 [[attribute(3)]];
    short4 s4  [[attribute(4)]];
};
vertex VOut vs_vfmt_int4_w22(VInInt4W22 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float r = saturate(float(in.uc4.x) / 255.0f * 0.5f + float(int(in.c4.x) + 128) / 255.0f * 0.5f);
    float g = saturate(float(in.us4.y) / 65535.0f * 0.5f + float(int(in.s4.y) + 32768) / 65535.0f * 0.5f);
    float b = saturate(float(in.uc4.z) / 255.0f * 0.5f + float(int(in.s4.w) + 32768) / 65535.0f * 0.5f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 774: Vertex Half2, Half4, UInt1010102Normalized, Int1010102Normalized ----
struct VInPackW22 {
    half2  pos [[attribute(0)]];
    half4  hcol [[attribute(1)]];
    float4 un10 [[attribute(2)]];
    float4 sn10 [[attribute(3)]];
};
vertex VOut vs_vfmt_half_1010102_w22(VInPackW22 in [[stage_in]]) {
    VOut o;
    o.pos = float4(float2(in.pos), 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float3 c = float3(in.hcol.rgb) * 0.35f + in.un10.rgb * 0.35f + (in.sn10.rgb * 0.5f + 0.5f) * 0.3f;
    o.col = float4(saturate(c), 1.0f);
    return o;
}

// ---- 775: Per-instance vertex buffers with stepRate 2 and 3 ----
struct VInStepRateW22 {
    float2 pos [[attribute(0)]];
    float2 off [[attribute(1)]]; // buffer(1), stepRate=2
    float4 col [[attribute(2)]]; // buffer(2), stepRate=3
};
vertex VOut vs_step_rate_w22(VInStepRateW22 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float2 p = in.pos * 0.21f + in.off + float2(float(iid % 3u) * 0.08f - 0.08f, float(iid / 3u) * 0.08f - 0.04f);
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = in.col;
    return o;
}

// ---- 776: Vertex shader tex2d.read() + get_width()/get_height() ----
vertex VOut vs_tex_read_query_w22(uint vid [[vertex_id]],
                                  texture2d<float> lut [[texture(0)]]) {
    float2 q[6] = { float2(-0.78f,-0.78f), float2(0.78f,-0.78f), float2(0.78f,0.78f),
                    float2(-0.78f,-0.78f), float2(0.78f,0.78f), float2(-0.78f,0.78f) };
    uint w = lut.get_width();
    uint h = lut.get_height();
    float4 c = lut.read(uint2(vid % w, (vid / 2u) % h));
    VOut o;
    o.pos = float4(q[vid], 0.0f, 1.0f);
    o.uv = float2(float(w) / 32.0f, float(h) / 32.0f);
    o.col = float4(saturate(c.rgb * 0.8f + float3(float(w) / 64.0f, float(h) / 64.0f, 0.0f)), 1.0f);
    return o;
}

// ---- 780: 2-MRT write for per-MRT colorWriteMask ----
struct MRT2OutW22 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};
fragment MRT2OutW22 fs_mrt2_mask_w22(VOut in [[stage_in]]) {
    MRT2OutW22 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.9f, 0.9f);
    o.c1 = float4(0.9f, 0.9f, 1.0f - in.uv.x, 1.0f - in.uv.y);
    return o;
}

// ---- 781: Global device atomic_int & atomic_uint all ops ----
kernel void cs_global_atomics_w22(device atomic_int *ia [[buffer(0)]],
                                  device atomic_uint *ua [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    if (tid < 64u) {
        int sv = int(tid) * 7 - 200;
        uint uv = tid * 13u + 5u;
        atomic_fetch_add_explicit(&ia[0], sv, memory_order_relaxed);
        atomic_fetch_sub_explicit(&ia[1], sv, memory_order_relaxed);
        atomic_fetch_min_explicit(&ia[2], sv, memory_order_relaxed);
        atomic_fetch_max_explicit(&ia[3], sv, memory_order_relaxed);
        atomic_fetch_add_explicit(&ua[0], uv, memory_order_relaxed);
        atomic_fetch_xor_explicit(&ua[1], uv, memory_order_relaxed);
        atomic_fetch_or_explicit(&ua[2], 1u << (tid & 31u), memory_order_relaxed);
        atomic_fetch_and_explicit(&ua[3], ~(1u << (tid & 7u)), memory_order_relaxed);
    }
}

// ---- 782: Static 2D threadgroup float[4][8] & int[4][8] transpose ----
kernel void cs_tg_2d_dual_w22(device uint *out [[buffer(0)]],
                              uint lid [[thread_position_in_threadgroup]]) {
    threadgroup float fa[4][8];
    threadgroup int   ia[4][8];
    if (lid < 32u) {
        uint r = lid / 8u, c = lid % 8u;
        fa[r][c] = float(r) * 10.0f + float(c) * 0.5f + 1.0f;
        ia[r][c] = int(r) * 100 - int(c) * 11;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 32u) {
        uint r = lid / 8u, c = lid % 8u;
        float fv = fa[3u - r][7u - c];
        int iv = ia[3u - r][7u - c];
        out[lid] = uint(int(round(fv * 10.0f)) + iv);
    }
}

// ---- 783: simd_prefix_inclusive_sum & simd_prefix_exclusive_sum (float & int) ----
kernel void cs_simd_prefix_w22(device uint *out [[buffer(0)]],
                               uint tid [[thread_position_in_grid]]) {
    float fv = (tid < 4u) ? (float(tid) * 1.5f + 1.0f) : 0.0f;
    int   iv = (tid < 4u) ? (int(tid) * 5 - 3) : 0;
    float fi = simd_prefix_inclusive_sum(fv);
    float fe = simd_prefix_exclusive_sum(fv);
    int   ii = simd_prefix_inclusive_sum(iv);
    int   ie = simd_prefix_exclusive_sum(iv);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(int(round(fi * 10.0f)));
        out[tid * 4u + 1u] = uint(int(round(fe * 10.0f)));
        out[tid * 4u + 2u] = uint(ii);
        out[tid * 4u + 3u] = uint(ie);
    }
}

// ---- 784: simd_min/max (float & int) + simd_and/or/xor (uint) ----
kernel void cs_simd_minmax_bit_w22(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]]) {
    float fv = (tid < 4u) ? (float(tid) * 3.0f - 4.5f) : 0.0f;
    int   iv = (tid < 4u) ? (int(tid) * 17 - 25) : 0;
    uint  ua = (tid < 4u) ? (0xFF00u | (1u << tid) | 0xF0u) : 0xFFFFu;
    uint  uo = (tid < 4u) ? (1u << (tid * 3u)) : 0u;
    uint  ux = (tid < 4u) ? (0x1234u + tid * 0x111u) : 0u;
    float fmn = simd_min(fv);
    float fmx = simd_max(fv);
    int   imn = simd_min(iv);
    int   imx = simd_max(iv);
    uint  rand_v = simd_and(ua);
    uint  ror_v  = simd_or(uo);
    uint  rxor_v = simd_xor(ux);
    if (tid == 0u) {
        out[0] = uint(int(round(fmn * 10.0f)));
        out[1] = uint(int(round(fmx * 10.0f)));
        out[2] = uint(imn);
        out[3] = uint(imx);
        out[4] = rand_v;
        out[5] = ror_v;
        out[6] = rxor_v;
    }
}

// ---- 785: 64-bit long/ulong div, rem, shift, cmp, select ----
kernel void cs_i64_div_rem_w22(device const ulong *in [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        ulong ua = in[tid * 2u];
        ulong ub = in[tid * 2u + 1u];
        ulong uq = ua / ub;
        ulong ur = ua % ub;
        long sa = long(ua) - 500000000000L;
        long sb = long(ub) - 100000L;
        if (sb == 0L) sb = 7L;
        long sq = sa / sb;
        long sr = sa % sb;
        ulong sh = (ua << 5) ^ (ua >> 7);
        ulong sel = (sa < 0L) ? uq : (uq + ur);
        out[tid * 4u + 0u] = uint(sel & 0xFFFFFFFFul);
        out[tid * 4u + 1u] = uint((sel >> 32) & 0xFFFFFFFFul);
        out[tid * 4u + 2u] = uint(ulong(sq ^ sr) & 0xFFFFFFFFul);
        out[tid * 4u + 3u] = uint(sh & 0xFFFFFFFFul);
    }
}

// ---- 786: Compute write all 6 faces of texturecube<float, access::write> ----
kernel void cs_write_cube_6faces_w22(texturecube<float, access::write> tc [[texture(0)]],
                                     uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u && tid.z < 6u) {
        float u = float(tid.x) / 15.0f;
        float v = float(tid.y) / 15.0f;
        float f = float(tid.z) / 5.0f;
        float4 col = float4(u * (1.0f - 0.4f * f) + 0.1f * f,
                            v * (0.5f + 0.5f * f),
                            f * 0.8f + 0.2f * (1.0f - u), 1.0f);
        tc.write(col, tid.xy, tid.z);
    }
}

// ---- 787: 2-stage indirect compute with non-zero indirectBufferOffset ----
kernel void cs_ind_stage1_w22(device uint *ind_args [[buffer(0)]],
                              device uint *data [[buffer(1)]],
                              uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        // Place dispatch args at uint offset 4 (byte offset 16!)
        ind_args[4] = 4u; // 4 threadgroups of 8 = 32 threads
        ind_args[5] = 1u;
        ind_args[6] = 1u;
    }
    if (tid < 32u) {
        data[tid] = tid * 11u + 3u;
    }
}
kernel void cs_ind_stage2_w22(device uint *data [[buffer(0)]],
                              uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) {
        data[tid] = data[tid] * 3u + 7u;
    }
}

// ---- 788: E2E 2-pass shadow map + 2x2 PCF lit scene ----
fragment float4 fs_shadow_pcf_lit_w22(VOut in [[stage_in]],
                                      depth2d<float> smap [[texture(0)]],
                                      sampler s_cmp [[sampler(0)]]) {
    float2 uv = in.uv;
    float recv_z = 0.25f + 0.5f * uv.x;
    float2 texel = float2(1.0f / 64.0f);
    float vis = 0.0f;
    vis += smap.sample_compare(s_cmp, uv + float2(-0.5f, -0.5f) * texel, recv_z);
    vis += smap.sample_compare(s_cmp, uv + float2( 0.5f, -0.5f) * texel, recv_z);
    vis += smap.sample_compare(s_cmp, uv + float2(-0.5f,  0.5f) * texel, recv_z);
    vis += smap.sample_compare(s_cmp, uv + float2( 0.5f,  0.5f) * texel, recv_z);
    vis *= 0.25f;
    float3 alb = float3(0.25f + 0.65f * uv.x, 0.35f + 0.5f * uv.y, 0.4f);
    float3 col = alb * (0.25f + 0.75f * vis);
    return float4(saturate(col), 1.0f);
}


// ============================================================================
// Wave 23 Shaders (789..828 -> 840 TOTAL)
// ============================================================================

// ---- 789: pack/unpack snorm2x16 & unorm2x16 on float2 & half2 ----
fragment float4 fs_pack_unpack_norm2x16_w23(VOut in [[stage_in]]) {
    float2 f2 = float2(in.uv.x * 1.8f - 0.9f, in.uv.y * 1.8f - 0.9f);
    half2  h2 = half2(half(in.uv.x * 0.9f + 0.05f), half(in.uv.y * 0.9f + 0.05f));
    uint psf = pack_float_to_snorm2x16(f2);
    float2 usf = unpack_snorm2x16_to_float(psf);
    uint puf = pack_float_to_unorm2x16(saturate(f2 * 0.5f + 0.5f));
    float2 uuf = unpack_unorm2x16_to_float(puf);
    uint psh = pack_half_to_snorm2x16(half2(f2));
    half2 ush = unpack_snorm2x16_to_half(psh);
    uint puh = pack_half_to_unorm2x16(h2);
    half2 uuh = unpack_unorm2x16_to_half(puh);
    float r = saturate((usf.x * 0.5f + 0.5f) * 0.5f + uuf.x * 0.5f);
    float g = saturate((float(ush.y) * 0.5f + 0.5f) * 0.5f + float(uuh.y) * 0.5f);
    float b = saturate(uuf.y * 0.5f + float(uuh.x) * 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 790: mulhi, hadd, rhadd, addsat, subsat on int2/uint2/int3/uint3 ----
fragment float4 fs_int2_int3_ext_math_w23(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f) - 32;
    int iy = int(in.uv.y * 64.0f) - 32;
    int2 i2a = int2(ix * 60000000, iy * 60000000);
    int2 i2b = int2(500000000, -700000000);
    int2 h2 = hadd(i2a, i2b);
    int2 s2 = addsat(i2a, i2b);
    uint2 u2a = uint2(uint(ix + 32) * 50000000u + 1000u, uint(iy + 32) * 50000000u + 2000u);
    uint2 u2b = uint2(300000000u, 900000000u);
    uint2 m2 = mulhi(u2a, u2b);
    int3 i3a = int3(ix * 30000000, iy * 30000000, (ix + iy) * 20000000);
    int3 i3b = int3(800000000, -400000000, 600000000);
    int3 r3 = rhadd(i3a, i3b);
    uint3 u3a = uint3(uint(ix + 32) * 40000000u, uint(iy + 32) * 40000000u, 1000000000u);
    uint3 u3b = uint3(700000000u, 800000000u, 500000000u);
    uint3 sb3 = subsat(u3a, u3b);
    float r = saturate(float(h2.x >> 20) / 2000.0f + 0.5f) * 0.5f + saturate(float(s2.y >> 20) / 2000.0f + 0.5f) * 0.5f;
    float g = saturate(float(m2.x & 255u) / 255.0f * 0.5f + float((r3.z >> 20) + 1000) / 2000.0f * 0.5f);
    float b = saturate(float(sb3.x >> 20) / 2000.0f * 0.5f + float(sb3.z >> 20) / 1000.0f * 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 791: short2, ushort2, char3, uchar3 shifts, bitwise, rotate, popcount ----
fragment float4 fs_narrow_vec2_vec3_bit_w23(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    short2 s2 = short2(short(int(x) * 300 - 9000), short(int(y) * 300 - 9000));
    short2 s2r = (s2 >> short2(3, 4)) ^ short2(0x00FF, -0x0055);
    ushort2 u2 = ushort2(ushort(x * 700u + 15u), ushort(y * 700u + 33u));
    ushort2 u2r = rotate(u2, ushort2(5u, 7u)) & ushort2(0x0FFFu);
    uchar3 c3 = uchar3(uchar(x * 3u + 5u), uchar(y * 3u + 9u), uchar((x ^ y) * 3u + 1u));
    uchar3 c3p = popcount(c3) * uchar3(25u);
    char3 sc3 = char3(char(int(x) * 3 - 96), char(int(y) * 3 - 96), char(int(x - y) * 2));
    char3 sc3r = sc3 >> char3(2);
    float r = saturate(float(int(s2r.x) + 2048) / 4096.0f * 0.5f + float(u2r.y) / 4095.0f * 0.5f);
    float g = saturate(float(c3p.x + c3p.y) / 400.0f);
    float b = saturate(float(int(sc3r.x) + int(sc3r.z) + 64) / 128.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 792: copysign, fma, fmod, fract, sign on float4 & half4 with negative values ----
fragment float4 fs_copysign_fma_neg_w23(VOut in [[stage_in]]) {
    float4 a = float4(in.uv.x * 4.0f - 2.0f, in.uv.y * 4.0f - 2.0f, (in.uv.x - in.uv.y) * 3.0f + 0.013f, -1.35f);
    float4 sgn = float4(in.uv.y - 0.5f, 0.5f - in.uv.x, in.uv.x - 0.3f, 1.0f);
    float4 cs = copysign(a, sgn);
    half4  hc = copysign(half4(a), half4(-sgn));
    float4 fm = fma(cs, float4(0.5f, -0.5f, 0.4f, 0.6f), float4(0.25f));
    float4 md = fmod(a, float4(1.1f, 1.3f, 0.9f, 0.7f));
    float4 sg = sign(a);
    float r = saturate(fm.x * 0.25f + float(hc.x) * 0.2f + 0.5f);
    float g = saturate(md.y * 0.3f + sg.z * 0.2f + 0.5f);
    float b = saturate(fract(cs.z) * 0.5f + (md.w + 1.0f) * 0.25f);
    return float4(r, g, b, 1.0f);
}

// ---- 793: Hyperbolic functions sinh, cosh, tanh, asinh, acosh, atanh (float & half) ----
fragment float4 fs_hyperbolic_w23(VOut in [[stage_in]]) {
    float u = in.uv.x * 1.4f - 0.7f;
    float v = in.uv.y * 1.4f - 0.7f;
    float r = saturate(sinh(u) * 0.3f + tanh(v * 2.0f) * 0.3f + 0.5f);
    float g = saturate((cosh(u) - 1.0f) * 0.5f + asinh(v * 2.0f) * 0.25f + 0.3f);
    half  hu = half(in.uv.x * 0.8f + 1.1f); // >= 1.1 for acosh
    half  hv = half(in.uv.y * 1.4f - 0.7f); // in (-0.7, 0.7) for atanh
    float b = saturate(float(acosh(hu)) * 0.35f + float(atanh(hv)) * 0.25f + 0.4f);
    return float4(r, g, b, 1.0f);
}

// ---- 794: Vector extract_bits & insert_bits on uint2/int2 & uint4/int4 ----
fragment float4 fs_bitfield_vec_w23(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 64.0f);
    uint y = uint(in.uv.y * 64.0f);
    uint2 u2 = uint2(x * 0x10203u + 0x55AAu, y * 0x30201u + 0xAA55u);
    uint2 e2 = extract_bits(u2, 4u, 8u);
    uint2 ins2 = insert_bits(u2, uint2(x, y), 2u, 6u) & 0xFFu;
    int4 s4 = int4(int(x) * 100 - 3000, int(y) * 100 - 3000, int(x - y) * 200, -12345);
    int4 es4 = extract_bits(s4, 3u, 8u);
    uint4 u4 = uint4(x * 13u, y * 17u, (x + y) * 7u, 0xF0F0u);
    uint4 ins4 = insert_bits(u4, uint4(0xAu, 0x5u, 0xCu, 0x3u), 4u, 4u) & 0xFFu;
    float r = saturate(float(e2.x + ins2.y) / 510.0f);
    float g = saturate(float(es4.x + es4.y + 256) / 512.0f);
    float b = saturate(float(ins4.x + ins4.z) / 510.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 795: Deep while + do-while + nested for with break/continue & PHI ----
fragment float4 fs_deep_loops_phi_w23(VOut in [[stage_in]]) {
    int n = int(in.uv.x * 10.0f) + 2;
    int m = int(in.uv.y * 8.0f) + 1;
    int sum = 0, i = 0;
    while (i < n) {
        i++;
        if ((i & 1) == 0 && i > 4) continue;
        int j = 0;
        do {
            j++;
            sum += i * 3 + j;
            if (j >= m) break;
        } while (j < 6);
        if (sum > 180) break;
    }
    return float4(saturate(float(sum) / 220.0f),
                  saturate(float(i) / 12.0f),
                  saturate(float((sum ^ (i * 17)) & 255) / 255.0f), 1.0f);
}

// ---- 796: Local array of structs with dynamic read/modify/write ----
struct LocalPartW23 {
    float2 pos;
    int tag;
    float weight;
};
fragment float4 fs_local_struct_arr_dyn_w23(VOut in [[stage_in]]) {
    LocalPartW23 arr[4];
    for (int i = 0; i < 4; ++i) {
        arr[i].pos = float2(in.uv.x + float(i) * 0.1f, in.uv.y + float(i) * 0.15f);
        arr[i].tag = i * 3 + 1;
        arr[i].weight = 0.2f * float(i + 1);
    }
    uint ix = min(uint(in.uv.x * 4.0f), 3u);
    uint iy = min(uint(in.uv.y * 4.0f), 3u);
    arr[ix].pos.x *= 1.5f;
    arr[ix].tag += 5;
    arr[iy].weight += 0.3f;
    float r = saturate(arr[iy].pos.x * 0.6f);
    float g = saturate(arr[ix].weight * 0.7f);
    float b = saturate(float(arr[iy].tag) / 16.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 797: Fragment shader SSBO write (atomic_fetch_add) + color output ----
fragment float4 fs_ssbo_write_frag_w23(VOut in [[stage_in]],
                                       device atomic_uint *counters [[buffer(0)]]) {
    uint bx = min(uint(in.uv.x * 4.0f), 3u);
    atomic_fetch_add_explicit(&counters[bx], 1u, memory_order_relaxed);
    return float4(in.uv.x, in.uv.y, float(bx) / 3.0f, 1.0f);
}

// ---- 798: Point primitive with [[point_size]] & [[point_coord]] ----
struct PtOutW23 {
    float4 pos [[position]];
    float  psize [[point_size]];
    float4 col;
};
vertex PtOutW23 vs_point_coord_w23(uint vid [[vertex_id]]) {
    float2 pts[4] = { float2(-0.5f, -0.5f), float2(0.5f, -0.5f), float2(-0.5f, 0.5f), float2(0.5f, 0.5f) };
    float3 cls[4] = { float3(1,0.2,0.2), float3(0.2,1,0.2), float3(0.2,0.3,1), float3(1,0.8,0.1) };
    PtOutW23 o;
    o.pos = float4(pts[vid], 0.0f, 1.0f);
    o.psize = 8.0f;
    o.col = float4(cls[vid], 1.0f);
    return o;
}
fragment float4 fs_point_coord_w23(PtOutW23 in [[stage_in]], float2 pc [[point_coord]]) {
    return float4(saturate(in.col.rgb * 0.4f + float3(pc.x * 0.6f, pc.y * 0.6f, 0.2f)), 1.0f);
}

// ---- 799: Flat + center_perspective + center_no_perspective on perspective quad (w != 1) ----
struct InterpOutW23 {
    float4 pos [[position]];
    float2 uv_persp [[center_perspective]];
    float2 uv_nopersp [[center_no_perspective]];
    uint   flat_id [[flat]];
};
vertex InterpOutW23 vs_interp_persp_w23(uint vid [[vertex_id]]) {
    float4 pos[6] = {
        float4(-0.8f,-0.8f,0.0f, 1.0f), float4( 0.8f,-0.8f,0.0f, 1.0f), float4( 1.6f, 1.6f,0.0f, 2.0f),
        float4(-0.8f,-0.8f,0.0f, 1.0f), float4( 1.6f, 1.6f,0.0f, 2.0f), float4(-1.6f, 1.6f,0.0f, 2.0f),
    };
    float2 uv[6] = {
        float2(0,0), float2(1,0), float2(1,1),
        float2(0,0), float2(1,1), float2(0,1),
    };
    InterpOutW23 o;
    o.pos = pos[vid];
    o.uv_persp = uv[vid];
    o.uv_nopersp = uv[vid];
    o.flat_id = (vid < 3u) ? 1u : 2u;
    return o;
}
fragment float4 fs_interp_persp_w23(InterpOutW23 in [[stage_in]]) {
    return float4(saturate(in.uv_persp.x), saturate(in.uv_nopersp.y), float(in.flat_id) * 0.35f, 1.0f);
}

// ---- 800: 3 [[noinline]] helpers with thread& out params returning structs ----
struct HelperResW23 { float2 a; int b; };
__attribute__((noinline)) static HelperResW23 h1_w23(float2 uv, thread int &acc) {
    acc += int(uv.x * 10.0f);
    return HelperResW23{ float2(uv.x * 0.8f + 0.1f, uv.y * 0.7f + 0.15f), acc * 2 };
}
__attribute__((noinline)) static void h2_w23(thread float2 &v, thread int &acc) {
    v = float2(v.x * 0.9f + v.y * 0.1f, v.y * 0.9f + 0.05f);
    acc += 7;
}
__attribute__((noinline)) static float3 h3_w23(HelperResW23 r, int acc) {
    return float3(r.a.x, r.a.y, float((r.b + acc) & 63) / 63.0f);
}
fragment float4 fs_noinline_out_params_w23(VOut in [[stage_in]]) {
    int acc = 3;
    HelperResW23 r = h1_w23(in.uv, acc);
    h2_w23(r.a, acc);
    return float4(saturate(h3_w23(r, acc)), 1.0f);
}

// ---- 801: texturecube sample with min_lod_clamp ----
fragment float4 fs_cube_min_lod_w23(VOut in [[stage_in]],
                                    texturecube<float> tc [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float2 f = in.uv * 2.0f - 1.0f;
    float3 dir = float3(f.x * 0.7f, f.y * 0.7f, 1.0f);
    float4 c = tc.sample(s, dir, min_lod_clamp(1.0f));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 802: texture3d sample with min_lod_clamp ----
fragment float4 fs_3d_min_lod_w23(VOut in [[stage_in]],
                                  texture3d<float> t3d [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, (in.uv.x + in.uv.y) * 0.5f);
    float4 c = t3d.sample(s, uvw, min_lod_clamp(1.0f));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 803: texture1d_array sample & read ----
fragment float4 fs_1da_sample_read_w23(VOut in [[stage_in]],
                                       texture1d_array<float> t1a [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.y * 4.0f), 3u);
    float4 cs = t1a.sample(s, in.uv.x, sl);
    uint px = min(uint(in.uv.x * 16.0f), 15u);
    float4 cr = t1a.read(px, sl);
    return float4(saturate(cs.rgb * 0.5f + cr.rgb * 0.5f), 1.0f);
}

// ---- 804: depth2d_array gather_compare ----
fragment float4 fs_depth_2da_gather_cmp_w23(VOut in [[stage_in]],
                                            depth2d_array<float> da [[texture(0)]],
                                            sampler s_cmp [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float2 uv = float2(fract(in.uv.x * 3.0f), in.uv.y);
    float4 g = da.gather_compare(s_cmp, uv, sl, 0.55f);
    float avg = (g.x + g.y + g.z + g.w) * 0.25f;
    return float4(avg, float(sl) * 0.35f, 1.0f - avg, 1.0f);
}

// ---- 805: depthcube gather_compare ----
fragment float4 fs_depth_cube_gather_cmp_w23(VOut in [[stage_in]],
                                             depthcube<float> dc [[texture(0)]],
                                             sampler s_cmp [[sampler(0)]]) {
    float2 f = in.uv * 2.0f - 1.0f;
    float3 dir = float3(f.x * 0.7f, f.y * 0.7f, 1.0f);
    float4 g = dc.gather_compare(s_cmp, dir, 0.5f);
    float avg = (g.x + g.y + g.z + g.w) * 0.25f;
    return float4(avg, in.uv.x * 0.5f, 1.0f - avg, 1.0f);
}

// ---- 808: RGB10A2Uint RT write & read ----
fragment uint4 fs_write_rgb10a2u_w23(VOut in [[stage_in]]) {
    return uint4(uint(in.uv.x * 900.0f), uint(in.uv.y * 900.0f), uint((in.uv.x + in.uv.y) * 450.0f), 2u);
}
fragment float4 fs_read_rgb10a2u_w23(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint4 v = t.read(p);
    return float4(float(v.x) / 1023.0f, float(v.y) / 1023.0f, float(v.z) / 1023.0f, 1.0f);
}

// ---- 812: 3D texture simple sample ----
fragment float4 fs_sample_3d_plain_w23(VOut in [[stage_in]],
                                       texture3d<float> t3d [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, (in.uv.x + in.uv.y) * 0.5f);
    return float4(t3d.sample(s, uvw, level(0.0f)).rgb, 1.0f);
}

// ---- 813: Vertex normalized 4-comp integer formats ----
struct VInNorm4W23 {
    float2 pos [[attribute(0)]];
    float4 uc4n [[attribute(1)]];
    float4 c4n  [[attribute(2)]];
    float4 us4n [[attribute(3)]];
    float4 s4n  [[attribute(4)]];
};
vertex VOut vs_vfmt_norm4_w23(VInNorm4W23 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float3 c = in.uc4n.rgb * 0.25f + (in.c4n.rgb * 0.5f + 0.5f) * 0.25f +
               in.us4n.rgb * 0.25f + (in.s4n.rgb * 0.5f + 0.5f) * 0.25f;
    o.col = float4(saturate(c), 1.0f);
    return o;
}

// ---- 814: Tightly-packed 3-comp vertex attributes (Float3, Int3, UInt3) ----
struct VIn3CompW23 {
    float3 pos [[attribute(0)]];
    int3   iv  [[attribute(1)]];
    uint3  uv3 [[attribute(2)]];
};
vertex VOut vs_vfmt_3comp_w23(VIn3CompW23 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos.xy, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float r = saturate(float(in.iv.x + 100) / 200.0f * 0.5f + float(in.uv3.x) / 255.0f * 0.5f);
    float g = saturate(float(in.iv.y + 100) / 200.0f * 0.5f + float(in.uv3.y) / 255.0f * 0.5f);
    float b = saturate(in.pos.z * 0.5f + float(in.uv3.z) / 255.0f * 0.5f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 815: 4 clip_distance planes clipping a fullscreen quad ----
struct Clip4OutW23 {
    float4 pos [[position]];
    float2 uv;
    float  clip [[clip_distance]] [4];
};
vertex Clip4OutW23 vs_clip4_w23(uint vid [[vertex_id]]) {
    float2 q[6] = { float2(-1,-1), float2(1,-1), float2(1,1), float2(-1,-1), float2(1,1), float2(-1,1) };
    float2 p = q[vid];
    Clip4OutW23 o;
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv = p * 0.5f + 0.5f;
    o.clip[0] = p.x + 0.62f; // x >= -0.62
    o.clip[1] = 0.62f - p.x; // x <=  0.62
    o.clip[2] = p.y + 0.58f; // y >= -0.58
    o.clip[3] = 0.58f - p.y; // y <=  0.58
    return o;
}
struct Clip4InW23 {
    float4 pos [[position]];
    float2 uv;
};
fragment float4 fs_clip4_w23(Clip4InW23 in [[stage_in]]) {
    return float4(in.uv.x, in.uv.y, 0.7f, 1.0f);
}

// ---- 821: Global atomic_exchange & atomic_compare_exchange_weak spin-loop ----
kernel void cs_atomic_exch_cas_w23(device atomic_uint *buf [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) {
        // Atomic CAS loop adding (tid + 1) to buf[0]
        uint expected = atomic_load_explicit(&buf[0], memory_order_relaxed);
        for (int tries = 0; tries < 64; ++tries) {
            if (atomic_compare_exchange_weak_explicit(&buf[0], &expected, expected + (tid + 1u),
                                                      memory_order_relaxed, memory_order_relaxed)) {
                break;
            }
        }
        if (tid == 7u) {
            uint old_v = atomic_exchange_explicit(&buf[1], 0xCAFEBABEu, memory_order_relaxed);
            atomic_store_explicit(&buf[2], old_v, memory_order_relaxed);
        }
    }
}

// ---- 822: Dual dynamic threadgroup params [[threadgroup(0)]] & [[threadgroup(1)]] ----
kernel void cs_dual_dyn_tg_w23(device const float *in [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               threadgroup float *fa [[threadgroup(0)]],
                               threadgroup int   *ib [[threadgroup(1)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    if (lid < 16u) {
        fa[lid] = in[lid] * 1.5f + 0.5f;
        ib[lid] = int(lid) * 20 - 100;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        float fv = fa[lid] + fa[15u - lid];
        int iv = ib[lid] - ib[15u - lid];
        out[lid] = uint(int(round(fv * 100.0f)) + iv);
    }
}

// ---- 823: simd_shuffle_up, simd_shuffle_down, simd_shuffle_xor (float & int) ----
kernel void cs_simd_shuf_udx_w23(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]],
                                 uint lane [[thread_index_in_simdgroup]]) {
    float fv = float(lane & 3u) * 2.5f + 1.0f;
    int   iv = int(lane & 3u) * 13 - 20;
    float fu = simd_shuffle_up(fv, 1u);
    float fd = simd_shuffle_down(fv, 1u);
    float fx = simd_shuffle_xor(fv, 2u);
    int   ix = simd_shuffle_xor(iv, 1u);
    if (tid < 4u) {
        out[tid * 4u + 0u] = (tid >= 1u) ? uint(int(round(fu * 10.0f))) : 0u;
        out[tid * 4u + 1u] = (tid < 3u)  ? uint(int(round(fd * 10.0f))) : 0u;
        out[tid * 4u + 2u] = uint(int(round(fx * 10.0f)));
        out[tid * 4u + 3u] = uint(ix);
    }
}

// ---- 824: simd_broadcast, simd_broadcast_first, simd_all, simd_any, simd_ballot ----
kernel void cs_simd_bcast_vote_w23(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]],
                                   uint lane [[thread_index_in_simdgroup]]) {
    int   v = int(lane) * 11 + 5;
    float f = float(lane) * 0.5f + 1.25f;
    int   b2 = simd_broadcast(v, 2u);
    float bf = simd_broadcast_first(f);
    bool  p_all = simd_all(lane < 100u);
    bool  p_any = simd_any(lane == 3u);
    bool  p_none = simd_any(lane == 999u);
    simd_vote vmask = simd_ballot(lane < 4u);
    uint  m = uint(simd_vote::vote_t(vmask) & 0xFu);
    if (tid == 0u) {
        out[0] = uint(b2);
        out[1] = uint(int(round(bf * 100.0f)));
        out[2] = (p_all ? 1u : 0u) | (p_any ? 2u : 0u) | (p_none ? 4u : 0u);
        out[3] = m;
    }
}

// ---- 825: quad_shuffle, quad_shuffle_xor, quad_broadcast, quad_sum ----
kernel void cs_quad_ops_w23(device uint *out [[buffer(0)]],
                            uint tid [[thread_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]]) {
    uint ql = lane & 3u;
    float fv = float(ql) * 1.5f + 0.5f;
    int   iv = int(ql) * 9 - 10;
    float qs = quad_shuffle(fv, 3u - ql);
    int   qx = quad_shuffle_xor(iv, 2u);
    float qb = quad_broadcast(fv, 1u);
    float qsum = quad_sum(fv);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(int(round(qs * 10.0f)));
        out[tid * 4u + 1u] = uint(qx);
        out[tid * 4u + 2u] = uint(int(round(qb * 10.0f)));
        out[tid * 4u + 3u] = uint(int(round(qsum * 10.0f)));
    }
}

// ---- 826: Compute read_write texture2d<float> in RGBA16Float & R32Float ----
kernel void cs_tex_rw_f16_r32_w23(texture2d<float, access::read_write> t16 [[texture(0)]],
                                  texture2d<float, access::read_write> tr32 [[texture(1)]],
                                  uint2 tid [[thread_position_in_grid]]) {
    if (tid.x < 32u && tid.y < 32u) {
        float4 c = t16.read(tid);
        float  r = tr32.read(tid).x;
        t16.write(float4(saturate(c.r + r * 0.4f), saturate(c.g * 0.7f + 0.15f), saturate(1.0f - c.b), 1.0f), tid);
        tr32.write(float4(saturate(r * 0.5f + c.g * 0.5f), 0.0f, 0.0f, 1.0f), tid);
    }
}

// ---- 827: Compute setBufferOffset sub-256B ----
kernel void cs_buf_off_sub256_w23(device const uint *in [[buffer(0)]],
                                  device uint *out [[buffer(1)]],
                                  uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        out[tid] = in[tid] * 5u + tid;
    }
}

// ---- 828: E2E compute particle sim -> instanced quad render ----
struct SimPartW23 {
    float2 pos;
    float2 vel;
    float4 col;
};
kernel void cs_sim_particles_w23(device SimPartW23 *parts [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]]) {
    if (tid < 16u) {
        float gx = float(tid % 4u) * 0.42f - 0.63f;
        float gy = float(tid / 4u) * 0.42f - 0.63f;
        parts[tid].pos = float2(gx, gy) + parts[tid].vel * 0.1f;
        parts[tid].col = float4(0.2f + 0.25f * float(tid % 4u),
                                0.2f + 0.25f * float(tid / 4u),
                                0.8f - 0.04f * float(tid), 1.0f);
    }
}
vertex VOut vs_draw_sim_parts_w23(uint vid [[vertex_id]],
                                  uint iid [[instance_id]],
                                  device const SimPartW23 *parts [[buffer(0)]]) {
    float2 q[6] = { float2(-0.12f,-0.12f), float2(0.12f,-0.12f), float2(0.12f,0.12f),
                    float2(-0.12f,-0.12f), float2(0.12f,0.12f), float2(-0.12f,0.12f) };
    VOut o;
    o.pos = float4(parts[iid].pos + q[vid], 0.0f, 1.0f);
    o.uv = float2(0.0f);
    o.col = parts[iid].col;
    return o;
}


// ============================================================================
// Wave 24 Shaders (829..868 -> 880 TOTAL)
// ============================================================================

// ---- 829: half2x2, half3x3, half4x4 transpose & mul ----
fragment float4 fs_half_sq_mats_w24(VOut in [[stage_in]]) {
    half u = half(in.uv.x), v = half(in.uv.y);
    half2x2 m2 = half2x2(half2(u + 0.2h, 0.3h), half2(-0.2h, v + 0.4h));
    half2 v2 = (m2 * transpose(m2)) * half2(0.6h, 0.5h);
    half3x3 m3 = half3x3(half3(u, 0.2h, 0.1h), half3(0.3h, v, 0.2h), half3(0.1h, 0.2h, 0.8h));
    half3 v3 = transpose(m3) * half3(0.5h, 0.4h, 0.6h);
    half4x4 m4 = half4x4(half4(0.8h, 0.1h, 0.0h, 0.0h),
                         half4(0.1h, 0.7h, 0.2h, 0.0h),
                         half4(0.0h, 0.2h, 0.6h, 0.1h),
                         half4(u * 0.2h, v * 0.2h, 0.1h, 1.0h));
    half4 v4 = m4 * half4(u, v, 0.5h, 1.0h);
    return float4(saturate(float(v2.x) * 0.5f + float(v4.x) * 0.4f),
                  saturate(float(v2.y) * 0.4f + float(v3.y) * 0.5f),
                  saturate(float(v3.z) * 0.4f + float(v4.z) * 0.5f), 1.0f);
}

// ---- 830: asin, acos, atan, sqrt, rsqrt on float2/3/4 & half2/3 ----
fragment float4 fs_inv_trig_vec_w24(VOut in [[stage_in]]) {
    float2 f2 = in.uv * 1.6f - 0.8f;
    float3 f3 = float3(f2, (in.uv.x - in.uv.y) * 0.7f);
    float2 a2 = asin(f2);
    float3 c3 = acos(f3);
    float4 t4 = atan(float4(f3, in.uv.x * 2.0f));
    half2  h2 = sqrt(half2(half(in.uv.x + 0.1f), half(in.uv.y + 0.1f)));
    half3  h3 = rsqrt(half3(half(in.uv.x + 0.25f), half(in.uv.y + 0.25f), 0.75h));
    float r = saturate((a2.x + 1.57f) / 3.14f * 0.5f + float(h2.x) * 0.4f);
    float g = saturate(c3.y / 3.14f * 0.5f + (t4.z + 1.57f) / 3.14f * 0.5f);
    float b = saturate(float(h3.x + h3.y + h3.z) * 0.15f);
    return float4(r, g, b, 1.0f);
}

// ---- 831: absdiff on int2, uint2, int3, uint3, short4, ushort4, char4, uchar4 ----
fragment float4 fs_absdiff_all_vecs_w24(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f) - 32;
    int iy = int(in.uv.y * 64.0f) - 32;
    uint2 d_i2 = absdiff(int2(ix * 5, iy * 5), int2(-40, 50));
    uint3 d_u3 = absdiff(uint3(uint(ix + 32) * 3u, uint(iy + 32) * 3u, 80u), uint3(100u, 50u, uint(ix + 32) * 2u));
    ushort4 d_s4 = absdiff(short4(short(ix * 10), short(iy * 10), short(-200), short(300)),
                           short4(short(-150), short(120), short(100), short(-100)));
    uchar4 d_c4 = absdiff(char4(char(ix * 2), char(iy * 2), char(-50), char(40)),
                          char4(char(30), char(-40), char(20), char(-30)));
    float r = saturate(float(d_i2.x + d_i2.y) / 400.0f * 0.5f + float(d_u3.z) / 200.0f * 0.5f);
    float g = saturate(float(d_s4.x + d_s4.y) / 900.0f);
    float b = saturate(float(uint(d_c4.x) + uint(d_c4.y) + uint(d_c4.z)) / 400.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 832: bool2/bool3/bool4 logical ops, any, all, select ----
fragment float4 fs_bool_vec_ops_w24(VOut in [[stage_in]]) {
    float2 u = in.uv;
    bool2 b2 = (u > float2(0.3f, 0.6f)) && (u < float2(0.8f, 0.9f));
    bool3 b3 = bool3(u.x > 0.25f, u.y > 0.45f, (u.x + u.y) > 0.9f);
    bool4 b4 = bool4(b2, !b3.x, b3.y || b3.z);
    float4 fv = select(float4(0.15f, 0.25f, 0.35f, 1.0f), float4(0.85f, 0.75f, 0.95f, 1.0f), b4);
    int3   iv = select(int3(10, 20, 30), int3(200, 180, 220), b3);
    float r = saturate(fv.x * 0.5f + (any(b2) ? 0.35f : 0.05f));
    float g = saturate(float(iv.y) / 255.0f * 0.5f + (all(b3) ? 0.4f : 0.1f));
    float b = saturate(fv.z * 0.5f + (any(!b4) ? 0.3f : 0.0f));
    return float4(r, g, b, 1.0f);
}

// ---- 833: mul24 & mad24 on scalar & vector int/uint ----
fragment float4 fs_mul24_mad24_w24(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 64.0f) - 32;
    int iy = int(in.uv.y * 64.0f) - 32;
    uint ux = uint(ix + 32), uy = uint(iy + 32);
    int m1 = mul24(ix * 10, iy * 10);
    uint m2 = mad24(ux + 5u, uy + 7u, 100u);
    int2 mv2 = mad24(int2(ix, iy), int2(17, -23), int2(500, 600));
    uint4 mv4 = mul24(uint4(ux, uy, ux + uy, 13u), uint4(7u, 11u, 5u, 19u));
    float r = saturate(float(m1 + 100000) / 200000.0f * 0.5f + float(m2) / 6000.0f * 0.5f);
    float g = saturate(float(mv2.x + mv2.y) / 2000.0f);
    float b = saturate(float(mv4.x + mv4.y + mv4.z + mv4.w) / 2000.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 834: step, smoothstep, mix, clamp on float2 & float3 ----
fragment float4 fs_step_smooth_vec23_w24(VOut in [[stage_in]]) {
    float2 u = in.uv;
    float2 st2 = step(0.4f, u);
    float2 sm2 = smoothstep(0.15f, 0.85f, u);
    float3 v3 = float3(u.x, u.y, (u.x + u.y) * 0.5f);
    float3 sm3 = smoothstep(float3(0.1f, 0.2f, 0.15f), float3(0.8f, 0.9f, 0.85f), v3);
    float3 mx3 = mix(float3(0.1f, 0.3f, 0.6f), float3(0.9f, 0.7f, 0.2f), sm3);
    float2 cl2 = clamp(sm2 * 1.2f - 0.1f, 0.05f, 0.95f);
    return float4(saturate(mx3.x * 0.6f + st2.x * 0.3f),
                  saturate(mx3.y * 0.6f + cl2.y * 0.3f),
                  saturate(mx3.z * 0.7f + st2.y * 0.2f), 1.0f);
}

// ---- 835: half & half4 frexp + ldexp ----
fragment float4 fs_half_frexp_ldexp_w24(VOut in [[stage_in]]) {
    half hs = half(in.uv.x * 6.0f + 0.5f);
    int es;
    half ms = frexp(hs, es);
    half ls = ldexp(ms, es - 1);
    half4 h4 = half4(half(in.uv.x * 5.0f + 0.25f), half(in.uv.y * 5.0f + 0.25f),
                     half((in.uv.x + in.uv.y) * 3.0f + 0.5f), 3.5h);
    int4 e4;
    half4 m4 = frexp(h4, e4);
    half4 l4 = ldexp(m4, e4 - int4(2));
    float r = saturate(float(ls) * 0.25f + float(es) * 0.1f);
    float g = saturate(float(l4.x + l4.y) * 0.3f);
    float b = saturate(float(m4.z) * 0.6f + float(e4.w) * 0.15f);
    return float4(r, g, b, 1.0f);
}

// ---- 836: packed_float3, packed_half3, packed_int3, packed_short2, packed_uchar4 in cbuf ----
struct PackedCfgW24 {
    packed_float3 p3;
    int tag;
    packed_half3 h3;
    packed_short2 s2;
    packed_uchar4 uc4;
    packed_int3 i3;
};
fragment float4 fs_packed_cbuf_w24(VOut in [[stage_in]],
                                   constant PackedCfgW24 &cfg [[buffer(0)]]) {
    float3 p3 = float3(cfg.p3);
    float3 h3 = float3(half3(cfg.h3));
    int2 s2 = int2(short2(cfg.s2));
    uint4 uc4 = uint4(uchar4(cfg.uc4));
    int3 i3 = int3(cfg.i3);
    float r = saturate(p3.x * in.uv.x + h3.x * 0.4f + float(cfg.tag) * 0.05f);
    float g = saturate(p3.y * in.uv.y + float(s2.x + 100) / 400.0f * 0.4f + float(uc4.y) / 255.0f * 0.3f);
    float b = saturate(h3.z * 0.4f + float(i3.x + i3.z) / 100.0f * 0.3f + float(uc4.z) / 255.0f * 0.3f);
    return float4(r, g, b, 1.0f);
}

// ---- 837: gl_FragCoord + front_facing with CullModeNone ----
fragment float4 fs_fragcoord_ff_w24(VOut in [[stage_in]], bool ff [[front_facing]]) {
    float2 fc = in.pos.xy / 64.0f;
    return float4(ff ? fc.x : (1.0f - fc.x),
                  ff ? 0.85f : 0.25f,
                  fc.y, 1.0f);
}

// ---- 838: Fragment depth output [[depth(greater)]] & [[depth(less)]] ----
struct DepthOutGtW24 {
    float4 col [[color(0)]];
    float  dep [[depth(greater)]];
};
struct DepthOutLtW24 {
    float4 col [[color(0)]];
    float  dep [[depth(less)]];
};
fragment DepthOutGtW24 fs_depth_out_gt_w24(VOut in [[stage_in]]) {
    DepthOutGtW24 o;
    o.col = float4(0.9f, 0.25f, 0.2f, 1.0f);
    o.dep = saturate(0.5f + in.uv.x * 0.4f); // >= 0.5
    return o;
}
fragment DepthOutLtW24 fs_depth_out_lt_w24(VOut in [[stage_in]]) {
    DepthOutLtW24 o;
    o.col = float4(0.2f, 0.85f, 0.35f, 1.0f);
    o.dep = saturate(0.75f - in.uv.y * 0.4f); // <= 0.75
    return o;
}

// ---- 839: Multiple early returns inside nested loop & switch ----
fragment float4 fs_early_ret_nested_w24(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 8.0f);
    int iy = int(in.uv.y * 8.0f);
    for (int i = 0; i < 4; ++i) {
        switch ((ix + i) & 3) {
            case 0:
                if (iy == i) return float4(0.9f, 0.2f, 0.2f, 1.0f);
                break;
            case 1:
                if (iy == i + 2) return float4(0.2f, 0.9f, 0.3f, 1.0f);
                break;
            case 2:
                if (ix + iy == 7) return float4(0.2f, 0.3f, 0.95f, 1.0f);
                break;
            default:
                break;
        }
    }
    return float4(in.uv.x * 0.7f, in.uv.y * 0.7f, 0.5f, 1.0f);
}

// ---- 840: 8 simultaneous constant buffers (buffer 0..7) ----
fragment float4 fs_8_cbufs_w24(VOut in [[stage_in]],
                               constant float4 &b0 [[buffer(0)]],
                               constant float4 &b1 [[buffer(1)]],
                               constant float4 &b2 [[buffer(2)]],
                               constant float4 &b3 [[buffer(3)]],
                               constant float4 &b4 [[buffer(4)]],
                               constant float4 &b5 [[buffer(5)]],
                               constant float4 &b6 [[buffer(6)]],
                               constant float4 &b7 [[buffer(7)]]) {
    uint idx = min(uint(in.uv.x * 4.0f), 3u) + (in.uv.y >= 0.5f ? 4u : 0u);
    float4 c = (idx == 0u) ? b0 : (idx == 1u) ? b1 : (idx == 2u) ? b2 : (idx == 3u) ? b3 :
               (idx == 4u) ? b4 : (idx == 5u) ? b5 : (idx == 6u) ? b6 : b7;
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 841: depthcube_array sample_compare ----
fragment float4 fs_depth_cube_arr_cmp_w24(VOut in [[stage_in]],
                                          depthcube_array<float> dca [[texture(0)]],
                                          sampler s_cmp [[sampler(0)]]) {
    uint sl = (in.uv.y >= 0.5f) ? 1u : 0u;
    float2 f = fract(float2(in.uv.x * 2.0f, in.uv.y * 2.0f)) * 2.0f - 1.0f;
    float3 dir = (in.uv.x < 0.5f) ? float3(1.0f, f.y * 0.6f, f.x * 0.6f)
                                  : float3(f.x * 0.6f, f.y * 0.6f, 1.0f);
    float c = dca.sample_compare(s_cmp, dir, sl, 0.5f);
    return float4(c, float(sl) * 0.6f + 0.2f, 1.0f - c, 1.0f);
}

// ---- 842: texture2d_array sample with int2 offset & explicit level ----
fragment float4 fs_2da_off_lod_w24(VOut in [[stage_in]],
                                   texture2d_array<float> ta [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 2.0f), 1u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float2 uv = fract(in.uv * 2.0f);
    float4 c = ta.sample(s, uv, sl, level(0.0f), int2(1, -1));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 843: texture3d sample with int3 offset & explicit level ----
fragment float4 fs_3d_off_lod_w24(VOut in [[stage_in]],
                                  texture3d<float> t3d [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, (in.uv.x + in.uv.y) * 0.5f);
    float4 c = t3d.sample(s, uvw, level(0.0f), int3(1, -1, 1));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 844: texture2d read from explicit mip levels 0, 1, 2 ----
fragment float4 fs_2d_read_mips_w24(VOut in [[stage_in]],
                                    texture2d<float> t [[texture(0)]]) {
    uint2 p0 = min(uint2(in.uv * 16.0f), uint2(15u));
    uint2 p1 = min(uint2(in.uv * 8.0f),  uint2(7u));
    uint2 p2 = min(uint2(in.uv * 4.0f),  uint2(3u));
    float4 c0 = t.read(p0, 0u);
    float4 c1 = t.read(p1, 1u);
    float4 c2 = t.read(p2, 2u);
    return float4(saturate(c0.rgb * 0.34f + c1.rgb * 0.33f + c2.rgb * 0.33f), 1.0f);
}

// ---- 845: texture2d_array read from explicit mip levels 0 & 1 ----
fragment float4 fs_2da_read_mips_w24(VOut in [[stage_in]],
                                     texture2d_array<float> ta [[texture(0)]]) {
    uint sl = min(uint(in.uv.x * 2.0f), 1u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float2 uv = fract(in.uv * 2.0f);
    uint2 p0 = min(uint2(uv * 16.0f), uint2(15u));
    uint2 p1 = min(uint2(uv * 8.0f),  uint2(7u));
    float4 c0 = ta.read(p0, sl, 0u);
    float4 c1 = ta.read(p1, sl, 1u);
    return float4(saturate(c0.rgb * 0.5f + c1.rgb * 0.5f), 1.0f);
}

// ---- 846: texture3d read from explicit mip levels 0 & 1 ----
fragment float4 fs_3d_read_mips_w24(VOut in [[stage_in]],
                                    texture3d<float> t3d [[texture(0)]]) {
    uint3 p0 = min(uint3(uint(in.uv.x * 8.0f), uint(in.uv.y * 8.0f), uint((in.uv.x + in.uv.y) * 4.0f)), uint3(7u));
    uint3 p1 = min(uint3(uint(in.uv.x * 4.0f), uint(in.uv.y * 4.0f), uint((in.uv.x + in.uv.y) * 2.0f)), uint3(3u));
    float4 c0 = t3d.read(p0, 0u);
    float4 c1 = t3d.read(p1, 1u);
    return float4(saturate(c0.rgb * 0.5f + c1.rgb * 0.5f), 1.0f);
}

// ---- 849 & 850: R8Uint/RG8Uint & R8Sint/RG8Sint RT write & read ----
fragment uint4 fs_write_r8u_rg8u_w24(VOut in [[stage_in]]) {
    return uint4(uint(in.uv.x * 240.0f), uint(in.uv.y * 240.0f), 0u, 1u);
}
fragment float4 fs_read_r8u_rg8u_w24(VOut in [[stage_in]],
                                     texture2d<uint> t0 [[texture(0)]],
                                     texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint r0 = t0.read(p).x;
    uint2 rg1 = t1.read(p).xy;
    return float4(float(r0) / 255.0f, float(rg1.x) / 255.0f, float(rg1.y) / 255.0f, 1.0f);
}
fragment int4 fs_write_r8s_rg8s_w24(VOut in [[stage_in]]) {
    return int4(int(in.uv.x * 200.0f) - 100, int(in.uv.y * 200.0f) - 100, 0, 1);
}
fragment float4 fs_read_r8s_rg8s_w24(VOut in [[stage_in]],
                                     texture2d<int> t0 [[texture(0)]],
                                     texture2d<int> t1 [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    int r0 = t0.read(p).x;
    int2 rg1 = t1.read(p).xy;
    return float4(float(r0 + 128) / 255.0f, float(rg1.x + 128) / 255.0f, float(rg1.y + 128) / 255.0f, 1.0f);
}

// ---- 853: Vertex 2-comp normalized integer formats ----
struct VInNorm2W24 {
    float2 pos  [[attribute(0)]];
    float2 uc2n [[attribute(1)]];
    float2 c2n  [[attribute(2)]];
    float2 us2n [[attribute(3)]];
    float2 s2n  [[attribute(4)]];
};
vertex VOut vs_vfmt_norm2_w24(VInNorm2W24 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float r = saturate(in.uc2n.x * 0.5f + (in.c2n.x * 0.5f + 0.5f) * 0.5f);
    float g = saturate(in.us2n.x * 0.5f + (in.s2n.x * 0.5f + 0.5f) * 0.5f);
    float b = saturate(in.uc2n.y * 0.5f + in.us2n.y * 0.5f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 854: Vertex 1-comp scalar attributes (Float, Int, UInt, Half) ----
struct VInScalarW24 {
    float2 pos [[attribute(0)]];
    float  sf  [[attribute(1)]];
    int    si  [[attribute(2)]];
    uint   su  [[attribute(3)]];
    half   sh  [[attribute(4)]];
};
vertex VOut vs_vfmt_scalar_w24(VInScalarW24 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv = float2(0.0f);
    float r = saturate(in.sf * 0.5f + float(in.sh) * 0.5f);
    float g = saturate(float(in.si + 100) / 200.0f);
    float b = saturate(float(in.su) / 255.0f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 855: 4 vertex buffers with mixed step functions/rates ----
struct VIn4BufW24 {
    float2 pos [[attribute(0)]]; // buf 0, per-vertex
    float2 uv  [[attribute(1)]]; // buf 1, per-vertex
    float2 off [[attribute(2)]]; // buf 2, per-instance rate=1
    float4 col [[attribute(3)]]; // buf 3, per-instance rate=2
};
vertex VOut vs_4vbuf_mixed_w24(VIn4BufW24 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos * 0.28f + in.off, 0.0f, 1.0f);
    o.uv = in.uv;
    o.col = float4(saturate(in.col.rgb * (0.6f + 0.4f * in.uv.x)), 1.0f);
    return o;
}

// ---- 859: Separate RGB/Alpha blend test (visualize RGBA including alpha) ----
fragment float4 fs_vis_rgba_alpha_w24(VOut in [[stage_in]],
                                      texture2d<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, in.uv);
    return float4(saturate(c.r * 0.5f + c.a * 0.5f), saturate(c.g), saturate(c.b * 0.5f + c.a * 0.5f), 1.0f);
}

// ---- 861: threadgroup atomic_uint all ops ----
kernel void cs_tg_atomic_u32_w24(device uint *out [[buffer(0)]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint ua[7];
    if (lid == 0u) {
        atomic_store_explicit(&ua[0], 100u, memory_order_relaxed);
        atomic_store_explicit(&ua[1], 10000u, memory_order_relaxed);
        atomic_store_explicit(&ua[2], 0xFFFFFFFFu, memory_order_relaxed);
        atomic_store_explicit(&ua[3], 0u, memory_order_relaxed);
        atomic_store_explicit(&ua[4], 0x12345678u, memory_order_relaxed);
        atomic_store_explicit(&ua[5], 99999u, memory_order_relaxed);
        atomic_store_explicit(&ua[6], 0u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 32u) {
        uint v = lid * 17u + 3u;
        atomic_fetch_add_explicit(&ua[0], v, memory_order_relaxed);
        atomic_fetch_sub_explicit(&ua[1], v, memory_order_relaxed);
        atomic_fetch_and_explicit(&ua[2], ~(1u << (lid & 7u)), memory_order_relaxed);
        atomic_fetch_or_explicit(&ua[3], 1u << (lid & 15u), memory_order_relaxed);
        atomic_fetch_xor_explicit(&ua[4], v, memory_order_relaxed);
        atomic_fetch_min_explicit(&ua[5], v + 50u, memory_order_relaxed);
        atomic_fetch_max_explicit(&ua[6], v, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        for (int i = 0; i < 7; ++i) out[i] = atomic_load_explicit(&ua[i], memory_order_relaxed);
    }
}

// ---- 862: threadgroup struct array ----
struct TgItemW24 {
    float val;
    int   tag;
};
kernel void cs_tg_struct_arr_w24(device uint *out [[buffer(0)]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    threadgroup TgItemW24 items[32];
    if (lid < 32u) {
        items[lid].val = float(lid) * 1.25f + 0.5f;
        items[lid].tag = int(lid) * 7 - 50;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 32u) {
        uint nb = (lid + 5u) & 31u;
        out[lid] = uint(int(round(items[nb].val * 10.0f)) + items[31u - lid].tag);
    }
}

// ---- 863: simd_prefix_inclusive_product & exclusive_product (float & int) ----
kernel void cs_simd_prefix_prod_w24(device uint *out [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]]) {
    float fv = (tid < 4u) ? (float(tid) * 0.5f + 1.0f) : 1.0f;
    int   iv = (tid < 4u) ? (int(tid) + 2) : 1;
    float fi = simd_prefix_inclusive_product(fv);
    float fe = simd_prefix_exclusive_product(fv);
    int   ii = simd_prefix_inclusive_product(iv);
    int   ie = simd_prefix_exclusive_product(iv);
    if (tid < 4u) {
        out[tid * 4u + 0u] = uint(int(round(fi * 100.0f)));
        out[tid * 4u + 1u] = uint(int(round(fe * 100.0f)));
        out[tid * 4u + 2u] = uint(ii);
        out[tid * 4u + 3u] = uint(ie);
    }
}

// ---- 864: quad_shuffle_up, quad_shuffle_down, quad_product ----
kernel void cs_quad_ext_w24(device uint *out [[buffer(0)]],
                            uint tid [[thread_position_in_grid]],
                            uint lane [[thread_index_in_simdgroup]]) {
    uint ql = lane & 3u;
    float fv = float(ql) * 0.5f + 1.0f;
    int   iv = int(ql) + 2;
    float qu = quad_shuffle_up(fv, 1u);
    float qd = quad_shuffle_down(fv, 1u);
    float qpf = quad_product(fv);
    int   qpi = quad_product(iv);
    if (tid < 4u) {
        out[tid * 4u + 0u] = (tid >= 1u) ? uint(int(round(qu * 100.0f))) : 0u;
        out[tid * 4u + 1u] = (tid < 3u)  ? uint(int(round(qd * 100.0f))) : 0u;
        out[tid * 4u + 2u] = uint(int(round(qpf * 100.0f)));
        out[tid * 4u + 3u] = uint(qpi);
    }
}

// ---- 865: 64-bit ulong bitwise + popcount, clz, ctz ----
kernel void cs_i64_bitcnt_w24(device const ulong *in [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint tid [[thread_position_in_grid]]) {
    if (tid < 8u) {
        ulong a = in[tid * 2u];
        ulong b = in[tid * 2u + 1u];
        ulong c = (a & b) ^ (~a | (b << 3));
        out[tid * 4u + 0u] = uint(popcount(a));
        out[tid * 4u + 1u] = uint(clz(a));
        out[tid * 4u + 2u] = uint(ctz(b));
        out[tid * 4u + 3u] = uint((c ^ (c >> 32)) & 0xFFFFFFFFul);
    }
}

// ---- 866: Compute sample texture2d_array -> write texture2d_array ----
kernel void cs_sample_write_2da_w24(texture2d_array<float> src [[texture(0)]],
                                    texture2d_array<float, access::write> dst [[texture(1)]],
                                    sampler s [[sampler(0)]],
                                    uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 16u && tid.y < 16u && tid.z < 4u) {
        float2 uv = (float2(tid.xy) + 0.5f) / 16.0f;
        float4 c = src.sample(s, uv, tid.z, level(0.0f));
        dst.write(float4(c.brg, 1.0f), tid.xy, tid.z);
    }
}

// ---- 867: Compute sample texture3d -> write texture3d ----
kernel void cs_sample_write_3d_w24(texture3d<float> src [[texture(0)]],
                                   texture3d<float, access::write> dst [[texture(1)]],
                                   sampler s [[sampler(0)]],
                                   uint3 tid [[thread_position_in_grid]]) {
    if (tid.x < 8u && tid.y < 8u && tid.z < 4u) {
        float3 uvw = (float3(tid) + 0.5f) / float3(8.0f, 8.0f, 4.0f);
        float4 c = src.sample(s, uvw, level(0.0f));
        dst.write(float4(c.gbr, 1.0f), tid);
    }
}

// ---- 868: E2E Deferred G-Buffer (Albedo + Normal + Depth) -> Lighting Pass ----
struct GBufferOutW24 {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
};
fragment GBufferOutW24 fs_gbuf_mrt_w24(VOut in [[stage_in]]) {
    GBufferOutW24 o;
    float2 d = in.uv * 2.0f - 1.0f;
    float3 n = normalize(float3(d.x * 0.6f, d.y * 0.6f, 1.0f));
    o.albedo = float4(0.2f + 0.7f * in.uv.x, 0.3f + 0.5f * in.uv.y, 0.6f - 0.4f * in.uv.x, 1.0f);
    o.normal = float4(n * 0.5f + 0.5f, 1.0f);
    return o;
}
fragment float4 fs_deferred_shade_w24(VOut in [[stage_in]],
                                      texture2d<float> g_alb [[texture(0)]],
                                      texture2d<float> g_nrm [[texture(1)]],
                                      depth2d<float>   g_dep [[texture(2)]],
                                      sampler s [[sampler(0)]]) {
    float3 alb = g_alb.sample(s, in.uv).rgb;
    float3 n = normalize(g_nrm.sample(s, in.uv).rgb * 2.0f - 1.0f);
    float  dep = g_dep.sample(s, in.uv);
    float3 L = normalize(float3(0.4f, 0.5f, 0.8f));
    float diff = max(dot(n, L), 0.0f);
    float att = saturate(1.2f - dep);
    return float4(saturate(alb * (0.2f + 0.8f * diff) * att), 1.0f);
}

// ============================================================================
// Wave 25 (869..908): Matrix transpose/det, half trig/exp, hadd/rhadd/addsat/
// subsat, rotate, signed extract/insert_bits, vec bitcounts, packed struct
// arrays, MSAA sample_id+sample_mask, vec derivatives, nested switch-in-loop,
// multi-slot pointer select, gather offset/2da/cube, bias/grad3d, mip query,
// RG32F/RGBA16F/R32U/RG16U RTs, 2da/3d blits, 10-10-10-2 & norm4 VFs, strip
// restart, scissor/depthBias/colorMask/4-MRT, signed atomic min/max/cmpxchg,
// 2D threadgroup tile transpose, simd min/max/bit, simd rotate/bcast, quad
// bcast/xor/sum, i64 arith/shifts, uint storage tex, E2E compute->gfx mesh
// ============================================================================

// ---- 869: float2x2/3x3/4x4 transpose, determinant, matrix add/sub/scale ----
fragment float4 fs_mat_trans_det_w25(VOut in [[stage_in]]) {
    float2 u = in.uv;
    float2x2 m2 = float2x2(float2(1.0f + u.x, 0.3f), float2(-0.4f, 0.8f + u.y));
    float2x2 m2t = transpose(m2);
    float d2 = determinant(m2);
    float3x3 m3 = float3x3(float3(1.0f, 0.2f * u.x, -0.1f),
                           float3(0.3f, 0.9f + 0.2f * u.y, 0.25f),
                           float3(-0.15f, 0.1f, 0.85f));
    float3x3 m3t = transpose(m3);
    float d3 = determinant(m3);
    float4x4 m4 = float4x4(float4(1.0f, 0.1f, 0.0f, 0.0f),
                           float4(-0.1f, 0.9f, 0.2f * u.x, 0.0f),
                           float4(0.0f, -0.2f * u.y, 0.8f, 0.1f),
                           float4(0.05f, 0.0f, -0.1f, 1.1f));
    float4x4 m4t = transpose(m4);
    float d4 = determinant(m4);
    float2 v2 = (m2t + m2 * 0.5f) * float2(0.4f, 0.6f);
    float3 v3 = (m3t - m3 * 0.25f) * float3(0.5f, 0.3f, 0.4f);
    float4 v4 = m4t * float4(0.3f, 0.4f, 0.5f, 0.6f);
    float r = saturate(d2 * 0.35f + v2.x * 0.25f);
    float g = saturate(d3 * 0.45f + v3.y * 0.35f);
    float b = saturate(d4 * 0.4f + v4.z * 0.4f);
    return float4(r, g, b, 1.0f);
}

// ---- 870: half trig & exp/log/pow ----
fragment float4 fs_half_trig_exp_w25(VOut in [[stage_in]]) {
    half2 u = half2(in.uv) * half(0.8h) + half(0.1h);
    half s = sin(u.x * half(3.0h)) * half(0.5h) + half(0.5h);
    half c = cos(u.y * half(2.5h)) * half(0.5h) + half(0.5h);
    half a = atan2(u.y, u.x) * half(0.6h);
    half e = exp2(u.x) * half(0.35h);
    half l = log2(u.y + half(1.0h));
    half p = pow(u.x, half(1.5h));
    return float4(saturate(float(s * half(0.5h) + e * half(0.5h))),
                  saturate(float(c * half(0.5h) + l * half(0.5h))),
                  saturate(float(a * half(0.5h) + p * half(0.5h))), 1.0f);
}

// ---- 871: hadd & rhadd on scalar & int2/uint2/int4/uint4 ----
fragment float4 fs_hadd_rhadd_w25(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 200.0f) - 100;
    int iy = int(in.uv.y * 200.0f) - 80;
    uint ux = uint(in.uv.x * 250.0f) + 5u;
    uint uy = uint(in.uv.y * 250.0f) + 13u;
    int2 iv2 = hadd(int2(ix, iy), int2(iy + 17, ix - 23));
    uint2 uv2 = rhadd(uint2(ux, uy), uint2(uy + 3u, ux + 7u));
    int4 iv4 = rhadd(int4(ix, iy, ix + 5, iy - 9), int4(31, -41, 53, -19));
    uint4 uv4 = hadd(uint4(ux, uy, ux + 11u, uy + 29u), uint4(100u, 200u, 50u, 150u));
    float r = saturate(float(iv2.x + iv4.z + 150) / 300.0f);
    float g = saturate(float(uv2.y + uv4.x) / 512.0f);
    float b = saturate(float(iv4.w + 100 + int(uv4.w)) / 360.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 872: addsat & subsat on int2/uint2/int4/uint4 & short2/ushort2 ----
fragment float4 fs_addsat_subsat_w25(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 100.0f);
    int iy = int(in.uv.y * 100.0f);
    int2 s2 = addsat(int2(2147483600, -2147483600), int2(ix * 2, -iy * 2));
    uint2 u2 = subsat(uint2(uint(ix), 40u), uint2(50u, uint(iy)));
    short2 sh2 = addsat(short2(32700, -32700), short2(short(ix * 2), short(-iy * 2)));
    ushort2 ush2 = subsat(ushort2(ushort(ix * 3), 120), ushort2(150, ushort(iy * 3)));
    float r = saturate((s2.x == 2147483647 ? 0.45f : 0.15f) + (s2.y == -2147483648 ? 0.45f : 0.1f));
    float g = saturate(float(u2.x + u2.y) / 90.0f);
    float b = saturate(float(int(sh2.x) - 32600 + int(ush2.x)) / 350.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 873: rotate() on uint, uint2, uint4, ushort, uchar ----
fragment float4 fs_rotate_vecs_w25(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 255.0f) + 1u;
    uint y = uint(in.uv.y * 255.0f) + 1u;
    uint r1 = rotate(0x12345678u ^ x, (x & 15u) + 1u);
    uint2 r2 = rotate(uint2(x * 0x010101u, y * 0x020103u), uint2(5u, 11u));
    uint4 r4 = rotate(uint4(x, y, x ^ y, x + y), uint4(3u, 7u, 13u, 19u));
    ushort rs = rotate(ushort(0xA500u | (x & 0xFFu)), ushort(4u));
    uchar rc = rotate(uchar(x & 0xFFu), uchar(3u));
    float r = float((r1 ^ r2.x) & 0xFFu) / 255.0f;
    float g = float((r2.y ^ r4.z) & 0xFFu) / 255.0f;
    float b = float((uint(rs) ^ uint(rc) ^ r4.w) & 0xFFu) / 255.0f;
    return float4(r, g, b, 1.0f);
}

// ---- 874: extract_bits & insert_bits (signed & unsigned, dynamic offset/count) ----
fragment float4 fs_bitfield_dyn_w25(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 63.0f);
    uint y = uint(in.uv.y * 63.0f);
    uint off = (x & 7u) + 2u;
    uint cnt = (y & 3u) + 4u;
    int sval = int(0xF0A53C91u ^ (x * 0x01010101u));
    uint uval = 0x5A3C91E7u ^ (y * 0x01020304u);
    int es = extract_bits(sval, off, cnt);
    uint eu = extract_bits(uval, off, cnt);
    int ins_s = insert_bits(sval, int(y), off, cnt);
    uint ins_u = insert_bits(uval, x, off, cnt);
    float r = saturate(float(es + 128) / 256.0f);
    float g = saturate(float(eu & 0xFFu) / 255.0f);
    float b = float((uint(ins_s) ^ ins_u) & 0xFFu) / 255.0f;
    return float4(r, g, b, 1.0f);
}

// ---- 875: reverse_bits, clz, ctz, popcount on uint2/uint4 & ushort/uchar ----
fragment float4 fs_bitcnt_vecs_w25(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 255.0f) + 1u;
    uint y = uint(in.uv.y * 255.0f) + 1u;
    uint2 rv2 = reverse_bits(uint2(x, y));
    uint4 pc4 = popcount(uint4(x, y, x ^ y, x * y + 1u));
    uint2 lz2 = clz(uint2(x, y << 8u));
    uint2 tz2 = ctz(uint2(x | 16u, y | 32u));
    ushort us = popcount(ushort((x << 8u) | y));
    uchar uc = reverse_bits(uchar(x & 0xFFu));
    float r = saturate(float((rv2.x >> 24u) ^ pc4.x) / 255.0f);
    float g = saturate(float(lz2.x + lz2.y + tz2.x + tz2.y) / 64.0f);
    float b = saturate(float(uint(us) * 12u + (uint(uc) >> 1u)) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 876: packed_float3 / packed_half4 / packed_int3 array in constant buffer ----
struct PackedRecW25 {
    packed_float3 pos;
    packed_half4  col;
    packed_int3   tag;
};
fragment float4 fs_packed_arr_w25(VOut in [[stage_in]],
                                  constant PackedRecW25 *arr [[buffer(0)]]) {
    uint idx = min(uint(in.uv.x * 4.0f), 3u);
    float3 p = float3(arr[idx].pos);
    float4 c = float4(arr[idx].col);
    int3   t = int3(arr[idx].tag);
    float r = saturate(p.x * 0.4f + c.x * 0.4f + float(t.x) * 0.02f);
    float g = saturate(p.y * 0.4f + c.y * 0.4f + float(t.y) * 0.02f);
    float b = saturate(p.z * 0.4f + c.z * 0.4f + float(t.z) * 0.02f);
    return float4(r, g, b, 1.0f);
}

// ---- 877: [[sample_id]] + [[sample_mask]] input in 4x MSAA fragment ----
fragment float4 fs_msaa_sid_smask_w25(VOut in [[stage_in]],
                                      uint sid [[sample_id]],
                                      uint smask [[sample_mask]]) {
    float r = saturate(float(sid) / 3.0f * 0.6f + in.uv.x * 0.3f);
    float g = saturate(((smask & (1u << sid)) != 0u ? 0.7f : 0.1f) + in.uv.y * 0.2f);
    float b = saturate(((smask & 0xFu) != 0u ? 0.8f : 0.0f));
    return float4(r, g, b, 1.0f);
}

// ---- 878: dfdx/dfdy/fwidth on float2/float3/float4 ----
fragment float4 fs_vec_derivs_w25(VOut in [[stage_in]]) {
    float2 u = in.uv;
    float2 v2 = float2(u.x * u.x, u.y * u.y);
    float3 v3 = float3(u.x * 2.0f, u.y * 3.0f, (u.x + u.y) * 1.5f);
    float4 v4 = float4(u.x, u.y, u.x * u.y, 1.0f - u.x);
    float2 d2 = abs(dfdx(v2)) * 20.0f;
    float3 d3 = abs(dfdy(v3)) * 12.0f;
    float4 d4 = fwidth(v4) * 15.0f;
    return float4(saturate(d2.x + d4.x), saturate(d3.y + d4.y), saturate(d3.z + d4.z), 1.0f);
}

// ---- 879: Nested switch inside for-loop with break & continue ----
fragment float4 fs_switch_in_loop_w25(VOut in [[stage_in]]) {
    int mode = int(in.uv.x * 6.0f);
    int limit = int(in.uv.y * 5.0f) + 2;
    int acc = 0;
    for (int i = 0; i < 8; ++i) {
        if (i == limit) break;
        if ((i & 1) == 1 && mode >= 3) continue;
        switch ((mode + i) & 3) {
            case 0: acc += 11; break;
            case 1: acc += 23; break;
            case 2: acc += 37; break;
            default: acc += 5; break;
        }
    }
    return float4(saturate(float(acc & 0xFF) / 255.0f),
                  saturate(float(acc) / 180.0f),
                  saturate(float(mode * 30 + limit * 10) / 255.0f), 1.0f);
}

// ---- 880: Dynamic pointer select between two constant buffers + GEP ----
fragment float4 fs_ptr_select_cbufs_w25(VOut in [[stage_in]],
                                        constant float4 *b0 [[buffer(0)]],
                                        constant float4 *b1 [[buffer(1)]]) {
    constant float4 *p = (in.uv.x >= 0.5f) ? b1 : b0;
    uint idx = (in.uv.y >= 0.5f) ? 1u : 0u;
    float4 c = p[idx];
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 881: texture2d gather with int2 offset & component::x/y/z/w ----
fragment float4 fs_tex2d_gather_off_w25(VOut in [[stage_in]],
                                        texture2d<float> t [[texture(0)]],
                                        sampler s [[sampler(0)]]) {
    float2 uv = in.uv * 0.7f + 0.15f;
    float4 gx = t.gather(s, uv, int2(1, 0), component::x);
    float4 gy = t.gather(s, uv, int2(0, 1), component::y);
    float4 gz = t.gather(s, uv, int2(-1, 1), component::z);
    float4 gw = t.gather(s, uv, int2(1, -1), component::w);
    return float4(saturate((gx.x + gx.y + gx.z + gx.w) * 0.25f),
                  saturate((gy.x + gy.y + gy.z + gy.w) * 0.25f),
                  saturate((gz.x + gz.y + gz.z + gz.w) * 0.25f),
                  saturate((gw.x + gw.y + gw.z + gw.w) * 0.25f * 0.5f + 0.5f));
}

// ---- 882: texture2d_array gather with component::x/y/z/w ----
fragment float4 fs_tex2da_gather_comp_w25(VOut in [[stage_in]],
                                          texture2d_array<float> ta [[texture(0)]],
                                          sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 4.0f), 3u);
    float2 uv = float2(fract(in.uv.x * 4.0f), in.uv.y) * 0.7f + 0.15f;
    float4 gx = ta.gather(s, uv, sl, int2(0, 0), component::x);
    float4 gy = ta.gather(s, uv, sl, int2(0, 0), component::y);
    float4 gz = ta.gather(s, uv, sl, int2(0, 0), component::z);
    return float4(saturate((gx.x + gx.z) * 0.5f),
                  saturate((gy.y + gy.w) * 0.5f),
                  saturate((gz.x + gz.y) * 0.5f), 1.0f);
}

// ---- 883: texturecube gather with component::x/y/z ----
fragment float4 fs_texcube_gather_comp_w25(VOut in [[stage_in]],
                                           texturecube<float> tc [[texture(0)]],
                                           sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x * 0.6f, p.y * 0.6f, 1.0f));
    float4 gx = tc.gather(s, dir, component::x);
    float4 gy = tc.gather(s, dir, component::y);
    float4 gz = tc.gather(s, dir, component::z);
    return float4(saturate((gx.x + gx.y + gx.z + gx.w) * 0.25f),
                  saturate((gy.x + gy.y + gy.z + gy.w) * 0.25f),
                  saturate((gz.x + gz.y + gz.z + gz.w) * 0.25f), 1.0f);
}

// ---- 884: texture2d sample with positive & negative bias() ----
fragment float4 fs_tex2d_bias_w25(VOut in [[stage_in]],
                                  texture2d<float> t [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    float b = (in.uv.x < 0.33f) ? -1.0f : ((in.uv.x < 0.66f) ? 1.25f : 2.75f);
    float4 c = t.sample(s, in.uv, bias(b));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 885: texture2d_array sample with bias() ----
fragment float4 fs_tex2da_bias_w25(VOut in [[stage_in]],
                                   texture2d_array<float> ta [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    uint sl = (in.uv.y >= 0.5f) ? 1u : 0u;
    float b = (in.uv.x >= 0.5f) ? 2.0f : 0.0f;
    float4 c = ta.sample(s, in.uv, sl, bias(b));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 886: texture3d sample with bias() & gradient3d() ----
fragment float4 fs_tex3d_bias_grad_w25(VOut in [[stage_in]],
                                       texture3d<float> t3 [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, fract(in.uv.x + in.uv.y));
    float4 c = (in.uv.x < 0.5f)
        ? t3.sample(s, uvw, bias(1.5f))
        : t3.sample(s, uvw, gradient3d(float3(0.25f, 0.0f, 0.0f), float3(0.0f, 0.25f, 0.0f)));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 887: texture2d get_width(mip), get_height(mip), get_num_mip_levels() ----
fragment float4 fs_tex2d_mip_query_w25(VOut in [[stage_in]],
                                       texture2d<float> t [[texture(0)]]) {
    uint nm = t.get_num_mip_levels();
    uint mip = min(uint(in.uv.x * 4.0f), nm - 1u);
    uint w = t.get_width(mip);
    uint h = t.get_height(mip);
    return float4(saturate(float(w) / 32.0f), saturate(float(h) / 16.0f), saturate(float(nm) / 8.0f), 1.0f);
}

// ---- 888: texture3d get_width/height/depth(mip) ----
fragment float4 fs_tex3d_mip_query_w25(VOut in [[stage_in]],
                                       texture3d<float> t3 [[texture(0)]]) {
    uint nm = t3.get_num_mip_levels();
    uint mip = min(uint(in.uv.x * 3.0f), nm - 1u);
    uint w = t3.get_width(mip);
    uint h = t3.get_height(mip);
    uint d = t3.get_depth(mip);
    return float4(saturate(float(w) / 16.0f), saturate(float(h) / 8.0f), saturate(float(d) / 8.0f), 1.0f);
}

// ---- 889: RG32Float + RGBA16Float RT write & sample ----
fragment float4 fs_write_rg32f_w25(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.85f + 0.1f, in.uv.y * 0.75f + 0.15f, (in.uv.x + in.uv.y) * 0.4f, 1.0f);
}
fragment float4 fs_sample_rg32_rgba16_w25(VOut in [[stage_in]],
                                          texture2d<float> t0 [[texture(0)]],
                                          texture2d<float> t1 [[texture(1)]],
                                          sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    return float4(saturate(a.x * 0.5f + b.x * 0.5f),
                  saturate(a.y * 0.5f + b.y * 0.5f),
                  saturate(b.z), 1.0f);
}

// ---- 890: R32Uint + RG16Uint RT write & read ----
fragment uint4 fs_write_r32u_rg16u_w25(VOut in [[stage_in]]) {
    uint rx = uint(in.uv.x * 240.0f) + 10u;
    uint ry = uint(in.uv.y * 240.0f) + 5u;
    return uint4(rx, ry, rx ^ ry, 255u);
}
fragment float4 fs_read_r32u_rg16u_w25(VOut in [[stage_in]],
                                       texture2d<uint> t0 [[texture(0)]],
                                       texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 a = t0.read(p);
    uint4 b = t1.read(p);
    return float4(saturate(float(a.x) / 255.0f),
                  saturate(float(b.x) / 255.0f),
                  saturate(float(b.y) / 255.0f), 1.0f);
}

// ---- 893: UChar4Normalized, Char4Normalized, UShort4Normalized, Short4Normalized ----
struct VInNorm4W25 {
    float2 pos [[attribute(0)]];
    float4 uc4 [[attribute(1)]];
    float4 sc4 [[attribute(2)]];
    float4 us4 [[attribute(3)]];
    float4 ss4 [[attribute(4)]];
};
vertex VOut vs_vfmt_norm4_w25(VInNorm4W25 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    float r = saturate(in.uc4.x * 0.5f + (in.sc4.x * 0.5f + 0.5f) * 0.5f);
    float g = saturate(in.us4.y * 0.5f + (in.ss4.y * 0.5f + 0.5f) * 0.5f);
    float b = saturate(in.uc4.z * 0.5f + in.us4.w * 0.5f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 894: Half2/Half4 + Int1010102Normalized + UInt1010102Normalized ----
struct VInHalf10W25 {
    float2 pos  [[attribute(0)]];
    half2  h2   [[attribute(1)]];
    half4  h4   [[attribute(2)]];
    float4 i10  [[attribute(3)]];
    float4 u10  [[attribute(4)]];
};
vertex VOut vs_vfmt_half10_w25(VInHalf10W25 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = float2(in.h2);
    float r = saturate(float(in.h4.x) * 0.5f + (in.i10.x * 0.5f + 0.5f) * 0.5f);
    float g = saturate(float(in.h4.y) * 0.5f + in.u10.y * 0.5f);
    float b = saturate(float(in.h2.x) * 0.5f + in.u10.z * 0.5f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 895 / 896 / 897 / 898 / 899: simple vertex-colored shader ----
struct VInColW25 {
    float3 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_pos3_col_w25(VInColW25 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 1.0f);
    o.uv  = in.pos.xy * 0.5f + 0.5f;
    o.col = in.col;
    return o;
}
fragment float4 fs_vcol_w25(VOut in [[stage_in]]) {
    return in.col;
}

// ---- 900: 4-MRT with mixed pixel formats (RGBA8, RGBA16F, R32F, RG16Unorm) ----
struct Mrt4OutW25 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment Mrt4OutW25 fs_mrt4_mixed_w25(VOut in [[stage_in]]) {
    Mrt4OutW25 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.3f, 1.0f);
    o.c1 = float4(1.0f - in.uv.x, in.uv.y * 0.7f, 0.6f, 1.0f);
    o.c2 = float4((in.uv.x + in.uv.y) * 0.45f, 0.0f, 0.0f, 1.0f);
    o.c3 = float4(in.uv.y * 0.9f, (1.0f - in.uv.y) * 0.8f, 0.0f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_combine_w25(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    texture2d<float> t3 [[texture(3)]],
                                    sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    float4 c = t2.sample(s, in.uv);
    float4 d = t3.sample(s, in.uv);
    return float4(saturate(a.x * 0.5f + b.x * 0.5f),
                  saturate(c.x * 0.6f + d.x * 0.4f),
                  saturate(b.z * 0.5f + d.y * 0.5f), 1.0f);
}

// ---- 901: atomic_fetch_min/max (signed & unsigned) + compare_exchange_weak ----
kernel void cs_atomic_minmax_cas_w25(device atomic_int  *si [[buffer(0)]],
                                     device atomic_uint *ui [[buffer(1)]],
                                     device uint *out [[buffer(2)]],
                                     uint tid [[thread_position_in_grid]]) {
    int sv = int(tid) * 7 - 100;
    uint uv = (tid * 13u + 17u) ^ 0x55u;
    atomic_fetch_min_explicit(&si[0], sv, memory_order_relaxed);
    atomic_fetch_max_explicit(&si[1], sv, memory_order_relaxed);
    atomic_fetch_min_explicit(&ui[0], uv, memory_order_relaxed);
    atomic_fetch_max_explicit(&ui[1], uv, memory_order_relaxed);
    // CAS loop to add (tid + 1) into ui[2]
    uint exp = atomic_load_explicit(&ui[2], memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&ui[2], &exp, exp + tid + 1u,
                                                  memory_order_relaxed, memory_order_relaxed)) {
    }
    threadgroup_barrier(mem_flags::mem_device);
    if (tid == 0u) {
        out[0] = uint(atomic_load_explicit(&si[0], memory_order_relaxed));
        out[1] = uint(atomic_load_explicit(&si[1], memory_order_relaxed));
        out[2] = atomic_load_explicit(&ui[0], memory_order_relaxed);
        out[3] = atomic_load_explicit(&ui[1], memory_order_relaxed);
        out[4] = atomic_load_explicit(&ui[2], memory_order_relaxed);
    }
}

// ---- 902: threadgroup 2D array tile transpose ----
kernel void cs_tg_2d_transpose_w25(device uint *out [[buffer(0)]],
                                   uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float tile[8][8];
    if (lid.x < 8u && lid.y < 8u) {
        tile[lid.y][lid.x] = float(lid.y * 10u + lid.x) + 0.5f;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid.x < 8u && lid.y < 8u) {
        float v = tile[lid.x][lid.y];
        out[lid.y * 8u + lid.x] = uint(int(round(v * 2.0f)));
    }
}

// ---- 903: simd_min/max/and/or/xor on signed int, uint, float ----
kernel void cs_simd_minmax_bit_w25(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]],
                                   uint lane [[thread_index_in_simdgroup]],
                                   uint sg_sz [[threads_per_simdgroup]]) {
    int sv = int(lane) - 3;
    uint uv = (lane & 7u) + 1u;
    float fv = float(lane) * 0.5f - 1.5f;
    // Clamp to first 4 lanes so result is independent of simdgroup size (4 vs 32)
    bool in4 = (lane < 4u);
    int smin_v = simd_min(in4 ? sv : 100);
    int smax_v = simd_max(in4 ? sv : -100);
    uint uand_v = simd_and(in4 ? (uv | 0xF0u) : 0xFFFFFFFFu);
    uint uor_v  = simd_or(in4 ? uv : 0u);
    uint uxor_v = simd_xor(in4 ? uv : 0u);
    float fmin_v = simd_min(in4 ? fv : 100.0f);
    float fmax_v = simd_max(in4 ? fv : -100.0f);
    if (tid == 0u && sg_sz >= 4u) {
        out[0] = uint(smin_v + 100);
        out[1] = uint(smax_v + 100);
        out[2] = uand_v;
        out[3] = uor_v;
        out[4] = uxor_v;
        out[5] = uint(int(round(fmin_v * 10.0f)) + 100);
        out[6] = uint(int(round(fmax_v * 10.0f)) + 100);
    }
}

// ---- 904: simd_shuffle_rotate_up/down + simd_broadcast_first ----
kernel void cs_simd_rot_bcast_w25(device uint *out [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]],
                                  uint lane [[thread_index_in_simdgroup]],
                                  uint sg_sz [[threads_per_simdgroup]]) {
    float fv = float(lane) * 2.0f + 1.0f;
    uint uv = lane * 10u + 3u;
    float ru = simd_shuffle_rotate_up(fv, 1u);
    uint rd = simd_shuffle_rotate_down(uv, 1u);
    float bf = simd_broadcast_first(fv);
    if (tid < 4u && sg_sz >= 4u) {
        // lane 1..2 are unaffected by wrap at sg_sz
        out[tid * 3u + 0u] = (tid >= 1u && tid <= 2u) ? uint(int(round(ru))) : 0u;
        out[tid * 3u + 1u] = (tid >= 1u && tid <= 2u) ? rd : 0u;
        out[tid * 3u + 2u] = uint(int(round(bf)));
    }
}

// ---- 905: quad_broadcast + quad_shuffle_xor + quad_sum ----
kernel void cs_quad_bcast_xor_sum_w25(device uint *out [[buffer(0)]],
                                      uint tid [[thread_position_in_grid]],
                                      uint lane [[thread_index_in_simdgroup]]) {
    uint ql = lane & 3u;
    float fv = float(ql) * 1.5f + 0.5f;
    int   iv = int(ql) * 5 - 3;
    float qb2 = quad_broadcast(fv, 2u);
    float qx1 = quad_shuffle_xor(fv, 1u);
    float qx3 = quad_shuffle_xor(fv, 3u);
    float qsf = quad_sum(fv);
    int   qsi = quad_sum(iv);
    if (tid < 4u) {
        out[tid * 5u + 0u] = uint(int(round(qb2 * 10.0f)));
        out[tid * 5u + 1u] = uint(int(round(qx1 * 10.0f)));
        out[tid * 5u + 2u] = uint(int(round(qx3 * 10.0f)));
        out[tid * 5u + 3u] = uint(int(round(qsf * 10.0f)));
        out[tid * 5u + 4u] = uint(qsi + 100);
    }
}

// ---- 906: int64_t & uint64_t mul, add, sub, shl, ashr, lshr, cmp ----
kernel void cs_i64_arith_shift_w25(device uint *out [[buffer(0)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid >= 8u) return;
    int64_t a = int64_t(tid) * 1000000007LL - 3000000000LL;
    int64_t b = int64_t(tid + 3u) * 500000003LL;
    int64_t s = a + b;
    int64_t d = a - b;
    int64_t m = (int64_t(tid) - 4LL) * 0x100000005LL;
    int64_t asr = a >> int64_t((tid & 3u) + 2u);
    uint64_t lsr = uint64_t(a) >> uint64_t((tid & 3u) + 2u);
    uint64_t shl = (uint64_t(tid) + 1ULL) << uint64_t(28u + (tid & 7u));
    uint cmp = (s < d ? 1u : 0u) | (uint64_t(a) > uint64_t(b) ? 2u : 0u);
    uint64_t acc = uint64_t(s) ^ uint64_t(d) ^ uint64_t(m) ^ uint64_t(asr) ^ lsr ^ shl ^ uint64_t(cmp);
    out[tid * 2u + 0u] = uint(acc & 0xFFFFFFFFULL);
    out[tid * 2u + 1u] = uint(acc >> 32ULL);
}

// ---- 907: Compute uint storage texture write (RGBA8Uint & R32Uint) ----
kernel void cs_write_uint_tex_w25(texture2d<uint, access::write> t0 [[texture(0)]],
                                  texture2d<uint, access::write> t1 [[texture(1)]],
                                  uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    t0.write(uint4(gid.x * 8u, gid.y * 8u, ((gid.x + gid.y) * 4u) & 255u, 255u), gid);
    t1.write(uint4((gid.x * 5u + gid.y * 3u) & 255u, 0u, 0u, 0u), gid);
}
fragment float4 fs_vis_uint_tex_w25(VOut in [[stage_in]],
                                    texture2d<uint> t0 [[texture(0)]],
                                    texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 a = t0.read(p);
    uint4 b = t1.read(p);
    return float4(saturate(float(a.x) / 255.0f),
                  saturate(float(a.y) / 255.0f),
                  saturate(float(b.x) / 255.0f), 1.0f);
}

// ---- 908: E2E compute->graphics generated mesh + depth lighting ----
struct GenVertW25 {
    float4 pos;
    float4 col;
};
kernel void cs_gen_mesh_w25(device GenVertW25 *verts [[buffer(0)]],
                            uint tid [[thread_position_in_grid]]) {
    if (tid >= 6u) return;
    float2 p[6] = {
        float2(-0.75f, -0.75f), float2( 0.75f, -0.75f), float2( 0.75f,  0.75f),
        float2(-0.75f, -0.75f), float2( 0.75f,  0.75f), float2(-0.75f,  0.75f)
    };
    float z[6] = { 0.3f, 0.5f, 0.7f, 0.3f, 0.7f, 0.5f };
    float3 c[6] = {
        float3(0.9f, 0.2f, 0.2f), float3(0.2f, 0.9f, 0.2f), float3(0.2f, 0.3f, 0.9f),
        float3(0.9f, 0.2f, 0.2f), float3(0.2f, 0.3f, 0.9f), float3(0.9f, 0.8f, 0.2f)
    };
    verts[tid].pos = float4(p[tid], z[tid], 1.0f);
    verts[tid].col = float4(c[tid], 1.0f);
}
vertex VOut vs_gen_mesh_w25(device const GenVertW25 *verts [[buffer(0)]],
                            uint vid [[vertex_id]]) {
    VOut o;
    o.pos = verts[vid].pos;
    o.uv  = verts[vid].pos.xy * 0.5f + 0.5f;
    o.col = verts[vid].col;
    return o;
}

// ============================================================================
// Wave 26 (909..948): half2/3/4 arith, hyperbolic trig, mulhi/madhi, char/short
// vec bitwise & cmp/select, float classify (isinf/isnan/copysign), geom ops,
// mixed flat/nopersp/persp interp, thread ptr out-params, setFragmentBufferOffset,
// unaligned char/short dynamic array indexing, discard in loop/switch, tex1d &
// tex1d_array, mirror-clamp & border samplers, sampler lod clamp, unnormalized
// sampler, sint/uint tex reads, texture swizzle & sub-mip/slice views, RG11B10F
// & RGB10A2Unorm RTs, generateMipmaps, fillBuffer/copyBuffer, indirect draws &
// dispatch, stepRate=2, winding+cull, depthClipMode=Clamp, min/max/revsub blend,
// dual-source blend, atomic_exchange, 3D wid/num_wg/lidx, dynamic tg float4,
// sint storage tex write, compute box blur, simd ballot/all/any/prefix, E2E
// compute-cull -> indirect-draw -> post-process
// ============================================================================

// ---- 909: half2/half3/half4 arithmetic & math ----
fragment float4 fs_half_vecs_arith_w26(VOut in [[stage_in]]) {
    half2 u = half2(in.uv) * half(0.8h) + half(0.1h);
    half3 a = half3(u.x, u.y, u.x + u.y);
    half3 b = half3(half(0.3h), half(0.7h), half(0.5h));
    half3 c = fma(a, b, half3(half(0.1h), half(0.2h), half(0.15h)));
    half4 d = mix(half4(c, half(1.0h)), half4(abs(a - b), half(1.0h)), half(0.4h));
    half2 e = clamp(fract(u * half(3.5h)) + floor(u * half(2.0h)) * half(0.25h), half(0.0h), half(1.0h));
    return float4(saturate(float(d.x * half(0.5h) + e.x * half(0.5h))),
                  saturate(float(d.y * half(0.5h) + e.y * half(0.5h))),
                  saturate(float(d.z)), 1.0f);
}

// ---- 910: hyperbolic & inverse hyperbolic trig (sinh/cosh/tanh/asinh/acosh/atanh) ----
fragment float4 fs_hyperbolic_w26(VOut in [[stage_in]]) {
    float2 u = in.uv * 0.7f + 0.1f;
    float sh = sinh(u.x) * 0.5f;
    float ch = (cosh(u.y) - 1.0f) * 1.5f;
    float th = tanh(u.x + u.y);
    float ash = asinh(u.x * 2.0f) * 0.5f;
    float ach = acosh(1.2f + u.y * 2.0f) * 0.4f;
    float ath = atanh(u.x * 0.8f) * 0.6f;
    return float4(saturate(sh * 0.5f + ash * 0.5f),
                  saturate(ch * 0.5f + ach * 0.5f),
                  saturate(th * 0.5f + ath * 0.5f), 1.0f);
}

// ---- 911: mulhi & madhi on int/uint/int2/uint2/int4/uint4 ----
fragment float4 fs_mulhi_madhi_w26(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 200.0f) - 100;
    int iy = int(in.uv.y * 200.0f) - 100;
    uint ux = uint(in.uv.x * 250.0f) + 1u;
    uint uy = uint(in.uv.y * 250.0f) + 1u;
    int s1 = mulhi(ix * 10000000, iy * 10000000);
    uint u1 = mulhi(ux * 10000000u, uy * 10000000u);
    int2 s2 = madhi(int2(ix * 20000000, iy * 20000000), int2(30000000, -40000000), int2(10, -20));
    uint2 u2 = madhi(uint2(ux * 20000000u, uy * 20000000u), uint2(50000000u, 60000000u), uint2(5u, 7u));
    float r = saturate(float((s1 + s2.x + 200) & 0xFF) / 255.0f);
    float g = saturate(float((u1 + u2.x) & 0xFFu) / 255.0f);
    float b = saturate(float((uint(s2.y) ^ u2.y) & 0xFFu) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 912: char4/uchar4/short4/ushort4 bitwise ops & shifts ----
fragment float4 fs_narrow_vec_bitops_w26(VOut in [[stage_in]]) {
    int x = int(in.uv.x * 120.0f) - 60;
    int y = int(in.uv.y * 120.0f) - 60;
    char4 c4 = (char4(char(x), char(y), char(-40), char(55)) >> char4(1, 2, 1, 2)) ^ char4(0x0F);
    uchar4 uc4 = (uchar4(uchar(x + 80), uchar(y + 80), 0xA5, 0x3C) >> uchar4(1, 2, 1, 2)) | uchar4(0x11);
    short4 s4 = (short4(short(x * 10), short(y * 10), -500, 700) >> short4(2, 3, 2, 3)) & short4(0xFF);
    ushort4 us4 = (ushort4(ushort(x + 100), ushort(y + 100), 0x1234, 0xABCD) << ushort4(1, 2, 1, 1)) >> ushort4(2, 2, 3, 4);
    float r = saturate(float((int(c4.x) + int(c4.z) + 128) & 0xFF) / 255.0f);
    float g = saturate(float((uint(uc4.x) + uint(uc4.y)) & 0xFFu) / 255.0f);
    float b = saturate(float((int(s4.z) + int(us4.w)) & 0xFF) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 913: char4/uchar4/short4/ushort4 comparisons, select, min, max, clamp ----
fragment float4 fs_narrow_vec_cmp_sel_w26(VOut in [[stage_in]]) {
    int x = int(in.uv.x * 100.0f) - 50;
    int y = int(in.uv.y * 100.0f) - 50;
    char4 a = char4(char(x), char(y), char(x + y), char(x - y));
    char4 b = char4(10, -10, 0, 20);
    char4 c = select(min(a, b), max(a, b), a > b);
    ushort4 ua = ushort4(ushort(x + 60), ushort(y + 60), 100, 200);
    ushort4 ub = clamp(ua, ushort4(30), ushort4(150));
    short4 sa = short4(short(x * 4), short(y * 4), -80, 90);
    short4 sb = select(short4(-50), short4(120), sa >= short4(0));
    float r = saturate(float(int(c.x) + int(c.y) + 120) / 240.0f);
    float g = saturate(float(uint(ub.x) + uint(ub.y)) / 300.0f);
    float b_ch = saturate(float(int(sb.x) + int(sb.z) + 150) / 300.0f);
    return float4(r, g, b_ch, 1.0f);
}

// ---- 914: isinf, isnan, isfinite, signbit, copysign ----
fragment float4 fs_float_classify_w26(VOut in [[stage_in]]) {
    float x = in.uv.x;
    float y = in.uv.y;
    float pos_inf = as_type<float>(0x7F800000u);
    float neg_inf = as_type<float>(0xFF800000u);
    float qnan    = as_type<float>(0x7FC00000u);
    float neg_z   = as_type<float>(0x80000000u);
    float v = (x < 0.25f) ? pos_inf : ((x < 0.5f) ? neg_inf : ((x < 0.75f) ? qnan : (y - 0.5f)));
    float cs = copysign(0.6f, (y < 0.5f) ? neg_z : 1.0f);
    float r = (isinf(v) ? 0.5f : 0.0f) + (isnan(v) ? 0.35f : 0.0f) + (isfinite(v) ? 0.15f : 0.0f);
    float g = (signbit(v) ? 0.65f : 0.2f);
    float b = saturate(cs * 0.5f + 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 915: geometric ops (length/distance/normalize/dot/cross/reflect/refract/faceforward) ----
fragment float4 fs_geom_ops_w26(VOut in [[stage_in]]) {
    float3 p = normalize(float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 1.0f));
    float3 n = normalize(float3(0.2f, 0.3f, 0.93f));
    float3 cr = cross(p, n);
    float3 rf = reflect(-p, n);
    float3 rr = refract(-p, n, 0.75f);
    float3 ff = faceforward(n, -p, n);
    float d = distance(p.xy, n.xy);
    float r = saturate(length(cr) * 0.6f + dot(rf, ff) * 0.4f);
    float g = saturate(rr.x * 0.5f + 0.5f);
    float b = saturate(d * 0.5f + ff.z * 0.4f);
    return float4(r, g, b, 1.0f);
}

// ---- 916: Mixed [[flat]], [[center_no_perspective]], [[center_perspective]] on w!=1 quad ----
struct InterpOutW26 {
    float4 pos [[position]];
    float2 uv_persp [[center_perspective]];
    float2 uv_nopersp [[center_no_perspective]];
    uint   tag_flat [[flat]];
};
vertex InterpOutW26 vs_interp_mix_w26(uint vid [[vertex_id]]) {
    float2 p[6] = {
        float2(-0.85f,-0.85f), float2(0.85f,-0.85f), float2(0.85f,0.85f),
        float2(-0.85f,-0.85f), float2(0.85f,0.85f), float2(-0.85f,0.85f)
    };
    float w[6] = { 1.0f, 1.0f, 3.0f, 1.0f, 3.0f, 3.0f };
    float2 u[6] = {
        float2(0,0), float2(1,0), float2(1,1),
        float2(0,0), float2(1,1), float2(0,1)
    };
    uint t[6] = { 1u, 1u, 1u, 2u, 2u, 2u };
    InterpOutW26 o;
    o.pos = float4(p[vid] * w[vid], 0.0f, w[vid]);
    o.uv_persp = u[vid];
    o.uv_nopersp = u[vid];
    o.tag_flat = t[vid];
    return o;
}
fragment float4 fs_interp_mix_w26(InterpOutW26 in [[stage_in]]) {
    return float4(saturate(in.uv_persp.y),
                  saturate(in.uv_nopersp.y),
                  saturate(float(in.tag_flat) * 0.4f), 1.0f);
}

// ---- 917: Function with thread pointer out-params (__attribute__((noinline))) ----
static __attribute__((noinline)) void compute_out_w26(float2 u, thread float3 *out_c, thread int *out_k) {
    float3 c = float3(u.x * 0.8f + 0.1f, u.y * 0.7f + 0.15f, (u.x + u.y) * 0.45f);
    *out_c = c;
    *out_k = int(u.x * 10.0f) + int(u.y * 5.0f);
}
fragment float4 fs_thread_out_param_w26(VOut in [[stage_in]]) {
    float3 c = float3(0.0f);
    int k = 0;
    compute_out_w26(in.uv, &c, &k);
    return float4(saturate(c.x), saturate(c.y), saturate(c.z * 0.5f + float(k) / 30.0f), 1.0f);
}

// ---- 918: setFragmentBufferOffset dynamic update ----
fragment float4 fs_buf_off_w26(VOut in [[stage_in]],
                               constant float4 &c0 [[buffer(0)]]) {
    return float4(saturate(c0.rgb * (0.5f + 0.5f * in.uv.x)), 1.0f);
}

// ---- 919: Dynamic unaligned char/short/ushort buffer array indexing ----
fragment float4 fs_subword_dyn_idx_w26(VOut in [[stage_in]],
                                       constant uchar  *b_u8  [[buffer(0)]],
                                       constant char   *b_s8  [[buffer(1)]],
                                       constant ushort *b_u16 [[buffer(2)]],
                                       constant short  *b_s16 [[buffer(3)]]) {
    uint i = min(uint(in.uv.x * 16.0f), 15u);
    uint j = min(uint(in.uv.y * 16.0f), 15u);
    float r = saturate(float(b_u8[i]) / 255.0f);
    float g = saturate(float(int(b_s8[j]) + 128) / 255.0f);
    float b = saturate(float(int(b_u16[i]) + int(b_s16[j]) + 200) / 512.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 920: discard_fragment inside loop & switch ----
fragment float4 fs_discard_loop_switch_w26(VOut in [[stage_in]]) {
    int bx = int(in.uv.x * 8.0f);
    int by = int(in.uv.y * 8.0f);
    for (int i = 0; i < 4; ++i) {
        if (i == (bx & 3) && ((bx + by) & 1) == 0) {
            switch (by & 3) {
                case 0: discard_fragment(); break;
                case 2: discard_fragment(); break;
                default: break;
            }
        }
    }
    return float4(saturate(in.uv.x * 0.9f + 0.1f), saturate(in.uv.y * 0.9f + 0.1f), 0.7f, 1.0f);
}

// ---- 921: texture1d<float> sample, read, get_width ----
fragment float4 fs_tex1d_w26(VOut in [[stage_in]],
                             texture1d<float> t1 [[texture(0)]],
                             sampler s [[sampler(0)]]) {
    float4 cs = t1.sample(s, in.uv.x);
    uint w = t1.get_width();
    uint idx = min(uint(in.uv.y * float(w)), w - 1u);
    float4 cr = t1.read(idx);
    return float4(saturate(cs.r * 0.5f + cr.r * 0.5f),
                  saturate(cs.g * 0.5f + cr.g * 0.5f),
                  saturate(float(w) / 32.0f), 1.0f);
}

// ---- 922: texture1d_array<float> sample, read, get_width, get_array_size ----
fragment float4 fs_tex1da_w26(VOut in [[stage_in]],
                              texture1d_array<float> t1a [[texture(0)]],
                              sampler s [[sampler(0)]]) {
    uint ns = t1a.get_array_size();
    uint sl = min(uint(in.uv.y * float(ns)), ns - 1u);
    float4 cs = t1a.sample(s, in.uv.x, sl);
    uint w = t1a.get_width();
    uint idx = min(uint(in.uv.x * float(w)), w - 1u);
    float4 cr = t1a.read(idx, sl);
    return float4(saturate(cs.r * 0.5f + cr.r * 0.5f),
                  saturate(cs.g),
                  saturate(float(ns) / 8.0f), 1.0f);
}

// ---- 923: sampler address modes MirrorClampToEdge & ClampToBorderColor ----
fragment float4 fs_smp_border_mirror_w26(VOut in [[stage_in]],
                                         texture2d<float> t [[texture(0)]],
                                         sampler s_mc [[sampler(0)]],
                                         sampler s_b0 [[sampler(1)]],
                                         sampler s_bw [[sampler(2)]]) {
    float2 uv = in.uv * 2.4f - 0.7f;
    float4 c = (in.uv.x < 0.33f) ? t.sample(s_mc, uv)
             : ((in.uv.x < 0.66f) ? t.sample(s_b0, uv)
                                  : t.sample(s_bw, uv));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 924: sampler lodMinClamp & lodMaxClamp ----
fragment float4 fs_smp_lod_clamp_w26(VOut in [[stage_in]],
                                     texture2d<float> t [[texture(0)]],
                                     sampler s_lo [[sampler(0)]],
                                     sampler s_hi [[sampler(1)]]) {
    float4 c = (in.uv.x < 0.5f) ? t.sample(s_lo, in.uv, level(0.0f))
                                : t.sample(s_hi, in.uv, level(3.0f));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 925: unnormalized sampler (normalizedCoordinates = NO) ----
fragment float4 fs_smp_unnorm_w26(VOut in [[stage_in]],
                                  texture2d<float> t [[texture(0)]],
                                  sampler s [[sampler(0)]]) {
    float2 px = in.uv * float2(16.0f, 16.0f);
    float4 c = t.sample(s, px);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 926: texture2d<int> RGBA8Sint & RGBA16Sint read with negatives ----
fragment float4 fs_tex2d_sint_read_w26(VOut in [[stage_in]],
                                       texture2d<int> t0 [[texture(0)]],
                                       texture2d<int> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    int4 a = t0.read(p);
    int4 b = t1.read(p);
    return float4(saturate(float(a.x + 128) / 255.0f),
                  saturate(float(b.y + 500) / 1000.0f),
                  saturate(float(a.z + b.z + 256) / 512.0f), 1.0f);
}

// ---- 927: texture2d<uint> RGBA16Uint & RGBA32Uint read ----
fragment float4 fs_tex2d_uint_read_w26(VOut in [[stage_in]],
                                       texture2d<uint> t0 [[texture(0)]],
                                       texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint4 a = t0.read(p);
    uint4 b = t1.read(p);
    return float4(saturate(float(a.x) / 1000.0f),
                  saturate(float(b.y) / 1000.0f),
                  saturate(float((a.z + b.z) & 0xFFu) / 255.0f), 1.0f);
}

// ---- 928 & 929: simple sample2d for swizzle & sub-view tests ----
fragment float4 fs_sample2d_simple_w26(VOut in [[stage_in]],
                                       texture2d<float> t [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    return float4(saturate(t.sample(s, in.uv).rgb), 1.0f);
}

// ---- 930: RG11B10Float & RGB10A2Unorm RT write & sample ----
fragment float4 fs_write_packed_rt_w26(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.9f + 0.05f, in.uv.y * 0.85f + 0.1f, (1.0f - in.uv.x) * 0.8f + 0.1f, 1.0f);
}
fragment float4 fs_sample_pair_w26(VOut in [[stage_in]],
                                   texture2d<float> t0 [[texture(0)]],
                                   texture2d<float> t1 [[texture(1)]],
                                   sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    return float4(saturate(a.r * 0.5f + b.r * 0.5f),
                  saturate(a.g * 0.5f + b.g * 0.5f),
                  saturate(a.b * 0.5f + b.b * 0.5f), 1.0f);
}

// ---- 936: Per-instance stepRate = 2 ----
struct VInInst2W26 {
    float2 pos [[attribute(0)]];
    float2 off [[attribute(1)]];
    float4 col [[attribute(2)]];
};
vertex VOut vs_inst_steprate2_w26(VInInst2W26 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos + in.off, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = in.col;
    return o;
}

// ---- 940: SourceAlphaSaturated blending ----
fragment float4 fs_src_alpha_sat_w26(VOut in [[stage_in]]) {
    return float4(0.9f, 0.35f, 0.25f, in.uv.x);
}

// ---- 941: Indirect compute dispatch ----
kernel void cs_indirect_fill_w26(device uint *out [[buffer(0)]],
                                 uint3 gid [[thread_position_in_grid]]) {
    uint idx = gid.y * 16u + gid.x;
    if (idx < 64u) out[idx] = gid.x * 100u + gid.y * 7u + 13u;
}

// ---- 942: atomic_exchange_explicit on device & threadgroup ----
kernel void cs_atomic_xchg_w26(device atomic_uint *dev_a [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint tg_a;
    if (lid == 0u) atomic_store_explicit(&tg_a, 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint old_d = atomic_exchange_explicit(&dev_a[lid], lid * 11u + 5u, memory_order_relaxed);
    atomic_fetch_add_explicit(&tg_a, 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        uint prev_tg = atomic_exchange_explicit(&tg_a, 999u, memory_order_relaxed);
        out[16] = prev_tg;
        out[17] = atomic_load_explicit(&tg_a, memory_order_relaxed);
    }
    if (lid < 16u) {
        out[lid] = old_d + atomic_load_explicit(&dev_a[lid], memory_order_relaxed);
    }
}

// ---- 943: 3D wid, num_wg, lidx ----
kernel void cs_3d_ids_w26(device uint *out [[buffer(0)]],
                          uint3 wid [[threadgroup_position_in_grid]],
                          uint3 nwg [[threadgroups_per_grid]],
                          uint  lidx [[thread_index_in_threadgroup]]) {
    uint g = ((wid.z * nwg.y + wid.y) * nwg.x + wid.x) * 4u + lidx;
    if (g < 48u) {
        out[g] = wid.x * 1000u + wid.y * 100u + wid.z * 10u + lidx + nwg.x * 10000u + nwg.y * 20000u + nwg.z * 30000u;
    }
}

// ---- 944: Dynamic [[threadgroup(0)]] float4 array ----
kernel void cs_dyn_tg_float4_w26(threadgroup float4 *sh [[threadgroup(0)]],
                                 device uint *out [[buffer(0)]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    if (lid < 16u) {
        sh[lid] = float4(float(lid), float(lid * 2u), float(lid * 3u), 1.0f);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        float4 v = sh[15u - lid];
        out[lid] = uint(int(round(v.x + v.y + v.z + v.w)));
    }
}

// ---- 945: Compute texture2d<int, access::write> (RGBA8Sint & R32Sint) ----
kernel void cs_write_sint_tex_w26(texture2d<int, access::write> t0 [[texture(0)]],
                                  texture2d<int, access::write> t1 [[texture(1)]],
                                  uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 16u || gid.y >= 16u) return;
    t0.write(int4(int(gid.x) * 14 - 100, int(gid.y) * 14 - 100, int(gid.x - gid.y) * 6, 127), gid);
    t1.write(int4(int(gid.x) * 30 - 200, 0, 0, 0), gid);
}
fragment float4 fs_vis_sint_tex_w26(VOut in [[stage_in]],
                                    texture2d<int> t0 [[texture(0)]],
                                    texture2d<int> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    int4 a = t0.read(p);
    int4 b = t1.read(p);
    return float4(saturate(float(a.x + 128) / 255.0f),
                  saturate(float(a.y + 128) / 255.0f),
                  saturate(float(b.x + 256) / 512.0f), 1.0f);
}

// ---- 946: Compute image box-blur (read + write) ----
kernel void cs_box_blur_w26(texture2d<float, access::read>  src [[texture(0)]],
                            texture2d<float, access::write> dst [[texture(1)]],
                            uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float4 acc = float4(0.0f);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            uint2 p = uint2(clamp(int(gid.x) + dx, 0, 31), clamp(int(gid.y) + dy, 0, 31));
            acc += src.read(p);
        }
    }
    dst.write(acc / 9.0f, gid);
}

// ---- 947: simd_ballot, simd_all, simd_any, simd_prefix_inclusive/exclusive_sum ----
kernel void cs_simd_vote_prefix_w26(device uint *out [[buffer(0)]],
                                    uint tid [[thread_position_in_grid]],
                                    uint lane [[thread_index_in_simdgroup]],
                                    uint sg_sz [[threads_per_simdgroup]]) {
    bool in4 = (lane < 4u);
    bool pred = in4 && ((lane & 1u) == 0u);
    uint64_t bal = uint64_t(simd_ballot(pred));
    bool all_t = simd_all(!in4 || (lane < 4u));
    bool any_t = simd_any(pred);
    int  iv = in4 ? int(lane + 1u) : 0;
    float fv = in4 ? (float(lane) * 0.5f + 1.0f) : 0.0f;
    int  inc_i = simd_prefix_inclusive_sum(iv);
    int  exc_i = simd_prefix_exclusive_sum(iv);
    float inc_f = simd_prefix_inclusive_sum(fv);
    float exc_f = simd_prefix_exclusive_sum(fv);
    if (tid < 4u && sg_sz >= 4u) {
        out[tid * 5u + 0u] = uint(bal & 0xFu);
        out[tid * 5u + 1u] = (all_t ? 2u : 0u) | (any_t ? 1u : 0u);
        out[tid * 5u + 2u] = uint(inc_i * 100 + exc_i);
        out[tid * 5u + 3u] = uint(int(round(inc_f * 10.0f)));
        out[tid * 5u + 4u] = uint(int(round(exc_f * 10.0f)));
    }
}

// ---- 948: E2E compute-cull -> indirect-draw -> post-process ----
struct IndirectArgsW26 {
    uint vertexCount;
    uint instanceCount;
    uint vertexStart;
    uint baseInstance;
};
kernel void cs_e2e_cull_w26(device IndirectArgsW26 *args [[buffer(0)]],
                            device GenVertW25 *verts [[buffer(1)]],
                            uint tid [[thread_position_in_grid]]) {
    if (tid == 0u) {
        args->vertexCount = 3u;
        args->instanceCount = 1u;
        args->vertexStart = 0u;
        args->baseInstance = 0u;
    }
    if (tid < 3u) {
        float2 p[3] = { float2(-0.75f, -0.7f), float2(0.75f, -0.7f), float2(0.0f, 0.8f) };
        float3 c[3] = { float3(0.95f, 0.25f, 0.15f), float3(0.15f, 0.9f, 0.35f), float3(0.2f, 0.4f, 0.95f) };
        verts[tid].pos = float4(p[tid], 0.2f, 1.0f);
        verts[tid].col = float4(c[tid], 1.0f);
    }
}
fragment float4 fs_e2e_post_w26(VOut in [[stage_in]],
                                texture2d<float> scene [[texture(0)]],
                                sampler s [[sampler(0)]]) {
    float4 c = scene.sample(s, in.uv);
    float2 d = in.uv - float2(0.5f);
    float vig = saturate(1.0f - dot(d, d) * 1.4f);
    return float4(saturate(c.rgb * vig + float3(0.05f)), 1.0f);
}

// ============================================================================
// Wave 27 (949..988 -> 1,000 TOTAL!): as_type bitcasts, pack/unpack unorm/snorm,
// fmod/trunc/rint/round, exp10/log10/powr, sincos/fast math, int2/3/4 clamp/abs,
// narrow mul/div/rem, nested struct-in-struct cbuf, 2D constant table, do-while
// & while break/continue, local struct array, point_coord sprites, texture2d_ms,
// depth2d/depth2d_array read+sample+compare, cube bias/level/grad, non-cubic 3D,
// sRGB RTs, R8/RG8/R16/RG16 Unorm RTs, R8/RG8/RGBA8 & R16/RG16/RGBA16 Snorm,
// sub-rect 2D blit, padded buf<->tex2d blit, cube face-to-face blit, unnorm
// int/uint/short/char vertex formats, indexBufferOffset, multi-pass load/store
// color+depth, depth compare ops, stencil inc/dec/invert, viewport znear/zfar,
// dynamic setBlendColor, atomic bitops & signed add/sub, threadgroup tree
// reduction, simd sum/product/shuffle, i64 udiv/urem/sdiv/srem, 2da+3d storage
// writes, compute-to-compute barrier, E2E #1000 3-pass shadow-mapped scene
// ============================================================================

// ---- 949: as_type bitcasts (float/uint/int2/float4/ushort2/half2) ----
fragment float4 fs_as_type_bitcasts_w27(VOut in [[stage_in]]) {
    float2 u = in.uv * 0.8f + 0.1f;
    uint uf = as_type<uint>(u.x);
    float rf = as_type<float>(uf ^ 0x000000FFu);
    int2 i2 = as_type<int2>(u);
    float2 f2 = as_type<float2>(i2);
    half2 h2 = as_type<half2>(as_type<uint>(half2(half(u.x), half(u.y))));
    ushort2 us2 = as_type<ushort2>(u.y);
    float r = saturate(rf);
    float g = saturate(f2.y * 0.5f + float(h2.x) * 0.5f);
    float b = saturate(float(h2.y) * 0.5f + float(us2.y & 0xFFu) / 512.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 950: pack/unpack unorm4x8, snorm4x8, unorm2x16, snorm2x16 ----
fragment float4 fs_pack_unpack_norm_w27(VOut in [[stage_in]]) {
    float4 v4 = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 0.5f);
    float4 s4 = v4 * 2.0f - 1.0f;
    uint pu8 = pack_float_to_unorm4x8(v4);
    uint ps8 = pack_float_to_snorm4x8(s4);
    uint pu16 = pack_float_to_unorm2x16(in.uv);
    uint ps16 = pack_float_to_snorm2x16(in.uv * 2.0f - 1.0f);
    float4 uu8 = unpack_unorm4x8_to_float(pu8);
    float4 us8 = unpack_snorm4x8_to_float(ps8) * 0.5f + 0.5f;
    float2 uu16 = unpack_unorm2x16_to_float(pu16);
    float2 us16 = unpack_snorm2x16_to_float(ps16) * 0.5f + 0.5f;
    return float4(saturate(uu8.x * 0.5f + uu16.x * 0.5f),
                  saturate(us8.y * 0.5f + us16.y * 0.5f),
                  saturate(uu8.z * 0.5f + us8.z * 0.5f), 1.0f);
}

// ---- 951: fmod, trunc, rint, round, floor, ceil (signed & positive) ----
fragment float4 fs_float_rounding_fmod_w27(VOut in [[stage_in]]) {
    float x = in.uv.x * 4.3f - 2.13f;
    float y = in.uv.y * 3.7f - 1.81f;
    float fm = fmod(x, 1.3f);
    float tr = trunc(x);
    float ri = rint(y);
    float ro = round(x + 0.13f);
    float fl = floor(y);
    float ce = ceil(x);
    return float4(saturate(fm * 0.35f + 0.5f),
                  saturate((tr + ri + 4.0f) / 8.0f),
                  saturate((ro + fl + ce + 6.0f) / 12.0f), 1.0f);
}

// ---- 952: exp, exp2, exp10, log, log2, log10, pow, powr on vec2/vec3 ----
fragment float4 fs_exp_log_pow_vecs_w27(VOut in [[stage_in]]) {
    float2 u = in.uv * 0.7f + 0.2f;
    float2 e1 = exp(u) * 0.3f;
    float2 e2 = exp2(u) * 0.4f;
    float2 e10 = exp10(u * 0.5f) * 0.25f;
    float2 l1 = log(u + 1.0f);
    float2 l2 = log2(u + 1.0f);
    float2 l10 = log10(u * 5.0f + 1.0f);
    float2 pw = powr(u, float2(1.4f, 0.8f));
    return float4(saturate((e1.x + e2.y + e10.x) * 0.33f),
                  saturate((l1.x + l2.y + l10.x) * 0.33f),
                  saturate((pw.x + pw.y) * 0.5f), 1.0f);
}

// ---- 953: sincos + precise::fma + fast::sin/cos/divide ----
fragment float4 fs_sincos_fast_math_w27(VOut in [[stage_in]]) {
    float a = in.uv.x * 3.1f + 0.2f;
    float c_out = 0.0f;
    float s_out = sincos(a, c_out);
    float f1 = precise::fma(s_out, 0.45f, 0.5f);
    float f2 = fast::cos(in.uv.y * 2.8f) * 0.45f + 0.5f;
    float f3 = fast::divide(in.uv.x + 0.2f, in.uv.y + 1.2f);
    return float4(saturate(f1), saturate(c_out * 0.45f + 0.5f), saturate(f2 * 0.5f + f3 * 0.5f), 1.0f);
}

// ---- 954: int2/3/4 & uint2/3/4 clamp, min, max, abs ----
fragment float4 fs_int_vec_minmax_abs_w27(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 200.0f) - 100;
    int iy = int(in.uv.y * 200.0f) - 100;
    int3 s3 = clamp(abs(int3(ix, iy, ix - iy)), int3(10), int3(90));
    int4 s4 = min(max(int4(ix, iy, -ix, -iy), int4(-60)), int4(60));
    uint3 u3 = clamp(uint3(uint(ix + 120), uint(iy + 120), 80u), uint3(30u), uint3(200u));
    uint4 u4 = max(min(uint4(u3, 100u), uint4(180u)), uint4(40u));
    return float4(saturate(float(s3.x + s3.y + s3.z) / 270.0f),
                  saturate(float(s4.x + s4.w + 120) / 240.0f),
                  saturate(float(u3.y + u4.z) / 400.0f), 1.0f);
}

// ---- 955: short/ushort/char/uchar mul, div, rem ----
fragment float4 fs_narrow_mul_div_rem_w27(VOut in [[stage_in]]) {
    short sx = short(int(in.uv.x * 100.0f) - 50);
    short sy = short(int(in.uv.y * 12.0f) + 3);
    ushort ux = ushort(uint(in.uv.x * 200.0f) + 10u);
    ushort uy = ushort(uint(in.uv.y * 13.0f) + 3u);
    char cx = char(int(in.uv.x * 80.0f) - 40);
    char cy = char(int(in.uv.y * 7.0f) + 2);
    short sd = sx / sy;
    short sr = sx % sy;
    ushort ud = ux / uy;
    ushort ur = ux % uy;
    char cd = cx / cy;
    char cm = char((int(cx) * 3) >> 1);
    return float4(saturate(float(int(sd) + int(sr) + 40) / 80.0f),
                  saturate(float(uint(ud) + uint(ur)) / 90.0f),
                  saturate(float(int(cd) + int(cm) + 80) / 160.0f), 1.0f);
}

// ---- 956: Nested struct-in-struct with array inside constant buffer ----
struct InnerW27 {
    float2 a;
    int    b;
    float  c;
};
struct OuterW27 {
    InnerW27 items[4];
    float4   scale;
};
fragment float4 fs_nested_struct_cbuf_w27(VOut in [[stage_in]],
                                          constant OuterW27 &o [[buffer(0)]]) {
    uint i = min(uint(in.uv.x * 4.0f), 3u);
    float2 a = o.items[i].a * o.scale.xy;
    float  v = float(o.items[i].b) * 0.05f + o.items[i].c * o.scale.z;
    return float4(saturate(a.x), saturate(a.y), saturate(v), 1.0f);
}

// ---- 957: 2D constant table lookup ----
constant float kTblW27[4][4] = {
    {0.10f, 0.25f, 0.40f, 0.55f},
    {0.20f, 0.45f, 0.65f, 0.85f},
    {0.35f, 0.55f, 0.75f, 0.95f},
    {0.50f, 0.70f, 0.80f, 0.90f},
};
fragment float4 fs_const_2d_table_w27(VOut in [[stage_in]]) {
    uint r = min(uint(in.uv.y * 4.0f), 3u);
    uint c = min(uint(in.uv.x * 4.0f), 3u);
    float v0 = kTblW27[r][c];
    float v1 = kTblW27[3u - r][c];
    float v2 = kTblW27[c][r];
    return float4(v0, v1, v2, 1.0f);
}

// ---- 958: do-while & while loops with break, continue, phi accumulators ----
fragment float4 fs_dowhile_while_w27(VOut in [[stage_in]]) {
    int n = int(in.uv.x * 7.0f) + 1;
    int m = int(in.uv.y * 6.0f) + 1;
    int s1 = 0, i = 0;
    do {
        i++;
        if (i == 3) continue;
        s1 += i * 7;
        if (i >= n) break;
    } while (i < 10);
    int s2 = 0, j = 0;
    while (j < m) {
        j++;
        if ((j & 1) == 0) continue;
        s2 += j * 13;
    }
    return float4(saturate(float(s1) / 200.0f),
                  saturate(float(s2) / 180.0f),
                  saturate(float(i + j) / 16.0f), 1.0f);
}

// ---- 959: Function-local mutable array of structs ----
struct LocalPairW27 {
    float x;
    int   k;
};
fragment float4 fs_local_struct_arr_w27(VOut in [[stage_in]]) {
    LocalPairW27 arr[4];
    for (int i = 0; i < 4; ++i) {
        arr[i].x = in.uv.x * float(i + 1) * 0.22f + 0.05f;
        arr[i].k = int(in.uv.y * 20.0f) + i * 5;
    }
    uint a = min(uint(in.uv.x * 4.0f), 3u);
    uint b = min(uint(in.uv.y * 4.0f), 3u);
    return float4(saturate(arr[a].x),
                  saturate(float(arr[b].k) / 40.0f),
                  saturate(arr[3u - a].x), 1.0f);
}

// ---- 960: Point sprites with [[point_size]] & [[point_coord]] ----
struct PtOutW27 {
    float4 pos [[position]];
    float  psize [[point_size]];
    float4 col;
};
vertex PtOutW27 vs_point_sprite_w27(uint vid [[vertex_id]]) {
    float2 p[4] = { float2(-0.5f, 0.5f), float2(0.5f, 0.5f), float2(-0.5f, -0.5f), float2(0.5f, -0.5f) };
    float3 c[4] = { float3(0.95f,0.2f,0.2f), float3(0.2f,0.95f,0.3f), float3(0.2f,0.4f,0.95f), float3(0.95f,0.85f,0.2f) };
    PtOutW27 o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.psize = 16.0f;
    o.col = float4(c[vid], 1.0f);
    return o;
}
fragment float4 fs_point_sprite_w27(PtOutW27 in [[stage_in]], float2 pc [[point_coord]]) {
    float d = saturate(1.0f - length(pc - float2(0.5f)) * 1.6f);
    return float4(saturate(in.col.rgb * d + float3(pc.x * 0.2f, pc.y * 0.2f, 0.0f)), 1.0f);
}

// ---- 961: texture2d_ms<float> read(coord, sample) + get_num_samples() ----
fragment float4 fs_tex2d_ms_read_w27(VOut in [[stage_in]],
                                     texture2d_ms<float> tms [[texture(0)]]) {
    uint ns = tms.get_num_samples();
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    float4 acc = float4(0.0f);
    for (uint s = 0u; s < ns; ++s) acc += tms.read(p, s);
    acc /= float(ns);
    return float4(saturate(acc.rgb), 1.0f);
}

// ---- 962: depth2d<float> read + sample + sample_compare ----
fragment float4 fs_depth2d_all_w27(VOut in [[stage_in]],
                                   depth2d<float> dt [[texture(0)]],
                                   sampler s [[sampler(0)]],
                                   sampler scmp [[sampler(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    float dr = dt.read(p, 0u);
    float ds = dt.sample(s, in.uv);
    float dc = dt.sample_compare(scmp, in.uv, 0.55f);
    return float4(saturate(dr), saturate(ds), saturate(dc), 1.0f);
}

// ---- 963: depth2d_array<float> sample + read ----
fragment float4 fs_depth2da_all_w27(VOut in [[stage_in]],
                                    depth2d_array<float> da [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 4.0f), 3u);
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    float dr = da.read(p, sl, 0u);
    float ds = da.sample(s, in.uv, sl);
    return float4(saturate(dr), saturate(ds), saturate(float(sl) * 0.25f), 1.0f);
}

// ---- 964: texturecube<float> sample with level() & gradientcube() ----
fragment float4 fs_cube_lod_grad_w27(VOut in [[stage_in]],
                                     texturecube<float> tc [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x * 0.7f, p.y * 0.7f, 1.0f));
    float4 c = (in.uv.x < 0.5f)
        ? tc.sample(s, dir, level(1.0f))
        : tc.sample(s, dir, gradientcube(float3(0.02f, 0.0f, 0.0f), float3(0.0f, 0.02f, 0.0f)));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 965: Non-cubic 16x8x4 texture3d read + sample + size queries ----
fragment float4 fs_tex3d_noncubic_w27(VOut in [[stage_in]],
                                      texture3d<float> t3 [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    uint w = t3.get_width(), h = t3.get_height(), d = t3.get_depth();
    uint3 p = uint3(min(uint(in.uv.x * float(w)), w - 1u),
                    min(uint(in.uv.y * float(h)), h - 1u),
                    min(uint((in.uv.x + in.uv.y) * 0.5f * float(d)), d - 1u));
    float4 cr = t3.read(p);
    float4 cs = t3.sample(s, float3(in.uv.x, in.uv.y, 0.375f));
    return float4(saturate(cr.r * 0.5f + cs.r * 0.5f),
                  saturate(cr.g * 0.5f + cs.g * 0.5f),
                  saturate(float(w + h + d) / 32.0f), 1.0f);
}

// ---- 968 & 969: Snorm texture sample (remapped [-1,1] -> [0,1]) ----
fragment float4 fs_sample_snorm_trio_w27(VOut in [[stage_in]],
                                         texture2d<float> t0 [[texture(0)]],
                                         texture2d<float> t1 [[texture(1)]],
                                         texture2d<float> t2 [[texture(2)]],
                                         sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    float4 c = t2.sample(s, in.uv);
    return float4(saturate(a.r * 0.5f + 0.5f),
                  saturate(b.g * 0.5f + 0.5f),
                  saturate(c.b * 0.5f + 0.5f), 1.0f);
}

// ---- 973: Unnormalized UInt/UInt2/Int/Int2 vertex attributes ----
struct VInIntAttrW27 {
    float2 pos [[attribute(0)]];
    uint   u1  [[attribute(1)]];
    uint2  u2  [[attribute(2)]];
    int    i1  [[attribute(3)]];
    int2   i2  [[attribute(4)]];
};
vertex VOut vs_vfmt_int_unnorm_w27(VInIntAttrW27 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    float r = saturate(float(in.u1 + in.u2.x) / 300.0f);
    float g = saturate(float(in.i1 + in.i2.y + 150) / 300.0f);
    float b = saturate(float(in.u2.y) / 255.0f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 974: Unnormalized UShort2/Short2/UChar4/Char4 vertex attributes ----
struct VInNarrowAttrW27 {
    float2  pos [[attribute(0)]];
    ushort2 us2 [[attribute(1)]];
    short2  ss2 [[attribute(2)]];
    uchar4  uc4 [[attribute(3)]];
    char4   sc4 [[attribute(4)]];
};
vertex VOut vs_vfmt_narrow_unnorm_w27(VInNarrowAttrW27 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    float r = saturate(float(uint(in.us2.x) + uint(in.uc4.x)) / 500.0f);
    float g = saturate(float(int(in.ss2.y) + int(in.sc4.y) + 200) / 400.0f);
    float b = saturate(float(uint(in.uc4.z) + uint(in.us2.y)) / 500.0f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// ---- 981: Compute device atomic bitops & signed add/sub ----
kernel void cs_atomic_dev_bit_signed_w27(device atomic_uint *ua [[buffer(0)]],
                                         device atomic_int  *sa [[buffer(1)]],
                                         device uint *out [[buffer(2)]],
                                         uint tid [[thread_position_in_grid]]) {
    atomic_fetch_or_explicit(&ua[0], 1u << (tid & 15u), memory_order_relaxed);
    atomic_fetch_and_explicit(&ua[1], ~(1u << (tid & 7u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&ua[2], tid * 3u + 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&sa[0], int(tid) - 10, memory_order_relaxed);
    atomic_fetch_sub_explicit(&sa[1], int(tid) + 1, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device);
    if (tid == 0u) {
        out[0] = atomic_load_explicit(&ua[0], memory_order_relaxed);
        out[1] = atomic_load_explicit(&ua[1], memory_order_relaxed);
        out[2] = atomic_load_explicit(&ua[2], memory_order_relaxed);
        out[3] = uint(atomic_load_explicit(&sa[0], memory_order_relaxed));
        out[4] = uint(atomic_load_explicit(&sa[1], memory_order_relaxed));
    }
}

// ---- 982: Threadgroup tree reduction (64 threads -> 1 sum) ----
kernel void cs_tg_tree_reduce_w27(device uint *out [[buffer(0)]],
                                  uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uint sdata[64];
    sdata[lid] = (lid + 1u) * (lid + 1u);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint s = 32u; s > 0u; s >>= 1u) {
        if (lid < s) sdata[lid] += sdata[lid + s];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid == 0u) out[0] = sdata[0];
}

// ---- 983: simd_sum + simd_product on float, int, uint ----
kernel void cs_simd_sum_prod_w27(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]],
                                 uint lane [[thread_index_in_simdgroup]],
                                 uint sg_sz [[threads_per_simdgroup]]) {
    bool in4 = (lane < 4u);
    float fv = in4 ? (float(lane) * 0.5f + 1.0f) : 0.0f;
    float fp = in4 ? (float(lane) * 0.5f + 1.0f) : 1.0f;
    int   iv = in4 ? (int(lane) + 2) : 0;
    int   ip = in4 ? (int(lane) + 2) : 1;
    uint  uv = in4 ? (lane * 3u + 1u) : 0u;
    float sf = simd_sum(fv);
    float pf = simd_product(fp);
    int   si = simd_sum(iv);
    int   pi = simd_product(ip);
    uint  su = simd_sum(uv);
    if (tid == 0u && sg_sz >= 4u) {
        out[0] = uint(int(round(sf * 100.0f)));
        out[1] = uint(int(round(pf * 100.0f)));
        out[2] = uint(si);
        out[3] = uint(pi);
        out[4] = su;
    }
}

// ---- 984: simd_shuffle, simd_shuffle_up, simd_shuffle_down ----
kernel void cs_simd_shuf_ops_w27(device uint *out [[buffer(0)]],
                                 uint tid [[thread_position_in_grid]],
                                 uint lane [[thread_index_in_simdgroup]],
                                 uint sg_sz [[threads_per_simdgroup]]) {
    float fv = float(lane) * 3.0f + 1.0f;
    int   iv = int(lane) * 10 - 5;
    float sh = simd_shuffle(fv, lane ^ 2u);
    float su = simd_shuffle_up(fv, 1u);
    int   sd = simd_shuffle_down(iv, 1u);
    if (tid < 4u && sg_sz >= 4u) {
        out[tid * 3u + 0u] = uint(int(round(sh)));
        out[tid * 3u + 1u] = (tid >= 1u) ? uint(int(round(su))) : 0u;
        out[tid * 3u + 2u] = (tid < 3u)  ? uint(sd + 100) : 0u;
    }
}

// ---- 985: 64-bit integer udiv, urem, sdiv, srem ----
kernel void cs_i64_div_rem_w27(device uint *out [[buffer(0)]],
                               uint tid [[thread_position_in_grid]]) {
    if (tid >= 8u) return;
    uint64_t ua = 1000000000000ULL + uint64_t(tid) * 123456789ULL;
    uint64_t ub = 98765ULL + uint64_t(tid) * 1111ULL;
    int64_t  sa = -500000000000LL + int64_t(tid) * 987654321LL;
    int64_t  sb = (tid & 1u) ? -77777LL : 55555LL;
    uint64_t uq = ua / ub;
    uint64_t ur = ua % ub;
    int64_t  sq = sa / sb;
    int64_t  sr = sa % sb;
    uint64_t acc = uq ^ (ur << 13ULL) ^ uint64_t(sq) ^ (uint64_t(sr) << 7ULL);
    out[tid * 2u + 0u] = uint(acc & 0xFFFFFFFFULL);
    out[tid * 2u + 1u] = uint(acc >> 32ULL);
}

// ---- 986: Compute texture2d_array + texture3d storage writes in one kernel ----
kernel void cs_write_2da_3d_w27(texture2d_array<float, access::write> t2a [[texture(0)]],
                                texture3d<float, access::write>       t3d [[texture(1)]],
                                uint3 gid [[thread_position_in_grid]]) {
    if (gid.x < 8u && gid.y < 8u && gid.z < 4u) {
        t2a.write(float4(float(gid.x) / 7.0f, float(gid.y) / 7.0f, float(gid.z) / 3.0f, 1.0f), gid.xy, gid.z);
        t3d.write(float4(float(gid.z) / 3.0f, float(gid.x) / 7.0f, float(gid.y) / 7.0f, 1.0f), gid);
    }
}
fragment float4 fs_vis_2da_3d_w27(VOut in [[stage_in]],
                                  texture2d_array<float> t2a [[texture(0)]],
                                  texture3d<float>       t3d [[texture(1)]],
                                  sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 4.0f), 3u);
    float4 a = t2a.sample(s, in.uv, sl);
    float4 b = t3d.sample(s, float3(in.uv.x, in.uv.y, (float(sl) + 0.5f) / 4.0f));
    return float4(saturate(a.rgb * 0.5f + b.rgb * 0.5f), 1.0f);
}

// ---- 987: Sequential compute-to-compute buffer RMW ----
kernel void cs_rmw_pass1_w27(device uint *buf [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) buf[tid] = tid * 17u + 3u;
}
kernel void cs_rmw_pass2_w27(device const uint *in_b [[buffer(0)]],
                             device uint *out_b [[buffer(1)]],
                             uint tid [[thread_position_in_grid]]) {
    if (tid < 32u) out_b[tid] = in_b[tid] * 2u + in_b[(tid + 1u) & 31u];
}

// ---- 988 (TEST #1000!): E2E 3-pass Shadow-Mapped Lit Scene ----
kernel void cs_proc_albedo_w27(texture2d<float, access::write> albedo [[texture(0)]],
                               uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float2 u = (float2(gid) + 0.5f) / 32.0f;
    int chk = ((gid.x >> 2) ^ (gid.y >> 2)) & 1;
    float3 base = chk ? float3(0.85f, 0.72f, 0.55f) : float3(0.35f, 0.55f, 0.75f);
    albedo.write(float4(base * (0.75f + 0.25f * u.x), 1.0f), gid);
}
fragment float4 fs_shadow_lit_w27(VOut in [[stage_in]],
                                  depth2d<float> shadow_map [[texture(0)]],
                                  texture2d<float> albedo [[texture(1)]],
                                  sampler scmp [[sampler(0)]],
                                  sampler slin [[sampler(1)]]) {
    float lit = shadow_map.sample_compare(scmp, in.uv, 0.55f);
    float3 alb = albedo.sample(slin, in.uv).rgb;
    float shade = 0.28f + 0.72f * lit;
    return float4(saturate(alb * shade), 1.0f);
}

// ============================================================================
// Wave 28 (989..1028 -> 1,040 TOTAL): non-square half matrices, 3-deep noinline
// call chain, 2D local mutable array, negative-case switch fallthrough, i64 in
// fragment shader, half math suite, loop dfdx/dfdy, tight mixed-width struct
// cbuf, 8 dynamic textures via switch, 4 dynamic samplers, MSAA color+depth+
// sample_mask out, function constants 210..215, min_lod_clamp/bias+off/grad+off,
// depth gather_compare+off, cube_array level, Depth32Float_Stencil8, RGB9E5F,
// unclamped HDR R32F/RGBA32F, RGBA16Unorm/Snorm RTs, cross-mip blit, 3D->2D
// blit, RGBA8Uint->Unorm view reinterpret, vertex displacement tex, baseVertex+
// baseInstance, narrow 3-comp VFs, Half3+norm2 VFs, StoreAndMultisampleResolve,
// render-to-mip/slice/cubeface, dual dynamic threadgroup(0)+(1), tg int4 array,
// sub-word i8/i16 SSBO write, half/half2/half4 SSBO write, tex1d storage write,
// simd broadcast/xor, non-uniform 3D dispatch, E2E cubemap reflection
// ============================================================================

// ---- 989: Non-square half matrices (half2x3, half3x2, half3x4, half4x3) ----
fragment float4 fs_half_nonsq_mats_w28(VOut in [[stage_in]]) {
    half2 u = half2(in.uv) * half(0.8h) + half(0.1h);
    half2x3 m23 = half2x3(half3(half(1.0h), half(0.2h), half(0.3h)),
                          half3(half(0.4h), half(0.9h), half(0.5h)));
    half3x2 m32 = half3x2(half2(half(0.8h), half(0.1h)),
                          half2(half(0.2h), half(0.7h)),
                          half2(half(0.3h), half(0.4h)));
    half3 v3 = m23 * u;
    half2 v2 = m32 * v3;
    half3x3 p33 = m23 * m32;
    half3 w3 = p33 * half3(u.x, u.y, half(0.5h));
    return float4(saturate(float(v2.x) * 0.5f),
                  saturate(float(v2.y) * 0.5f),
                  saturate(float(w3.z) * 0.4f), 1.0f);
}

// ---- 990: 3-deep __attribute__((noinline)) call chain with struct returns ----
struct ChainPairW28 { float2 v; float w; };
static __attribute__((noinline)) float leaf_fn_w28(float x, float y) {
    return saturate(x * 0.7f + y * 0.3f + 0.05f);
}
static __attribute__((noinline)) ChainPairW28 mid_fn_w28(float2 u) {
    ChainPairW28 r;
    r.v = float2(leaf_fn_w28(u.x, u.y), leaf_fn_w28(u.y, 1.0f - u.x));
    r.w = leaf_fn_w28(r.v.x, r.v.y);
    return r;
}
static __attribute__((noinline)) float3 top_fn_w28(float2 u) {
    ChainPairW28 p = mid_fn_w28(u);
    return float3(p.v.x, p.v.y, p.w);
}
fragment float4 fs_3deep_noinline_w28(VOut in [[stage_in]]) {
    return float4(top_fn_w28(in.uv), 1.0f);
}

// ---- 991: 2D local mutable array (float grid[4][4]) ----
fragment float4 fs_local_2d_arr_w28(VOut in [[stage_in]]) {
    float g[4][4];
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            g[r][c] = saturate(in.uv.x * float(r + 1) * 0.2f + in.uv.y * float(c + 1) * 0.2f);
        }
    }
    uint ri = min(uint(in.uv.y * 4.0f), 3u);
    uint ci = min(uint(in.uv.x * 4.0f), 3u);
    return float4(g[ri][ci], g[3u - ri][ci], g[ci][ri], 1.0f);
}

// ---- 992: switch with negative case labels & fallthrough ----
fragment float4 fs_switch_neg_fall_w28(VOut in [[stage_in]]) {
    int k = int(in.uv.x * 8.0f) - 4; // -4..3
    float r = 0.1f, g = 0.1f, b = 0.1f;
    switch (k) {
        case -4:
        case -3: r += 0.35f; [[fallthrough]];
        case -2: g += 0.45f; break;
        case -1: b += 0.75f; break;
        case  0: r += 0.85f; g += 0.2f; break;
        case  1:
        case  2: g += 0.75f; b += 0.35f; break;
        default: r += 0.5f; g += 0.5f; b += 0.8f; break;
    }
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 993: 64-bit integer arithmetic & loop in a FRAGMENT shader ----
fragment float4 fs_i64_in_frag_w28(VOut in [[stage_in]]) {
    uint64_t x = uint64_t(uint(in.uv.x * 63.0f)) + 1ULL;
    uint64_t y = uint64_t(uint(in.uv.y * 63.0f)) + 1ULL;
    uint64_t acc = (x << 33ULL) | (y * 1000003ULL);
    for (int i = 0; i < 4; ++i) {
        acc = (acc * 3ULL + uint64_t(i + 7)) ^ (acc >> 17ULL);
    }
    int64_t s = int64_t(acc) >> 35LL;
    return float4(float(acc & 0xFFULL) / 255.0f,
                  float((acc >> 24ULL) & 0xFFULL) / 255.0f,
                  float(uint64_t(s) & 0xFFULL) / 255.0f, 1.0f);
}

// ---- 994: half math suite (step/smoothstep/mix/sign/abs/fract/floor/ceil/round/trunc) ----
fragment float4 fs_half_math_suite_w28(VOut in [[stage_in]]) {
    half2 u = half2(in.uv) * half(1.8h) - half(0.4h);
    half2 st = step(half2(half(0.2h), half(0.5h)), u);
    half2 sm = smoothstep(half2(half(0.0h)), half2(half(1.0h)), u);
    half2 fr = fract(abs(u) * half(2.3h) + half(0.10h));
    half  tr = trunc(u.x * half(3.1h) + half(0.11h)) * half(0.2h) + half(0.5h);
    return float4(saturate(float(mix(st.x, sm.x, half(0.6h)))),
                  saturate(float(fr.y * half(0.5h) + sm.y * half(0.5h))),
                  saturate(float(tr)), 1.0f);
}

// ---- 995: dfdx/dfdy + fma inside loop ----
fragment float4 fs_loop_derivs_fma_w28(VOut in [[stage_in]]) {
    float2 u = in.uv;
    float acc = 0.0f;
    for (int i = 0; i < 4; ++i) {
        float t = fma(u.x, float(i + 1), u.y * 0.5f);
        acc += abs(dfdx(t)) * 12.0f + abs(dfdy(t)) * 12.0f;
    }
    return float4(saturate(acc * 0.25f), saturate(u.x * 0.8f), saturate(u.y * 0.8f), 1.0f);
}

// ---- 996: Tight mixed-width struct array (half2 + uchar4 + short2 + float) ----
struct MixedW28 {
    half2  h;
    uchar4 uc;
    short2 ss;
    float  f;
};
fragment float4 fs_mixed_struct_cbuf_w28(VOut in [[stage_in]],
                                         constant MixedW28 *arr [[buffer(0)]]) {
    uint i = min(uint(in.uv.x * 4.0f), 3u);
    float r = saturate(float(arr[i].h.x) * 0.5f + float(arr[i].uc.x) / 510.0f);
    float g = saturate(float(arr[i].h.y) * 0.5f + float(int(arr[i].ss.x) + 100) / 400.0f);
    float b = saturate(arr[i].f * 0.5f + float(arr[i].uc.z) / 510.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 997: 8 simultaneous texture2d bindings selected dynamically via switch ----
fragment float4 fs_8_textures_w28(VOut in [[stage_in]],
                                  texture2d<float> t0 [[texture(0)]],
                                  texture2d<float> t1 [[texture(1)]],
                                  texture2d<float> t2 [[texture(2)]],
                                  texture2d<float> t3 [[texture(3)]],
                                  texture2d<float> t4 [[texture(4)]],
                                  texture2d<float> t5 [[texture(5)]],
                                  texture2d<float> t6 [[texture(6)]],
                                  texture2d<float> t7 [[texture(7)]],
                                  sampler s [[sampler(0)]]) {
    uint idx = min(uint(in.uv.x * 4.0f), 3u) + (in.uv.y >= 0.5f ? 4u : 0u);
    float4 c = float4(0.0f);
    switch (idx) {
        case 0: c = t0.sample(s, in.uv); break;
        case 1: c = t1.sample(s, in.uv); break;
        case 2: c = t2.sample(s, in.uv); break;
        case 3: c = t3.sample(s, in.uv); break;
        case 4: c = t4.sample(s, in.uv); break;
        case 5: c = t5.sample(s, in.uv); break;
        case 6: c = t6.sample(s, in.uv); break;
        default: c = t7.sample(s, in.uv); break;
    }
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 998: 4 simultaneous samplers with different address modes ----
fragment float4 fs_4_samplers_w28(VOut in [[stage_in]],
                                  texture2d<float> t [[texture(0)]],
                                  sampler s0 [[sampler(0)]],
                                  sampler s1 [[sampler(1)]],
                                  sampler s2 [[sampler(2)]],
                                  sampler s3 [[sampler(3)]]) {
    float2 uv = in.uv * 2.5f - 0.75f;
    uint idx = (in.uv.x >= 0.5f ? 1u : 0u) + (in.uv.y >= 0.5f ? 2u : 0u);
    float4 c = (idx == 0u) ? t.sample(s0, uv)
             : (idx == 1u) ? t.sample(s1, uv)
             : (idx == 2u) ? t.sample(s2, uv)
                           : t.sample(s3, uv);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 999: Fragment [[color(0)]] + [[depth(any)]] + [[sample_mask]] out ----
struct FragAllOutW28 {
    float4 col [[color(0)]];
    float  dep [[depth(any)]];
    uint   msk [[sample_mask]];
};
fragment FragAllOutW28 fs_color_depth_smask_out_w28(VOut in [[stage_in]]) {
    FragAllOutW28 o;
    o.col = float4(in.uv.x * 0.9f + 0.1f, in.uv.y * 0.85f + 0.1f, 0.6f, 1.0f);
    o.dep = saturate(in.uv.x * 0.6f + 0.2f);
    o.msk = (in.uv.x < 0.5f) ? 0xFu : 0x5u;
    return o;
}

// ---- 1000: Function constants (bool/int/uint/float) + is_function_constant_defined ----
constant bool  kFcBoolW28  [[function_constant(210)]];
constant int   kFcIntW28   [[function_constant(211)]];
constant uint  kFcUintW28  [[function_constant(212)]];
constant float kFcFloatW28 [[function_constant(213)]];
constant float kFcOptW28   [[function_constant(214)]];
fragment float4 fs_func_consts_w28(VOut in [[stage_in]]) {
    float r = saturate((kFcBoolW28 ? 0.45f : 0.1f) + in.uv.x * kFcFloatW28);
    float g = saturate(float(kFcIntW28 + int(kFcUintW28)) / 100.0f);
    float b = is_function_constant_defined(kFcOptW28) ? saturate(kFcOptW28) : 0.25f;
    return float4(r, g, b, 1.0f);
}

// ---- 1001: texture2d sample with min_lod_clamp ----
fragment float4 fs_tex2d_min_lod_w28(VOut in [[stage_in]],
                                     texture2d<float> t [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float ml = (in.uv.x < 0.5f) ? 1.0f : 2.0f;
    float4 c = t.sample(s, in.uv, min_lod_clamp(ml));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1002: texture2d sample with BOTH bias() AND int2 offset ----
fragment float4 fs_tex2d_bias_off_w28(VOut in [[stage_in]],
                                      texture2d<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, in.uv, bias(1.75f), int2(1, -1));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1003: texture2d sample with BOTH gradient2d() AND int2 offset ----
fragment float4 fs_tex2d_grad_off_w28(VOut in [[stage_in]],
                                      texture2d<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, in.uv, gradient2d(float2(0.06f, 0.0f), float2(0.0f, 0.06f)), int2(-1, 1));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1004: depth2d gather_compare with int2 offset ----
fragment float4 fs_depth2d_gcmp_off_w28(VOut in [[stage_in]],
                                        depth2d<float> dt [[texture(0)]],
                                        sampler scmp [[sampler(0)]]) {
    float2 uv = in.uv * 0.7f + 0.15f;
    float4 g = dt.gather_compare(scmp, uv, 0.55f, int2(1, 0));
    return float4(saturate((g.x + g.y) * 0.5f), saturate((g.z + g.w) * 0.5f), 0.3f, 1.0f);
}

// ---- 1005: texturecube_array sample with explicit level() ----
fragment float4 fs_cube_arr_lod_w28(VOut in [[stage_in]],
                                    texturecube_array<float> tca [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    uint sl = (in.uv.x >= 0.5f) ? 1u : 0u;
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x * 0.6f, p.y * 0.6f, 1.0f));
    float lv = (in.uv.y >= 0.5f) ? 1.0f : 0.0f;
    float4 c = tca.sample(s, dir, sl, level(lv));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1008: Unclamped HDR R32Float & RGBA32Float RT write + read + sample ----
fragment float4 fs_write_hdr_w28(VOut in [[stage_in]]) {
    return float4(in.uv.x * 4.0f - 1.0f, in.uv.y * 3.0f - 0.5f, 2.5f - in.uv.x * 2.0f, 1.0f);
}
fragment float4 fs_read_hdr_w28(VOut in [[stage_in]],
                                texture2d<float> t0 [[texture(0)]],
                                texture2d<float> t1 [[texture(1)]],
                                sampler s [[sampler(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    float4 a = t0.read(p);
    float4 b = t1.sample(s, in.uv);
    return float4(saturate((a.x + 1.0f) / 4.0f),
                  saturate((b.y + 0.5f) / 3.0f),
                  saturate(b.z / 3.0f), 1.0f);
}

// ---- 1013: Vertex shader texture displacement + buffer ----
vertex VOut vs_vtx_displace_w28(uint vid [[vertex_id]],
                                constant float2 *quad [[buffer(0)]],
                                texture2d<float> hmap [[texture(0)]],
                                sampler s [[sampler(0)]]) {
    float2 p = quad[vid];
    float2 uv = p * 0.5f + 0.5f;
    float4 h = hmap.sample(s, uv, level(0.0f));
    float4 hc = hmap.sample(s, float2(0.5f, 0.5f), level(0.0f));
    float2 disp = float2(0.0625f, -0.0625f) * floor(hc.rg * 3.0f + 0.5f);
    VOut o;
    o.pos = float4(p * 0.625f + disp, 0.0f, 1.0f);
    o.uv = uv;
    o.col = float4(h.rgb, 1.0f);
    return o;
}

// ---- 1014: [[vertex_id]] + [[instance_id]] + [[base_instance]] + [[base_vertex]] ----
vertex VOut vs_vid_iid_base_w28(uint vid [[vertex_id]],
                                uint iid [[instance_id]],
                                uint biid [[base_instance]],
                                uint bvid [[base_vertex]]) {
    uint li = iid - biid;
    uint lv = vid - bvid;
    float2 tri[3] = { float2(-0.2f,-0.2f), float2(0.2f,-0.2f), float2(0.0f,0.2f) };
    float2 off = float2((li & 1u) ? 0.45f : -0.45f, (li >= 2u) ? -0.45f : 0.45f);
    VOut o;
    o.pos = float4(tri[lv % 3u] + off, 0.0f, 1.0f);
    o.uv = tri[lv % 3u] + 0.5f;
    o.col = float4(saturate(float(bvid) / 6.0f), saturate(float(biid) / 8.0f), saturate(float(li + 1u) / 4.0f), 1.0f);
    return o;
}

// ---- 1006: Solid color from constant buffer for combined depth-stencil test ----
fragment float4 fs_solid_color_w28(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) {
    (void)in;
    return col;
}

// ---- 1015: Narrow 2/4-component integer vertex formats (UChar2, Char2, UShort4, Short4) ----
struct VInNarrow3W28 {
    float2  pos [[attribute(0)]];
    uchar2  uc2 [[attribute(1)]];
    char2   sc2 [[attribute(2)]];
    ushort4 us4 [[attribute(3)]];
    short4  ss4 [[attribute(4)]];
};
vertex VOut vs_vfmt_narrow3_w28(VInNarrow3W28 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate(float(uint(in.uc2.x) + uint(in.us4.x)) / 500.0f),
                   saturate(float(int(in.sc2.y) + int(in.ss4.y) + 200) / 400.0f),
                   saturate(float(uint(in.uc2.y) + uint(in.us4.z) + uint(in.us4.w)) / 700.0f), 1.0f);
    return o;
}

// ---- 1016: Half3 + Float3 + UShort2Normalized + Short2Normalized ----
struct VInHalf3W28 {
    float3 pos [[attribute(0)]];
    half3  h3  [[attribute(1)]];
    float2 un2 [[attribute(2)]];
    float2 sn2 [[attribute(3)]];
};
vertex VOut vs_vfmt_half3_w28(VInHalf3W28 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 1.0f);
    o.uv  = in.pos.xy * 0.5f + 0.5f;
    o.col = float4(saturate(float(in.h3.x) * 0.5f + in.un2.x * 0.5f),
                   saturate(float(in.h3.y) * 0.5f + (in.sn2.y * 0.5f + 0.5f) * 0.5f),
                   saturate(float(in.h3.z) * 0.5f + in.un2.y * 0.5f), 1.0f);
    return o;
}

// ---- 1017: Read BOTH resolved 1x texture & 4x MSAA texture ----
fragment float4 fs_msaa_plus_resolved_w28(VOut in [[stage_in]],
                                          texture2d<float> res1x [[texture(0)]],
                                          texture2d_ms<float> ms4x [[texture(1)]],
                                          sampler s [[sampler(0)]]) {
    float4 a = res1x.sample(s, in.uv);
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    float4 b = (ms4x.read(p, 0) + ms4x.read(p, 1) + ms4x.read(p, 2) + ms4x.read(p, 3)) * 0.25f;
    return float4(saturate(a.rgb * 0.5f + b.rgb * 0.5f), 1.0f);
}

// ---- 1021: Dual dynamic [[threadgroup(0)]] + [[threadgroup(1)]] ----
kernel void cs_dual_dyn_tg_w28(threadgroup float *sh0 [[threadgroup(0)]],
                               threadgroup uint  *sh1 [[threadgroup(1)]],
                               device uint *out [[buffer(0)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    if (lid < 16u) {
        sh0[lid] = float(lid) * 2.5f + 1.0f;
        sh1[lid] = lid * 10u + 3u;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        out[lid] = uint(int(round(sh0[15u - lid] * 2.0f))) + sh1[(lid + 3u) & 15u];
    }
}

// ---- 1022: Static threadgroup int4 array ----
kernel void cs_tg_int4_arr_w28(device uint *out [[buffer(0)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    threadgroup int4 arr[16];
    if (lid < 16u) {
        int v = int(lid) - 7;
        arr[lid] = int4(v, v * 2, v * 3, 100);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        int4 a = arr[15u - lid];
        out[lid] = uint(a.x + a.y + a.z + a.w + 100);
    }
}

// ---- 1023: Sub-word i8/i16 SSBO write & readback ----
kernel void cs_subword_ssbo_rw_w28(device uchar  *b8  [[buffer(0)]],
                                   device short  *b16 [[buffer(1)]],
                                   device uint   *out [[buffer(2)]],
                                   uint tid [[thread_position_in_grid]]) {
    if (tid != 0u) return;
    for (uint i = 0u; i < 16u; ++i) {
        b8[i]  = uchar(i * 13u + 5u);
        b16[i] = short(int(i) * 200 - 1500);
    }
    for (uint i = 0u; i < 16u; ++i) {
        out[i] = uint(int(b8[15u - i]) + int(b16[i]) + 2000);
    }
}

// ---- 1024: half / half2 / half4 SSBO write & readback ----
kernel void cs_half_ssbo_rw_w28(device half  *bh1 [[buffer(0)]],
                                device half4 *bh4 [[buffer(1)]],
                                device uint  *out [[buffer(2)]],
                                uint tid [[thread_position_in_grid]]) {
    if (tid >= 8u) return;
    bh4[tid] = half4(half(float(tid) * 0.5f + 1.0f),
                     half(float(tid) * 0.25f + 0.5f),
                     half(2.0f), half(4.0f));
    threadgroup_barrier(mem_flags::mem_device);
    if (tid == 0u) {
        for (uint i = 0u; i < 8u; ++i) bh1[i] = half(float(i) * 1.5f + 0.25f);
    }
    threadgroup_barrier(mem_flags::mem_device);
    half4 v = bh4[7u - tid];
    float s = float(v.x) + float(v.y) + float(v.z) + float(v.w) + float(bh1[tid]);
    out[tid] = uint(int(round(s * 100.0f)));
}

// ---- 1025: Compute texture1d<float, access::write> ----
kernel void cs_write_tex1d_w28(texture1d<float, access::write> t1 [[texture(0)]],
                               uint gid [[thread_position_in_grid]]) {
    if (gid < 16u) {
        float t = float(gid) / 15.0f;
        t1.write(float4(t, 1.0f - t, 0.5f, 1.0f), gid);
    }
}

// ---- 1026: simd_broadcast + simd_shuffle_xor ----
kernel void cs_simd_bcast_xor_w28(device uint *out [[buffer(0)]],
                                  uint tid [[thread_position_in_grid]],
                                  uint lane [[thread_index_in_simdgroup]],
                                  uint sg_sz [[threads_per_simdgroup]]) {
    float fv = float(lane) * 2.0f + 0.5f;
    int   iv = int(lane) * 7 - 10;
    float bc = simd_broadcast(fv, 2u);
    float x1 = simd_shuffle_xor(fv, 1u);
    int   x3 = simd_shuffle_xor(iv, 3u);
    if (tid < 4u && sg_sz >= 4u) {
        out[tid * 3u + 0u] = uint(int(round(bc * 10.0f)));
        out[tid * 3u + 1u] = uint(int(round(x1 * 10.0f)));
        out[tid * 3u + 2u] = uint(x3 + 100);
    }
}

// ---- 1027: Non-uniform 3D dispatchThreads (13 x 9 x 3) ----
kernel void cs_nonuniform_3d_w28(device atomic_uint *cnt [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint3 gid [[thread_position_in_grid]]) {
    uint idx = (gid.z * 9u + gid.y) * 13u + gid.x;
    atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
    if (idx < 351u && gid.z == 2u && gid.y == 8u) {
        out[gid.x] = gid.x * 100u + gid.y * 10u + gid.z;
    }
}

// ---- 1028: E2E 6-face cubemap render + reflective sphere ----
fragment float4 fs_cube_reflect_w28(VOut in [[stage_in]],
                                    texturecube<float> env [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    if (r2 > 0.85f) return float4(0.08f, 0.08f, 0.14f, 1.0f);
    float3 n = normalize(float3(p.x, p.y, sqrt(max(0.001f, 0.85f - r2))));
    float3 v = float3(0.0f, 0.0f, 1.0f);
    float3 r = reflect(-v, n);
    float4 c = env.sample(s, r);
    return float4(saturate(c.rgb), 1.0f);
}

// ============================================================================
// Wave 29 (1029..1068): 40 differential tests
// ============================================================================

// ---- 1029: bitfield extract_bits (signed & unsigned) + insert_bits ----
fragment float4 fs_bitfield_ext_ins_w29(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 63.0f);
    uint y = uint(in.uv.y * 63.0f);
    uint v = (x * 0x01010101u) ^ (y * 0x10203040u) ^ 0xA5C35A3Cu;
    uint eu = extract_bits(v, 5u, 8u);
    int  es = extract_bits(int(v), 13u, 8u);
    uint ins = insert_bits(v, (x ^ y) & 0xFFu, 8u, 8u);
    uint2 v2 = uint2(v, ins);
    uint2 e2 = extract_bits(v2, 4u, 6u);
    return float4(saturate(float(eu) / 255.0f),
                  saturate(float(es + 128) / 255.0f),
                  saturate(float(e2.x ^ e2.y) / 63.0f), 1.0f);
}

// ---- 1030: popcount, clz, ctz, reverse_bits on uint & uint4 ----
fragment float4 fs_bit_counts_rev_w29(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 63.0f) + 1u;
    uint y = uint(in.uv.y * 63.0f) + 1u;
    uint a = (x << 12u) | (y << 3u);
    uint4 v4 = uint4(a, a ^ 0x0F0F0F0Fu, reverse_bits(a), a * 2654435761u);
    uint4 pc = popcount(v4);
    uint4 lz = clz(v4);
    uint4 tz = ctz(v4);
    float r = saturate(float(pc.x + pc.y + pc.z + pc.w) / 128.0f);
    float g = saturate(float(lz.x + lz.y + tz.z + tz.w) / 64.0f);
    float b = saturate(float(reverse_bits(x | (y << 8u)) >> 24u) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 1031: pack/unpack snorm2x16 & unorm2x16 ----
fragment float4 fs_pack_2x16_w29(VOut in [[stage_in]]) {
    float2 u = in.uv;
    float2 s = u * 2.0f - 1.0f;
    uint pu = pack_float_to_unorm2x16(u);
    uint ps = pack_float_to_snorm2x16(s);
    float2 uu = unpack_unorm2x16_to_float(pu);
    float2 us = unpack_snorm2x16_to_float(ps);
    return float4(saturate(uu.x), saturate(us.x * 0.5f + 0.5f),
                  saturate((uu.y + us.y * 0.5f + 0.5f) * 0.5f), 1.0f);
}

// ---- 1032: pack/unpack unorm4x8 & snorm4x8 ----
fragment float4 fs_pack_4x8_w29(VOut in [[stage_in]]) {
    float4 u = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, (in.uv.x + in.uv.y) * 0.5f);
    float4 s = u * 2.0f - 1.0f;
    uint pu = pack_float_to_unorm4x8(u);
    uint ps = pack_float_to_snorm4x8(s);
    float4 uu = unpack_unorm4x8_to_float(pu);
    float4 us = unpack_snorm4x8_to_float(ps);
    return float4(saturate((uu.x + us.y * 0.5f + 0.5f) * 0.5f),
                  saturate((uu.y + us.z * 0.5f + 0.5f) * 0.5f),
                  saturate((uu.z + us.w * 0.5f + 0.5f) * 0.5f), 1.0f);
}

// ---- 1033: hyperbolic & inverse hyperbolic trig ----
fragment float4 fs_hyperbolic_w29(VOut in [[stage_in]]) {
    float x = in.uv.x * 1.4f - 0.7f;
    float y = in.uv.y * 0.8f + 0.1f;
    float r = saturate((sinh(x) + 1.0f) * 0.5f);
    float g = saturate((cosh(x) - 1.0f) * 2.0f + tanh(x) * 0.3f + 0.3f);
    float b = saturate((asinh(x) + acosh(1.0f + y) + atanh(x * 0.8f)) * 0.25f + 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 1034: frexp, ldexp, modf ----
fragment float4 fs_frexp_ldexp_modf_w29(VOut in [[stage_in]]) {
    float v = in.uv.x * 11.5f + 0.37f;
    int exp_out = 0;
    float mant = frexp(v, exp_out);
    float recon = ldexp(mant, exp_out);
    float ipart = 0.0f;
    float fpart = modf(in.uv.y * 5.3f + 0.17f, ipart);
    return float4(saturate(mant),
                  saturate(float(exp_out + 4) / 10.0f),
                  saturate(fpart * 0.5f + (recon / 16.0f) * 0.25f + ipart / 24.0f), 1.0f);
}

// ---- 1035: isinf, isnan, isfinite, signbit, copysign ----
fragment float4 fs_fp_classify_w29(VOut in [[stage_in]]) {
    float x = in.uv.x * 2.0f - 1.0f;
    float y = in.uv.y * 2.0f - 1.0f;
    float pos_inf = as_type<float>(0x7F800000u);
    float qnan    = as_type<float>(0x7FC00001u);
    float test_v = (in.uv.x > 0.75f) ? pos_inf : ((in.uv.x < 0.25f) ? qnan : x);
    float r = isinf(test_v) ? 0.9f : (isnan(test_v) ? 0.3f : (isfinite(test_v) ? 0.6f : 0.0f));
    float g = signbit(x) ? 0.25f : 0.75f;
    float b = saturate(copysign(abs(y) * 0.5f + 0.25f, x) * 0.5f + 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 1036: 3x3 matrix transpose, determinant, analytic inverse ----
fragment float4 fs_mat3_inv_w29(VOut in [[stage_in]]) {
    float a = in.uv.x * 0.4f + 1.2f;
    float b = in.uv.y * 0.3f + 0.1f;
    float3x3 m = float3x3(
        float3(a,    0.2f, -0.1f),
        float3(b,    1.4f,  0.25f),
        float3(-0.15f, 0.1f, 1.3f)
    );
    float3x3 mt = transpose(m);
    float3 c0 = cross(m[1], m[2]);
    float3 c1 = cross(m[2], m[0]);
    float3 c2 = cross(m[0], m[1]);
    float det = dot(m[0], c0);
    float3x3 inv = transpose(float3x3(c0, c1, c2)) * (1.0f / det);
    float3 v = float3(in.uv.x, in.uv.y, 0.5f);
    float3 p = inv * (m * v);
    float3 q = mt * float3(0.3f, 0.4f, 0.2f);
    return float4(saturate(p.x), saturate(p.y), saturate((p.z + q.x) * 0.5f), 1.0f);
}

// ---- 1037: short-circuit &&/|| with side effects + struct ternary ----
struct PairW29 { float a; float b; };
static bool bump_and_check_w29(thread float &acc, float addv, float thresh) {
    acc += addv;
    return acc > thresh;
}
fragment float4 fs_short_circuit_w29(VOut in [[stage_in]]) {
    float acc = 0.1f;
    bool c1 = (in.uv.x > 0.35f) && bump_and_check_w29(acc, 0.4f, 0.3f);
    bool c2 = (in.uv.y < 0.65f) || bump_and_check_w29(acc, 0.3f, 0.5f);
    PairW29 p0 = { in.uv.x * 0.8f, acc };
    PairW29 p1 = { 1.0f - in.uv.y * 0.7f, acc * 0.5f };
    PairW29 chosen = (c1 && c2) ? p0 : p1;
    return float4(saturate(chosen.a), saturate(chosen.b), c2 ? 0.8f : 0.2f, 1.0f);
}

// ---- 1038: nested array inside constant buffer struct ----
struct NestedArrCBW29 {
    float4 palette[4];
    uint   indices[4];
    float4 scale;
};
fragment float4 fs_nested_arr_cbuf_w29(VOut in [[stage_in]],
                                       constant NestedArrCBW29 &cb [[buffer(0)]]) {
    uint i0 = min(uint(in.uv.x * 4.0f), 3u);
    uint i1 = min(uint(in.uv.y * 4.0f), 3u);
    uint p0 = cb.indices[i0] & 3u;
    uint p1 = cb.indices[i1] & 3u;
    float4 c = (cb.palette[p0] + cb.palette[p1]) * cb.scale;
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1039: half/half2 bitcast via as_type ----
fragment float4 fs_half_astype_w29(VOut in [[stage_in]]) {
    half h0 = half(in.uv.x * 2.0f + 0.25f);
    half h1 = half(in.uv.y * 2.0f + 0.5f);
    ushort bits0 = as_type<ushort>(h0);
    half   back0 = as_type<half>(ushort(bits0 ^ 0x0010u));
    uint   packed = as_type<uint>(half2(h0, h1));
    half2  unp = as_type<half2>(packed);
    return float4(saturate(float(back0) * 0.4f),
                  saturate(float(unp.x + unp.y) * 0.25f),
                  saturate(float((packed >> 8u) & 0xFFu) / 255.0f), 1.0f);
}

// ---- 1040: fragment quad_broadcast, quad_shuffle_xor, quad_sum ----
fragment float4 fs_quad_ops_w29(VOut in [[stage_in]]) {
    float v = in.uv.x * 0.7f + in.uv.y * 0.3f;
    float b0 = quad_broadcast(v, 0u);
    float sx = quad_shuffle_xor(v, 3u);
    float qs = quad_sum(v) * 0.25f;
    return float4(saturate(b0), saturate(sx), saturate(qs), 1.0f);
}

// ---- 1041: texture1d_array sample + read + get_width/get_array_size ----
fragment float4 fs_tex1da_w29(VOut in [[stage_in]],
                              texture1d_array<float> t [[texture(0)]],
                              sampler s [[sampler(0)]]) {
    uint w = t.get_width();
    uint n = t.get_array_size();
    uint sl = min(uint(in.uv.y * float(n)), n - 1u);
    float4 cs = t.sample(s, in.uv.x, sl);
    float4 cr = t.read(min(uint(in.uv.x * float(w)), w - 1u), (sl + 1u) % n);
    return float4(saturate(cs.r * 0.6f + cr.r * 0.4f),
                  saturate(cs.g * 0.6f + cr.g * 0.4f),
                  saturate(cs.b * 0.6f + cr.b * 0.4f), 1.0f);
}

// ---- 1042: texture2d gather all 4 components (x/y/z/w) ----
fragment float4 fs_gather_rgba_w29(VOut in [[stage_in]],
                                   texture2d<float> t [[texture(0)]],
                                   sampler s [[sampler(0)]]) {
    float2 uv = in.uv * 0.85f + 0.075f;
    float4 gx = t.gather(s, uv, int2(0, 0), component::x);
    float4 gy = t.gather(s, uv, int2(0, 0), component::y);
    float4 gz = t.gather(s, uv, int2(0, 0), component::z);
    float4 gw = t.gather(s, uv, int2(0, 0), component::w);
    return float4(saturate(dot(gx, float4(0.25f))),
                  saturate(dot(gy, float4(0.25f))),
                  saturate((dot(gz, float4(0.25f)) + dot(gw, float4(0.25f))) * 0.5f), 1.0f);
}

// ---- 1047: integer RT write (R16Sint + RG16Uint) & read ----
fragment int4 fs_write_r16s_w29(VOut in [[stage_in]]) {
    int v = int(floor(in.uv.x * 200.0f)) - 100;
    return int4(v, 0, 0, 1);
}
fragment uint4 fs_write_rg16u_w29(VOut in [[stage_in]]) {
    uint r = uint(floor(in.uv.x * 1000.0f));
    uint g = uint(floor(in.uv.y * 1000.0f));
    return uint4(r, g, 0u, 1u);
}
fragment float4 fs_read_int16_rts_w29(VOut in [[stage_in]],
                                      texture2d<int>  t0 [[texture(0)]],
                                      texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int4  a = t0.read(p);
    uint4 b = t1.read(p);
    return float4(saturate(float(a.r + 100) / 200.0f),
                  saturate(float(b.r) / 1000.0f),
                  saturate(float(b.g) / 1000.0f), 1.0f);
}

// ---- 1048: RGBA8Uint RT write & read ----
fragment uint4 fs_write_rgba8u_w29(VOut in [[stage_in]]) {
    return uint4(uint(floor(in.uv.x * 240.0f)),
                 uint(floor(in.uv.y * 240.0f)),
                 uint(floor((1.0f - in.uv.x) * 200.0f)), 255u);
}
fragment float4 fs_read_rgba8u_w29(VOut in [[stage_in]],
                                   texture2d<uint> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 v = t.read(p);
    return float4(float3(v.rgb) / 255.0f, 1.0f);
}

// ---- 1049: texture2d_ms per-sample read + get_num_samples ----
fragment float4 fs_read_msaa_w29(VOut in [[stage_in]],
                                 texture2d_ms<float> ms [[texture(0)]]) {
    uint ns = ms.get_num_samples();
    uint2 p = uint2(min(uint(in.uv.x * 64.0f), 63u), min(uint(in.uv.y * 64.0f), 63u));
    float4 acc = float4(0.0f);
    for (uint s = 0u; s < ns; ++s) {
        acc += ms.read(p, s);
    }
    return float4(saturate((acc / float(max(ns, 1u))).rgb), 1.0f);
}

// ---- 1050: depth2d render -> sample & read ----
vertex float4 vs_depth_ramp_w29(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };
    float  z[3] = { 0.15f, 0.85f, 0.65f };
    return float4(p[vid], z[vid], 1.0f);
}
fragment float4 fs_read_depth2d_w29(VOut in [[stage_in]],
                                    depth2d<float> dt [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float ds = dt.sample(s, in.uv);
    uint2 p = uint2(min(uint(in.uv.x * 64.0f), 63u), min(uint(in.uv.y * 64.0f), 63u));
    float dr = dt.read(p);
    return float4(saturate(ds), saturate(dr), saturate(abs(ds - dr) * 10.0f + 0.2f), 1.0f);
}

// ---- 1052: 3D texture trilinear mip sample ----
fragment float4 fs_tex3d_mip_w29(VOut in [[stage_in]],
                                 texture3d<float> t [[texture(0)]],
                                 sampler s [[sampler(0)]]) {
    float3 uvw = float3(in.uv.x, in.uv.y, (in.uv.x + in.uv.y) * 0.5f);
    float lod = (in.uv.x < 0.5f) ? 0.5f : 1.5f;
    float4 c = t.sample(s, uvw, level(lod));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1053: Instanced stepRate=2 ----
struct VInInstStepW29 {
    float2 pos [[attribute(0)]];
    float2 off [[attribute(1)]];
    float3 col [[attribute(2)]];
};
vertex VOut vs_inst_step2_w29(VInInstStepW29 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float xshift = (iid & 1u) ? 0.35f : -0.35f;
    o.pos = float4(in.pos + in.off + float2(xshift, 0.0f), 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(in.col, 1.0f);
    return o;
}

// ---- 1054: 3 separate vertex buffer streams with non-zero offsets ----
struct VIn3StreamW29 {
    float2 pos [[attribute(0)]];
    float2 uv  [[attribute(1)]];
    float4 col [[attribute(2)]];
};
vertex VOut vs_3stream_w29(VIn3StreamW29 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.uv;
    o.col = float4(saturate(in.col.rgb * (0.6f + 0.4f * in.uv.x)), 1.0f);
    return o;
}

// ---- 1055: 4-MRT mixed formats ----
struct MRT4OutW29 {
    float4 c0 [[color(0)]];
    float2 c1 [[color(1)]];
    float  c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment MRT4OutW29 fs_mrt4_mixed_w29(VOut in [[stage_in]]) {
    MRT4OutW29 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.3f, 1.0f);
    o.c1 = float2(in.uv.x * 2.0f - 0.5f, in.uv.y * 2.0f - 0.5f);
    o.c2 = in.uv.x * 3.0f + in.uv.y * 2.0f;
    o.c3 = float4(1.0f - in.uv.x, in.uv.x * in.uv.y, 0.75f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_combine_w29(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    texture2d<float> t3 [[texture(3)]],
                                    sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    float4 c = t2.sample(s, in.uv);
    float4 d = t3.sample(s, in.uv);
    return float4(saturate((a.r + b.r * 0.5f + 0.25f) * 0.5f),
                  saturate((c.r / 5.0f + d.g) * 0.5f),
                  saturate((b.g * 0.5f + 0.25f + d.r) * 0.5f), 1.0f);
}

// ---- 1056: 2-MRT color write mask ----
struct MRT2OutW29 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
};
fragment MRT2OutW29 fs_mrt2_mask_w29(VOut in [[stage_in]]) {
    MRT2OutW29 o;
    o.c0 = float4(in.uv.x, 0.9f, in.uv.y, 0.9f);
    o.c1 = float4(0.9f, in.uv.x, 0.9f, in.uv.y);
    return o;
}

// ---- 1058: Depth bias separating coplanar triangles ----
vertex VOut vs_coplanar_w29(uint vid [[vertex_id]], constant float4 &col [[buffer(0)]]) {
    float2 p[3] = { float2(-0.75f, -0.75f), float2(0.75f, -0.75f), float2(0.0f, 0.75f) };
    VOut o;
    o.pos = float4(p[vid], 0.5f, 1.0f);
    o.uv  = p[vid] * 0.5f + 0.5f;
    o.col = col;
    return o;
}

// ---- 1059: Blit fillBuffer + copyFromBuffer with offsets ----
fragment float4 fs_read_buf_bytes_w29(VOut in [[stage_in]],
                                      device const uint *buf [[buffer(0)]]) {
    uint i = min(uint(in.uv.x * 16.0f), 15u);
    uint w = buf[i];
    return float4(float((w >> 0u) & 0xFFu) / 255.0f,
                  float((w >> 8u) & 0xFFu) / 255.0f,
                  float((w >> 16u) & 0xFFu) / 255.0f, 1.0f);
}

// ---- 1060: atomic_fetch_min/max on signed atomic_int & unsigned atomic_uint ----
kernel void cs_atomic_minmax_su_w29(device atomic_int  *sbuf [[buffer(0)]],
                                    device atomic_uint *ubuf [[buffer(1)]],
                                    uint gid [[thread_position_in_grid]]) {
    if (gid >= 32u) return;
    int  sv = int(gid) * 7 - 100; // [-100 .. +117]
    uint uv = (gid * 37u + 13u) & 0xFFu;
    atomic_fetch_min_explicit(&sbuf[0], sv, memory_order_relaxed);
    atomic_fetch_max_explicit(&sbuf[1], sv, memory_order_relaxed);
    atomic_fetch_min_explicit(&ubuf[0], uv, memory_order_relaxed);
    atomic_fetch_max_explicit(&ubuf[1], uv, memory_order_relaxed);
}

// ---- 1061: atomic_exchange + atomic_compare_exchange_weak CAS spin-loop ----
kernel void cs_atomic_cas_fadd_w29(device atomic_uint *acc [[buffer(0)]],
                                   device atomic_uint *exch [[buffer(1)]],
                                   device uint *out [[buffer(2)]],
                                   uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    float addv = float(gid + 1u) * 0.5f;
    uint expected = atomic_load_explicit(&acc[0], memory_order_relaxed);
    for (int iter = 0; iter < 64; ++iter) {
        uint desired = as_type<uint>(as_type<float>(expected) + addv);
        if (atomic_compare_exchange_weak_explicit(&acc[0], &expected, desired,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
    }
    if (gid == 0u) {
        uint prev = atomic_exchange_explicit(&exch[0], 0x12345678u, memory_order_relaxed);
        out[0] = prev;
    }
}

// ---- 1062: threadgroup atomic_uint histogram ----
kernel void cs_tg_atomic_hist_w29(device const uint *in_data [[buffer(0)]],
                                  device uint *out_bins [[buffer(1)]],
                                  uint lid [[thread_position_in_threadgroup]],
                                  uint gid [[thread_position_in_grid]]) {
    threadgroup atomic_uint bins[16];
    if (lid < 16u) atomic_store_explicit(&bins[lid], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (gid < 64u) {
        uint b = in_data[gid] & 15u;
        atomic_fetch_add_explicit(&bins[b], 1u, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        out_bins[lid] = atomic_load_explicit(&bins[lid], memory_order_relaxed);
    }
}

// ---- 1063: simd_prefix_exclusive_sum & simd_prefix_inclusive_sum ----
kernel void cs_simd_prefix_w29(device uint *out [[buffer(0)]],
                               uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    uint u = (gid % 7u) + 1u;
    int  s = int(gid % 5u) - 2;
    uint exu = simd_prefix_exclusive_sum(u);
    uint inu = simd_prefix_inclusive_sum(u);
    int  ins = simd_prefix_inclusive_sum(s);
    out[gid] = (exu << 16u) ^ (inu << 8u) ^ uint(ins + 1000);
}

// ---- 1064: simd_min, simd_max, simd_and, simd_or, simd_xor ----
kernel void cs_simd_minmax_bit_w29(device uint *out [[buffer(0)]],
                                   uint gid [[thread_position_in_grid]],
                                   uint lid [[thread_position_in_threadgroup]],
                                   uint wid [[threadgroup_position_in_grid]]) {
    if (gid >= 16u) return;
    uint u = 0xAA00u | (gid * 7u + 5u);
    int  s = int(gid) * 9 - 60;
    uint mn_u = simd_min(u);
    uint mx_u = simd_max(u);
    int  mn_s = simd_min(s);
    int  mx_s = simd_max(s);
    uint ba   = simd_and(u);
    uint bo   = simd_or(u);
    uint bx   = simd_xor(u);
    if (lid == 0u && wid < 4u) {
        uint base = wid * 7u;
        out[base + 0u] = mn_u;
        out[base + 1u] = mx_u;
        out[base + 2u] = uint(mn_s + 1000);
        out[base + 3u] = uint(mx_s + 1000);
        out[base + 4u] = ba;
        out[base + 5u] = bo;
        out[base + 6u] = bx;
    }
}

// ---- 1065: compute write texture2d<half> & texture2d<uint> ----
kernel void cs_write_tex_hu_w29(texture2d<half, access::write> th [[texture(0)]],
                                texture2d<uint, access::write> tu [[texture(1)]],
                                uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    half r = half(float(gid.x) / 31.0f);
    half g = half(float(gid.y) / 31.0f);
    th.write(half4(r, g, half(0.5h), half(1.0h)), gid);
    tu.write(uint4(gid.x * 8u, gid.y * 8u, ((gid.x ^ gid.y) * 8u) & 0xFFu, 255u), gid);
}
fragment float4 fs_read_tex_hu_w29(VOut in [[stage_in]],
                                   texture2d<float> th [[texture(0)]],
                                   texture2d<uint>  tu [[texture(1)]],
                                   sampler s [[sampler(0)]]) {
    float4 ch = th.sample(s, in.uv);
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 cu = tu.read(p);
    return float4(saturate((ch.r + float(cu.r) / 255.0f) * 0.5f),
                  saturate((ch.g + float(cu.g) / 255.0f) * 0.5f),
                  saturate((ch.b + float(cu.b) / 255.0f) * 0.5f), 1.0f);
}

// ---- 1066: compute pass 1 writes indirect args -> pass 2 indirect dispatch ----
kernel void cs_write_ind_args_w29(device uint *args [[buffer(0)]],
                                  uint gid [[thread_position_in_grid]]) {
    if (gid == 0u) {
        args[0] = 3u;
        args[1] = 2u;
        args[2] = 1u;
    }
}
kernel void cs_ind_worker_w29(device atomic_uint *cnt [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint3 gid [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
    uint idx = gid.y * 12u + gid.x; // 3*4 x 2*4 = 12 x 8 = 96 threads
    if (idx < 16u) {
        out[idx] = gid.x * 10u + gid.y + 1u;
    }
}

// ---- 1067: SoA -> AoS struct transpose ----
struct AoSOutW29 {
    uint key;
    uint packed_h2;
    uint packed_u8;
    uint checksum;
};
kernel void cs_soa_to_aos_w29(device const float  *in_f  [[buffer(0)]],
                              device const half2  *in_h2 [[buffer(1)]],
                              device const uchar4 *in_c4 [[buffer(2)]],
                              device AoSOutW29    *out   [[buffer(3)]],
                              uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    float  f  = in_f[gid];
    half2  h2 = in_h2[gid];
    uchar4 c4 = in_c4[gid];
    uint k = uint(f * 100.0f);
    uint ph = as_type<uint>(h2);
    uint pc = uint(c4.x) | (uint(c4.y) << 8u) | (uint(c4.z) << 16u) | (uint(c4.w) << 24u);
    out[gid].key = k;
    out[gid].packed_h2 = ph;
    out[gid].packed_u8 = pc;
    out[gid].checksum = k ^ ph ^ pc;
}

// ---- 1068: E2E 2-pass Deferred G-Buffer + Blinn-Phong Lighting ----
struct GBufferOutW29 {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
};
fragment GBufferOutW29 fs_gbuffer_w29(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    GBufferOutW29 o;
    if (r2 < 0.72f) {
        float nz = sqrt(max(0.001f, 0.72f - r2));
        float3 n = normalize(float3(p.x, p.y, nz));
        o.albedo = float4(0.85f, 0.35f, 0.25f, 1.0f);
        o.normal = float4(n * 0.5f + 0.5f, 1.0f);
    } else {
        o.albedo = float4(0.25f, 0.45f, 0.75f, 1.0f);
        o.normal = float4(0.5f, 0.5f, 1.0f, 1.0f);
    }
    return o;
}
fragment float4 fs_deferred_light_w29(VOut in [[stage_in]],
                                      texture2d<float> g_alb [[texture(0)]],
                                      texture2d<float> g_nrm [[texture(1)]],
                                      depth2d<float>   g_dep [[texture(2)]],
                                      sampler s [[sampler(0)]]) {
    float4 alb = g_alb.sample(s, in.uv);
    float3 n   = normalize(g_nrm.sample(s, in.uv).rgb * 2.0f - 1.0f);
    float  dep = g_dep.sample(s, in.uv);
    float3 ldir = normalize(float3(0.55f, 0.65f, 0.8f));
    float3 vdir = float3(0.0f, 0.0f, 1.0f);
    float3 hdir = normalize(ldir + vdir);
    float ndl = max(dot(n, ldir), 0.0f);
    float spec = pow(max(dot(n, hdir), 0.0f), 16.0f);
    float3 lit = alb.rgb * (0.2f + 0.8f * ndl) + float3(0.45f) * spec + float3(0.05f * dep);
    return float4(saturate(lit), 1.0f);
}

// ============================================================================
// Wave 30 (1069..1108): 40 differential tests (1,120 total, 1,000+ shaders!)
// ============================================================================

// ---- 1069: Double nested loops with inner continue & outer break ----
fragment float4 fs_nested_loops_bc_w30(VOut in [[stage_in]]) {
    float3 acc = float3(0.0f);
    int limit = 2 + int(in.uv.x * 4.0f);
    for (int i = 0; i < 6; ++i) {
        if (i >= limit) break;
        for (int j = 0; j < 5; ++j) {
            if ((i + j) % 2 == 0) continue;
            acc.x += 0.08f * float(i + 1);
            acc.y += 0.06f * float(j + 1);
        }
        acc.z += in.uv.y * 0.15f;
    }
    return float4(saturate(acc), 1.0f);
}

// ---- 1070: Switch inside a loop (break exits switch, not loop) ----
fragment float4 fs_switch_in_loop_w30(VOut in [[stage_in]]) {
    float3 acc = float3(0.1f);
    int base = int(in.uv.x * 4.0f);
    for (int k = 0; k < 5; ++k) {
        int sel = (base + k) % 4;
        switch (sel) {
            case 0: acc.x += 0.18f; break;
            case 1: acc.y += 0.16f; break;
            case 2: acc.z += 0.20f; break;
            default: acc += float3(0.05f, 0.08f, 0.04f); break;
        }
    }
    return float4(saturate(acc * (0.5f + 0.5f * in.uv.y)), 1.0f);
}

// ---- 1071: Helper call chain mutating via thread float4* pointer ----
static void helper_step_a_w30(thread float4 *p, float k) {
    p->x = p->x * 0.7f + k;
    p->y = p->y + p->x * 0.25f;
}
static void helper_step_b_w30(thread float4 *p, float2 uv) {
    helper_step_a_w30(p, uv.x * 0.5f);
    p->z = saturate(p->y * 0.6f + uv.y * 0.4f);
}
static void helper_step_c_w30(thread float4 *p, float2 uv) {
    helper_step_b_w30(p, uv);
    p->x = saturate(p->x + p->z * 0.2f);
}
fragment float4 fs_ptr_call_chain_w30(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x * 0.4f, in.uv.y * 0.5f, 0.2f, 1.0f);
    helper_step_c_w30(&v, in.uv);
    return float4(saturate(v.rgb), 1.0f);
}

// ---- 1072: uint4/int4 per-lane variable shifts & rotate ----
fragment float4 fs_ivec_shift_rot_w30(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 63.0f) + 1u;
    uint y = uint(in.uv.y * 63.0f) + 1u;
    uint4 u = uint4(x * 0x0101u, y * 0x0203u, (x ^ y) * 0x0405u, (x + y) * 0x0807u);
    uint4 sh = uint4(1u, 3u, 5u, 7u);
    uint4 rot = rotate(u, sh);
    int4  sv = int4(int(x) - 32, int(y) - 32, int(x) - int(y), -int(x + y));
    int4  ash = sv >> int4(1, 2, 1, 2);
    return float4(saturate(float((rot.x ^ rot.y) & 0xFFu) / 255.0f),
                  saturate(float((rot.z ^ rot.w) & 0xFFu) / 255.0f),
                  saturate(float(ash.x + ash.y + ash.z + ash.w + 128) / 256.0f), 1.0f);
}

// ---- 1073: mulhi, addsat, subsat (signed & unsigned) ----
fragment float4 fs_sat_mulhi_w30(VOut in [[stage_in]]) {
    int  sx = (int(in.uv.x * 64.0f) - 32) * 50000000;
    int  sy = (int(in.uv.y * 64.0f) - 32) * 50000000;
    uint ux = uint(in.uv.x * 64.0f) * 60000000u + 100000000u;
    uint uy = uint(in.uv.y * 64.0f) * 60000000u + 100000000u;
    int  sa = addsat(sx, sy);
    int  ss = subsat(sx, sy);
    uint ua = addsat(ux, uy);
    uint us = subsat(ux, uy);
    int  smh = mulhi(sx, sy);
    uint umh = mulhi(ux, uy);
    float r = saturate(float((sa >> 24) + 128) / 255.0f);
    float g = saturate(float(((ua >> 24) ^ (us >> 24)) & 0xFFu) / 255.0f);
    float b = saturate(float(((uint(smh) ^ umh ^ uint(ss)) >> 20) & 0xFFu) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 1074: int4 & high-bit uint4 min/max/clamp/abs ----
fragment float4 fs_ivec_minmax_clamp_w30(VOut in [[stage_in]]) {
    int  x = int(in.uv.x * 63.0f) - 32;
    int  y = int(in.uv.y * 63.0f) - 32;
    int4 sv = int4(x, y, x - y, -x - y);
    int4 sc = clamp(sv, int4(-20), int4(20));
    int4 sa = abs(sv);
    uint4 uv = uint4(0x80000000u + uint(x + 40) * 1000u,
                     0x7FFFFFF0u + uint(y + 40) * 1000u,
                     0x90000000u - uint(x + 40) * 500u,
                     0x40000000u + uint(y + 40) * 2000u);
    uint4 umn = min(uv, uint4(0x80008000u));
    uint4 umx = max(uv, uint4(0x80008000u));
    float r = saturate(float(sc.x + sc.y + 40) / 80.0f);
    float g = saturate(float(sa.z + sa.w) / 128.0f);
    float b = saturate(float(((umn.x >> 24u) + (umx.y >> 24u)) & 0xFFu) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 1075: half4x4 & half3x3 multiply + dot/cross/normalize ----
fragment float4 fs_half_mat_mul_w30(VOut in [[stage_in]]) {
    half2 u = half2(in.uv);
    half4x4 m4 = half4x4(
        half4(1.0h, 0.2h, 0.0h, 0.1h),
        half4(-0.1h, 1.1h, 0.2h, 0.0h),
        half4(0.0h, -0.2h, 0.9h, 0.1h),
        half4(0.1h, 0.05h, 0.05h, 1.0h)
    );
    half4 v4 = m4 * half4(u.x, u.y, half(0.5h), half(1.0h));
    half3 a = normalize(half3(u.x + half(0.2h), u.y + half(0.3h), half(0.7h)));
    half3 b = normalize(half3(half(0.4h), half(1.0h) - u.x, half(0.5h)));
    half3 cr = cross(a, b);
    half  dp = dot(a, b);
    return float4(saturate(float(v4.x)), saturate(float(dp)), saturate(float(cr.z * half(0.5h) + half(0.5h))), 1.0f);
}

// ---- 1076: [[flat]] + [[center_no_perspective]] + perspective mix ----
struct VOutInterpW30 {
    float4 pos   [[position]];
    float3 persp;
    float3 nopersp [[center_no_perspective]];
    uint   flat_id [[flat]];
};
vertex VOutInterpW30 vs_interp_mix_w30(uint vid [[vertex_id]]) {
    // 2 triangles forming a perspective-foreshortened trapezoid (w = 1.0 vs w = 3.0)
    float4 p[6] = {
        float4(-0.8f, -0.8f, 0.2f, 1.0f), float4( 0.8f, -0.8f, 0.2f, 1.0f), float4( 2.4f,  2.4f, 0.6f, 3.0f),
        float4(-0.8f, -0.8f, 0.2f, 1.0f), float4( 2.4f,  2.4f, 0.6f, 3.0f), float4(-2.4f,  2.4f, 0.6f, 3.0f)
    };
    float3 c[6] = {
        float3(1,0,0), float3(0,1,0), float3(0,0,1),
        float3(1,0,0), float3(0,0,1), float3(1,1,0)
    };
    VOutInterpW30 o;
    o.pos = p[vid];
    o.persp = c[vid];
    o.nopersp = c[vid];
    o.flat_id = (vid < 3u) ? 1u : 2u;
    return o;
}
fragment float4 fs_interp_mix_w30(VOutInterpW30 in [[stage_in]]) {
    return float4(saturate(in.persp.r),
                  saturate(in.nopersp.b),
                  float(in.flat_id) * 0.4f, 1.0f);
}

// ---- 1077: Conditional discard_fragment() inside loop ----
fragment float4 fs_discard_in_loop_w30(VOut in [[stage_in]]) {
    float2 p = in.uv * 4.0f;
    float acc = 0.0f;
    for (int i = 0; i < 4; ++i) {
        float d = length(p - float2(float(i) + 0.5f, float(i) + 0.5f));
        if (d < 0.38f) discard_fragment();
        acc += d * 0.12f;
    }
    return float4(saturate(in.uv.x), saturate(in.uv.y), saturate(acc), 1.0f);
}

// ---- 1078: [[point_size]] + [[point_coord]] ----
struct VOutPtW30 {
    float4 pos [[position]];
    float  psize [[point_size]];
    float3 col;
};
vertex VOutPtW30 vs_points_w30(uint vid [[vertex_id]]) {
    float2 pts[4] = { float2(-0.5f,-0.5f), float2(0.5f,-0.5f), float2(-0.5f,0.5f), float2(0.5f,0.5f) };
    float  sz[4]  = { 14.0f, 18.0f, 20.0f, 16.0f };
    float3 cl[4]  = { float3(1,0.2f,0.2f), float3(0.2f,1,0.2f), float3(0.2f,0.3f,1), float3(1,0.9f,0.2f) };
    VOutPtW30 o;
    o.pos = float4(pts[vid], 0.0f, 1.0f);
    o.psize = sz[vid];
    o.col = cl[vid];
    return o;
}
fragment float4 fs_points_w30(VOutPtW30 in [[stage_in]], float2 pc [[point_coord]]) {
    float2 d = pc - 0.5f;
    if (dot(d, d) > 0.22f) discard_fragment();
    return float4(saturate(in.col * (1.0f - length(d))), 1.0f);
}

// ---- 1079: 2-plane [[clip_distance]] ----
struct VOutClip2W30 {
    float4 pos [[position]];
    float2 uv;
    float  clip [[clip_distance]] [2];
};
struct FInClip2W30 {
    float4 pos [[position]];
    float2 uv;
};
vertex VOutClip2W30 vs_clip2_w30(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0f,-1.0f), float2(3.0f,-1.0f), float2(-1.0f,3.0f) };
    VOutClip2W30 o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv  = p[vid] * 0.5f + 0.5f;
    o.clip[0] = p[vid].x + p[vid].y + 0.37f;  // clip lower-left corner
    o.clip[1] = 0.73f - p[vid].x + 0.17f * p[vid].y; // clip right strip
    return o;
}
fragment float4 fs_clip2_w30(FInClip2W30 in [[stage_in]]) {
    return float4(saturate(in.uv.x), saturate(in.uv.y), 0.7f, 1.0f);
}

// ---- 1080: [[position]] + [[front_facing]] two-sided CW & CCW ----
vertex VOut vs_two_sided_w30(uint vid [[vertex_id]]) {
    // Triangle 0: CCW left half; Triangle 1: CW right half
    float2 p[6] = {
        float2(-0.9f,-0.8f), float2(-0.1f,-0.8f), float2(-0.5f, 0.8f),
        float2( 0.1f,-0.8f), float2( 0.5f, 0.8f), float2( 0.9f,-0.8f)
    };
    VOut o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv  = p[vid] * 0.5f + 0.5f;
    o.col = float4(1.0f);
    return o;
}
fragment float4 fs_two_sided_w30(VOut in [[stage_in]], bool ff [[front_facing]]) {
    float2 fp = in.pos.xy / 64.0f;
    return ff ? float4(saturate(fp.x), 0.85f, saturate(fp.y), 1.0f)
              : float4(0.9f, saturate(fp.y), 0.2f, 1.0f);
}

// ---- 1081: texture2d_array sample with gradient2d & bias ----
fragment float4 fs_t2da_grad_bias_w30(VOut in [[stage_in]],
                                      texture2d_array<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    uint sl = (in.uv.y < 0.5f) ? 0u : 1u;
    float4 c = (in.uv.x < 0.5f)
        ? t.sample(s, in.uv, sl, gradient2d(float2(0.08f, 0.0f), float2(0.0f, 0.08f)))
        : t.sample(s, in.uv, sl, bias(1.2f));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1082: texture2d_array gather & read ----
fragment float4 fs_t2da_gather_read_w30(VOut in [[stage_in]],
                                        texture2d_array<float> t [[texture(0)]],
                                        sampler s [[sampler(0)]]) {
    uint sl = (in.uv.y < 0.5f) ? 0u : 1u;
    float4 g = t.gather(s, in.uv * 0.85f + 0.075f, sl);
    uint2 p = uint2(min(uint(in.uv.x * 8.0f), 7u), min(uint(in.uv.y * 8.0f), 7u));
    float4 r = t.read(p, sl, 1u);
    return float4(saturate(dot(g, float4(0.25f))), saturate(r.g), saturate(r.b), 1.0f);
}

// ---- 1083: texturecube sample with gradientcube & bias ----
fragment float4 fs_cube_grad_bias_w30(VOut in [[stage_in]],
                                      texturecube<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x, p.y, 0.65f));
    float4 c = (in.uv.x < 0.5f)
        ? t.sample(s, dir, gradientcube(float3(0.02f, 0.0f, 0.0f), float3(0.0f, 0.02f, 0.0f)))
        : t.sample(s, dir, bias(0.5f));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1084: 4 sampler address modes on out-of-range UVs ----
fragment float4 fs_addr_modes_w30(VOut in [[stage_in]],
                                  texture2d<float> t [[texture(0)]],
                                  sampler s0 [[sampler(0)]],
                                  sampler s1 [[sampler(1)]],
                                  sampler s2 [[sampler(2)]],
                                  sampler s3 [[sampler(3)]]) {
    float2 uv = in.uv * 2.0f - 0.5f; // [-0.5, 1.5]
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return t.sample(s0, uv);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return t.sample(s1, uv);
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) return t.sample(s2, uv);
    return t.sample(s3, uv);
}

// ---- 1088: RGBA16Sint & RGBA32Uint RT write & read ----
fragment int4 fs_write_rgba16s_w30(VOut in [[stage_in]]) {
    return int4(int(floor(in.uv.x * 200.0f)) - 100,
                int(floor(in.uv.y * 200.0f)) - 100,
                50, 1);
}
fragment uint4 fs_write_rgba32u_w30(VOut in [[stage_in]]) {
    return uint4(uint(floor(in.uv.x * 10000.0f)),
                 uint(floor(in.uv.y * 10000.0f)),
                 5000u, 1u);
}
fragment float4 fs_read_int_rts_w30(VOut in [[stage_in]],
                                    texture2d<int>  t0 [[texture(0)]],
                                    texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int4  a = t0.read(p);
    uint4 b = t1.read(p);
    return float4(saturate(float(a.r + 100) / 200.0f),
                  saturate(float(b.r) / 10000.0f),
                  saturate((float(a.g + 100) / 200.0f + float(b.g) / 10000.0f) * 0.5f), 1.0f);
}

// ---- 1090: texture1d sample + read + get_width ----
fragment float4 fs_tex1d_sr_w30(VOut in [[stage_in]],
                                texture1d<float> t [[texture(0)]],
                                sampler s [[sampler(0)]]) {
    uint w = t.get_width();
    float4 a = t.sample(s, in.uv.x);
    float4 b = t.read(min(uint(in.uv.y * float(w)), w - 1u));
    return float4(saturate((a.rgb + b.rgb) * 0.5f), 1.0f);
}

// ---- 1091: depth2d_array sample_compare ----
fragment float4 fs_depth2da_cmp_w30(VOut in [[stage_in]],
                                    depth2d_array<float> dt [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    uint sl = (in.uv.y < 0.5f) ? 0u : 1u;
    float c = dt.sample_compare(s, in.uv, sl, 0.513f);
    return float4(c, 0.25f + 0.5f * float(sl), 1.0f - c, 1.0f);
}

// ---- 1092: texture3d read + get_width/height/depth ----
fragment float4 fs_tex3d_read_w30(VOut in [[stage_in]],
                                  texture3d<float> t [[texture(0)]]) {
    uint w = t.get_width(), h = t.get_height(), d = t.get_depth();
    uint3 p = uint3(min(uint(in.uv.x * float(w)), w - 1u),
                    min(uint(in.uv.y * float(h)), h - 1u),
                    min(uint(((in.uv.x + in.uv.y) * 0.5f) * float(d)), d - 1u));
    float4 c = t.read(p, 0u);
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1093/1094: Primitive restart triangle strip ----
struct VInPosColW30 {
    float2 pos [[attribute(0)]];
    float3 col [[attribute(1)]];
};
vertex VOut vs_poscol_w30(VInPosColW30 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(in.col, 1.0f);
    return o;
}

// ---- 1100: atomic_fetch_and/or/xor/sub ----
kernel void cs_atomic_bit_sub_w30(device atomic_uint *buf [[buffer(0)]],
                                  uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    atomic_fetch_and_explicit(&buf[0], ~(1u << (gid & 7u)), memory_order_relaxed);
    atomic_fetch_or_explicit (&buf[1],  (1u << (gid & 15u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&buf[2],  (gid * 0x101u + 1u), memory_order_relaxed);
    atomic_fetch_sub_explicit(&buf[3],  (gid + 1u), memory_order_relaxed);
}

// ---- 1101: 16x16 tiled matrix transpose in threadgroup memory ----
kernel void cs_tg_transpose16_w30(device const uint *src [[buffer(0)]],
                                  device uint *dst [[buffer(1)]],
                                  uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup uint tile[16][17];
    if (lid.x < 16u && lid.y < 16u) {
        tile[lid.y][lid.x] = src[lid.y * 16u + lid.x];
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid.x < 16u && lid.y < 16u) {
        dst[lid.y * 16u + lid.x] = tile[lid.x][lid.y];
    }
}

// ---- 1102: 32-element Blelloch exclusive prefix scan with barriers in loops ----
kernel void cs_blelloch_scan32_w30(device const uint *inp [[buffer(0)]],
                                   device uint *out [[buffer(1)]],
                                   uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uint sdata[32];
    if (lid < 32u) sdata[lid] = inp[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint offset = 1u; offset < 32u; offset <<= 1u) {
        uint idx = (lid + 1u) * offset * 2u - 1u;
        if (idx < 32u) sdata[idx] += sdata[idx - offset];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid == 0u) sdata[31] = 0u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint offset = 16u; offset >= 1u; offset >>= 1u) {
        uint idx = (lid + 1u) * offset * 2u - 1u;
        if (idx < 32u) {
            uint t = sdata[idx - offset];
            sdata[idx - offset] = sdata[idx];
            sdata[idx] += t;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid < 32u) out[lid] = sdata[lid];
}

// ---- 1103: simd_all, simd_any, simd_ballot (4-lane threadgroup) ----
kernel void cs_simd_vote_w30(device uint *out [[buffer(0)]],
                             uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    bool b_all_t = simd_all(lid < 4u);
    bool b_all_f = simd_all(lid < 3u);
    bool b_any_t = simd_any(lid == 2u);
    bool b_any_f = simd_any(lid == 9u);
    uint mask = uint(simd_vote::vote_t(simd_ballot((lid & 1u) != 0u)));
    if (lid == 0u) {
        out[0] = (b_all_t ? 1u : 0u) | (b_all_f ? 2u : 0u) | (b_any_t ? 4u : 0u) | (b_any_f ? 8u : 0u);
        out[1] = mask & 0xFu;
    }
}

// ---- 1104: simd_shuffle, simd_shuffle_rotate_down, simd_shuffle_rotate_up (4-lane) ----
kernel void cs_simd_shuf_rot_w30(device uint *out [[buffer(0)]],
                                 uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    uint v = (lid + 1u) * 10u;
    uint s = simd_shuffle(v, 3u - lid);
    uint rd = (lid < 3u) ? simd_shuffle_rotate_down(v, 1u) : 0u;
    uint ru = (lid > 0u) ? simd_shuffle_rotate_up(v, 1u) : 0u;
    out[lid] = (s << 16u) | (rd << 8u) | ru;
}

// ---- 1105: Compute read+write texture2d_array ----
kernel void cs_rw_t2da_w30(texture2d_array<float, access::read>  src [[texture(0)]],
                           texture2d_array<float, access::write> dst [[texture(1)]],
                           uint3 gid [[thread_position_in_grid]]) {
    if (gid.x >= 16u || gid.y >= 16u || gid.z >= 3u) return;
    float4 c = src.read(gid.xy, gid.z);
    dst.write(float4(1.0f - c.r, c.g, saturate(c.b + 0.25f * float(gid.z)), 1.0f), gid.xy, gid.z);
}
fragment float4 fs_sample_t2da_3_w30(VOut in [[stage_in]],
                                     texture2d_array<float> t [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    return float4(saturate(t.sample(s, in.uv, sl).rgb), 1.0f);
}

// ---- 1106: 16-element bitonic sort in threadgroup memory ----
kernel void cs_bitonic16_w30(device const uint *inp [[buffer(0)]],
                             device uint *out [[buffer(1)]],
                             uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uint arr[16];
    if (lid < 16u) arr[lid] = inp[lid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint k = 2u; k <= 16u; k <<= 1u) {
        for (uint j = k >> 1u; j > 0u; j >>= 1u) {
            uint ixj = lid ^ j;
            if (ixj > lid && ixj < 16u) {
                uint a = arr[lid], b = arr[ixj];
                bool asc = ((lid & k) == 0u);
                if ((asc && a > b) || (!asc && a < b)) {
                    arr[lid] = b;
                    arr[ixj] = a;
                }
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
        }
    }
    if (lid < 16u) out[lid] = arr[lid];
}

// ---- 1107: packed_float3 + half4 compute buffer ----
struct PackedInW30 {
    packed_float3 p;
    half4         h;
};
kernel void cs_packed_f3_h4_w30(device const PackedInW30 *inp [[buffer(0)]],
                                device uint *out [[buffer(1)]],
                                uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    float3 p = float3(inp[gid].p);
    float4 h = float4(inp[gid].h);
    float3 cr = cross(p, h.xyz);
    float  dp = dot(p, h.xyz) + h.w;
    out[gid * 2u + 0u] = uint(max(0.0f, (cr.x + cr.y + cr.z + 50.0f) * 10.0f));
    out[gid * 2u + 1u] = uint(max(0.0f, (dp + 50.0f) * 10.0f));
}

// ---- 1108: E2E Compute particle update -> Instanced quad render ----
struct ParticleW30 {
    float2 pos;
    float2 vel;
    float4 col;
};
kernel void cs_update_particles_w30(device ParticleW30 *ps [[buffer(0)]],
                                    uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    ps[gid].pos += ps[gid].vel * 0.25f;
    ps[gid].col.b = saturate(ps[gid].col.b + 0.15f);
}
vertex VOut vs_particles_w30(uint vid [[vertex_id]],
                             uint iid [[instance_id]],
                             device const ParticleW30 *ps [[buffer(0)]]) {
    float2 quad[6] = {
        float2(-0.08f,-0.08f), float2(0.08f,-0.08f), float2(0.08f,0.08f),
        float2(-0.08f,-0.08f), float2(0.08f,0.08f), float2(-0.08f,0.08f)
    };
    VOut o;
    o.pos = float4(ps[iid].pos + quad[vid], 0.0f, 1.0f);
    o.uv  = quad[vid] * 6.0f + 0.5f;
    o.col = ps[iid].col;
    return o;
}

// ============================================================================
// Wave 31 (1109..1148): 40 differential tests (1,160 total)
// ============================================================================

// ---- 1109: 3-level nested structs with arrays passed by value ----
struct InnerW31 { float2 v[2]; };
struct MidW31   { InnerW31 b[2]; float w; };
static float3 eval_nested_w31(MidW31 m, uint i, uint j) {
    float2 p = m.b[i & 1u].v[j & 1u];
    return float3(p.x * m.w, p.y * m.w, (p.x + p.y) * 0.5f);
}
fragment float4 fs_nested_struct_arr_w31(VOut in [[stage_in]]) {
    MidW31 m;
    m.b[0].v[0] = float2(in.uv.x, 0.2f);
    m.b[0].v[1] = float2(0.4f, in.uv.y);
    m.b[1].v[0] = float2(1.0f - in.uv.x, 0.7f);
    m.b[1].v[1] = float2(0.8f, 1.0f - in.uv.y);
    m.w = 0.85f;
    uint i = (in.uv.x >= 0.5f) ? 1u : 0u;
    uint j = (in.uv.y >= 0.5f) ? 1u : 0u;
    return float4(saturate(eval_nested_w31(m, i, j)), 1.0f);
}

// ---- 1110: Dynamic vector lane read & write (OpVectorExtractDynamic / InsertDynamic) ----
fragment float4 fs_vec_dyn_rw_w31(VOut in [[stage_in]]) {
    uint lane = min(uint(in.uv.x * 4.0f), 3u);
    uint lane2 = min(uint(in.uv.y * 4.0f), 3u);
    float4 fv = float4(0.15f, 0.35f, 0.65f, 0.85f);
    fv[lane] = in.uv.y * 0.9f + 0.05f;
    int4 iv = int4(10, 40, 80, 120);
    iv[lane2] = int(in.uv.x * 100.0f) + 20;
    return float4(saturate(fv[lane2]),
                  saturate(float(iv[lane]) / 140.0f),
                  saturate((fv.x + fv.w) * 0.5f), 1.0f);
}

// ---- 1111: char/uchar/short/ushort wraparound arithmetic & sign extension ----
fragment float4 fs_narrow_int_arith_w31(VOut in [[stage_in]]) {
    int xi = int(in.uv.x * 63.0f);
    int yi = int(in.uv.y * 63.0f);
    uchar uc = uchar(xi * 5 + 200) + uchar(yi * 3 + 100);
    char  sc = char(xi * 4 - 120) - char(yi * 3 - 80);
    ushort us = ushort(xi * 1000 + 50000) + ushort(yi * 1000 + 30000);
    short  ss = short(xi * 600 - 20000) >> short(2);
    return float4(saturate(float(uint(uc)) / 255.0f),
                  saturate(float(int(sc) + 128) / 255.0f),
                  saturate(float((uint(us >> 8u) ^ uint(int(ss) + 32768)) & 0xFFu) / 255.0f), 1.0f);
}

// ---- 1112: i64/u64 shifts, bitwise & comparisons across 32-bit boundary ----
fragment float4 fs_i64_shift_cmp_w31(VOut in [[stage_in]]) {
    ulong x = ulong(uint(in.uv.x * 63.0f) + 1u);
    ulong y = ulong(uint(in.uv.y * 63.0f) + 1u);
    ulong a = (x << 30u) | (y * 0x01010101ull);
    ulong b = (y << 31u) ^ (x * 0x10203040ull);
    ulong sh = (a >> 17u) ^ (b << 5u);
    long  sa = long(a) - long(0x8000000000000000ull);
    long  sb = sa >> 20;
    bool  lt = (sa < long(b));
    return float4(saturate(float((sh >> 16u) & 0xFFull) / 255.0f),
                  saturate(float((ulong(sb) >> 12u) & 0xFFull) / 255.0f),
                  lt ? 0.85f : 0.25f, 1.0f);
}

// ---- 1113: sincos, atan2, rsqrt, exp2, log2, powr, fmod, fma ----
fragment float4 fs_math_suite_w31(VOut in [[stage_in]]) {
    float x = in.uv.x * 2.5f + 0.2f;
    float y = in.uv.y * 2.5f + 0.2f;
    float cval = 0.0f;
    float sval = sincos(x, cval);
    float a2 = atan2(y - 1.2f, x - 1.2f);
    float rs = rsqrt(x * x + y * y);
    float el = exp2(log2(x) * 0.5f);
    float pr = powr(in.uv.x * 0.8f + 0.15f, 1.5f);
    float fm = fmod(x + y, 1.3f);
    return float4(saturate(fma(sval, 0.4f, 0.5f)),
                  saturate((a2 / 6.2831853f) + 0.5f),
                  saturate((rs + el * 0.2f + pr * 0.3f + fm * 0.2f) * 0.5f + cval * 0.1f), 1.0f);
}

// ---- 1114: dfdx, dfdy, fwidth on float4 vectors ----
fragment float4 fs_vec4_derivs_w31(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x * in.uv.x, in.uv.y * in.uv.y, in.uv.x * in.uv.y, in.uv.x + in.uv.y);
    float4 dx = abs(dfdx(v)) * 24.0f;
    float4 dy = abs(dfdy(v)) * 24.0f;
    float4 fw = fwidth(v) * 16.0f;
    return float4(saturate(dx.x + dy.y), saturate(fw.z), saturate((dx.w + dy.w) * 0.5f), 1.0f);
}

// ---- 1115: select on float4, half4, int4, uint4 ----
fragment float4 fs_vec_select_w31(VOut in [[stage_in]]) {
    bool4 m = bool4(in.uv.x > 0.3f, in.uv.y > 0.4f, (in.uv.x + in.uv.y) > 0.9f, in.uv.x < in.uv.y + 0.03f);
    float4 fs = select(float4(0.1f, 0.2f, 0.3f, 0.4f), float4(0.9f, 0.8f, 0.7f, 0.6f), m);
    half4  hs = select(half4(0.2h, 0.3h, 0.4h, 0.5h), half4(0.8h, 0.7h, 0.6h, 0.9h), m);
    int4   is = select(int4(-20, -10, 0, 10), int4(30, 40, 50, 60), m);
    uint4  us = select(uint4(10u, 20u, 30u, 40u), uint4(100u, 150u, 200u, 250u), m);
    return float4(saturate((fs.x + float(hs.y)) * 0.5f),
                  saturate(float(is.z + is.w + 40) / 160.0f),
                  saturate(float(us.x + us.w) / 300.0f), 1.0f);
}

// ---- 1116: do-while loop with multiple early returns ----
fragment float4 fs_dowhile_ret_w31(VOut in [[stage_in]]) {
    float x = in.uv.x;
    int i = 0;
    do {
        x = x * 1.35f + 0.08f;
        if (x > 1.25f && i == 1) return float4(0.9f, 0.25f, saturate(in.uv.y), 1.0f);
        if (x > 1.85f && i == 3) return float4(0.25f, 0.9f, saturate(in.uv.y), 1.0f);
        ++i;
    } while (i < 5);
    return float4(saturate(x * 0.2f), saturate(in.uv.y), 0.75f, 1.0f);
}

// ---- 1117: Module-global constant array LUT ----
constant float4 kLutW31[8] = {
    float4(0.95f, 0.15f, 0.15f, 1.0f), float4(0.95f, 0.55f, 0.15f, 1.0f),
    float4(0.90f, 0.90f, 0.20f, 1.0f), float4(0.20f, 0.85f, 0.30f, 1.0f),
    float4(0.15f, 0.80f, 0.85f, 1.0f), float4(0.20f, 0.35f, 0.95f, 1.0f),
    float4(0.65f, 0.25f, 0.95f, 1.0f), float4(0.95f, 0.30f, 0.70f, 1.0f)
};
fragment float4 fs_const_lut_w31(VOut in [[stage_in]]) {
    uint i0 = min(uint(in.uv.x * 8.0f), 7u);
    uint i1 = min(uint(in.uv.y * 8.0f), 7u);
    return float4(saturate((kLutW31[i0].rgb + kLutW31[i1].rgb) * 0.5f), 1.0f);
}

// ---- 1118: Dynamic float4x4 column & element mutation ----
fragment float4 fs_mat4_mutate_w31(VOut in [[stage_in]]) {
    float4x4 m = float4x4(1.0f);
    uint c = min(uint(in.uv.x * 4.0f), 3u);
    uint r = min(uint(in.uv.y * 4.0f), 3u);
    m[c] = float4(0.4f, 0.6f, 0.8f, 1.0f);
    m[r][c] = in.uv.x * 0.7f + 0.2f;
    float4 res = m * float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
    return float4(saturate(res.xyz * 0.5f), 1.0f);
}

// ---- 1119: step, smoothstep, mix, clamp, saturate on float4/float3 ----
fragment float4 fs_vec_interp_ops_w31(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, (in.uv.x + in.uv.y) * 0.5f);
    float4 st = step(float4(0.25f, 0.5f, 0.35f, 0.6f), v);
    float4 sm = smoothstep(float4(0.1f), float4(0.9f), v);
    float4 mx = mix(st, sm, float4(0.6f, 0.4f, 0.7f, 0.5f));
    float3 cl = clamp(mx.xyz * 1.2f - 0.1f, float3(0.05f), float3(0.95f));
    return float4(saturate(cl), 1.0f);
}

// ---- 1120: [[depth(greater)]] and [[depth(less)]] output qualifiers ----
struct FragDepthGtW31 { float4 col [[color(0)]]; float z [[depth(greater)]]; };
struct FragDepthLtW31 { float4 col [[color(0)]]; float z [[depth(less)]]; };
fragment FragDepthGtW31 fs_depth_gt_w31(VOut in [[stage_in]]) {
    FragDepthGtW31 o;
    o.col = float4(0.9f, 0.3f, 0.2f, 1.0f);
    o.z   = 0.3f + in.uv.x * 0.5f;
    return o;
}
fragment FragDepthLtW31 fs_depth_lt_w31(VOut in [[stage_in]]) {
    FragDepthLtW31 o;
    o.col = float4(0.2f, 0.85f, 0.45f, 1.0f);
    o.z   = 0.75f - in.uv.x * 0.5f;
    return o;
}

// ---- 1121: Pixel-coordinate sampler (normalizedCoordinates = NO) ----
fragment float4 fs_sample_pixel_coord_w31(VOut in [[stage_in]],
                                          texture2d<float> t [[texture(0)]],
                                          sampler s [[sampler(0)]]) {
    float2 px = in.uv * float2(float(t.get_width()), float(t.get_height()));
    return float4(saturate(t.sample(s, px).rgb), 1.0f);
}

// ---- 1122: In-shader constexpr sampler (normalized, repeat, linear) ----
fragment float4 fs_constexpr_smp_norm_w31(VOut in [[stage_in]],
                                          texture2d<float> t [[texture(0)]]) {
    constexpr sampler s(coord::normalized, address::repeat, filter::linear);
    return float4(saturate(t.sample(s, in.uv * 2.0f).rgb), 1.0f);
}

// ---- 1123: In-shader constexpr sampler (pixel, clamp_to_edge, nearest) ----
fragment float4 fs_constexpr_smp_pix_w31(VOut in [[stage_in]],
                                         texture2d<float> t [[texture(0)]]) {
    constexpr sampler s(coord::pixel, address::clamp_to_edge, filter::nearest);
    float2 px = in.uv * float2(float(t.get_width()), float(t.get_height()));
    return float4(saturate(t.sample(s, px).rgb), 1.0f);
}

// ---- 1126: RGBA8Unorm reinterpreted as R32Uint ----
fragment float4 fs_read_r32u_view_w31(VOut in [[stage_in]],
                                      texture2d<uint> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint w = t.read(p).r;
    return float4(float((w >> 0u) & 0xFFu) / 255.0f,
                  float((w >> 8u) & 0xFFu) / 255.0f,
                  float((w >> 16u) & 0xFFu) / 255.0f, 1.0f);
}

// ---- 1128: R8Sint & RG8Uint RT write & read ----
fragment int4 fs_write_r8s_w31(VOut in [[stage_in]]) {
    return int4(int(floor(in.uv.x * 200.0f)) - 100, 0, 0, 1);
}
fragment uint4 fs_write_rg8u_w31(VOut in [[stage_in]]) {
    return uint4(uint(floor(in.uv.x * 240.0f)), uint(floor(in.uv.y * 240.0f)), 0u, 1u);
}
fragment float4 fs_read_int8_rts_w31(VOut in [[stage_in]],
                                     texture2d<int>  t0 [[texture(0)]],
                                     texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int4  a = t0.read(p);
    uint4 b = t1.read(p);
    return float4(saturate(float(a.r + 100) / 200.0f),
                  saturate(float(b.r) / 240.0f),
                  saturate(float(b.g) / 240.0f), 1.0f);
}

// ---- 1129: Cubemap render to mip 0 & mip 1, sample both ----
fragment float4 fs_cube_face_grad_w31(VOut in [[stage_in]], constant float4 &tint [[buffer(0)]]) {
    return float4(saturate(tint.rgb * (0.4f + 0.6f * in.uv.x)), 1.0f);
}
fragment float4 fs_sample_cube_lod01_w31(VOut in [[stage_in]],
                                         texturecube<float> c [[texture(0)]],
                                         sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x, p.y, 0.5f));
    float lod = (in.uv.y < 0.5f) ? 0.0f : 1.0f;
    return float4(saturate(c.sample(s, dir, level(lod)).rgb), 1.0f);
}

// ---- 1132: get_width(lod), get_height(lod), get_num_mip_levels ----
fragment float4 fs_tex_mip_dims_w31(VOut in [[stage_in]],
                                    texture2d<float> t [[texture(0)]]) {
    uint mips = t.get_num_mip_levels();
    uint w0 = t.get_width(0u), w1 = t.get_width(1u), h2 = t.get_height(2u), h3 = t.get_height(3u);
    return float4(saturate(float(mips) / 8.0f),
                  saturate(float(w0 + w1) / 32.0f),
                  saturate(float(h2 + h3) / 16.0f), 1.0f);
}

// ---- 1133: UChar4Normalized, Char4Normalized, UShort4Normalized, Short4Normalized ----
struct VInNorm4W31 {
    float2 pos [[attribute(0)]];
    float4 uc4 [[attribute(1)]];
    float4 sc4 [[attribute(2)]];
    float4 us4 [[attribute(3)]];
    float4 ss4 [[attribute(4)]];
};
vertex VOut vs_vfmt_norm4_w31(VInNorm4W31 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate((in.uc4.r + in.us4.r) * 0.5f),
                   saturate((in.sc4.g * 0.5f + 0.5f + in.ss4.g * 0.5f + 0.5f) * 0.5f),
                   saturate((in.uc4.b + in.us4.a) * 0.5f), 1.0f);
    return o;
}

// ---- 1134: Int1010102Normalized & UInt1010102Normalized ----
struct VIn1010102W31 {
    float2 pos [[attribute(0)]];
    float4 u10 [[attribute(1)]];
    float4 s10 [[attribute(2)]];
};
vertex VOut vs_vfmt_1010102_w31(VIn1010102W31 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate((in.u10.r + in.s10.r * 0.5f + 0.5f) * 0.5f),
                   saturate((in.u10.g + in.s10.g * 0.5f + 0.5f) * 0.5f),
                   saturate((in.u10.b + in.s10.b * 0.5f + 0.5f) * 0.5f), 1.0f);
    return o;
}

// ---- 1137: Depth clip mode clamp (z > 1.0 clamped to 1.0) ----
vertex VOut vs_z_overflow_w31(uint vid [[vertex_id]], constant float &zval [[buffer(0)]]) {
    float2 p[3] = { float2(-0.75f, -0.75f), float2(0.75f, -0.75f), float2(0.0f, 0.75f) };
    VOut o;
    o.pos = float4(p[vid], zval, 1.0f);
    o.uv  = p[vid] * 0.5f + 0.5f;
    o.col = float4(0.25f, 0.85f, 0.45f, 1.0f);
    return o;
}

// ---- 1140: atomic_store / atomic_load / atomic_exchange ----
kernel void cs_atomic_sle_w31(device atomic_uint *buf [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    atomic_store_explicit(&buf[gid], gid * 10u + 3u, memory_order_relaxed);
    uint v0 = atomic_load_explicit(&buf[gid], memory_order_relaxed);
    uint old = atomic_exchange_explicit(&buf[gid], v0 + 100u, memory_order_relaxed);
    uint v1 = atomic_load_explicit(&buf[gid], memory_order_relaxed);
    out[gid] = (old << 16u) | (v1 & 0xFFFFu);
}

// ---- 1141: threadgroup float4 reduction ----
kernel void cs_tg_f4_reduce_w31(device const float4 *inp [[buffer(0)]],
                                device uint *out [[buffer(1)]],
                                uint lid [[thread_position_in_threadgroup]]) {
    threadgroup float4 sdata[16];
    sdata[lid] = (lid < 16u) ? inp[lid] : float4(0.0f);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint s = 8u; s > 0u; s >>= 1u) {
        if (lid < s) sdata[lid] += sdata[lid + s];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (lid == 0u) {
        out[0] = uint(sdata[0].x * 10.0f + 0.5f);
        out[1] = uint(sdata[0].y * 10.0f + 0.5f);
        out[2] = uint(sdata[0].z * 10.0f + 0.5f);
        out[3] = uint(sdata[0].w * 10.0f + 0.5f);
    }
}

// ---- 1142: All 2D threadgroup builtins verified together ----
kernel void cs_2d_builtins_w31(device uint *out [[buffer(0)]],
                               uint  tidx [[thread_index_in_threadgroup]],
                               uint2 lid  [[thread_position_in_threadgroup]],
                               uint2 wid  [[threadgroup_position_in_grid]],
                               uint2 nwg  [[threadgroups_per_grid]],
                               uint2 tpg  [[threads_per_threadgroup]]) {
    uint gidx = (wid.y * nwg.x + wid.x) * (tpg.x * tpg.y) + tidx;
    if (gidx < 96u) {
        out[gidx] = (wid.x << 16u) | (wid.y << 12u) | (lid.y << 8u) | (lid.x << 4u) | (tidx & 0xFu);
    }
}

// ---- 1143: Compute function constants specialization ----
constant bool  kUseBiasW31  [[function_constant(310)]];
constant uint  kItersW31    [[function_constant(311)]];
constant float kScaleW31    [[function_constant(312)]];
kernel void cs_func_const_w31(device uint *out [[buffer(0)]],
                              uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    float acc = float(gid + 1u);
    for (uint i = 0u; i < kItersW31; ++i) {
        acc = acc * kScaleW31 + (kUseBiasW31 ? 1.5f : 0.0f);
    }
    out[gid] = uint(acc * 10.0f + 0.5f);
}

// ---- 1144: 3 sequential compute dispatches in one encoder ----
kernel void cs_seq_a_w31(device uint *buf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid < 16u) buf[gid] = gid * 3u + 5u;
}
kernel void cs_seq_b_w31(device uint *buf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid < 16u) buf[gid] = buf[gid] * 2u + 7u;
}
kernel void cs_seq_c_w31(device uint *buf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid < 16u) buf[gid] = buf[gid] ^ (gid * 0x11u);
}

// ---- 1145: Compute write texture3d<float, access::write> + fragment sample ----
kernel void cs_write_tex3d_w31(texture3d<float, access::write> t [[texture(0)]],
                               uint3 gid [[thread_position_in_grid]]) {
    if (gid.x >= 8u || gid.y >= 8u || gid.z >= 8u) return;
    t.write(float4(float(gid.x) / 7.0f, float(gid.y) / 7.0f, float(gid.z) / 7.0f, 1.0f), gid);
}

// ---- 1146: Compute 64-bit ulong multiply, shift & XOR-fold ----
kernel void cs_u64_mul_hash_w31(device uint *out [[buffer(0)]],
                                uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    ulong x = ulong(gid + 1u) * 0x9E3779B97F4A7C15ull;
    x ^= (x >> 30u);
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= (x >> 27u);
    out[gid] = uint(x ^ (x >> 32u));
}

// ---- 1147: Compute half4x4 * half4 SSBO read/write ----
kernel void cs_half_mat_ssbo_w31(device const half4 *inp [[buffer(0)]],
                                 device half4 *out [[buffer(1)]],
                                 uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    half4x4 m = half4x4(
        half4(1.0h, 0.25h, 0.0h, 0.0h),
        half4(0.0h, 1.0h, 0.25h, 0.0h),
        half4(0.0h, 0.0h, 1.0h, 0.25h),
        half4(0.25h, 0.0h, 0.0h, 1.0h)
    );
    out[gid] = m * inp[gid];
}

// ---- 1148: E2E Compute mipmap downsample chain -> Fragment sample all 3 mips ----
kernel void cs_downsample_2x_w31(texture2d<float, access::read>  src [[texture(0)]],
                                 texture2d<float, access::write> dst [[texture(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;
    uint2 p = gid * 2u;
    float4 s = (src.read(p) + src.read(p + uint2(1u, 0u)) +
                src.read(p + uint2(0u, 1u)) + src.read(p + uint2(1u, 1u))) * 0.25f;
    dst.write(s, gid);
}
fragment float4 fs_sample_3mips_w31(VOut in [[stage_in]],
                                    texture2d<float> t [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.33f) ? 0.0f : ((in.uv.x < 0.66f) ? 1.0f : 2.0f);
    return float4(saturate(t.sample(s, in.uv, level(lod)).rgb), 1.0f);
}

// ============================================================================
// Wave 32 (1149..1188): 40 differential tests (1,200 TOTAL MILESTONE!)
// ============================================================================

// ---- 1149: Fragment device pointer arithmetic with dynamic loop stride ----
fragment float4 fs_dev_ptr_stride_w32(VOut in [[stage_in]],
                                      device const float4 *arr [[buffer(0)]]) {
    uint step = 1u + (uint(in.uv.x * 3.0f) & 1u);
    device const float4 *p = arr + (uint(in.uv.y * 4.0f) & 3u);
    float4 acc = float4(0.0f);
    for (uint i = 0u; i < 4u; ++i) {
        acc += *p;
        p += step;
    }
    return float4(saturate(acc.rgb * 0.25f), 1.0f);
}

// ---- 1150: Misaligned/mixed-width constant struct array ----
struct MixedElemW32 {
    half2  h;
    float  f;
    uchar  u;
    short2 s;
    float2 v;
};
fragment float4 fs_mixed_struct_arr_w32(VOut in [[stage_in]],
                                        constant MixedElemW32 *arr [[buffer(0)]]) {
    uint idx = min(uint(in.uv.x * 4.0f), 3u);
    MixedElemW32 e = arr[idx];
    return float4(saturate(float(e.h.x) * 0.5f + e.f * 0.5f),
                  saturate(float(e.u) / 255.0f * 0.5f + float(e.s.x + 100) / 400.0f),
                  saturate(e.v.x * 0.5f + e.v.y * 0.5f), 1.0f);
}

// ---- 1151: 8-way if/else-if chain + nested switch inside branch 4 ----
fragment float4 fs_8branch_switch_w32(VOut in [[stage_in]]) {
    int b = min(int(in.uv.x * 8.0f), 7);
    int sub = min(int(in.uv.y * 3.0f), 2);
    float3 c = float3(0.0f);
    if (b == 0) c = float3(0.9f, 0.1f, 0.1f);
    else if (b == 1) c = float3(0.9f, 0.5f, 0.1f);
    else if (b == 2) c = float3(0.9f, 0.9f, 0.1f);
    else if (b == 3) c = float3(0.2f, 0.85f, 0.2f);
    else if (b == 4) {
        switch (sub) {
            case 0: c = float3(0.1f, 0.8f, 0.9f); break;
            case 1: c = float3(0.2f, 0.4f, 0.95f); break;
            default: c = float3(0.6f, 0.2f, 0.95f); break;
        }
    }
    else if (b == 5) c = float3(0.9f, 0.2f, 0.7f);
    else if (b == 6) c = float3(0.7f, 0.7f, 0.85f);
    else c = float3(0.35f, 0.55f, 0.45f);
    return float4(c, 1.0f);
}

// ---- 1152: bool4 all/any/not/eq + float4 comparisons ----
fragment float4 fs_bool_vec_ops_w32(VOut in [[stage_in]]) {
    float4 a = float4(in.uv.x, in.uv.y, in.uv.x + 0.2f, in.uv.y + 0.1f);
    float4 b = float4(0.31f, 0.41f, 0.61f, 0.71f);
    bool4 lt = (a < b);
    bool4 ge = (a >= float4(0.19f, 0.29f, 0.39f, 0.49f));
    bool4 eq = (lt == ge);
    bool4 ne = (lt != (!ge));
    return float4(all(lt) ? 0.9f : (any(lt) ? 0.5f : 0.1f),
                  all(ge) ? 0.9f : (any(eq) ? 0.6f : 0.2f),
                  any(ne) ? 0.85f : 0.25f, 1.0f);
}

// ---- 1153: float bitcast + round/rint/floor/ceil/trunc ----
fragment float4 fs_float_bits_round_w32(VOut in [[stage_in]]) {
    float x = in.uv.x * 4.3f + 0.13f;
    uint bits = as_type<uint>(x);
    uint exp_f = (bits >> 23u) & 0xFFu;
    float recon = as_type<float>((bits & 0x7FFFFFFFu) | 0x00000000u);
    float r = saturate((floor(x) + ceil(x) + trunc(x) + round(x) + rint(x)) / 30.0f);
    return float4(r, saturate(float(exp_f - 120u) / 16.0f), saturate(recon / 5.0f), 1.0f);
}

// ---- 1154: half & half2 trig, exp, log, pow, sqrt, rsqrt ----
fragment float4 fs_half_trans_w32(VOut in [[stage_in]]) {
    half2 u = half2(in.uv) * half(1.2h) + half(0.25h);
    half  s = sin(u.x) * half(0.4h) + cos(u.y) * half(0.4h) + half(0.5h);
    half2 el = exp(u * half(0.5h)) * half(0.2h) + log(u + half(0.5h)) * half(0.3h);
    half  p = pow(u.x, half(1.5h)) * half(0.3h) + sqrt(u.y) * half(0.3h) + rsqrt(u.x + half(0.5h)) * half(0.2h);
    return float4(saturate(float(s)), saturate(float(el.x + el.y) * 0.5f), saturate(float(p)), 1.0f);
}

// ---- 1155: Signed int & int4 div/mod across all 4 sign combos ----
fragment float4 fs_sdiv_srem_w32(VOut in [[stage_in]]) {
    int a = int(in.uv.x * 63.0f) - 31;
    int b = int(in.uv.y * 13.0f) - 6;
    if (b == 0) b = 3;
    int q = a / b;
    int r = a % b;
    int4 va = int4(a, -a, a + 17, -a - 17);
    int4 vb = int4(b, b, -b, -b);
    int4 vq = va / vb;
    int4 vr = va % vb;
    return float4(saturate(float(q + 32) / 64.0f),
                  saturate(float(r + 8) / 16.0f),
                  saturate(float(vq.x + vq.y + vr.z + vr.w + 32) / 64.0f), 1.0f);
}

// ---- 1156: High-bit unsigned uint div/mod (>= 0x80000000u) ----
fragment float4 fs_udiv_urem_hi_w32(VOut in [[stage_in]]) {
    uint x = uint(in.uv.x * 63.0f) + 1u;
    uint y = uint(in.uv.y * 63.0f) + 1u;
    uint a = 0x80000000u + x * 0x01010101u;
    uint b = 0x00010000u + y * 0x00001234u;
    uint q = a / b;
    uint r = a % b;
    return float4(saturate(float(q & 0xFFu) / 255.0f),
                  saturate(float((q >> 8u) & 0xFFu) / 255.0f),
                  saturate(float((r >> 8u) & 0xFFu) / 255.0f), 1.0f);
}

// ---- 1157: Non-square matrix-matrix multiplications (2x4*4x2, 3x4*4x3) ----
fragment float4 fs_nonsq_matmul_w32(VOut in [[stage_in]]) {
    float x = in.uv.x, y = in.uv.y;
    float2x4 a = float2x4(float4(x, 0.2f, 0.3f, 0.4f), float4(0.1f, y, 0.5f, 0.2f));
    float4x2 b = float4x2(float2(0.5f, 0.2f), float2(0.3f, 0.6f), float2(0.4f, 0.1f), float2(0.2f, 0.7f));
    float2x2 c2 = b * a; // 4x2 * 2x4 -> wait: in MSL col-major, float2x4 has 2 cols x 4 rows!
    float4x4 c4 = a * b; // (2 cols x 4 rows) * (4 cols x 2 rows) -> 4 cols x 4 rows!
    float3x4 p = float3x4(float4(x,0.1f,0.2f,0.3f), float4(0.2f,y,0.3f,0.1f), float4(0.3f,0.2f,0.5f,0.4f));
    float4x3 q = float4x3(float3(0.4f,0.2f,0.1f), float3(0.1f,0.5f,0.2f), float3(0.2f,0.3f,0.6f), float3(0.3f,0.1f,0.4f));
    float3x3 r3 = q * p;
    return float4(saturate(c2[0][0] + c2[1][1]),
                  saturate(c4[0][0] + c4[3][3]),
                  saturate((r3[0][0] + r3[1][1] + r3[2][2]) * 0.5f), 1.0f);
}

// ---- 1158: MSAA 4x [[sample_mask]] output ----
struct FragMaskOutW32 { float4 col [[color(0)]]; uint mask [[sample_mask]]; };
fragment FragMaskOutW32 fs_sample_mask_out_w32(VOut in [[stage_in]]) {
    FragMaskOutW32 o;
    o.col  = float4(0.9f, 0.3f, 0.2f, 1.0f);
    o.mask = (in.uv.x < 0.5f) ? 0x5u : 0xAu;
    return o;
}

// ---- 1159: MSAA 4x [[sample_id]] per-sample shading ----
fragment float4 fs_sample_id_w32(VOut in [[stage_in]], uint sid [[sample_id]]) {
    float3 cols[4] = { float3(1,0,0), float3(0,1,0), float3(0,0,1), float3(1,1,0) };
    return float4(cols[sid & 3u], 1.0f);
}

// ---- 1160: 6 constant buffers (0..5) with non-zero offsets ----
fragment float4 fs_6_cbufs_w32(VOut in [[stage_in]],
                               constant float4 &c0 [[buffer(0)]],
                               constant float4 &c1 [[buffer(1)]],
                               constant float4 &c2 [[buffer(2)]],
                               constant float4 &c3 [[buffer(3)]],
                               constant float4 &c4 [[buffer(4)]],
                               constant float4 &c5 [[buffer(5)]]) {
    float4 s = (c0 + c1 + c2 + c3 + c4 + c5) / 6.0f;
    return float4(saturate(s.rgb * (0.5f + 0.5f * in.uv.x)), 1.0f);
}

// ---- 1161: depth2d.sample_compare with 4 compare functions ----
fragment float4 fs_depth_cmp4_w32(VOut in [[stage_in]],
                                  depth2d<float> dt [[texture(0)]],
                                  sampler s0 [[sampler(0)]],
                                  sampler s1 [[sampler(1)]],
                                  sampler s2 [[sampler(2)]],
                                  sampler s3 [[sampler(3)]]) {
    float c;
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) c = dt.sample_compare(s0, in.uv, 0.513f);
    else if (in.uv.x >= 0.5f && in.uv.y < 0.5f) c = dt.sample_compare(s1, in.uv, 0.513f);
    else if (in.uv.x < 0.5f && in.uv.y >= 0.5f) c = dt.sample_compare(s2, in.uv, 0.513f);
    else c = dt.sample_compare(s3, in.uv, 0.513f);
    return float4(c, 0.3f, 1.0f - c, 1.0f);
}

// ---- 1162: depthcube<float>.sample_compare ----
fragment float4 fs_depthcube_cmp_w32(VOut in [[stage_in]],
                                     depthcube<float> dc [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 dir = normalize(float3(p.x + 0.013f, p.y, 0.45f));
    float c = dc.sample_compare(s, dir, 0.513f);
    return float4(c, saturate(in.uv.x), 1.0f - c, 1.0f);
}

// ---- 1163..1165: Snorm textures (decode [-1,1] -> [0,1]) ----
fragment float4 fs_sample_snorm_w32(VOut in [[stage_in]],
                                    texture2d<float> t [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, in.uv);
    return float4(saturate(c.rgb * 0.5f + 0.5f), 1.0f);
}
fragment float4 fs_sample_snorm_pair_w32(VOut in [[stage_in]],
                                         texture2d<float> t0 [[texture(0)]],
                                         texture2d<float> t1 [[texture(1)]],
                                         sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    return float4(saturate(a.r * 0.5f + 0.5f),
                  saturate(b.r * 0.5f + 0.5f),
                  saturate(b.g * 0.5f + 0.5f), 1.0f);
}

// ---- 1166 & 1167: R32Sint/RG32Sint & R32Uint/RG32Uint RT write & read ----
fragment int4 fs_write_r32s_w32(VOut in [[stage_in]]) {
    return int4(int(floor(in.uv.x * 2000.0f)) - 1000, 0, 0, 1);
}
fragment int4 fs_write_rg32s_w32(VOut in [[stage_in]]) {
    return int4(int(floor(in.uv.x * 2000.0f)) - 1000, int(floor(in.uv.y * 2000.0f)) - 1000, 0, 1);
}
fragment float4 fs_read_s32_rts_w32(VOut in [[stage_in]],
                                    texture2d<int> t0 [[texture(0)]],
                                    texture2d<int> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int4 a = t0.read(p), b = t1.read(p);
    return float4(saturate(float(a.r + 1000) / 2000.0f),
                  saturate(float(b.r + 1000) / 2000.0f),
                  saturate(float(b.g + 1000) / 2000.0f), 1.0f);
}
fragment uint4 fs_write_r32u_w32(VOut in [[stage_in]]) {
    return uint4(uint(floor(in.uv.x * 50000.0f)), 0u, 0u, 1u);
}
fragment uint4 fs_write_rg32u_w32(VOut in [[stage_in]]) {
    return uint4(uint(floor(in.uv.x * 50000.0f)), uint(floor(in.uv.y * 50000.0f)), 0u, 1u);
}
fragment float4 fs_read_u32_rts_w32(VOut in [[stage_in]],
                                    texture2d<uint> t0 [[texture(0)]],
                                    texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 a = t0.read(p), b = t1.read(p);
    return float4(saturate(float(a.r) / 50000.0f),
                  saturate(float(b.r) / 50000.0f),
                  saturate(float(b.g) / 50000.0f), 1.0f);
}

// ---- 1169: Sample 4 mip levels generated by generateMipmapsForTexture ----
fragment float4 fs_sample_4mips_w32(VOut in [[stage_in]],
                                    texture2d<float> t [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    float lod = floor(min(in.uv.x * 4.0f, 3.0f));
    return float4(saturate(t.sample(s, in.uv, level(lod)).rgb), 1.0f);
}

// ---- 1170: Sample mip 1 of 2D array ----
fragment float4 fs_sample_t2da_mip1_w32(VOut in [[stage_in]],
                                        texture2d_array<float> t [[texture(0)]],
                                        sampler s [[sampler(0)]]) {
    uint sl = (in.uv.x < 0.5f) ? 0u : 1u;
    return float4(saturate(t.sample(s, in.uv, sl, level(1.0f)).rgb), 1.0f);
}

// ---- 1171: Sample with negative & positive int2 offsets ----
fragment float4 fs_sample_offsets_w32(VOut in [[stage_in]],
                                      texture2d<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float4 a = t.sample(s, in.uv, int2(-2, 3));
    float4 b = t.sample(s, in.uv, int2(3, -2));
    return float4(saturate((a.rgb + b.rgb) * 0.5f), 1.0f);
}

// ---- 1172: 3D RGBA16Float texture sample ----
fragment float4 fs_sample_3d_f16_w32(VOut in [[stage_in]],
                                     texture3d<float> t [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, float3(in.uv.x, in.uv.y, (in.uv.x + in.uv.y) * 0.5f), level(0.0f));
    return float4(saturate(c.rgb * 0.5f + 0.5f), 1.0f);
}

// ---- 1175: Half2 + Half4 + Float3 interleaved vertex format ----
struct VInHalfF3W32 {
    float3 pos [[attribute(0)]];
    half2  h2  [[attribute(1)]];
    half4  h4  [[attribute(2)]];
};
vertex VOut vs_vfmt_hf3_w32(VInHalfF3W32 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos.xy, 0.0f, 1.0f);
    o.uv  = float2(in.h2);
    o.col = float4(saturate(float(in.h4.r) + float(in.h2.x) * 0.2f),
                   saturate(float(in.h4.g) + float(in.h2.y) * 0.2f),
                   saturate(float(in.h4.b)), 1.0f);
    return o;
}

// ---- 1176: Int2, Int3, UInt2, UInt3 vertex attributes ----
struct VInInt23W32 {
    float2 pos [[attribute(0)]];
    int2   i2  [[attribute(1)]];
    int3   i3  [[attribute(2)]];
    uint2  u2  [[attribute(3)]];
    uint3  u3  [[attribute(4)]];
};
vertex VOut vs_vfmt_int23_w32(VInInt23W32 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate(float(in.i2.x + in.i3.x + 200) / 400.0f),
                   saturate(float(in.u2.y + in.u3.y) / 400.0f),
                   saturate(float(in.i3.z + int(in.u3.z) + 100) / 400.0f), 1.0f);
    return o;
}

// ---- 1178: Reverse-Z triangle with constant depth & color ----
vertex VOut vs_tri_z_w32(uint vid [[vertex_id]], constant float4 &p [[buffer(0)]], constant float4 &col [[buffer(1)]]) {
    float2 v[3] = { float2(p.x, p.y), float2(p.z, p.y), float2((p.x + p.z) * 0.5f, p.y + 0.9f) };
    VOut o;
    o.pos = float4(v[vid], p.w, 1.0f);
    o.uv  = v[vid] * 0.5f + 0.5f;
    o.col = col;
    return o;
}

// ---- 1180: Compute 3-way device pointer select (load + store) ----
kernel void cs_ptr_sel3_w32(device uint *b0 [[buffer(0)]],
                            device uint *b1 [[buffer(1)]],
                            device uint *b2 [[buffer(2)]],
                            device uint *out [[buffer(3)]],
                            uint gid [[thread_position_in_grid]]) {
    if (gid >= 12u) return;
    uint m = gid % 3u;
    device uint *p = (m == 0u) ? b0 : ((m == 1u) ? b1 : b2);
    uint v = p[gid] + (gid + 1u) * 10u;
    p[gid] = v;
    out[gid] = v;
}

// ---- 1181: threadgroup struct with uint + half2 ----
struct TgItemW32 { uint tag; half2 val; };
kernel void cs_tg_struct_half_w32(device uint *out [[buffer(0)]],
                                  uint lid [[thread_position_in_threadgroup]]) {
    threadgroup TgItemW32 tg[16];
    if (lid < 16u) {
        tg[lid].tag = lid * 7u + 3u;
        tg[lid].val = half2(half(float(lid) * 0.5f), half(float(15u - lid) * 0.25f));
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        TgItemW32 other = tg[15u - lid];
        out[lid] = other.tag * 100u + uint(float(other.val.x + other.val.y) * 10.0f);
    }
}

// ---- 1182: Non-uniform 2D dispatchThreads (17 x 13) ----
kernel void cs_nonuniform_2d_w32(device atomic_uint *cnt [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
    if (gid.y == 12u && gid.x < 17u) {
        out[gid.x] = gid.x * 100u + gid.y;
    }
}

// ---- 1183: Compute sampling texture2d with sampler + writing storage texture ----
kernel void cs_sample_and_write_w32(texture2d<float, access::sample> src [[texture(0)]],
                                    sampler s [[sampler(0)]],
                                    texture2d<float, access::write>  dst [[texture(1)]],
                                    uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float2 uv = (float2(gid) + 0.5f) / 32.0f;
    float4 c = src.sample(s, uv, level(0.0f));
    dst.write(float4(c.b, c.r, c.g, 1.0f), gid);
}

// ---- 1184: Compute quad_sum, quad_broadcast, quad_shuffle_xor, quad_shuffle_down ----
kernel void cs_quad_ops_w32(device uint *out [[buffer(0)]],
                            uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 8u) return;
    uint v = (lid + 1u) * 5u;
    uint qs = quad_sum(v);
    uint qb = quad_broadcast(v, 2u);
    uint qx = quad_shuffle_xor(v, 1u);
    uint qd = ((lid & 3u) < 3u) ? quad_shuffle_down(v, 1u) : 0u;
    out[lid] = (qs << 20u) | (qb << 12u) | (qx << 6u) | (qd & 0x3Fu);
}

// ---- 1185: Compute sequential uchar + short subword RMW ----
kernel void cs_subword_rmw_w32(device uchar *b8 [[buffer(0)]],
                               device short *b16 [[buffer(1)]],
                               uint gid [[thread_position_in_grid]]) {
    if (gid == 0u) {
        for (uint i = 0u; i < 16u; ++i) b8[i] = uchar(i * 13u + 5u);
        for (uint i = 0u; i < 8u; ++i)  b16[i] = short(int(i) * 300 - 1000);
    }
}

// ---- 1186: Compute signed i64 div/rem with negative operands ----
kernel void cs_i64_sdiv_srem_w32(device uint *out [[buffer(0)]],
                                 uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    long a = (long(gid) - 8) * 100000000000ll + 123456789ll;
    long b = (gid & 1u) ? -9876543ll : 9876543ll;
    long q = a / b;
    long r = a % b;
    out[gid * 2u + 0u] = uint(q & 0xFFFFFFFFll);
    out[gid * 2u + 1u] = uint(r & 0xFFFFFFFFll);
}

// ---- 1187: Compute 4 buffers with non-zero byte offsets ----
kernel void cs_4buf_offsets_w32(device const uint *b0 [[buffer(0)]],
                                device const uint *b1 [[buffer(1)]],
                                device const uint *b2 [[buffer(2)]],
                                device uint       *b3 [[buffer(3)]],
                                uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    b3[gid] = b0[gid] + b1[gid] * 10u + b2[gid] * 100u;
}

// ---- 1188: E2E 1,200th test: HDR Render -> Compute 3x3 Blur -> Fragment Tonemap ----
fragment float4 fs_hdr_scene_w32(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float d = length(p);
    float glow = 3.5f / (d * d * 8.0f + 0.25f);
    return float4(glow * 0.9f, glow * 0.45f + in.uv.y * 0.8f, glow * 0.2f + in.uv.x * 0.9f, 1.0f);
}
kernel void cs_blur3x3_hdr_w32(texture2d<float, access::read>  src [[texture(0)]],
                               texture2d<float, access::write> dst [[texture(1)]],
                               uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    float4 acc = float4(0.0f);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            uint2 p = uint2(clamp(int(gid.x) + dx, 0, 63), clamp(int(gid.y) + dy, 0, 63));
            acc += src.read(p);
        }
    }
    dst.write(acc / 9.0f, gid);
}
fragment float4 fs_tonemap_w32(VOut in [[stage_in]],
                               texture2d<float> hdr [[texture(0)]],
                               sampler s [[sampler(0)]]) {
    float3 c = hdr.sample(s, in.uv).rgb;
    float3 tm = c / (c + float3(1.0f));
    float3 gam = pow(max(tm, float3(0.0f)), float3(1.0f / 2.2f));
    return float4(saturate(gam), 1.0f);
}

// ============================================================================
// Wave 33 (1189..1228): 40 differential tests (1,240 total)
// ============================================================================

// ---- 1189: packed_float2, packed_float4, packed_half2 device buffers ----
fragment float4 fs_packed_vecs_w33(VOut in [[stage_in]],
                                   device const packed_float2 *p2 [[buffer(0)]],
                                   device const packed_float4 *p4 [[buffer(1)]],
                                   device const packed_half2  *h2 [[buffer(2)]]) {
    uint i = min(uint(in.uv.x * 8.0f), 7u);
    float2 a = float2(p2[i]);
    float4 b = float4(p4[i]);
    float2 c = float2(half2(h2[i]));
    return float4(saturate((a.x + b.x + c.x) * 0.33f),
                  saturate((a.y + b.y + c.y) * 0.33f),
                  saturate((b.z + b.w) * 0.5f), 1.0f);
}

// ---- 1190: Constant buffer struct containing float3x3 + float2x2 + float4 ----
struct MatCBW33 {
    float3x3 m3;
    float2x2 m2;
    float4   bias;
};
fragment float4 fs_mat_in_cbuf_w33(VOut in [[stage_in]],
                                   constant MatCBW33 &cb [[buffer(0)]]) {
    float3 r3 = cb.m3 * float3(in.uv.x, in.uv.y, 0.5f);
    float2 r2 = cb.m2 * in.uv;
    return float4(saturate(r3.x + cb.bias.x),
                  saturate(r3.y + r2.x * 0.3f),
                  saturate(r3.z + r2.y * 0.3f + cb.bias.z), 1.0f);
}

// ---- 1191: 2-level nested switch with fallthrough ----
fragment float4 fs_nested_switch_w33(VOut in [[stage_in]]) {
    int a = min(int(in.uv.x * 4.0f), 3);
    int b = min(int(in.uv.y * 3.0f), 2);
    float3 c = float3(0.1f);
    switch (a) {
        case 0:
            switch (b) {
                case 0: c.x += 0.35f; [[fallthrough]];
                case 1: c.y += 0.45f; break;
                default: c.z += 0.75f; break;
            }
            break;
        case 1:
            c = float3(0.8f, 0.25f, float(b) * 0.35f);
            break;
        case 2:
            switch (b) {
                case 0: c = float3(0.2f, 0.85f, 0.3f); break;
                default: c = float3(0.2f, 0.5f, 0.9f); break;
            }
            break;
        default:
            c = float3(0.85f, 0.75f, 0.2f);
            break;
    }
    return float4(saturate(c), 1.0f);
}

// ---- 1192: fma(float4/half4), length, distance, faceforward, reflect, refract ----
fragment float4 fs_geom_fma_w33(VOut in [[stage_in]]) {
    float4 a = float4(in.uv.x, in.uv.y, 0.3f, 0.5f);
    float4 b = float4(0.6f, 0.4f, 0.8f, 0.2f);
    float4 fm = fma(a, b, float4(0.1f, 0.2f, 0.15f, 0.05f));
    half4  hm = fma(half4(a), half4(b), half4(0.1h));
    float3 n = normalize(float3(in.uv.x - 0.5f, in.uv.y - 0.5f, 0.8f));
    float3 i = normalize(float3(0.2f, -0.3f, -0.9f));
    float3 ff = faceforward(n, i, n);
    float3 rf = reflect(i, ff);
    float3 rr = refract(i, ff, 0.75f);
    float d = distance(in.uv, float2(0.5f, 0.5f));
    return float4(saturate(fm.x + float(hm.y) * 0.5f),
                  saturate(length(rf.xy) * 0.5f + d * 0.5f),
                  saturate(rr.z * 0.5f + 0.5f), 1.0f);
}

// ---- 1193: mul24 & mad24 (signed & unsigned) ----
fragment float4 fs_mul24_mad24_w33(VOut in [[stage_in]]) {
    int  sx = int(in.uv.x * 63.0f) - 31;
    int  sy = int(in.uv.y * 63.0f) - 31;
    uint ux = uint(in.uv.x * 63.0f) + 10u;
    uint uy = uint(in.uv.y * 63.0f) + 20u;
    int  sm = mul24(sx, sy);
    int  sa = mad24(sx, 17, sy * 3);
    uint um = mul24(ux, uy);
    uint ua = mad24(ux, 19u, uy);
    return float4(saturate(float(sm + 1000) / 2000.0f),
                  saturate(float(sa + 700) / 1400.0f),
                  saturate(float((um ^ ua) & 0xFFu) / 255.0f), 1.0f);
}

// ---- 1194: clamp/min/max/abs on short4, ushort4, char4, uchar4 ----
fragment float4 fs_narrow_vec_clamp_w33(VOut in [[stage_in]]) {
    int x = int(in.uv.x * 63.0f) - 32;
    int y = int(in.uv.y * 63.0f) - 32;
    short4  s4 = clamp(short4(x*3, y*3, x-y, -x-y), short4(-50), short4(50));
    ushort4 u4 = min(ushort4(uint(x+40)*5u, uint(y+40)*5u, 120u, 200u), ushort4(180u));
    char4   c4 = abs(char4(x, y, x-y, y-x));
    uchar4  b4 = max(uchar4(uint(x+40)*3u, uint(y+40)*3u, 50u, 90u), uchar4(80u));
    return float4(saturate(float(int(s4.x) + int(s4.y) + 100) / 200.0f),
                  saturate(float(uint(u4.x) + uint(b4.y)) / 400.0f),
                  saturate(float(int(c4.z) + int(c4.w)) / 128.0f), 1.0f);
}

// ---- 1195: half4 comparisons (<,<=,>,>=,==,!=) -> bool4 + select/all/any ----
fragment float4 fs_half4_cmp_w33(VOut in [[stage_in]]) {
    half4 a = half4(half(in.uv.x), half(in.uv.y), half(in.uv.x + 0.15f), half(in.uv.y + 0.25f));
    half4 b = half4(0.31h, 0.43h, 0.57h, 0.71h);
    bool4 lt = (a < b);
    bool4 ge = (a >= half4(0.17h, 0.23h, 0.37h, 0.47h));
    bool4 ne = (a != b);
    half4 s  = select(half4(0.2h), half4(0.85h), lt && ge);
    return float4(saturate(float(s.x + s.y) * 0.5f),
                  all(ne) ? 0.85f : 0.25f,
                  any(lt) ? float(s.z) : 0.15f, 1.0f);
}

// ---- 1196: while loop with dynamic exit & float4 + int2 PHI nodes ----
fragment float4 fs_while_phi_w33(VOut in [[stage_in]]) {
    float4 acc = float4(in.uv.x * 0.2f, in.uv.y * 0.2f, 0.1f, 1.0f);
    int2 cnt = int2(0, 1);
    while (acc.x + acc.y < 1.35f && cnt.x < 7) {
        acc.x += 0.17f;
        acc.y += 0.13f;
        acc.z += 0.09f * float(cnt.y & 1);
        cnt = int2(cnt.x + 1, cnt.y + cnt.x);
    }
    return float4(saturate(acc.x * 0.7f), saturate(acc.y * 0.7f), saturate(float(cnt.y) / 25.0f + acc.z * 0.3f), 1.0f);
}

// ---- 1197: Local thread array of structs with dynamic read/write ----
struct LocItemW33 { float2 a; uint b; };
fragment float4 fs_local_struct_arr_w33(VOut in [[stage_in]]) {
    LocItemW33 arr[4];
    for (uint i = 0u; i < 4u; ++i) {
        arr[i].a = float2(in.uv.x * 0.2f * float(i + 1u), in.uv.y * 0.2f * float(4u - i));
        arr[i].b = i * 3u + 1u;
    }
    uint idx = min(uint(in.uv.x * 4.0f), 3u);
    arr[idx].a.x = saturate(arr[idx].a.x + 0.35f);
    arr[idx].b += 5u;
    uint ridx = min(uint(in.uv.y * 4.0f), 3u);
    return float4(saturate(arr[ridx].a.x), saturate(arr[ridx].a.y), saturate(float(arr[ridx].b) / 16.0f), 1.0f);
}

// ---- 1198: Pass 2 reading 2 MRT outputs at uint2(in.pos.xy) ----
fragment float4 fs_mrt_read_pos_w33(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]]) {
    uint2 p = uint2(in.pos.xy);
    float4 a = t0.read(p);
    float4 b = t1.read(p);
    return float4(saturate((a.rgb + b.rgb) * 0.5f), 1.0f);
}

// ---- 1199: as_type<uint4>(float4) -> XOR -> as_type<int4> -> as_type<float4> ----
fragment float4 fs_astype_v4_w33(VOut in [[stage_in]]) {
    float4 f = float4(in.uv.x + 1.0f, in.uv.y + 1.0f, 1.5f, 2.0f);
    uint4 u = as_type<uint4>(f);
    int4  s = as_type<int4>(u ^ uint4(0x00080000u, 0x00100000u, 0x00040000u, 0u));
    float4 g = as_type<float4>(s);
    return float4(saturate(g.x - 1.0f), saturate(g.y - 1.0f), saturate(g.z - 1.0f), 1.0f);
}

// ---- 1200: dfdx/dfdy on non-linear sin/cos ----
fragment float4 fs_trig_derivs_w33(VOut in [[stage_in]]) {
    float s = sin(in.uv.x * 6.0f) * cos(in.uv.y * 6.0f);
    float dx = dfdx(s) * 10.0f;
    float dy = dfdy(s) * 10.0f;
    return float4(saturate(dx * 0.5f + 0.5f), saturate(dy * 0.5f + 0.5f), saturate(s * 0.5f + 0.5f), 1.0f);
}

// ---- 1201: 3 border colors (TransparentBlack, OpaqueBlack, OpaqueWhite) ----
fragment float4 fs_border_colors_w33(VOut in [[stage_in]],
                                     texture2d<float> t [[texture(0)]],
                                     sampler s0 [[sampler(0)]],
                                     sampler s1 [[sampler(1)]],
                                     sampler s2 [[sampler(2)]]) {
    float2 uv = in.uv * 2.0f - 0.5f;
    float4 c = (in.uv.x < 0.33f) ? t.sample(s0, uv)
             : ((in.uv.x < 0.66f) ? t.sample(s1, uv) : t.sample(s2, uv));
    return float4(saturate(c.rgb * 0.7f + float3(c.a * 0.3f)), 1.0f);
}

// ---- 1202: Linear PCF depth2d.sample_compare (LessEqual vs GreaterEqual) ----
fragment float4 fs_pcf_depth_w33(VOut in [[stage_in]],
                                 depth2d<float> dt [[texture(0)]],
                                 sampler s0 [[sampler(0)]],
                                 sampler s1 [[sampler(1)]]) {
    float c = (in.uv.y < 0.5f) ? dt.sample_compare(s0, in.uv, 0.513f)
                               : dt.sample_compare(s1, in.uv, 0.513f);
    return float4(saturate(c), 0.35f, saturate(1.0f - c), 1.0f);
}

// ---- 1206: R16Uint & RG16Sint RT write & read ----
fragment uint4 fs_write_r16u_w33(VOut in [[stage_in]]) {
    return uint4(uint(floor(in.uv.x * 1000.0f)), 0u, 0u, 1u);
}
fragment int4 fs_write_rg16s_w33(VOut in [[stage_in]]) {
    return int4(int(floor(in.uv.x * 200.0f)) - 100, int(floor(in.uv.y * 200.0f)) - 100, 0, 1);
}
fragment float4 fs_read_u16_s16_w33(VOut in [[stage_in]],
                                    texture2d<uint> t0 [[texture(0)]],
                                    texture2d<int>  t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 a = t0.read(p);
    int4  b = t1.read(p);
    return float4(saturate(float(a.r) / 1000.0f),
                  saturate(float(b.r + 100) / 200.0f),
                  saturate(float(b.g + 100) / 200.0f), 1.0f);
}

// ---- 1207: RGBA32Sint RT write & read ----
fragment int4 fs_write_rgba32s_w33(VOut in [[stage_in]]) {
    return int4(int(floor(in.uv.x * 2000.0f)) - 1000,
                int(floor(in.uv.y * 2000.0f)) - 1000,
                int(floor((1.0f - in.uv.x) * 1000.0f)) - 500, 1);
}
fragment float4 fs_read_rgba32s_w33(VOut in [[stage_in]],
                                    texture2d<int> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int4 v = t.read(p);
    return float4(saturate(float(v.r + 1000) / 2000.0f),
                  saturate(float(v.g + 1000) / 2000.0f),
                  saturate(float(v.b + 500) / 1000.0f), 1.0f);
}

// ---- 1204/1210: Cubemap 6-face grid sampling (strictly inside each face to avoid 3-face corner seam variance) ----
fragment float4 fs_cube_reflect_w33(VOut in [[stage_in]],
                                    texturecube<float> env [[texture(0)]],
                                    sampler s [[sampler(0)]]) {
    uint col = min(uint(in.uv.x * 3.0f), 2u);
    uint row = min(uint(in.uv.y * 2.0f), 1u);
    uint face = row * 3u + col;
    float u = (fract(in.uv.x * 3.0f) * 2.0f - 1.0f) * 0.8f;
    float v = (fract(in.uv.y * 2.0f) * 2.0f - 1.0f) * 0.8f;
    float3 d;
    if      (face == 0u) d = float3( 1.0f, -v, -u);
    else if (face == 1u) d = float3(-1.0f, -v,  u);
    else if (face == 2u) d = float3(    u,  1.0f,  v);
    else if (face == 3u) d = float3(    u, -1.0f, -v);
    else if (face == 4u) d = float3(    u, -v,  1.0f);
    else                 d = float3(   -u, -v, -1.0f);
    return float4(saturate(env.sample(s, d).rgb), 1.0f);
}

// ---- 1209: Cubemap viewed as 6-slice texture2d_array ----
fragment float4 fs_sample_6slices_w33(VOut in [[stage_in]],
                                      texture2d_array<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 6.0f), 5u);
    return float4(saturate(t.sample(s, in.uv, sl).rgb), 1.0f);
}

// ---- 1211: 3D RGBA8Uint upload & read ----
fragment float4 fs_read_3d_u8_w33(VOut in [[stage_in]],
                                  texture3d<uint> t [[texture(0)]]) {
    uint3 p = uint3(min(uint(in.uv.x * 8.0f), 7u),
                    min(uint(in.uv.y * 8.0f), 7u),
                    min(uint(((in.uv.x + in.uv.y) * 0.5f) * 8.0f), 7u));
    uint4 v = t.read(p, 0u);
    return float4(float3(v.rgb) / 255.0f, 1.0f);
}

// ---- 1213: UChar2Normalized, Char2Normalized, UShort2Normalized, Short2Normalized ----
struct VInNorm2W33 {
    float2 pos [[attribute(0)]];
    float2 uc2 [[attribute(1)]];
    float2 sc2 [[attribute(2)]];
    float2 us2 [[attribute(3)]];
    float2 ss2 [[attribute(4)]];
};
vertex VOut vs_vfmt_norm2_w33(VInNorm2W33 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate((in.uc2.x + in.us2.x) * 0.5f),
                   saturate((in.sc2.y * 0.5f + 0.5f + in.ss2.y * 0.5f + 0.5f) * 0.5f),
                   saturate((in.uc2.y + in.us2.y) * 0.5f), 1.0f);
    return o;
}

// ---- 1214: Scalar Int, UInt, Float, Half2 vertex attributes ----
struct VInScalarW33 {
    float2 pos [[attribute(0)]];
    int    si  [[attribute(1)]];
    uint   ui  [[attribute(2)]];
    float  sf  [[attribute(3)]];
};
vertex VOut vs_vfmt_scalar_w33(VInScalarW33 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate(float(in.si + 100) / 200.0f),
                   saturate(float(in.ui) / 200.0f),
                   saturate(in.sf), 1.0f);
    return o;
}

// ---- 1215: MTLVertexStepFunctionConstant (stepRate = 0) ----
struct VInStepConstW33 {
    float2 pos [[attribute(0)]];
    float3 ccol [[attribute(1)]];
};
vertex VOut vs_step_const_w33(VInStepConstW33 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(in.ccol, 1.0f);
    return o;
}

// ---- 1220: atomic_compare_exchange_weak on signed atomic_int ----
kernel void cs_atomic_cas_int_w33(device atomic_int *buf [[buffer(0)]],
                                  device uint *out [[buffer(1)]],
                                  uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    int delta = int(gid) - 5; // sum_{0..15} (gid - 5) = 120 - 80 = +40
    int expected = atomic_load_explicit(&buf[0], memory_order_relaxed);
    for (int it = 0; it < 64; ++it) {
        int desired = expected + delta;
        if (atomic_compare_exchange_weak_explicit(&buf[0], &expected, desired,
                                                  memory_order_relaxed, memory_order_relaxed)) {
            break;
        }
    }
    threadgroup_barrier(mem_flags::mem_device);
    if (gid == 0u) out[0] = uint(atomic_load_explicit(&buf[0], memory_order_relaxed) + 1000);
}

// ---- 1221: threadgroup 2D array of float2 + barrier ----
kernel void cs_tg_2d_f2_w33(device uint *out [[buffer(0)]],
                            uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float2 grid[4][4];
    if (lid.x < 4u && lid.y < 4u) {
        grid[lid.y][lid.x] = float2(float(lid.x + 1u) * 2.0f, float(lid.y + 1u) * 3.0f);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid.x < 4u && lid.y < 4u) {
        float2 a = grid[lid.y][lid.x];
        float2 b = grid[(lid.y + 1u) & 3u][(lid.x + 1u) & 3u];
        out[lid.y * 4u + lid.x] = uint((a.x + b.x) * 10.0f) * 100u + uint((a.y + b.y) * 10.0f);
    }
}

// ---- 1222: Compute 3-way device float4* pointer select (vec4 load + vec4 store) ----
kernel void cs_ptr_sel3_v4_w33(device float4 *b0 [[buffer(0)]],
                               device float4 *b1 [[buffer(1)]],
                               device float4 *b2 [[buffer(2)]],
                               device uint   *out [[buffer(3)]],
                               uint gid [[thread_position_in_grid]]) {
    if (gid >= 9u) return;
    uint m = gid % 3u;
    device float4 *p = (m == 0u) ? b0 : ((m == 1u) ? b1 : b2);
    float4 v = p[gid] + float4(1.0f, 2.0f, 3.0f, 4.0f);
    p[gid] = v;
    out[gid] = uint(v.x + v.y * 10.0f + v.z * 100.0f + v.w * 1000.0f);
}

// ---- 1223: Non-uniform 1D dispatchThreads (37) ----
kernel void cs_nonuniform_1d_w33(device atomic_uint *cnt [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint gid [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
    if (gid < 37u) out[gid] = gid * 5u + 1u;
}

// ---- 1224: Compute write R32Float & RG16Float storage textures ----
kernel void cs_write_r32f_rg16f_w33(texture2d<float, access::write> t0 [[texture(0)]],
                                    texture2d<float, access::write> t1 [[texture(1)]],
                                    uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float u = float(gid.x) / 31.0f, v = float(gid.y) / 31.0f;
    t0.write(float4(u * 0.9f + 0.05f, 0.0f, 0.0f, 1.0f), gid);
    t1.write(float4(v * 0.9f + 0.05f, (u + v) * 0.45f, 0.0f, 1.0f), gid);
}

// ---- 1225: Compute write RGBA32Sint storage texture + fragment read ----
kernel void cs_write_rgba32s_w33(texture2d<int, access::write> t [[texture(0)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    t.write(int4(int(gid.x) * 60 - 900, int(gid.y) * 60 - 900, int(gid.x ^ gid.y) * 30 - 450, 1), gid);
}

// ---- 1226: Compute 64-bit ulong SSBO load + arith + store ----
kernel void cs_u64_ssbo_rw_w33(device const ulong *src [[buffer(0)]],
                               device ulong       *dst [[buffer(1)]],
                               uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    ulong v = src[gid];
    dst[gid] = (v + 0x0000000100000007ull) ^ (v >> 13u);
}

// ---- 1227: threadgroup half4 array read/write ----
kernel void cs_tg_half4_w33(device uint *out [[buffer(0)]],
                            uint lid [[thread_position_in_threadgroup]]) {
    threadgroup half4 tg[16];
    if (lid < 16u) {
        tg[lid] = half4(half(float(lid) * 0.5f), half(float(15u - lid) * 0.25f), half(1.0h), half(2.0h));
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) {
        half4 v = tg[15u - lid];
        out[lid] = uint(float(v.x + v.y + v.z + v.w) * 100.0f + 0.5f);
    }
}

// ---- 1228: E2E Shadow Map with LINEAR PCF + Blinn-Phong ----
fragment float4 fs_shadow_pcf_e2e_w33(VOut in [[stage_in]],
                                      depth2d<float> smap [[texture(0)]],
                                      sampler ssmp [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 n = normalize(float3(p.x * 0.4f, p.y * 0.4f, 1.0f));
    float3 l = normalize(float3(0.5f, 0.6f, 0.8f));
    float3 h = normalize(l + float3(0.0f, 0.0f, 1.0f));
    float shadow = smap.sample_compare(ssmp, in.uv, 0.513f);
    float diff = max(dot(n, l), 0.0f);
    float spec = pow(max(dot(n, h), 0.0f), 16.0f);
    float3 col = float3(0.25f, 0.55f, 0.85f) * (0.2f + 0.8f * diff * shadow) + float3(0.4f) * spec * shadow;
    return float4(saturate(col), 1.0f);
}


// ============================================================================
// Wave 34 (1229..1268): 40 differential tests (1,280 total)
// ============================================================================

// ---- 1229: Signed narrow int vectors (char4, short4) min/max/abs/clamp ----
fragment float4 fs_narrow_signed_vec_w34(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 200.0f) - 100;
    int iy = int(in.uv.y * 200.0f) - 100;
    char4  c0 = char4(char(ix), char(iy), char(ix - iy), char(-ix));
    char4  c1 = char4(char(-30), char(25), char(-50), char(40));
    char4  cmin = min(c0, c1);
    char4  cmax = max(c0, c1);
    char4  cabs = abs(c0);
    short4 s0 = short4(short(ix * 100), short(iy * 100), short((ix - iy) * 80), short(-iy * 90));
    short4 scl = clamp(s0, short4(short(-4000)), short4(short(4000)));
    float r = saturate((float(cmin.x) + float(cmax.y) + 128.0f) / 256.0f);
    float g = saturate((float(cabs.z) + float(cabs.w)) / 255.0f);
    float b = saturate((float(scl.x) + float(scl.z) + 8000.0f) / 16000.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 1230: bool4 logic (!, &, |, ^, any, all, select) ----
fragment float4 fs_bool4_logic_w34(VOut in [[stage_in]]) {
    float4 a = float4(in.uv.x, in.uv.y, in.uv.x + in.uv.y, in.uv.x - in.uv.y);
    float4 b = float4(0.35f, 0.45f, 0.95f, 0.12f);
    bool4 m0 = a > b;
    bool4 m1 = a < float4(0.75f, 0.85f, 1.35f, 0.42f);
    bool4 mand = m0 && m1;
    bool4 mor  = m0 || (!m1);
    bool4 mxor = (m0 != m1);
    float4 s0 = select(float4(0.15f, 0.25f, 0.35f, 0.45f), float4(0.85f, 0.75f, 0.65f, 0.55f), mand);
    float4 s1 = select(s0, float4(0.95f, 0.2f, 0.9f, 0.1f), mxor);
    float r = s1.x * 0.5f + (any(mand) ? 0.35f : 0.05f);
    float g = s1.y * 0.5f + (all(mor) ? 0.4f : 0.1f);
    float bl = s1.z * 0.5f + (all(mand) ? 0.35f : 0.1f);
    return float4(saturate(r), saturate(g), saturate(bl), 1.0f);
}

// ---- 1231: [[noinline]] helper taking thread pointer/reference out params ----
static __attribute__((noinline)) void helper_out_w34(float2 uv, thread float4 &outCol, thread int *acc) {
    float v = sin(uv.x * 5.0f) * 0.5f + 0.5f;
    float w = cos(uv.y * 5.0f) * 0.5f + 0.5f;
    outCol = float4(v, w, (v + w) * 0.5f, 1.0f);
    *acc = *acc + int(uv.x * 16.0f) + int(uv.y * 16.0f);
}
fragment float4 fs_thread_ptr_out_w34(VOut in [[stage_in]]) {
    float4 col = float4(0.0f);
    int acc = 5;
    helper_out_w34(in.uv, col, &acc);
    helper_out_w34(in.uv.yx, col, &acc);
    float f = saturate(float(acc) / 80.0f);
    return float4(saturate(col.x * 0.7f + f * 0.3f), saturate(col.y * 0.7f + (1.0f - f) * 0.3f), col.z, 1.0f);
}

// ---- 1232: packed_char4, packed_uchar4, packed_short4, packed_ushort4 device buffers ----
fragment float4 fs_packed_int_bufs_w34(VOut in [[stage_in]],
                                       device const packed_char4   *bc  [[buffer(0)]],
                                       device const packed_uchar4  *buc [[buffer(1)]],
                                       device const packed_short4  *bs  [[buffer(2)]],
                                       device const packed_ushort4 *bus [[buffer(3)]]) {
    uint idx = min(uint(in.uv.x * 8.0f), 7u);
    char4   c  = bc[idx];
    uchar4  uc = buc[idx];
    short4  s  = bs[idx];
    ushort4 us = bus[idx];
    float r = saturate((float(c.x) + 128.0f) / 255.0f * 0.5f + float(uc.y) / 255.0f * 0.5f);
    float g = saturate((float(s.z) + 32768.0f) / 65535.0f * 0.5f + float(us.w) / 65535.0f * 0.5f);
    float b = saturate(float(uc.z) / 255.0f * 0.5f + float(us.x) / 65535.0f * 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 1233: Constant struct array with float3 (16-byte aligned) + float + half2 ----
struct Float3ItemW34 {
    float3 rgb;
    float  scale;
    half2  bias;
    half2  pad;
};
fragment float4 fs_cbuf_float3_arr_w34(VOut in [[stage_in]],
                                       constant Float3ItemW34 *items [[buffer(0)]]) {
    uint i0 = min(uint(in.uv.x * 4.0f), 3u);
    uint i1 = min(uint(in.uv.y * 4.0f), 3u);
    Float3ItemW34 a = items[i0];
    Float3ItemW34 b = items[i1];
    float3 c = a.rgb * a.scale + b.rgb * b.scale + float3(float(a.bias.x), float(a.bias.y), float(b.bias.x));
    return float4(saturate(c), 1.0f);
}

// ---- 1234: Signed & unsigned 32-bit div/rem with negative operands ----
fragment float4 fs_int_div_rem_w34(VOut in [[stage_in]]) {
    int a = int(in.uv.x * 120.0f) - 60;
    int b = int(in.uv.y * 14.0f) - 7;
    if (b == 0) b = 3;
    int sq = a / b;
    int sr = a % b;
    uint ua = uint(abs(a)) + 17u;
    uint ub = uint(abs(b)) + 2u;
    uint uq = ua / ub;
    uint ur = ua % ub;
    return float4(saturate(float(sq + 60) / 120.0f),
                  saturate(float(sr + 7) / 14.0f),
                  saturate(float(uq + ur) / 50.0f), 1.0f);
}

// ---- 1235: Bitfield insert/extract/reverse/clz/ctz/popcount (signed & unsigned) ----
fragment float4 fs_bitfield_ops_w34(VOut in [[stage_in]]) {
    uint px = uint(in.pos.x);
    uint py = uint(in.pos.y);
    uint base = (px * 0x1357u) ^ (py * 0x2468u) ^ 0xA5A50000u;
    uint ins = insert_bits(base, px ^ 0x3Fu, 8u, 7u);
    uint uex = extract_bits(ins, 5u, 6u);
    int  sex = extract_bits(int(ins), 12u, 6u); // sign-extended [-32, 31]
    uint rev = reverse_bits(ins);
    uint lz  = clz(ins | 1u);
    uint tz  = ctz(ins | 0x80000000u);
    uint pc  = popcount(rev);
    return float4(saturate(float(uex) / 63.0f),
                  saturate(float(sex + 32) / 63.0f),
                  saturate(float(lz + tz + pc) / 64.0f), 1.0f);
}

// ---- 1236: frexp, ldexp, modf, fract, rint, round ----
fragment float4 fs_frexp_modf_w34(VOut in [[stage_in]]) {
    float x = in.uv.x * 7.5f + 0.25f;
    float y = in.uv.y * 5.2f - 2.6f;
    int exp_v = 0;
    float mant = frexp(x, exp_v);
    float rec  = ldexp(mant, exp_v - 2);
    float ipart = 0.0f;
    float fpart = modf(x, ipart);
    float fr = fract(y);
    float ri = rint(y * 2.0f) * 0.1f + 0.5f;
    float ro = round(y * 2.0f) * 0.1f + 0.5f;
    return float4(saturate(mant * 0.5f + rec * 0.25f),
                  saturate(fpart * 0.5f + ipart * 0.06f),
                  saturate(fr * 0.4f + (ri + ro) * 0.3f), 1.0f);
}

// ---- 1237: atan2, sinh, cosh, tanh, asinh, acosh, atanh ----
fragment float4 fs_hyperbolic_w34(VOut in [[stage_in]]) {
    float x = in.uv.x * 1.4f - 0.7f;
    float y = in.uv.y * 1.4f - 0.7f;
    float a2 = atan2(y + 0.013f, x + 0.007f) / 6.2831853f + 0.5f;
    float h0 = (sinh(x) + tanh(y)) * 0.25f + 0.5f;
    float h1 = (cosh(x) - 1.0f) * 0.5f + (asinh(y) * 0.3f + 0.5f);
    float h2 = (acosh(1.1f + in.uv.x * 2.0f) * 0.25f) + (atanh(x * 0.8f) * 0.25f + 0.5f);
    return float4(saturate(a2 * 0.5f + h0 * 0.5f), saturate(h1 * 0.5f), saturate(h2 * 0.5f), 1.0f);
}

// ---- 1238: 2-level nested loops with continue + inner/outer dynamic break + multi-PHI ----
fragment float4 fs_nested_loop_phi_w34(VOut in [[stage_in]]) {
    int limit_i = 2 + int(in.uv.x * 6.0f);
    int limit_j = 2 + int(in.uv.y * 6.0f);
    float acc_f = 0.0f;
    int   acc_i = 0;
    for (int i = 0; i < 8; ++i) {
        if (i >= limit_i) break;
        for (int j = 0; j < 8; ++j) {
            if (((i + j) & 1) == 0) continue;
            if (j >= limit_j) break;
            acc_f += float(i + 1) * 0.03f + float(j + 1) * 0.02f;
            acc_i += (i * 3 + j);
        }
        if (acc_i > 45) break;
    }
    return float4(saturate(acc_f), saturate(float(acc_i) / 60.0f), saturate(float(limit_i + limit_j) / 16.0f), 1.0f);
}

// ---- 1239: float3x3 determinant, transpose, cofactor inverse, mat*vec ----
fragment float4 fs_mat3_inv_w34(VOut in [[stage_in]],
                                constant float4 *rows [[buffer(0)]]) {
    float3x3 m = float3x3(rows[0].xyz, rows[1].xyz, rows[2].xyz);
    float3x3 mt = transpose(m);
    float det = determinant(m);
    float3 c0 = cross(m[1], m[2]);
    float3 c1 = cross(m[2], m[0]);
    float3 c2 = cross(m[0], m[1]);
    float3x3 inv = transpose(float3x3(c0, c1, c2)) * (1.0f / det);
    float3 v = float3(in.uv.x, in.uv.y, 0.5f);
    float3 w = inv * (m * v); // should recover v!
    float3 t = mt * v;
    return float4(saturate(w.x * 0.7f + t.x * 0.1f),
                  saturate(w.y * 0.7f + t.y * 0.1f),
                  saturate(w.z * 0.7f + det * 0.1f), 1.0f);
}

// ---- 1240: 4-attachment mixed MRT (RGBA8Unorm, RGBA16Float, RGBA16Uint, RGBA16Sint) ----
struct Mrt4OutW34 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    uint4  c2 [[color(2)]];
    int4   c3 [[color(3)]];
};
fragment Mrt4OutW34 fs_mrt4_mixed_w34(VOut in [[stage_in]]) {
    Mrt4OutW34 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
    o.c1 = float4(in.uv.x * 2.0f - 0.5f, in.uv.y * 2.0f - 0.5f, 1.25f, 1.0f);
    o.c2 = uint4(uint(in.uv.x * 1000.0f), uint(in.uv.y * 1000.0f), 400u, 1u);
    o.c3 = int4(int(in.uv.x * 1000.0f) - 500, int(in.uv.y * 1000.0f) - 500, -250, 1);
    return o;
}
fragment float4 fs_mrt4_composite_w34(VOut in [[stage_in]],
                                      texture2d<float> t0 [[texture(0)]],
                                      texture2d<float> t1 [[texture(1)]],
                                      texture2d<uint>  t2 [[texture(2)]],
                                      texture2d<int>   t3 [[texture(3)]],
                                      sampler s [[sampler(0)]]) {
    uint2 p = uint2(min(uint(in.pos.x), 63u), min(uint(in.pos.y), 63u));
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    uint4  u = t2.read(p);
    int4   i = t3.read(p);
    float r = saturate(a.r * 0.25f + saturate(b.r * 0.5f + 0.25f) * 0.25f + float(u.r) / 4000.0f + float(i.r + 500) / 4000.0f);
    float g = saturate(a.g * 0.25f + saturate(b.g * 0.5f + 0.25f) * 0.25f + float(u.g) / 4000.0f + float(i.g + 500) / 4000.0f);
    float bl = saturate(a.b * 0.3f + b.b * 0.2f + float(u.b) / 2000.0f + float(i.b + 500) / 2000.0f);
    return float4(r, g, bl, 1.0f);
}

// ---- 1241: texture2d sample with bias() and gradient2d() ----
fragment float4 fs_bias_grad_w34(VOut in [[stage_in]],
                                 texture2d<float> t [[texture(0)]],
                                 sampler s [[sampler(0)]]) {
    float4 c;
    if (in.uv.x < 0.5f) {
        c = t.sample(s, in.uv, bias(1.5f));
    } else {
        float2 ddx = float2(0.06f, 0.0f);
        float2 ddy = float2(0.0f, 0.06f);
        c = t.sample(s, in.uv, gradient2d(ddx, ddy));
    }
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1242: texture2d_array explicit level() + gather(component::g) ----
fragment float4 fs_t2da_lod_gather_w34(VOut in [[stage_in]],
                                       texture2d_array<float> t [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    if (in.uv.y < 0.5f) {
        float4 c = t.sample(s, in.uv, sl, level(1.0f));
        return float4(saturate(c.rgb), 1.0f);
    } else {
        float2 uv = (floor(in.uv * 14.0f) + 0.5f) / 14.0f;
        float4 g = t.gather(s, uv, sl, int2(0), component::y);
        return float4(saturate(g.x), saturate(g.y), saturate((g.z + g.w) * 0.5f), 1.0f);
    }
}

// ---- 1243: Cubemap explicit level() across 4 mips ----
fragment float4 fs_cube_lod_w34(VOut in [[stage_in]],
                                texturecube<float> env [[texture(0)]],
                                sampler s [[sampler(0)]]) {
    uint col = min(uint(in.uv.x * 3.0f), 2u);
    uint row = min(uint(in.uv.y * 2.0f), 1u);
    uint face = row * 3u + col;
    float u = (fract(in.uv.x * 3.0f) * 2.0f - 1.0f) * 0.7f;
    float v = (fract(in.uv.y * 2.0f) * 2.0f - 1.0f) * 0.7f;
    float3 d;
    if      (face == 0u) d = float3( 1.0f, -v, -u);
    else if (face == 1u) d = float3(-1.0f, -v,  u);
    else if (face == 2u) d = float3(    u,  1.0f,  v);
    else if (face == 3u) d = float3(    u, -1.0f, -v);
    else if (face == 4u) d = float3(    u, -v,  1.0f);
    else                 d = float3(   -u, -v, -1.0f);
    float lod = floor(fract(in.uv.x * 3.0f) * 3.99f);
    return float4(saturate(env.sample(s, d, level(lod)).rgb), 1.0f);
}

// ---- 1244: texture1d_array sample & read ----
fragment float4 fs_tex1d_arr_w34(VOut in [[stage_in]],
                                 texture1d_array<float> t [[texture(0)]],
                                 sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.y * 4.0f), 3u);
    if (in.uv.x < 0.5f) {
        return float4(saturate(t.sample(s, in.uv.x * 2.0f, sl).rgb), 1.0f);
    } else {
        uint x = min(uint((in.uv.x - 0.5f) * 2.0f * 16.0f), 15u);
        return float4(saturate(t.read(x, sl).rgb), 1.0f);
    }
}

// ---- 1245: R32Uint & RG32Uint RT write & read ----
fragment uint4 fs_write_r32u_w34(VOut in [[stage_in]]) {
    return uint4(uint(in.uv.x * 50000.0f) + 100u, 0u, 0u, 1u);
}
fragment uint4 fs_write_rg32u_w34(VOut in [[stage_in]]) {
    return uint4(uint(in.uv.x * 40000.0f), uint(in.uv.y * 40000.0f), 0u, 1u);
}
fragment float4 fs_read_r32u_rg32u_w34(VOut in [[stage_in]],
                                       texture2d<uint> t0 [[texture(0)]],
                                       texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 v0 = t0.read(p);
    uint4 v1 = t1.read(p);
    return float4(saturate(float(v0.r) / 51000.0f),
                  saturate(float(v1.r) / 41000.0f),
                  saturate(float(v1.g) / 41000.0f), 1.0f);
}

// ---- 1246: RGBA16Snorm RT write & sample ----
fragment float4 fs_write_snorm16_w34(VOut in [[stage_in]]) {
    return float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, (in.uv.x - in.uv.y), 1.0f);
}
fragment float4 fs_sample_snorm16_w34(VOut in [[stage_in]],
                                      texture2d<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]]) {
    float4 c = t.sample(s, in.uv);
    return float4(saturate(c.rgb * 0.5f + 0.5f), 1.0f);
}

// ---- 1247: RGB10A2Uint upload & read ----
fragment float4 fs_read_rgb10a2u_w34(VOut in [[stage_in]],
                                     texture2d<uint> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint4 v = t.read(p);
    return float4(float(v.r) / 1023.0f, float(v.g) / 1023.0f, float(v.b) / 1023.0f * 0.7f + float(v.a) / 3.0f * 0.3f, 1.0f);
}

// ---- 1248: Texture view mip subrange (levels 1..2 of 4-mip tex) ----
fragment float4 fs_sample_view_mip_w34(VOut in [[stage_in]],
                                       texture2d<float> t [[texture(0)]],
                                       sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.5f) ? 0.0f : 1.0f;
    return float4(saturate(t.sample(s, in.uv, level(lod)).rgb), 1.0f);
}

// ---- 1249: 4x MSAA texture2d_ms individual sample read(coord, s) ----
fragment float4 fs_msaa_read_samples_w34(VOut in [[stage_in]],
                                         texture2d_ms<float> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.pos.x), 63u), min(uint(in.pos.y), 63u));
    float4 s0 = t.read(p, 0u);
    float4 s1 = t.read(p, 1u);
    float4 s2 = t.read(p, 2u);
    float4 s3 = t.read(p, 3u);
    float4 avg = (s0 + s1 + s2 + s3) * 0.25f;
    return float4(saturate(avg.rgb), 1.0f);
}

// ---- 1250: 3D RGBA16Float trilinear sample ----
fragment float4 fs_sample_3d_f16_w34(VOut in [[stage_in]],
                                     texture3d<float> t [[texture(0)]],
                                     sampler s [[sampler(0)]]) {
    float z = fract(in.uv.x * 2.0f + in.uv.y * 0.5f);
    float4 c = t.sample(s, float3(in.uv.x, in.uv.y, z));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1251: Unnormalized integer vertex formats (UShort4, Short4, UChar4, Char4) ----
struct VInInt4W34 {
    float2  pos [[attribute(0)]];
    ushort4 us4 [[attribute(1)]];
    short4  ss4 [[attribute(2)]];
    uchar4  uc4 [[attribute(3)]];
    char4   sc4 [[attribute(4)]];
};
vertex VOut vs_vfmt_int4_w34(VInInt4W34 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate(float(in.us4.x) / 1000.0f * 0.5f + float(in.uc4.y) / 255.0f * 0.5f),
                   saturate(float(in.ss4.z + 500) / 1000.0f * 0.5f + float(in.sc4.w + 100) / 200.0f * 0.5f),
                   saturate(float(in.us4.y + in.uc4.x) / 1255.0f), 1.0f);
    return o;
}

// ---- 1252: Per-instance stepRate=2 across 4 instances ----
struct VInStep2W34 {
    float2 pos   [[attribute(0)]];
    float4 icol  [[attribute(1)]];
};
vertex VOut vs_inst_step2_w34(VInStep2W34 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float ox = (iid & 1u) ? 0.5f : -0.5f;
    float oy = (iid >= 2u) ? 0.5f : -0.5f;
    o.pos = float4(in.pos * 0.42f + float2(ox, oy), 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = in.icol;
    return o;
}

// ---- 1253: Indexed u16 with baseVertex + baseInstance ----
vertex VOut vs_base_vtx_inst_w34(const device float2 *verts [[buffer(0)]],
                                 uint vid [[vertex_id]],
                                 uint iid [[instance_id]]) {
    VOut o;
    float2 p = verts[vid];
    float shift = (iid == 2u) ? -0.45f : 0.45f;
    o.pos = float4(p.x * 0.4f + shift, p.y * 0.7f, 0.0f, 1.0f);
    o.uv  = p * 0.5f + 0.5f;
    o.col = float4(saturate(float(vid) / 8.0f), saturate(float(iid) / 4.0f), 0.55f, 1.0f);
    return o;
}

// ---- 1254: 4 clip_distance planes forming an inner box ----
struct VOutClip4W34 {
    float4 pos [[position]];
    float2 uv;
    float  clip [[clip_distance]] [4];
};
vertex VOutClip4W34 vs_clip4_box_w34(uint vid [[vertex_id]]) {
    float2 pos[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };
    VOutClip4W34 o;
    float2 p = pos[vid];
    o.pos = float4(p, 0.0f, 1.0f);
    o.uv  = p * 0.5f + 0.5f;
    o.clip[0] =  p.x + 0.62f;
    o.clip[1] = -p.x + 0.62f;
    o.clip[2] =  p.y + 0.52f;
    o.clip[3] = -p.y + 0.52f;
    return o;
}
struct FInClip4W34 {
    float2 uv;
};
fragment float4 fs_clip4_box_w34(FInClip4W34 in [[stage_in]]) {
    return float4(saturate(in.uv.x), saturate(in.uv.y), 0.75f, 1.0f);
}

// ---- 1255/1256/1257/1258: Solid color constant fragment & flat quad vertex ----
vertex VOut vs_quad_z_w34(const device float4 *verts [[buffer(0)]], uint vid [[vertex_id]]) {
    VOut o;
    float4 v = verts[vid];
    o.pos = float4(v.xyz, 1.0f);
    o.uv  = v.xy * 0.5f + 0.5f;
    o.col = float4(1.0f);
    return o;
}
fragment float4 fs_const_col_w34(constant float4 &col [[buffer(0)]]) {
    return col;
}

// ---- 1260: Compute atomic min/max/and/or/xor on device atomic_uint ----
kernel void cs_atomic_bitwise_minmax_w34(device atomic_uint *out [[buffer(0)]],
                                         uint gid [[thread_position_in_grid]]) {
    if (gid >= 32u) return;
    uint val = (gid * 37u + 13u) & 0xFFu;
    atomic_fetch_min_explicit(&out[0], val + 10u, memory_order_relaxed);
    atomic_fetch_max_explicit(&out[1], val + 10u, memory_order_relaxed);
    atomic_fetch_and_explicit(&out[2], ~(1u << (gid & 7u)), memory_order_relaxed);
    atomic_fetch_or_explicit (&out[3],  (1u << (gid & 15u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&out[4],  (gid + 1u) * 3u, memory_order_relaxed);
}

// ---- 1261: Threadgroup atomic histogram (16 bins, 64 threads) ----
kernel void cs_tg_atomic_hist_w34(device uint *out [[buffer(0)]],
                                  uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint hist[16];
    if (lid < 16u) atomic_store_explicit(&hist[lid], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint bin = (lid * 5u + 3u) & 15u;
    atomic_fetch_add_explicit(&hist[bin], (lid & 3u) + 1u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) out[lid] = atomic_load_explicit(&hist[lid], memory_order_relaxed);
}

// ---- 1262: simd_prefix_inclusive_sum & simd_prefix_exclusive_sum (4-thread TG) ----
kernel void cs_simd_prefix_w34(device uint *out [[buffer(0)]],
                               uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    uint v = (lid + 1u) * 10u;
    uint inc = simd_prefix_inclusive_sum(v);
    uint exc = simd_prefix_exclusive_sum(v);
    out[lid]      = inc;
    out[lid + 4u] = exc;
}

// ---- 1263: Dynamic device pointer select struct load/store ----
struct DynRecW34 {
    float2 xy;
    uint   tag;
    int    delta;
};
kernel void cs_dev_ptr_select_struct_w34(device DynRecW34 *a [[buffer(0)]],
                                         device DynRecW34 *b [[buffer(1)]],
                                         device uint      *out [[buffer(2)]],
                                         uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    device DynRecW34 *src = ((gid & 1u) == 0u) ? a : b;
    device DynRecW34 *dst = ((gid & 1u) == 0u) ? b : a;
    DynRecW34 r = src[gid];
    r.xy = r.xy + float2(1.5f, 2.5f);
    r.tag = r.tag ^ 0x55u;
    r.delta = r.delta + int(gid) * 3;
    dst[gid] = r;
    out[gid] = uint(int(r.xy.x * 10.0f) + int(r.xy.y * 10.0f) + int(r.tag) + r.delta);
}

// ---- 1264: 2D non-uniform dispatchThreads(19, 13, 1) ----
kernel void cs_nonuniform_2d_w34(device atomic_uint *cnt [[buffer(0)]],
                                 device uint        *out [[buffer(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
    if (gid.x < 19u && gid.y < 13u) {
        out[gid.y * 19u + gid.x] = gid.y * 100u + gid.x + 1u;
    }
}

// ---- 1265: Compute write texture2d_array & texture3d ----
kernel void cs_write_t2da_t3d_w34(texture2d_array<float, access::write> t2da [[texture(0)]],
                                  texture3d<float, access::write>       t3d  [[texture(1)]],
                                  uint3 gid [[thread_position_in_grid]]) {
    if (gid.x >= 16u || gid.y >= 16u) return;
    float u = float(gid.x) / 15.0f;
    float v = float(gid.y) / 15.0f;
    if (gid.z < 3u) {
        float s = float(gid.z) * 0.35f + 0.15f;
        t2da.write(float4(u * s + 0.1f, v * (1.0f - s) + 0.1f, s, 1.0f), gid.xy, gid.z);
    }
    if (gid.z < 4u) {
        float w = float(gid.z) / 3.0f;
        t3d.write(float4(w, u * 0.8f + 0.1f, v * 0.8f + 0.1f, 1.0f), gid);
    }
}
fragment float4 fs_read_t2da_t3d_w34(VOut in [[stage_in]],
                                     texture2d_array<float> t2da [[texture(0)]],
                                     texture3d<float>       t3d  [[texture(1)]],
                                     sampler s [[sampler(0)]]) {
    if (in.uv.y < 0.5f) {
        uint sl = min(uint(in.uv.x * 3.0f), 2u);
        return float4(saturate(t2da.sample(s, float2(in.uv.x, in.uv.y * 2.0f), sl).rgb), 1.0f);
    } else {
        float z = fract(in.uv.x * 2.0f);
        return float4(saturate(t3d.sample(s, float3(in.uv.x, (in.uv.y - 0.5f) * 2.0f, z)).rgb), 1.0f);
    }
}

// ---- 1266: Compute read_write texture2d<uint, access::read_write> in-place ----
kernel void cs_rw_tex2d_r32u_w34(texture2d<uint, access::read_write> t [[texture(0)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    uint4 cur = t.read(gid);
    t.write(uint4(cur.r * 3u + gid.x + gid.y * 7u, 0u, 0u, 1u), gid);
}
fragment float4 fs_read_rw_r32u_w34(VOut in [[stage_in]],
                                    texture2d<uint> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint v = t.read(p).r;
    return float4(saturate(float(v & 0xFFu) / 255.0f),
                  saturate(float((v >> 4u) & 0xFFu) / 255.0f),
                  saturate(float(v) / 600.0f), 1.0f);
}

// ---- 1267: Compute indirect dispatch generated by previous kernel ----
kernel void cs_gen_indirect_w34(device uint *args [[buffer(0)]],
                                uint gid [[thread_position_in_grid]]) {
    if (gid == 0u) {
        args[0] = 3u; // 3 threadgroups in X
        args[1] = 2u; // 2 threadgroups in Y
        args[2] = 1u; // 1 threadgroup in Z
    }
}
kernel void cs_consume_indirect_w34(device uint *out [[buffer(0)]],
                                    uint2 gid [[thread_position_in_grid]]) {
    uint idx = gid.y * 12u + gid.x; // 3*4=12 wide, 2*2=4 tall -> 48 elements
    if (idx < 48u) out[idx] = gid.y * 100u + gid.x + 7u;
}

// ---- 1268: E2E Deferred G-Buffer MRT (albedo + normal + depth) + lighting ----
struct GBufferOutW34 {
    float4 albedo [[color(0)]];
    float4 normal [[color(1)]];
};
fragment GBufferOutW34 fs_gbuffer_pass_w34(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    float nz = sqrt(max(0.05f, 1.0f - min(r2, 0.95f)));
    float3 n = normalize(float3(p.x * 0.8f, p.y * 0.8f, nz));
    GBufferOutW34 o;
    o.albedo = float4(0.25f + 0.6f * in.uv.x, 0.3f + 0.5f * in.uv.y, 0.75f - 0.4f * in.uv.x, 1.0f);
    o.normal = float4(n, 1.0f);
    return o;
}
fragment float4 fs_deferred_light_w34(VOut in [[stage_in]],
                                      texture2d<float> gAlbedo [[texture(0)]],
                                      texture2d<float> gNormal [[texture(1)]],
                                      depth2d<float>   gDepth  [[texture(2)]],
                                      sampler s [[sampler(0)]]) {
    float3 alb = gAlbedo.sample(s, in.uv).rgb;
    float3 n   = normalize(gNormal.sample(s, in.uv).xyz);
    float  d   = gDepth.sample(s, in.uv);
    float3 l   = normalize(float3(0.45f, 0.55f, 0.7f));
    float3 h   = normalize(l + float3(0.0f, 0.0f, 1.0f));
    float diff = max(dot(n, l), 0.0f);
    float spec = pow(max(dot(n, h), 0.0f), 16.0f);
    float rim  = pow(1.0f - max(n.z, 0.0f), 2.0f) * 0.3f;
    float3 col = alb * (0.18f + 0.82f * diff) + float3(0.45f) * spec + float3(0.2f, 0.5f, 0.8f) * rim + float3(d * 0.05f);
    return float4(saturate(col), 1.0f);
}


// ============================================================================
// Wave 35 (1269..1308): 40 differential tests (1,320 total)
// ============================================================================

// ---- 1269: int4 ASR, uint4 LSR, SHL, and rotate(uint4, uint4) ----
fragment float4 fs_vec_shift_rot_w35(VOut in [[stage_in]]) {
    int4  si = int4(int(in.uv.x * 2000.0f) - 1000, int(in.uv.y * 2000.0f) - 1000, -512, 768);
    int4  sr = si >> int4(2, 3, 4, 2);
    uint4 ui = uint4(uint(in.uv.x * 255.0f) + 1u, uint(in.uv.y * 255.0f) + 2u, 0x12345678u, 0x80000001u);
    uint4 ul = (ui << uint4(1u, 2u, 3u, 1u)) >> uint4(2u, 1u, 4u, 2u);
    uint4 rt = rotate(ui, uint4(3u, 5u, 7u, 1u));
    float r = saturate(float(sr.x + 256) / 512.0f * 0.5f + float(sr.y + 128) / 256.0f * 0.5f);
    float g = saturate(float(ul.x & 0xFFu) / 255.0f * 0.5f + float(ul.y & 0xFFu) / 255.0f * 0.5f);
    float b = saturate(float((rt.x ^ rt.z) & 0xFFu) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 1270: Narrow int vectors (char4, uchar4, short4, ushort4) wrapping +, -, * ----
fragment float4 fs_narrow_int_arith_w35(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 200.0f) - 100;
    int iy = int(in.uv.y * 200.0f) - 100;
    char4   c0 = char4(char(ix), char(iy), char(90), char(-90));
    char4   c1 = char4(char(60), char(-70), char(50), char(-60));
    char4   ca = c0 + c1;
    uchar4  u0 = uchar4(uchar(in.uv.x * 255.0f), uchar(in.uv.y * 255.0f), 200u, 150u);
    uchar4  u1 = uchar4(100u, 120u, 90u, 180u);
    uchar4  us = u0 - u1;
    short4  s0 = short4(short(ix * 200), short(iy * 200), 20000, -20000);
    short4  s1 = short4(short(15000), short(-15000), 15000, -15000);
    short4  sa = s0 + s1;
    ushort4 w0 = ushort4(ushort(in.uv.x * 400.0f), ushort(in.uv.y * 400.0f), 300u, 250u);
    ushort4 wm = w0 * ushort4(200u, 200u, 250u, 300u);
    float r = saturate((float(ca.x) + 128.0f) / 255.0f * 0.5f + float(us.y) / 255.0f * 0.5f);
    float g = saturate((float(sa.x) + 32768.0f) / 65535.0f * 0.5f + float(wm.y) / 65535.0f * 0.5f);
    float b = saturate((float(ca.z) + 128.0f) / 255.0f * 0.5f + float(us.z) / 255.0f * 0.5f);
    return float4(r, g, b, 1.0f);
}

// ---- 1271: half2x2, half3x3, half4x4 transpose & mat*vec & mat*mat ----
fragment float4 fs_half_mats_w35(VOut in [[stage_in]]) {
    half2x2 m2 = half2x2(half2(0.8h, 0.2h), half2(-0.15h, 0.9h));
    half2 v2 = transpose(m2) * half2(half(in.uv.x), half(in.uv.y));
    half3x3 m3a = half3x3(half3(0.7h, 0.1h, 0.0h), half3(0.0h, 0.8h, 0.1h), half3(0.1h, 0.0h, 0.9h));
    half3x3 m3b = half3x3(half3(0.9h, 0.0h, 0.1h), half3(0.1h, 0.8h, 0.0h), half3(0.0h, 0.1h, 0.7h));
    half3 v3 = (m3a * m3b) * half3(half(in.uv.x), half(in.uv.y), 0.5h);
    half4x4 m4 = half4x4(half4(0.6h, 0.1h, 0.0h, 0.0h), half4(0.0h, 0.7h, 0.1h, 0.0h),
                         half4(0.0h, 0.0h, 0.8h, 0.1h), half4(0.1h, 0.1h, 0.1h, 1.0h));
    half4 v4 = m4 * half4(half(in.uv.x), half(in.uv.y), 0.5h, 1.0h);
    return float4(saturate(float(v2.x) * 0.4f + float(v3.x) * 0.3f + float(v4.x) * 0.3f),
                  saturate(float(v2.y) * 0.4f + float(v3.y) * 0.3f + float(v4.y) * 0.3f),
                  saturate(float(v3.z) * 0.5f + float(v4.z) * 0.5f), 1.0f);
}

// ---- 1272: long / ulong bitwise, ASR vs LSR, compare, select ----
fragment float4 fs_i64_bitwise_cmp_w35(VOut in [[stage_in]]) {
    long  a = long(int(in.uv.x * 2000.0f) - 1000) * 1000000ll;
    long  b = long(int(in.uv.y * 2000.0f) - 1000) * 500000ll;
    long  asr = a >> 10;
    ulong ua = ulong(uint(in.uv.x * 65535.0f)) << 20u;
    ulong ub = ulong(uint(in.uv.y * 65535.0f)) << 12u;
    ulong bw = ((ua ^ ub) | (ua & 0xFF00FF00ull)) >> 16u;
    long  sel = select(b, a, a > b);
    float r = saturate(float(int(asr >> 10) + 1000) / 2000.0f);
    float g = saturate(float(uint(bw & 0xFFFu)) / 4095.0f);
    float bl = saturate(float(int(sel >> 20) + 1000) / 2000.0f);
    return float4(r, g, bl, 1.0f);
}

// ---- 1273: isnan, isinf, isfinite, signbit ----
fragment float4 fs_nan_inf_pred_w35(VOut in [[stage_in]], constant float4 &z [[buffer(0)]]) {
    // z = (0.0f, 1.0f, -0.0f, -2.5f) from cbuf so compiler doesn't constant-fold
    float nanv = z.x / z.x;
    float infv = z.y / z.x;
    float neg0 = z.z;
    float norm = in.uv.x - 0.5f;
    float r = (isnan(nanv) && !isnan(norm) && !isnan(infv)) ? 0.85f : 0.1f;
    float g = (isinf(infv) && !isinf(norm) && isfinite(norm) && !isfinite(nanv) && !isfinite(infv)) ? 0.85f : 0.1f;
    float b = (signbit(neg0) && signbit(z.w) && !signbit(z.y)) ? (signbit(norm) ? 0.25f : 0.9f) : 0.05f;
    return float4(r, g, b, 1.0f);
}

// ---- 1274: half4 smoothstep, mix, step, fma, clamp, length, normalize, dot ----
fragment float4 fs_half4_math_w35(VOut in [[stage_in]]) {
    half4 a = half4(half(in.uv.x), half(in.uv.y), half(in.uv.x * 0.5f + 0.25f), 0.5h);
    half4 sm = smoothstep(half4(0.1h), half4(0.9h), a);
    half4 st = step(half4(0.45h), a);
    half4 mx = mix(sm, st, 0.35h);
    half4 fm = clamp(fma(mx, half4(0.8h), half4(0.1h)), half4(0.0h), half4(1.0h));
    half3 n = normalize(half3(a.x + 0.1h, a.y + 0.1h, 0.5h));
    half  d = dot(n, half3(0.577h, 0.577h, 0.577h));
    half  l = length(half2(a.x, a.y));
    return float4(saturate(float(fm.x) * 0.7f + float(d) * 0.3f),
                  saturate(float(fm.y) * 0.7f + float(l) * 0.2f),
                  saturate(float(fm.z)), 1.0f);
}

// ---- 1275: 4-deep [[noinline]] call chain passing & returning structs ----
struct ChainStateW35 { float3 c; float k; };
static __attribute__((noinline)) ChainStateW35 ch4_w35(ChainStateW35 s) { s.c = s.c.yzx * 0.8f + float3(0.1f); s.k += 0.1f; return s; }
static __attribute__((noinline)) ChainStateW35 ch3_w35(ChainStateW35 s) { s.c += float3(s.k * 0.2f, 0.05f, 0.0f); return ch4_w35(s); }
static __attribute__((noinline)) ChainStateW35 ch2_w35(ChainStateW35 s) { s.c *= float3(0.9f, 1.1f, 0.85f); return ch3_w35(s); }
static __attribute__((noinline)) ChainStateW35 ch1_w35(ChainStateW35 s) { s.k *= 1.5f; return ch2_w35(s); }
fragment float4 fs_4deep_chain_w35(VOut in [[stage_in]]) {
    ChainStateW35 init = { float3(in.uv.x, in.uv.y, 0.5f), 0.25f };
    ChainStateW35 res = ch1_w35(init);
    return float4(saturate(res.c), 1.0f);
}

// ---- 1276: Sparse switch with large/negative constants + default ----
fragment float4 fs_sparse_switch_w35(VOut in [[stage_in]]) {
    int keys[6] = { -100, 0, 17, 1024, 999999, 42 };
    int k = keys[min(int(in.uv.x * 6.0f), 5)];
    float3 col;
    switch (k) {
        case -100:   col = float3(0.9f, 0.15f, 0.15f); break;
        case 0:      col = float3(0.15f, 0.9f, 0.15f); break;
        case 17:     col = float3(0.15f, 0.25f, 0.95f); break;
        case 1024:   col = float3(0.95f, 0.85f, 0.15f); break;
        case 999999: col = float3(0.9f, 0.15f, 0.9f); break;
        default:     col = float3(0.2f, 0.85f, 0.85f); break;
    }
    return float4(col, 1.0f);
}

// ---- 1277: as_type<uint2>(ulong), as_type<half4>(uint2), as_type<short4>(uint2) ----
fragment float4 fs_astype_64_half4_w35(VOut in [[stage_in]]) {
    half4 h = half4(half(in.uv.x), half(in.uv.y), half(0.5f * in.uv.x + 0.25f), 0.75h);
    uint2 u2 = as_type<uint2>(h);
    ulong u64 = as_type<ulong>(u2);
    uint2 u2b = as_type<uint2>(u64 ^ 0x0000000000000000ull);
    half4 hb = as_type<half4>(u2b);
    short4 s4 = as_type<short4>(u2b);
    float r = saturate(float(hb.x));
    float g = saturate(float(hb.y));
    float b = saturate(float(hb.z) * 0.5f + float(int(s4.w) & 0xFF) / 510.0f);
    return float4(r, g, b, 1.0f);
}

// ---- 1278: stage_in mixing [[flat]] int4, [[flat]] uint2, [[center_no_perspective]] float2 ----
struct VOutInterpW35 {
    float4 pos [[position]];
    int4   fi4 [[flat]];
    uint2  fu2 [[flat]];
    float2 np  [[center_no_perspective]];
    float4 col;
};
vertex VOutInterpW35 vs_interp_mix_w35(uint vid [[vertex_id]]) {
    float2 pts[3] = { float2(-0.9f, -0.9f), float2(0.9f, -0.9f), float2(0.0f, 0.9f) };
    float  ws[3]  = { 1.0f, 2.0f, 0.5f };
    VOutInterpW35 o;
    o.pos = float4(pts[vid] * ws[vid], 0.0f, ws[vid]);
    o.fi4 = int4(vid == 0u ? -20 : 40, 100, -50, 1);
    o.fu2 = uint2(vid == 0u ? 180u : 50u, 90u);
    o.np  = float2(vid == 1u ? 1.0f : 0.0f, vid == 2u ? 1.0f : 0.0f);
    o.col = float4(vid == 0u ? 1.0f : 0.0f, vid == 1u ? 1.0f : 0.0f, vid == 2u ? 1.0f : 0.0f, 1.0f);
    return o;
}
fragment float4 fs_interp_mix_w35(VOutInterpW35 in [[stage_in]]) {
    float r = saturate(float(in.fi4.x + 50) / 150.0f * 0.4f + in.np.x * 0.6f);
    float g = saturate(float(in.fu2.x) / 255.0f * 0.4f + in.np.y * 0.6f);
    float b = saturate(in.col.z * 0.7f + float(in.fu2.y) / 255.0f * 0.3f);
    return float4(r, g, b, 1.0f);
}

// ---- 1279: discard_fragment() inside nested loop + early return ----
fragment float4 fs_discard_nested_loop_w35(VOut in [[stage_in]]) {
    if (in.uv.x < 0.2f && in.uv.y < 0.2f) return float4(0.95f, 0.85f, 0.1f, 1.0f);
    int gx = int(in.uv.x * 8.0f);
    int gy = int(in.uv.y * 8.0f);
    float acc = 0.0f;
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            if (i == 2 && j == 2 && ((gx + gy) & 1) == 0 && gx >= 2 && gx <= 5 && gy >= 2 && gy <= 5) {
                discard_fragment();
            }
            acc += 0.03f;
        }
    }
    return float4(saturate(in.uv.x), saturate(in.uv.y), saturate(acc), 1.0f);
}

// ---- 1280: 4-attachment MRT with per-attachment colorWriteMask ----
struct Mrt4ColW35 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
fragment Mrt4ColW35 fs_mrt4_wmask_w35(VOut in [[stage_in]]) {
    Mrt4ColW35 o;
    o.c0 = float4(0.9f, 0.8f, 0.7f, 0.6f);
    o.c1 = float4(0.8f, 0.7f, 0.9f, 0.5f);
    o.c2 = float4(0.7f, 0.9f, 0.8f, 0.4f);
    o.c3 = float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_wmask_comp_w35(VOut in [[stage_in]],
                                       texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
                                       texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]],
                                       sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return float4(t0.sample(s, in.uv * 2.0f).rgb, 1.0f);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return float4(t1.sample(s, float2((in.uv.x - 0.5f)*2.0f, in.uv.y*2.0f)).rgb, 1.0f);
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) return float4(t2.sample(s, float2(in.uv.x*2.0f, (in.uv.y - 0.5f)*2.0f)).rgb, 1.0f);
    return float4(t3.sample(s, (in.uv - 0.5f) * 2.0f).rgb, 1.0f);
}

// ---- 1281: texture2d get_width(mip), get_height(mip), get_num_mip_levels() ----
fragment float4 fs_tex2d_query_w35(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    uint mip = min(uint(in.uv.x * 4.0f), 3u);
    uint w = t.get_width(mip);
    uint h = t.get_height(mip);
    uint m = t.get_num_mip_levels();
    return float4(saturate(float(w) / 32.0f), saturate(float(h) / 16.0f), saturate(float(m) / 4.0f), 1.0f);
}

// ---- 1282: texture3d get_width/height/depth + read(uint3, lod) ----
fragment float4 fs_tex3d_query_lod_w35(VOut in [[stage_in]], texture3d<float> t [[texture(0)]]) {
    uint lod = (in.uv.x < 0.5f) ? 0u : 1u;
    uint w = t.get_width(lod), h = t.get_height(lod), d = t.get_depth(lod);
    uint3 p = uint3(min(uint(fract(in.uv.x * 2.0f) * float(w)), w - 1u),
                    min(uint(in.uv.y * float(h)), h - 1u),
                    min(uint(((in.uv.x + in.uv.y) * 0.5f) * float(d)), d - 1u));
    float4 c = t.read(p, lod);
    return float4(saturate(c.rgb * 0.7f + float3(float(w)/16.0f, float(h)/16.0f, float(d)/8.0f) * 0.3f), 1.0f);
}

// ---- 1283: texture2d_array get_array_size() + dynamic slice read ----
fragment float4 fs_t2da_query_read_w35(VOut in [[stage_in]], texture2d_array<float> t [[texture(0)]]) {
    uint n = t.get_array_size();
    uint sl = min(uint(in.uv.x * float(n)), n - 1u);
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    float4 c = t.read(p, sl, 0u);
    return float4(saturate(c.rgb * 0.8f + float3(float(n) / 8.0f) * 0.2f), 1.0f);
}

// ---- 1284/1285/1286: Generic texture2d linear sample ----
fragment float4 fs_sample_tex2d_w35(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return float4(saturate(t.sample(s, in.uv).rgb), 1.0f);
}

// ---- 1287: R8Sint & RG8Sint RT write & read ----
fragment int4 fs_write_r8s_w35(VOut in [[stage_in]]) {
    return int4(int(in.uv.x * 200.0f) - 100, 0, 0, 1);
}
fragment int4 fs_write_rg8s_w35(VOut in [[stage_in]]) {
    return int4(int(in.uv.x * 200.0f) - 100, int(in.uv.y * 200.0f) - 100, 0, 1);
}
fragment float4 fs_read_r8s_rg8s_w35(VOut in [[stage_in]], texture2d<int> t0 [[texture(0)]], texture2d<int> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int4 a = t0.read(p), b = t1.read(p);
    return float4(saturate(float(a.r + 100) / 200.0f),
                  saturate(float(b.r + 100) / 200.0f),
                  saturate(float(b.g + 100) / 200.0f), 1.0f);
}

// ---- 1288: R16Float & RG16Float RT write & sample ----
fragment float4 fs_write_f16_neg_w35(VOut in [[stage_in]]) {
    return float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.0f, 1.0f);
}
fragment float4 fs_sample_r16f_rg16f_w35(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    float r = t0.sample(s, in.uv).r * 0.5f + 0.5f;
    float2 rg = t1.sample(s, in.uv).rg * 0.5f + 0.5f;
    return float4(saturate(r), saturate(rg.x), saturate(rg.y), 1.0f);
}

// ---- 1289: RGBA8Unorm viewed as RGBA8Uint ----
fragment float4 fs_read_u8_view_w35(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 16.0f), 15u), min(uint(in.uv.y * 16.0f), 15u));
    uint4 v = t.read(p);
    return float4(float(v.r) / 255.0f, float(v.g) / 255.0f, float(v.b) / 255.0f, 1.0f);
}

// ---- 1290: Sampler lodMinClamp / lodMaxClamp ----
fragment float4 fs_lod_clamp_w35(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = in.uv.x * 4.0f; // 0..4, clamped by sampler to [1, 2]!
    return float4(saturate(t.sample(s, in.uv, level(lod)).rgb), 1.0f);
}

// ---- 1293: Point primitive with [[point_size]] & [[point_coord]] ----
struct VOutPtW35 { float4 pos [[position]]; float psize [[point_size]]; float4 col; };
vertex VOutPtW35 vs_point_w35(const device float4 *pts [[buffer(0)]], uint vid [[vertex_id]]) {
    VOutPtW35 o;
    o.pos = float4(pts[vid].xy, 0.0f, 1.0f);
    o.psize = 8.0f;
    o.col = float4(pts[vid].z, pts[vid].w, 0.5f, 1.0f);
    return o;
}
fragment float4 fs_point_w35(VOutPtW35 in [[stage_in]], float2 pc [[point_coord]]) {
    return float4(saturate(in.col.r * pc.x + 0.2f), saturate(in.col.g * pc.y + 0.2f), in.col.b, 1.0f);
}

// ---- 1300: Sample 4 mip levels side by side ----
fragment float4 fs_sample_4mips_w35(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = floor(min(in.uv.x * 4.0f, 3.0f));
    float2 uv = float2(fract(in.uv.x * 4.0f), in.uv.y);
    return float4(saturate(t.sample(s, uv, level(lod)).rgb), 1.0f);
}

// ---- 1301: atomic_exchange & atomic_fetch_sub on device atomic_int ----
kernel void cs_atomic_xchg_sub_w35(device atomic_int *buf [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    atomic_fetch_sub_explicit(&buf[0], int(gid + 1u), memory_order_relaxed);
    if (gid == 0u) {
        int oldv = atomic_exchange_explicit(&buf[1], -777, memory_order_relaxed);
        atomic_store_explicit(&buf[2], oldv, memory_order_relaxed);
    }
}

// ---- 1302: 8x8 TG matrix transpose ----
kernel void cs_tg_transpose_8x8_w35(device const float *src [[buffer(0)]],
                                    device float       *dst [[buffer(1)]],
                                    uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float tile[8][9];
    tile[lid.y][lid.x] = src[lid.y * 8u + lid.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    dst[lid.y * 8u + lid.x] = tile[lid.x][lid.y];
}

// ---- 1303: simd_sum, simd_min, simd_max, simd_product (uint & float, 4-thread TG) ----
kernel void cs_simd_reduce_w35(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    uint  uv = lid + 2u; // 2,3,4,5
    float fv = float(lid + 1u) * 0.5f; // 0.5, 1.0, 1.5, 2.0
    uint  us = simd_sum(uv), umn = simd_min(uv), umx = simd_max(uv), up = simd_product(uv);
    float fs = simd_sum(fv), fmn = simd_min(fv), fmx = simd_max(fv), fp = simd_product(fv);
    if (lid == 0u) {
        out[0] = us; out[1] = umn; out[2] = umx; out[3] = up;
        out[4] = uint(fs * 100.0f + 0.5f); out[5] = uint(fmn * 100.0f + 0.5f);
        out[6] = uint(fmx * 100.0f + 0.5f); out[7] = uint(fp * 100.0f + 0.5f);
    }
}

// ---- 1304: simd_broadcast & simd_broadcast_first (4-thread TG) ----
kernel void cs_simd_bcast_w35(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    uint v = (lid + 1u) * 111u;
    uint b2 = simd_broadcast(v, 2u);
    uint bf = simd_broadcast_first(v);
    out[lid]      = b2;
    out[lid + 4u] = bf;
}

// ---- 1305: Compute write RGBA16Float (half) & RG11B10Float (float) ----
kernel void cs_write_hdr_tex_w35(texture2d<half,  access::write> t0 [[texture(0)]],
                                 texture2d<float, access::write> t1 [[texture(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float u = float(gid.x) / 31.0f, v = float(gid.y) / 31.0f;
    t0.write(half4(half(u), half(v), half(0.5f * (u + v)), 1.0h), gid);
    t1.write(float4(v * 0.9f + 0.05f, u * 0.9f + 0.05f, 0.3f, 1.0f), gid);
}
fragment float4 fs_read_hdr_pair_w35(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    return float4(saturate(in.uv.x < 0.5f ? t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y)).rgb
                                          : t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y)).rgb), 1.0f);
}

// ---- 1306: 3D non-uniform dispatchThreads(5, 4, 3) ----
kernel void cs_nonuniform_3d_w35(device atomic_uint *cnt [[buffer(0)]],
                                 device uint        *out [[buffer(1)]],
                                 uint3 gid [[thread_position_in_grid]]) {
    atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
    if (gid.x < 5u && gid.y < 4u && gid.z < 3u) {
        out[(gid.z * 4u + gid.y) * 5u + gid.x] = gid.z * 100u + gid.y * 10u + gid.x + 1u;
    }
}

// ---- 1307: setBufferOffset between two dispatches ----
kernel void cs_add_const_w35(device uint *buf [[buffer(0)]], constant uint &k [[buffer(1)]], uint gid [[thread_position_in_grid]]) {
    if (gid < 8u) buf[gid] = buf[gid] + k + gid;
}

// ---- 1308: E2E GPU-driven compute particle sim -> indirect vertex render ----
struct ParticleVtxW35 { float2 pos; float4 col; };
kernel void cs_gen_particles_w35(device ParticleVtxW35 *vtx [[buffer(0)]],
                                 device uint           *ind [[buffer(1)]],
                                 uint gid [[thread_position_in_grid]]) {
    if (gid == 0u) {
        ind[0] = 6u * 4u; // 4 quads = 24 vertices
        ind[1] = 1u;      // 1 instance
        ind[2] = 0u;      // vertexStart
        ind[3] = 0u;      // baseInstance
    }
    if (gid >= 4u) return;
    float cx = ((gid & 1u) ? 0.45f : -0.45f);
    float cy = ((gid >= 2u) ? 0.45f : -0.45f);
    float r = 0.30f;
    float4 col = float4(gid == 0u ? 0.9f : 0.2f, gid == 1u ? 0.9f : 0.3f, gid == 2u ? 0.95f : (gid == 3u ? 0.9f : 0.2f), 1.0f);
    float2 corners[6] = {
        float2(cx - r, cy - r), float2(cx + r, cy - r), float2(cx + r, cy + r),
        float2(cx - r, cy - r), float2(cx + r, cy + r), float2(cx - r, cy + r)
    };
    for (uint i = 0u; i < 6u; ++i) {
        vtx[gid * 6u + i].pos = corners[i];
        vtx[gid * 6u + i].col = col;
    }
}
vertex VOut vs_particle_w35(const device ParticleVtxW35 *vtx [[buffer(0)]], uint vid [[vertex_id]]) {
    VOut o;
    o.pos = float4(vtx[vid].pos, 0.0f, 1.0f);
    o.uv  = vtx[vid].pos * 0.5f + 0.5f;
    o.col = vtx[vid].col;
    return o;
}


// ============================================================================
// Wave 36 (1309..1348): 40 differential tests (1,360 total)
// ============================================================================

// ---- 1309: int4 signed / & % and uint4 unsigned / & % ----
fragment float4 fs_ivec_div_rem_w36(VOut in [[stage_in]]) {
    int4  sa = int4(int(in.uv.x * 200.0f) - 100, int(in.uv.y * 200.0f) - 100, -77, 93);
    int4  sb = int4(7, -9, -11, 13);
    int4  sq = sa / sb;
    int4  sr = sa % sb;
    uint4 ua = uint4(uint(in.uv.x * 250.0f) + 10u, uint(in.uv.y * 250.0f) + 10u, 199u, 241u);
    uint4 ub = uint4(9u, 11u, 13u, 17u);
    uint4 uq = ua / ub;
    uint4 ur = ua % ub;
    return float4(saturate(float(sq.x + 20) / 40.0f * 0.5f + float(sr.y + 10) / 20.0f * 0.5f),
                  saturate(float(uq.x + ur.y) / 45.0f),
                  saturate(float(sq.z + 10) / 20.0f * 0.5f + float(ur.z) / 15.0f * 0.5f), 1.0f);
}

// ---- 1310: addsat & subsat on char4, uchar4, short4, ushort4 ----
fragment float4 fs_addsat_subsat_w36(VOut in [[stage_in]]) {
    int ix = int(in.uv.x * 220.0f) - 110;
    int iy = int(in.uv.y * 220.0f) - 110;
    char4   ca = addsat(char4(char(ix), char(iy), 100, -100), char4(60, -60, 50, -50));
    uchar4  us = subsat(uchar4(uchar(in.uv.x * 255.0f), uchar(in.uv.y * 255.0f), 80u, 220u), uchar4(100u, 150u, 120u, 50u));
    short4  sa = addsat(short4(short(ix * 250), short(iy * 250), 25000, -25000), short4(15000, -15000, 15000, -15000));
    ushort4 wm = subsat(ushort4(ushort(in.uv.x * 60000.0f), ushort(in.uv.y * 60000.0f), 10000u, 50000u), ushort4(20000u, 30000u, 25000u, 10000u));
    return float4(saturate((float(ca.x) + 128.0f) / 255.0f * 0.5f + float(us.y) / 255.0f * 0.5f),
                  saturate((float(sa.x) + 32768.0f) / 65535.0f * 0.5f + float(wm.y) / 65535.0f * 0.5f),
                  saturate((float(ca.z) + 128.0f) / 255.0f * 0.5f + float(us.z) / 255.0f * 0.5f), 1.0f);
}

// ---- 1311: hadd, rhadd, absdiff on int4 & uint4 ----
fragment float4 fs_hadd_absdiff_w36(VOut in [[stage_in]]) {
    int4  a = int4(int(in.uv.x * 200.0f) - 100, int(in.uv.y * 200.0f) - 100, -45, 73);
    int4  b = int4(int(in.uv.y * 160.0f) - 80,  int(in.uv.x * 160.0f) - 80,   32, -28);
    int4  ha = hadd(a, b);
    int4  rh = rhadd(a, b);
    uint4 ad = absdiff(a, b);
    uint4 ua = uint4(uint(in.uv.x * 255.0f), uint(in.uv.y * 255.0f), 180u, 40u);
    uint4 ub = uint4(100u, 150u, 75u, 210u);
    uint4 uad = absdiff(ua, ub);
    return float4(saturate(float(ha.x + 100) / 200.0f * 0.5f + float(rh.y + 100) / 200.0f * 0.5f),
                  saturate(float(ad.x + ad.y) / 400.0f),
                  saturate(float(uad.x + uad.w) / 510.0f), 1.0f);
}

// ---- 1312: mulhi & madhi on int & uint ----
fragment float4 fs_mulhi_madhi_w36(VOut in [[stage_in]]) {
    int  sa = int(in.uv.x * 100000.0f) - 50000;
    int  sb = int(in.uv.y * 100000.0f) - 50000;
    int  sm = mulhi(sa * 1000, sb * 1000);
    uint ua = uint(in.uv.x * 60000.0f) * 65537u;
    uint ub = uint(in.uv.y * 60000.0f) * 65537u;
    uint um = mulhi(ua, ub);
    uint umad = madhi(ua, ub, 0x10000000u);
    return float4(saturate(float(sm) / 1000000.0f * 0.5f + 0.5f),
                  saturate(float(um >> 24u) / 255.0f),
                  saturate(float(umad >> 24u) / 255.0f), 1.0f);
}

// ---- 1313: pack/unpack unorm4x8, snorm4x8, unorm2x16, snorm2x16 (float) ----
fragment float4 fs_pack_unpack_f32_w36(VOut in [[stage_in]]) {
    float4 u4 = float4(in.uv.x, in.uv.y, 0.5f * (in.uv.x + in.uv.y), 0.75f);
    float4 s4 = u4 * 2.0f - 1.0f;
    uint p_u48 = pack_float_to_unorm4x8(u4);
    uint p_s48 = pack_float_to_snorm4x8(s4);
    uint p_u216 = pack_float_to_unorm2x16(u4.xy);
    uint p_s216 = pack_float_to_snorm2x16(s4.xy);
    float4 r_u48 = unpack_unorm4x8_to_float(p_u48);
    float4 r_s48 = unpack_snorm4x8_to_float(p_s48) * 0.5f + 0.5f;
    float2 r_u216 = unpack_unorm2x16_to_float(p_u216);
    float2 r_s216 = unpack_snorm2x16_to_float(p_s216) * 0.5f + 0.5f;
    return float4(saturate((r_u48.x + r_s48.x + r_u216.x + r_s216.x) * 0.25f),
                  saturate((r_u48.y + r_s48.y + r_u216.y + r_s216.y) * 0.25f),
                  saturate((r_u48.z + r_s48.z) * 0.5f), 1.0f);
}

// ---- 1314: pack/unpack snorm2x16, unorm2x16, unorm4x8 (half) ----
fragment float4 fs_pack_unpack_f16_w36(VOut in [[stage_in]]) {
    half4 h4 = half4(half(in.uv.x), half(in.uv.y), half(0.3f + 0.5f * in.uv.x), 0.8h);
    half2 hs = half2(h4.x * 2.0h - 1.0h, h4.y * 2.0h - 1.0h);
    uint p0 = pack_half_to_snorm2x16(hs);
    uint p1 = pack_half_to_unorm2x16(h4.xy);
    uint p2 = pack_half_to_unorm4x8(h4);
    half2 u0 = unpack_snorm2x16_to_half(p0) * 0.5h + 0.5h;
    half2 u1 = unpack_unorm2x16_to_half(p1);
    half4 u2 = unpack_unorm4x8_to_half(p2);
    return float4(saturate((float(u0.x) + float(u1.x) + float(u2.x)) / 3.0f),
                  saturate((float(u0.y) + float(u1.y) + float(u2.y)) / 3.0f),
                  saturate(float(u2.z)), 1.0f);
}

// ---- 1315: sincos(x, cos_out), exp10, log10, exp2, log2, rsqrt, powr ----
fragment float4 fs_sincos_exp10_w36(VOut in [[stage_in]]) {
    float c = 0.0f;
    float s = sincos(in.uv.x * 6.0f, c);
    float e10 = exp10(in.uv.x * 0.5f - 0.25f);
    float l10 = log10(1.0f + in.uv.y * 9.0f);
    float e2  = exp2(in.uv.y - 0.5f);
    float l2  = log2(1.0f + in.uv.x * 3.0f);
    float rs  = rsqrt(0.5f + in.uv.x * 2.0f);
    float pw  = powr(0.2f + in.uv.x * 0.8f, 1.5f + in.uv.y);
    return float4(saturate((s * 0.5f + 0.5f) * 0.5f + (c * 0.5f + 0.5f) * 0.5f),
                  saturate(e10 * 0.25f + l10 * 0.35f + pw * 0.4f),
                  saturate(e2 * 0.25f + l2 * 0.25f + rs * 0.3f), 1.0f);
}

// ---- 1316: Dynamic column & element indexing on float4x4 ----
fragment float4 fs_mat4_dyn_idx_w36(VOut in [[stage_in]], constant float4x4 &m [[buffer(0)]]) {
    uint c = min(uint(in.uv.x * 4.0f), 3u);
    uint r = min(uint(in.uv.y * 4.0f), 3u);
    float4 col = m[c];
    float elem = m[c][r];
    float4x4 loc = m;
    loc[r] = loc[r] * 0.5f + float4(0.25f);
    float elem2 = loc[r][c];
    return float4(saturate(col.x * 0.5f + elem * 0.5f),
                  saturate(col.y * 0.5f + elem2 * 0.5f),
                  saturate(col.z), 1.0f);
}

// ---- 1317: Local struct with nested array mutated in loop + [[noinline]] ----
struct ArrBoxW36 { float arr[4]; int tag; };
static __attribute__((noinline)) float sum_box_w36(ArrBoxW36 b) {
    float s = 0.0f;
    for (int i = 0; i < 4; ++i) s += b.arr[i];
    return s + float(b.tag) * 0.05f;
}
fragment float4 fs_local_struct_arr_w36(VOut in [[stage_in]]) {
    ArrBoxW36 box;
    box.tag = int(in.uv.x * 6.0f);
    for (int i = 0; i < 4; ++i) box.arr[i] = in.uv.x * 0.15f + in.uv.y * 0.1f + float(i) * 0.04f;
    uint idx = min(uint(in.uv.y * 4.0f), 3u);
    box.arr[idx] *= 1.5f;
    float total = sum_box_w36(box);
    return float4(saturate(total * 0.5f), saturate(box.arr[idx]), saturate(box.arr[3u - idx]), 1.0f);
}

// ---- 1318: do-while loop with continue + early return ----
fragment float4 fs_dowhile_early_ret_w36(VOut in [[stage_in]]) {
    int n = 1 + int(in.uv.x * 7.0f);
    int i = 0;
    float acc = 0.0f;
    do {
        ++i;
        if ((i & 1) == 0) continue;
        acc += 0.14f + in.uv.y * 0.05f;
        if (acc > 0.75f && in.uv.y > 0.5f) return float4(0.9f, saturate(acc), 0.2f, 1.0f);
    } while (i < n);
    return float4(saturate(acc), saturate(in.uv.y), 0.55f, 1.0f);
}

// ---- 1319: [[front_facing]] on CW vs CCW triangles ----
fragment float4 fs_front_facing_w36(VOut in [[stage_in]], bool ff [[front_facing]]) {
    return ff ? float4(0.2f, 0.88f, 0.35f, 1.0f) : float4(0.95f, 0.45f, 0.15f, 1.0f);
}

// ---- 1320: 2-attachment MRT + [[depth(any)]] ----
struct Mrt2DepthW36 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float  d  [[depth(any)]];
};
fragment Mrt2DepthW36 fs_mrt2_depth_w36(VOut in [[stage_in]]) {
    Mrt2DepthW36 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.35f, 1.0f);
    o.c1 = float4(1.0f - in.uv.x, 1.0f - in.uv.y, 0.65f, 1.0f);
    o.d  = 0.2f + 0.6f * in.uv.x;
    return o;
}
fragment float4 fs_mrt2_depth_comp_w36(VOut in [[stage_in]],
                                       texture2d<float> t0 [[texture(0)]],
                                       texture2d<float> t1 [[texture(1)]],
                                       depth2d<float>   td [[texture(2)]],
                                       sampler s [[sampler(0)]]) {
    float3 a = t0.sample(s, in.uv).rgb;
    float3 b = t1.sample(s, in.uv).rgb;
    float  d = td.sample(s, in.uv);
    return float4(saturate(a.r * 0.5f + d * 0.5f), saturate(b.g * 0.5f + a.g * 0.5f), saturate(b.b * 0.5f + d * 0.5f), 1.0f);
}

// ---- 1321: texture2d.sample(s, uv, int2(dx, dy)) ----
fragment float4 fs_sample_offset_w36(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 c = (in.uv.x < 0.5f) ? t.sample(s, in.uv, int2(2, -1)) : t.sample(s, in.uv, int2(-2, 1));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1322: texture2d.gather(s, uv, int2(1,-1), component::x/y/z/w) ----
fragment float4 fs_gather_all4_w36(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 uv = (floor(in.uv * 12.0f) + 0.5f) / 12.0f;
    float4 gx = t.gather(s, uv, int2(1, -1), component::x);
    float4 gy = t.gather(s, uv, int2(1, -1), component::y);
    float4 gz = t.gather(s, uv, int2(1, -1), component::z);
    float4 gw = t.gather(s, uv, int2(1, -1), component::w);
    return float4(saturate((gx.x + gx.y) * 0.5f),
                  saturate((gy.z + gy.w) * 0.5f),
                  saturate((gz.x + gw.w) * 0.5f), 1.0f);
}

// ---- 1323: texture2d_array sample with bias + int2 offset ----
fragment float4 fs_t2da_bias_off_w36(VOut in [[stage_in]], texture2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    return float4(saturate(t.sample(s, in.uv, sl, bias(1.0f), int2(1, 0)).rgb), 1.0f);
}

// ---- 1324: texturecube get_width(mip) & get_num_mip_levels() + sample ----
fragment float4 fs_cube_query_w36(VOut in [[stage_in]], texturecube<float> env [[texture(0)]], sampler s [[sampler(0)]]) {
    uint m = min(uint(in.uv.x * 3.0f), 2u);
    uint w = env.get_width(m);
    uint nm = env.get_num_mip_levels();
    float3 d = float3(1.0f, (in.uv.y - 0.5f) * 1.2f, (in.uv.x - 0.5f) * 1.2f);
    float3 c = env.sample(s, d, level(float(m))).rgb;
    return float4(saturate(c.r * 0.6f + float(w) / 32.0f * 0.4f),
                  saturate(c.g * 0.6f + float(nm) / 4.0f * 0.4f),
                  saturate(c.b), 1.0f);
}

// ---- 1325: R32Sint & RG32Sint RT write & read ----
fragment int4 fs_write_r32s_w36(VOut in [[stage_in]]) {
    return int4(int(in.uv.x * 100000.0f) - 50000, 0, 0, 1);
}
fragment int4 fs_write_rg32s_w36(VOut in [[stage_in]]) {
    return int4(int(in.uv.x * 80000.0f) - 40000, int(in.uv.y * 80000.0f) - 40000, 0, 1);
}
fragment float4 fs_read_r32s_rg32s_w36(VOut in [[stage_in]], texture2d<int> t0 [[texture(0)]], texture2d<int> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int4 a = t0.read(p), b = t1.read(p);
    return float4(saturate(float(a.r + 50000) / 100000.0f),
                  saturate(float(b.r + 40000) / 80000.0f),
                  saturate(float(b.g + 40000) / 80000.0f), 1.0f);
}

// ---- 1326: RGBA32Uint RT write & read ----
fragment uint4 fs_write_rgba32u_w36(VOut in [[stage_in]]) {
    return uint4(uint(in.uv.x * 200000.0f) + 1000u, uint(in.uv.y * 200000.0f) + 2000u,
                 uint((in.uv.x + in.uv.y) * 100000.0f), 1u);
}
fragment float4 fs_read_rgba32u_w36(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 v = t.read(p);
    return float4(saturate(float(v.r) / 202000.0f), saturate(float(v.g) / 203000.0f), saturate(float(v.b) / 200000.0f), 1.0f);
}

// ---- 1327: R8Unorm & RG8Unorm RT sample ----
fragment float4 fs_sample_r8_rg8_w36(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    float r = t0.sample(s, in.uv).r;
    float2 rg = t1.sample(s, in.uv).rg;
    return float4(saturate(r), saturate(rg.x), saturate(rg.y), 1.0f);
}

// ---- 1329: MirrorRepeat vs Repeat vs ClampToEdge across [-1, 2] ----
fragment float4 fs_addr_modes_w36(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],
                                  sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]], sampler s2 [[sampler(2)]]) {
    float2 uv = in.uv * 3.0f - 1.0f;
    float4 c = (in.uv.x < 0.33f) ? t.sample(s0, uv)
             : ((in.uv.x < 0.66f) ? t.sample(s1, uv) : t.sample(s2, uv));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1330: depth2d.read(uint2) + depth2d.gather_compare(s, uv, ref, int2(1,0)) ----
fragment float4 fs_depth_read_gcmp_w36(VOut in [[stage_in]], depth2d<float> dt [[texture(0)]], sampler s [[sampler(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    float d = dt.read(p);
    float2 uv = (floor(in.uv * 14.0f) + 0.5f) / 14.0f;
    float4 gc = dt.gather_compare(s, uv, 0.513f, int2(1, 0));
    float avg = (gc.x + gc.y + gc.z + gc.w) * 0.25f;
    return float4(saturate(d), saturate(avg), 0.35f, 1.0f);
}

// ---- 1331: Interleaved Float3 + Half4 + Int2 + UInt2 vertex attributes ----
struct VInMixW36 {
    float3 pos [[attribute(0)]];
    half4  hc  [[attribute(1)]];
    int2   si  [[attribute(2)]];
    uint2  ui  [[attribute(3)]];
};
vertex VOut vs_vfmt_mix_w36(VInMixW36 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos.xy, 0.0f, 1.0f);
    o.uv  = in.pos.xy * 0.5f + 0.5f;
    o.col = float4(saturate(float(in.hc.r) * 0.5f + float(in.si.x + 100) / 200.0f * 0.5f),
                   saturate(float(in.hc.g) * 0.5f + float(in.ui.x) / 200.0f * 0.5f),
                   saturate(float(in.hc.b) * 0.5f + float(in.si.y + 100) / 200.0f * 0.5f), 1.0f);
    return o;
}

// ---- 1337: Dual-source blending (color(0) index(0) & index(1)) ----
struct DualSrcOutW36 {
    float4 c0 [[color(0), index(0)]];
    float4 c1 [[color(0), index(1)]];
};
fragment DualSrcOutW36 fs_dual_src_w36(VOut in [[stage_in]]) {
    DualSrcOutW36 o;
    o.c0 = float4(0.95f, 0.25f, 0.85f, 1.0f);
    o.c1 = float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
    return o;
}

// ---- 1338: Clear & partial-draw RGBA16Uint ----
fragment uint4 fs_const_u16_w36(VOut in [[stage_in]]) {
    return uint4(900u, 300u, 700u, 1u);
}
fragment float4 fs_read_u16_w36(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.pos.x), 63u), min(uint(in.pos.y), 63u));
    uint4 v = t.read(p);
    return float4(saturate(float(v.r) / 1000.0f), saturate(float(v.g) / 1000.0f), saturate(float(v.b) / 1000.0f), 1.0f);
}

// ---- 1341: threadgroup atomic_int add/min/max with negatives ----
kernel void cs_tg_atomic_int_w36(device int *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_int acc[3];
    if (lid == 0u) {
        atomic_store_explicit(&acc[0], 0, memory_order_relaxed);
        atomic_store_explicit(&acc[1], 10000, memory_order_relaxed);
        atomic_store_explicit(&acc[2], -10000, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    int v = int(lid) * 7 - 100; // [-100 .. +117]
    atomic_fetch_add_explicit(&acc[0], v, memory_order_relaxed);
    atomic_fetch_min_explicit(&acc[1], v, memory_order_relaxed);
    atomic_fetch_max_explicit(&acc[2], v, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid == 0u) {
        out[0] = atomic_load_explicit(&acc[0], memory_order_relaxed);
        out[1] = atomic_load_explicit(&acc[1], memory_order_relaxed);
        out[2] = atomic_load_explicit(&acc[2], memory_order_relaxed);
    }
}

// ---- 1342: simd_shuffle & simd_shuffle_xor (4-thread TG) ----
kernel void cs_simd_shuf_w36(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    uint v = (lid + 1u) * 100u + lid;
    out[lid]      = simd_shuffle(v, 3u - lid);
    out[lid + 4u] = simd_shuffle_xor(v, 1u);
    out[lid + 8u] = simd_shuffle_xor(v, 2u);
}

// ---- 1343: simd_all, simd_any, simd_ballot (4-thread TG) ----
kernel void cs_simd_vote_w36(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    bool p_all = (lid < 4u);
    bool p_any = (lid == 2u);
    bool p_odd = ((lid & 1u) != 0u);
    uint ball  = uint(simd_vote::vote_t(simd_ballot(p_odd))) & 0xFu;
    if (lid == 0u) {
        out[0] = simd_all(p_all) ? 1u : 0u;
        out[1] = simd_all(p_any) ? 1u : 0u;
        out[2] = simd_any(p_any) ? 1u : 0u;
        out[3] = ball;
    }
}

// ---- 1344: Compute device pointer arithmetic + negative indexing ----
kernel void cs_ptr_arith_neg_w36(device const uint *src [[buffer(0)]],
                                 device uint       *dst [[buffer(1)]],
                                 uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    device const uint *p = src + 8;
    int off = int(gid) - 4; // -4..+3 -> accesses src[4..11]
    dst[gid] = p[off] + p[-1] + p[2];
}

// ---- 1345: Compute write RGBA8Uint & R16Sint storage textures ----
kernel void cs_write_u8_s16_w36(texture2d<uint, access::write> t0 [[texture(0)]],
                                texture2d<int,  access::write> t1 [[texture(1)]],
                                uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    t0.write(uint4(gid.x * 8u, gid.y * 8u, (gid.x ^ gid.y) * 7u, 255u), gid);
    t1.write(int4(int(gid.x) * 40 - 600, 0, 0, 1), gid);
}
fragment float4 fs_read_u8_s16_w36(VOut in [[stage_in]], texture2d<uint> t0 [[texture(0)]], texture2d<int> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    uint4 u = t0.read(p);
    int4  s = t1.read(p);
    return float4(float(u.r) / 255.0f, float(u.g) / 255.0f, saturate(float(s.r + 600) / 1280.0f), 1.0f);
}

// ---- 1346: Dynamic threadgroup memory via setThreadgroupMemoryLength ----
kernel void cs_dyn_tg_mem_w36(device uint       *out  [[buffer(0)]],
                              threadgroup uint  *smem [[threadgroup(0)]],
                              uint lid [[thread_position_in_threadgroup]]) {
    if (lid < 16u) smem[lid] = lid * lid + 3u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) out[lid] = smem[15u - lid] + smem[lid];
}

// ---- 1347: 2D multi-threadgroup IDs ----
kernel void cs_2d_tg_ids_w36(device uint *out [[buffer(0)]],
                             uint2 tgid [[threadgroup_position_in_grid]],
                             uint2 ltid [[thread_position_in_threadgroup]],
                             uint  lidx [[thread_index_in_threadgroup]],
                             uint2 ntgs [[threadgroups_per_grid]]) {
    uint idx = (tgid.y * ntgs.x + tgid.x) * 16u + lidx;
    if (idx < 96u) {
        out[idx] = tgid.x * 1000u + tgid.y * 100u + ltid.y * 10u + ltid.x + ntgs.x * 10000u + ntgs.y * 100000u;
    }
}

// ---- 1348: E2E Compute procedural mip0 + compute 2x2 downsample to mip1 ----
kernel void cs_gen_mip0_w36(texture2d<float, access::write> dst [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float chk = float(((gid.x >> 2u) + (gid.y >> 2u)) & 1u);
    dst.write(float4(chk * 0.8f + 0.1f, float(gid.x) / 31.0f, float(gid.y) / 31.0f, 1.0f), gid);
}
kernel void cs_downsample_mip1_w36(texture2d<float, access::read>  src [[texture(0)]],
                                   texture2d<float, access::write> dst [[texture(1)]],
                                   uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 16u || gid.y >= 16u) return;
    uint2 b = gid * 2u;
    float4 avg = (src.read(b) + src.read(b + uint2(1,0)) + src.read(b + uint2(0,1)) + src.read(b + uint2(1,1))) * 0.25f;
    dst.write(avg, gid);
}
fragment float4 fs_show_2mips_w36(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f) return float4(saturate(t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y)).rgb), 1.0f);
    return float4(saturate(t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y)).rgb), 1.0f);
}


// ============================================================================
// Wave 37 (1349..1388): 40 differential tests (1,400 TOTAL MILESTONE!)
// ============================================================================

// ---- 1349: Pure constant negative int4 fragment return ----
fragment int4 fs_const_neg_sint_w37(VOut in [[stage_in]]) {
    return int4(-450, 200, -150, 1);
}
fragment float4 fs_read_s16_w37(VOut in [[stage_in]], texture2d<int> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.pos.x), 63u), min(uint(in.pos.y), 63u));
    int4 v = t.read(p);
    return float4(saturate(float(v.r + 500) / 1000.0f),
                  saturate(float(v.g + 500) / 1000.0f),
                  saturate(float(v.b + 500) / 1000.0f), 1.0f);
}

// ---- 1350: Non-square float matrices (2x3, 3x2, 3x4, 4x3) ----
fragment float4 fs_nonsq_mats_w37(VOut in [[stage_in]]) {
    float2x3 m23 = float2x3(float3(0.6f, 0.2f, 0.1f), float3(0.1f, 0.7f, 0.2f));
    float3x2 m32 = transpose(m23);
    float3 v3 = m23 * float2(in.uv.x, in.uv.y);
    float2 v2 = m32 * v3;
    float3x4 m34 = float3x4(float4(0.5f, 0.1f, 0.0f, 0.1f),
                            float4(0.0f, 0.6f, 0.1f, 0.1f),
                            float4(0.1f, 0.0f, 0.7f, 0.1f));
    float4x3 m43 = transpose(m34);
    float4 v4 = m34 * float3(in.uv.x, in.uv.y, 0.5f);
    float3 w3 = m43 * v4;
    return float4(saturate(v2.x + w3.x), saturate(v2.y + w3.y), saturate(v3.z + w3.z), 1.0f);
}

// ---- 1351: Vector swizzle write & compound assign ----
fragment float4 fs_swizzle_write_w37(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x, in.uv.y, 0.2f, 0.8f);
    v.zw = v.yx * 0.5f + float2(0.1f);
    v.xz += float2(0.15f, 0.25f);
    v.wy = v.yw * 0.7f + float2(0.1f, 0.05f);
    return float4(saturate(v.x), saturate(v.y), saturate(v.z * 0.5f + v.w * 0.5f), 1.0f);
}

// ---- 1352: 64-bit long/ulong div & rem (signed negative & unsigned) ----
fragment float4 fs_i64_div_rem_w37(VOut in [[stage_in]]) {
    long  sa = long(int(in.uv.x * 200.0f) - 100) * 10000000ll + 12345ll;
    long  sb = long(int(in.uv.y * 12.0f) - 6) * 100000ll;
    if (sb == 0ll) sb = 300000ll;
    long  sq = sa / sb;
    long  sr = sa % sb;
    ulong ua = ulong(uint(in.uv.x * 1000.0f) + 50u) * 100000000ull + 77777ull;
    ulong ub = ulong(uint(in.uv.y * 50.0f) + 5u) * 1000000ull;
    ulong uq = ua / ub;
    ulong ur = ua % ub;
    return float4(saturate(float(int(sq) + 500) / 1000.0f),
                  saturate(float(int(sr / 10000ll) + 60) / 120.0f),
                  saturate(float(uint(uq & 0xFFu)) / 255.0f * 0.5f + float(uint((ur >> 12u) & 0xFFu)) / 255.0f * 0.5f), 1.0f);
}

// ---- 1353: select() on f32, i32, u32, half, float4, int4, uint4, half4 ----
fragment float4 fs_select_all_w37(VOut in [[stage_in]]) {
    bool  b  = (in.uv.x > 0.5f);
    bool4 b4 = bool4(in.uv.x > 0.25f, in.uv.y > 0.25f, in.uv.x < 0.75f, in.uv.y < 0.75f);
    float  sf = select(0.2f, 0.8f, b);
    int    si = select(-30, 60, b);
    uint   su = select(40u, 200u, !b);
    half   sh = select(0.3h, 0.9h, in.uv.y > 0.5f);
    float4 vf = select(float4(0.1f), float4(0.9f, 0.7f, 0.5f, 0.3f), b4);
    int4   vi = select(int4(-20), int4(80, 40, -10, 20), b4);
    uint4  vu = select(uint4(10u), uint4(180u, 120u, 90u, 60u), b4);
    half4  vh = select(half4(0.2h), half4(0.8h, 0.6h, 0.4h, 0.9h), b4);
    return float4(saturate((sf + vf.x + float(sh)) / 3.0f),
                  saturate((float(si + 50) / 150.0f + float(vi.y + 50) / 150.0f + float(vh.y)) / 3.0f),
                  saturate((float(su) / 255.0f + float(vu.z) / 255.0f + vf.z) / 3.0f), 1.0f);
}

// ---- 1354: fmod (neg), copysign, fma, fmax, fmin, fdim ----
fragment float4 fs_fmod_fdim_w37(VOut in [[stage_in]]) {
    float x = in.uv.x * 5.0f - 2.5f;
    float y = in.uv.y * 3.0f - 1.5f;
    float fm = fmod(x, (y >= 0.0f) ? (y + 0.3f) : (y - 0.3f));
    float cs = copysign(0.4f, x) + 0.5f;
    float fd = fdim(in.uv.x, in.uv.y);
    float mn = fmin(in.uv.x, in.uv.y);
    float mx = fmax(in.uv.x, in.uv.y);
    float fa = fma(mn, mx, 0.15f);
    return float4(saturate(fm * 0.4f + 0.5f), saturate(cs * 0.5f + fd * 0.5f), saturate(fa), 1.0f);
}

// ---- 1355: Function constants (370..372: bool, int, float) ----
constant bool  kFcEnableW37 [[function_constant(370)]];
constant int   kFcModeW37   [[function_constant(371)]];
constant float kFcScaleW37  [[function_constant(372)]];
fragment float4 fs_fconst_w37(VOut in [[stage_in]]) {
    float r = kFcEnableW37 ? (in.uv.x * kFcScaleW37) : 0.1f;
    float g = (kFcModeW37 == 2) ? (in.uv.y * 0.85f + 0.1f) : 0.2f;
    float b = saturate(float(kFcModeW37) * 0.25f + (kFcEnableW37 ? 0.2f : 0.0f));
    return float4(saturate(r), saturate(g), b, 1.0f);
}

// ---- 1356: 8-way if/else-if ladder with 3 distinct PHI vars ----
fragment float4 fs_if_ladder8_w37(VOut in [[stage_in]]) {
    int bin = min(int(in.uv.x * 8.0f), 7);
    float3 c; int k; float s;
    if      (bin == 0) { c = float3(0.9f, 0.1f, 0.1f); k = 1; s = 0.2f; }
    else if (bin == 1) { c = float3(0.9f, 0.5f, 0.1f); k = 2; s = 0.3f; }
    else if (bin == 2) { c = float3(0.9f, 0.9f, 0.1f); k = 3; s = 0.4f; }
    else if (bin == 3) { c = float3(0.2f, 0.9f, 0.2f); k = 4; s = 0.5f; }
    else if (bin == 4) { c = float3(0.1f, 0.8f, 0.8f); k = 5; s = 0.6f; }
    else if (bin == 5) { c = float3(0.2f, 0.3f, 0.9f); k = 6; s = 0.7f; }
    else if (bin == 6) { c = float3(0.7f, 0.2f, 0.9f); k = 7; s = 0.8f; }
    else               { c = float3(0.9f, 0.2f, 0.6f); k = 8; s = 0.9f; }
    return float4(saturate(c.r * s + 0.1f), saturate(c.g * (float(k) / 8.0f)), saturate(c.b), 1.0f);
}

// ---- 1357: for loop with switch + continue inside ----
fragment float4 fs_loop_switch_cont_w37(VOut in [[stage_in]]) {
    int base = int(in.uv.x * 4.0f);
    float r = 0.0f, g = 0.0f, b = 0.0f;
    for (int i = 0; i < 6; ++i) {
        int tag = (base + i) & 3;
        switch (tag) {
            case 0: r += 0.22f; break;
            case 1: g += 0.22f; continue;
            case 2: b += 0.22f; break;
            default: r += 0.08f; g += 0.08f; break;
        }
        b += 0.05f;
    }
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 1358: Global 2D constant LUT array ----
constant float4 kLut2DW37[4][4] = {
    { float4(0.9,0.1,0.1,1), float4(0.8,0.3,0.1,1), float4(0.7,0.5,0.2,1), float4(0.6,0.7,0.2,1) },
    { float4(0.2,0.9,0.2,1), float4(0.2,0.8,0.4,1), float4(0.2,0.7,0.6,1), float4(0.2,0.6,0.8,1) },
    { float4(0.2,0.2,0.9,1), float4(0.4,0.2,0.8,1), float4(0.6,0.2,0.7,1), float4(0.8,0.2,0.6,1) },
    { float4(0.9,0.8,0.2,1), float4(0.8,0.9,0.4,1), float4(0.6,0.8,0.9,1), float4(0.9,0.9,0.9,1) },
};
fragment float4 fs_global_2d_lut_w37(VOut in [[stage_in]]) {
    uint ix = min(uint(in.uv.x * 4.0f), 3u);
    uint iy = min(uint(in.uv.y * 4.0f), 3u);
    return kLut2DW37[iy][ix];
}

// ---- 1359: packed_float3 device buffer (12-byte unaligned stride) ----
fragment float4 fs_packed_f3_buf_w37(VOut in [[stage_in]], device const packed_float3 *buf [[buffer(0)]]) {
    uint i = min(uint(in.uv.x * 8.0f), 7u);
    uint j = min(uint(in.uv.y * 8.0f), 7u);
    float3 a = float3(buf[i]);
    float3 b = float3(buf[j]);
    return float4(saturate(a * 0.5f + b * 0.5f), 1.0f);
}

// ---- 1360: 3-attachment ALL-integer MRT (RGBA16Uint + RGBA16Sint + R32Uint) ----
struct Mrt3IntW37 {
    uint4 c0 [[color(0)]];
    int4  c1 [[color(1)]];
    uint4 c2 [[color(2)]];
};
fragment Mrt3IntW37 fs_mrt3_all_int_w37(VOut in [[stage_in]]) {
    Mrt3IntW37 o;
    o.c0 = uint4(uint(in.uv.x * 800.0f), uint(in.uv.y * 800.0f), 300u, 1u);
    o.c1 = int4(int(in.uv.x * 800.0f) - 400, int(in.uv.y * 800.0f) - 400, -200, 1);
    o.c2 = uint4(uint((in.uv.x + in.uv.y) * 50000.0f), 0u, 0u, 1u);
    return o;
}
fragment float4 fs_mrt3_int_comp_w37(VOut in [[stage_in]],
                                     texture2d<uint> t0 [[texture(0)]],
                                     texture2d<int>  t1 [[texture(1)]],
                                     texture2d<uint> t2 [[texture(2)]]) {
    uint2 p = uint2(min(uint(in.pos.x), 63u), min(uint(in.pos.y), 63u));
    uint4 a = t0.read(p);
    int4  b = t1.read(p);
    uint4 c = t2.read(p);
    return float4(saturate(float(a.r) / 1600.0f + float(b.r + 400) / 1600.0f),
                  saturate(float(a.g) / 1600.0f + float(b.g + 400) / 1600.0f),
                  saturate(float(c.r) / 100000.0f * 0.5f + float(b.b + 400) / 800.0f * 0.5f), 1.0f);
}

// ---- 1361: depth2d.sample_compare with level(0) & int2(1,-1) offset ----
fragment float4 fs_depth_cmp_off_w37(VOut in [[stage_in]], depth2d<float> dt [[texture(0)]], sampler s [[sampler(0)]]) {
    float c0 = dt.sample_compare(s, in.uv, 0.513f, level(0u));
    float c1 = dt.sample_compare(s, in.uv, 0.513f, int2(1, -1));
    return float4(saturate(c0), saturate(c1), 0.35f, 1.0f);
}

// ---- 1362: depth2d_array sample_compare across 3 slices ----
fragment float4 fs_depth_arr_cmp_w37(VOut in [[stage_in]], depth2d_array<float> dt [[texture(0)]], sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float c = dt.sample_compare(s, in.uv, sl, 0.513f);
    return float4(saturate(c), float(sl) * 0.35f + 0.15f, saturate(1.0f - c), 1.0f);
}

// ---- 1363: depthcube sample across 6 faces ----
fragment float4 fs_depth_cube_w37(VOut in [[stage_in]], depthcube<float> dc [[texture(0)]], sampler s [[sampler(0)]]) {
    uint col = min(uint(in.uv.x * 3.0f), 2u);
    uint row = min(uint(in.uv.y * 2.0f), 1u);
    uint face = row * 3u + col;
    float u = (fract(in.uv.x * 3.0f) * 2.0f - 1.0f) * 0.7f;
    float v = (fract(in.uv.y * 2.0f) * 2.0f - 1.0f) * 0.7f;
    float3 d;
    if      (face == 0u) d = float3( 1.0f, -v, -u);
    else if (face == 1u) d = float3(-1.0f, -v,  u);
    else if (face == 2u) d = float3(    u,  1.0f,  v);
    else if (face == 3u) d = float3(    u, -1.0f, -v);
    else if (face == 4u) d = float3(    u, -v,  1.0f);
    else                 d = float3(   -u, -v, -1.0f);
    float dep = dc.sample(s, d);
    return float4(saturate(dep), saturate(1.0f - dep), 0.4f, 1.0f);
}

// ---- 1364: R32Float, RG32Float, RGBA32Float RT sample ----
fragment float4 fs_sample_f32_3_w37(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    texture2d<float> t2 [[texture(2)]],
                                    sampler s [[sampler(0)]]) {
    float  r  = t0.sample(s, in.uv).r * 0.5f + 0.5f;
    float2 rg = t1.sample(s, in.uv).rg * 0.5f + 0.5f;
    float3 c  = t2.sample(s, in.uv).rgb * 0.5f + 0.5f;
    return float4(saturate(r * 0.5f + c.r * 0.5f), saturate(rg.x * 0.5f + c.g * 0.5f), saturate(rg.y * 0.5f + c.b * 0.5f), 1.0f);
}

// ---- 1365: R8Uint & RG8Uint RT write & read ----
fragment uint4 fs_write_r8u_w37(VOut in [[stage_in]]) { return uint4(uint(in.uv.x * 240.0f) + 5u, 0u, 0u, 1u); }
fragment uint4 fs_write_rg8u_w37(VOut in [[stage_in]]) { return uint4(uint(in.uv.x * 240.0f), uint(in.uv.y * 240.0f), 0u, 1u); }
fragment float4 fs_read_r8u_rg8u_w37(VOut in [[stage_in]], texture2d<uint> t0 [[texture(0)]], texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    return float4(float(t0.read(p).r) / 255.0f, float(t1.read(p).r) / 255.0f, float(t1.read(p).g) / 255.0f, 1.0f);
}

// ---- 1366: R16Sint & RG16Uint RT write & read ----
fragment int4 fs_write_r16s_w37(VOut in [[stage_in]]) { return int4(int(in.uv.x * 2000.0f) - 1000, 0, 0, 1); }
fragment uint4 fs_write_rg16u_w37(VOut in [[stage_in]]) { return uint4(uint(in.uv.x * 2000.0f), uint(in.uv.y * 2000.0f), 0u, 1u); }
fragment float4 fs_read_r16s_rg16u_w37(VOut in [[stage_in]], texture2d<int> t0 [[texture(0)]], texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    return float4(saturate(float(t0.read(p).r + 1000) / 2000.0f),
                  saturate(float(t1.read(p).r) / 2000.0f),
                  saturate(float(t1.read(p).g) / 2000.0f), 1.0f);
}

// ---- 1367: Two swizzle views side-by-side ----
fragment float4 fs_swizzle_pair_w37(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    return float4(saturate(in.uv.x < 0.5f ? t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y)).rgb
                                          : t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y)).rgb), 1.0f);
}

// ---- 1368: 3D texture explicit LOD (mip 0 vs mip 1) ----
fragment float4 fs_tex3d_lod_w37(VOut in [[stage_in]], texture3d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.5f) ? 0.0f : 1.0f;
    float u = fract(in.uv.x * 2.0f);
    return float4(saturate(t.sample(s, float3(u, in.uv.y, 0.5f), level(lod)).rgb), 1.0f);
}

// ---- 1369: texture1d Repeat vs ClampToEdge ----
fragment float4 fs_tex1d_addr_w37(VOut in [[stage_in]], texture1d<float> t [[texture(0)]], sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]]) {
    float u = in.uv.x * 2.0f - 0.5f;
    return float4(saturate((in.uv.y < 0.5f ? t.sample(s0, u) : t.sample(s1, u)).rgb), 1.0f);
}

// ---- 1370: 2-attachment MSAA resolve MRT ----
struct Mrt2ColW37 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; };
fragment Mrt2ColW37 fs_mrt2_msaa_w37(VOut in [[stage_in]]) {
    Mrt2ColW37 o;
    o.c0 = float4(0.9f, 0.3f, 0.2f, 1.0f);
    o.c1 = float4(0.2f, 0.4f, 0.95f, 1.0f);
    return o;
}

// ---- 1371: Float4 + Half2 + UChar4Normalized + UShort4Normalized ----
struct VInMixW37 {
    float4 pos  [[attribute(0)]];
    half2  h2   [[attribute(1)]];
    float4 uc4n [[attribute(2)]];
    float4 us4n [[attribute(3)]];
};
vertex VOut vs_vfmt_norm4_w37(VInMixW37 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos.xy, 0.0f, 1.0f);
    o.uv  = in.pos.xy * 0.5f + 0.5f;
    o.col = float4(saturate(float(in.h2.x) * 0.5f + in.uc4n.r * 0.5f),
                   saturate(float(in.h2.y) * 0.5f + in.us4n.g * 0.5f),
                   saturate(in.uc4n.b * 0.5f + in.us4n.b * 0.5f), 1.0f);
    return o;
}

// ---- 1379: device atomic_int signed min/max ----
kernel void cs_dev_atomic_sminmax_w37(device atomic_int *out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= 32u) return;
    int v = int(gid) * 11 - 170; // [-170 .. +171]
    atomic_fetch_min_explicit(&out[0], v, memory_order_relaxed);
    atomic_fetch_max_explicit(&out[1], v, memory_order_relaxed);
}

// ---- 1380: 32-element TG Blelloch-style inclusive prefix sum ----
kernel void cs_tg_prefix32_w37(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uint s[32];
    s[lid] = lid + 1u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint stride = 1u; stride < 32u; stride <<= 1u) {
        uint addv = (lid >= stride) ? s[lid - stride] : 0u;
        threadgroup_barrier(mem_flags::mem_threadgroup);
        s[lid] += addv;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out[lid] = s[lid];
}

// ---- 1381: simd_shuffle_up & simd_shuffle_down (4-thread TG) ----
kernel void cs_simd_updown_w37(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    uint v = (lid + 1u) * 50u;
    uint up = simd_shuffle_up(v, 1u);
    uint dn = simd_shuffle_down(v, 1u);
    out[lid]      = (lid > 0u) ? up : 999u;
    out[lid + 4u] = (lid < 3u) ? dn : 888u;
}

// ---- 1382: simd_prefix_inclusive_product & exclusive_product (4-thread TG) ----
kernel void cs_simd_pprod_w37(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    uint  uv = lid + 2u; // 2, 3, 4, 5
    float fv = float(lid + 1u); // 1, 2, 3, 4
    out[lid]       = simd_prefix_inclusive_product(uv);
    out[lid + 4u]  = simd_prefix_exclusive_product(uv);
    out[lid + 8u]  = uint(simd_prefix_inclusive_product(fv) + 0.5f);
    out[lid + 12u] = uint(simd_prefix_exclusive_product(fv) + 0.5f);
}

// ---- 1383: Compute function constant specialization ----
constant uint kCsModeW37 [[function_constant(373)]];
kernel void cs_fconst_mode_w37(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    out[gid] = (kCsModeW37 == 1u) ? (gid * 10u + 3u) : (gid * 100u + 7u);
}

// ---- 1384: Compute read_write RGBA16Float in-place ----
kernel void cs_rw_rgba16f_w37(texture2d<float, access::read_write> t [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float4 c = t.read(gid);
    t.write(float4(c.b * 0.8f + 0.1f, c.r * 0.8f + 0.1f, c.g * 0.8f + 0.1f, 1.0f), gid);
}

// ---- 1385: Compute write R32Sint & RG32Uint ----
kernel void cs_write_r32s_rg32u_w37(texture2d<int,  access::write> t0 [[texture(0)]],
                                    texture2d<uint, access::write> t1 [[texture(1)]],
                                    uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    t0.write(int4(int(gid.x) * 1000 - 15000, 0, 0, 1), gid);
    t1.write(uint4(gid.x * 1200u, gid.y * 1200u, 0u, 1u), gid);
}
fragment float4 fs_read_r32s_rg32u_w37(VOut in [[stage_in]], texture2d<int> t0 [[texture(0)]], texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    return float4(saturate(float(t0.read(p).r + 15000) / 32000.0f),
                  saturate(float(t1.read(p).r) / 38000.0f),
                  saturate(float(t1.read(p).g) / 38000.0f), 1.0f);
}

// ---- 1387: Compute 3x3 Gaussian blur ----
kernel void cs_blur3x3_w37(texture2d<float, access::read>  src [[texture(0)]],
                           texture2d<float, access::write> dst [[texture(1)]],
                           uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float w[3] = { 0.25f, 0.5f, 0.25f };
    float4 acc = float4(0.0f);
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            uint2 p = uint2(uint(clamp(int(gid.x) + dx, 0, 31)), uint(clamp(int(gid.y) + dy, 0, 31)));
            acc += src.read(p) * (w[dy + 1] * w[dx + 1]);
        }
    }
    dst.write(float4(acc.rgb, 1.0f), gid);
}

// ---- 1388: E2E 3-pass Bloom (HDR scene -> compute bright+blur -> tone-mapped composite) ----
fragment float4 fs_hdr_scene_w37(VOut in [[stage_in]]) {
    float2 d = in.uv - float2(0.5f, 0.5f);
    float r2 = dot(d, d);
    float3 base = float3(0.15f + 0.3f * in.uv.x, 0.2f + 0.3f * in.uv.y, 0.35f);
    float3 sun  = (r2 < 0.04f) ? float3(3.0f, 2.2f, 0.8f) : float3(0.0f);
    return float4(base + sun, 1.0f);
}
kernel void cs_bloom_extract_blur_w37(texture2d<float, access::read>  src [[texture(0)]],
                                      texture2d<float, access::write> dst [[texture(1)]],
                                      uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 64u || gid.y >= 64u) return;
    float3 acc = float3(0.0f);
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            uint2 p = uint2(uint(clamp(int(gid.x) + dx, 0, 63)), uint(clamp(int(gid.y) + dy, 0, 63)));
            float3 c = src.read(p).rgb;
            acc += max(c - float3(1.0f), float3(0.0f));
        }
    }
    dst.write(float4(acc / 25.0f, 1.0f), gid);
}
fragment float4 fs_bloom_comp_w37(VOut in [[stage_in]],
                                  texture2d<float> scene [[texture(0)]],
                                  texture2d<float> bloom [[texture(1)]],
                                  sampler s [[sampler(0)]]) {
    float3 hdr = scene.sample(s, in.uv).rgb + bloom.sample(s, in.uv).rgb * 0.8f;
    float3 ldr = hdr / (hdr + float3(1.0f)); // Reinhard tone mapping
    return float4(saturate(ldr), 1.0f);
}


// ============================================================================
// Wave 38 (1389..1428): 40 differential tests (1,440 total)
// ============================================================================

// ---- 1389: Narrow int vector bitwise ~, &, |, ^ ----
fragment float4 fs_narrow_bitwise_w38(VOut in [[stage_in]]) {
    uchar4  u0 = uchar4(uchar(in.uv.x * 255.0f), uchar(in.uv.y * 255.0f), 0x5Au, 0xA5u);
    uchar4  un = ~u0;
    uchar4  ub = (u0 & uchar4(0xF0u)) | (un ^ uchar4(0x0Fu));
    ushort4 w0 = ushort4(ushort(in.uv.x * 65535.0f), ushort(in.uv.y * 65535.0f), 0x1234u, 0xABCDu);
    ushort4 wn = ~w0;
    char4   c0 = char4(char(int(in.uv.x * 200.0f) - 100), char(int(in.uv.y * 200.0f) - 100), 42, -42);
    char4   cn = ~c0;
    return float4(saturate(float(ub.x) / 255.0f * 0.5f + float(un.y) / 255.0f * 0.5f),
                  saturate(float(wn.x) / 65535.0f * 0.5f + float(wn.y) / 65535.0f * 0.5f),
                  saturate((float(cn.x) + 128.0f) / 255.0f * 0.5f + (float(cn.y) + 128.0f) / 255.0f * 0.5f), 1.0f);
}

// ---- 1390: Mixed vector constructors & shuffles ----
fragment float4 fs_vec_concat_shuf_w38(VOut in [[stage_in]]) {
    float2 f2 = in.uv;
    float4 f4 = float4(f2.yx, f2.xy);
    int2   i2 = int2(int(in.uv.x * 100.0f) - 50, int(in.uv.y * 100.0f) - 50);
    int4   i4 = int4(i2, i2.yx);
    uint3  u3 = uint3(uint(in.uv.x * 200.0f), uint(in.uv.y * 200.0f), 120u);
    uint4  u4 = uint4(u3.zxy, 7u);
    half2  h2 = half2(half(in.uv.x), half(in.uv.y));
    half4  h4 = half4(h2.yy, h2.xx);
    return float4(saturate(f4.x * 0.5f + float(h4.z) * 0.5f),
                  saturate(float(i4.z + 50) / 100.0f * 0.5f + float(u4.y) / 255.0f * 0.5f),
                  saturate(f4.w * 0.5f + float(u4.x) / 255.0f * 0.5f), 1.0f);
}

// ---- 1391: acos, asin, atan, sinpi, cospi, tanpi ----
fragment float4 fs_invtrig_pi_w38(VOut in [[stage_in]]) {
    float x = in.uv.x * 1.6f - 0.8f;
    float y = in.uv.y * 1.6f - 0.8f;
    float r = (acos(x) / 3.14159265f) * 0.5f + (asin(y) / 3.14159265f + 0.5f) * 0.5f;
    float g = (atan(x * 2.0f) / 3.14159265f + 0.5f) * 0.5f + (sinpi(x) * 0.5f + 0.5f) * 0.5f;
    float b = (cospi(y) * 0.5f + 0.5f) * 0.5f + saturate(tanpi(x * 0.4f) * 0.25f + 0.5f) * 0.5f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// ---- 1392: floor, ceil, trunc, fract, sign, abs on half4 ----
fragment float4 fs_half4_round_w38(VOut in [[stage_in]]) {
    half4 h = half4(half(in.uv.x * 4.0f - 2.0f), half(in.uv.y * 4.0f - 2.0f),
                    half((in.uv.x - in.uv.y) * 3.0f), half(in.uv.x * 2.5f - 1.25f));
    half4 fl = floor(h);
    half4 ce = ceil(h);
    half4 tr = trunc(h);
    half4 fr = fract(h);
    half4 sg = sign(h);
    half4 ab = abs(h);
    return float4(saturate((float(fl.x) + float(ce.y) + 4.0f) / 8.0f),
                  saturate((float(tr.z) + 3.0f) / 6.0f * 0.5f + float(fr.w) * 0.5f),
                  saturate((float(sg.x) * 0.25f + 0.25f) + float(ab.y) * 0.25f), 1.0f);
}

// ---- 1393: distance, reflect, refract, faceforward, cross on float3 ----
fragment float4 fs_geom_f3_w38(VOut in [[stage_in]]) {
    float3 a = normalize(float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.8f));
    float3 n = normalize(float3(0.2f, -0.3f, 1.0f));
    float  d = distance(a, n);
    float3 rf = reflect(-a, n);
    float3 rr = refract(-a, n, 0.75f);
    float3 ff = faceforward(n, -a, n);
    float3 cr = cross(a, n);
    return float4(saturate(d * 0.5f + rf.x * 0.25f + 0.25f),
                  saturate(rr.y * 0.5f + 0.5f),
                  saturate(ff.z * 0.4f + cr.z * 0.3f + 0.3f), 1.0f);
}

// ---- 1394: Scalar min/max/clamp on int, uint, short, ushort, char, uchar ----
fragment float4 fs_scalar_minmax_all_w38(VOut in [[stage_in]]) {
    int    si = clamp(int(in.uv.x * 200.0f) - 100, -40, 50);
    uint   su = min(max(uint(in.uv.y * 255.0f), 30u), 210u);
    short  ss = clamp(short(int(in.uv.x * 4000.0f) - 2000), short(-900), short(1100));
    ushort sw = min(ushort(in.uv.y * 5000.0f), ushort(3000));
    char   sc = max(char(int(in.uv.x * 200.0f) - 100), char(-35));
    uchar  uc = clamp(uchar(in.uv.y * 255.0f), uchar(40), uchar(200));
    return float4(saturate(float(si + 40) / 90.0f * 0.5f + float(su) / 255.0f * 0.5f),
                  saturate(float(ss + 900) / 2000.0f * 0.5f + float(sw) / 3000.0f * 0.5f),
                  saturate(float(sc + 35) / 135.0f * 0.5f + float(uc) / 255.0f * 0.5f), 1.0f);
}

// ---- 1395: Local array of int4 & half4 dynamically read & written ----
fragment float4 fs_local_i4_h4_arr_w38(VOut in [[stage_in]]) {
    int4  ia[4];
    half4 ha[4];
    for (int i = 0; i < 4; ++i) {
        ia[i] = int4(i * 20 - 30, i * 15, 50 - i * 10, 1);
        ha[i] = half4(half(in.uv.x * 0.5f + float(i) * 0.1f), half(in.uv.y * 0.5f + float(i) * 0.1f), 0.5h, 1.0h);
    }
    uint k = min(uint(in.uv.x * 4.0f), 3u);
    uint j = min(uint(in.uv.y * 4.0f), 3u);
    ia[k] = ia[k] + int4(10, -5, 15, 0);
    ha[j] = ha[j] * 0.8h + half4(0.1h);
    return float4(saturate(float(ia[k].x + 50) / 120.0f),
                  saturate(float(ha[j].x + ha[j].y) * 0.6f),
                  saturate(float(ia[j].z) / 80.0f), 1.0f);
}

// ---- 1396: 3-level nested constant struct with arrays & half4 ----
struct LeafW38 { float2 xy; half4 tint; };
struct MidW38  { LeafW38 leaves[2]; int flag; int pad; };
struct RootW38 { MidW38 mids[2]; float gain; float pad[3]; };
fragment float4 fs_nested_cbuf_w38(VOut in [[stage_in]], constant RootW38 &root [[buffer(0)]]) {
    uint m = (in.uv.x >= 0.5f) ? 1u : 0u;
    uint l = (in.uv.y >= 0.5f) ? 1u : 0u;
    LeafW38 lf = root.mids[m].leaves[l];
    float k = (root.mids[m].flag != 0) ? root.gain : 0.5f;
    return float4(saturate(lf.xy.x * k + float(lf.tint.r) * 0.4f),
                  saturate(lf.xy.y * k + float(lf.tint.g) * 0.4f),
                  saturate(float(lf.tint.b) * k), 1.0f);
}

// ---- 1397: Fragment atomic_fetch_add + SSBO store + color output ----
fragment float4 fs_frag_atomic_ssbo_w38(VOut in [[stage_in]],
                                        device atomic_uint *cnt [[buffer(0)]],
                                        device uint        *out [[buffer(1)]]) {
    uint px = min(uint(in.pos.x), 63u);
    uint py = min(uint(in.pos.y), 63u);
    if (px < 16u && py < 16u) {
        atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
        out[py * 16u + px] = py * 100u + px + 1u;
    }
    return float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
}

// ---- 1398: while loop with dynamic break + checkerboard discard_fragment ----
fragment float4 fs_while_discard_w38(VOut in [[stage_in]]) {
    int gx = int(in.uv.x * 8.0f), gy = int(in.uv.y * 8.0f);
    if (((gx + gy) & 1) == 0 && gx >= 2 && gx <= 5 && gy >= 2 && gy <= 5) discard_fragment();
    int i = 0;
    float s = 0.0f;
    while (i < 10) {
        s += 0.11f;
        if (s > in.uv.x + 0.15f) break;
        ++i;
    }
    return float4(saturate(s), saturate(in.uv.y), saturate(float(i) / 10.0f), 1.0f);
}

// ---- 1399: Vertex->Fragment struct with 6 varyings (mixed float & flat int/uint) ----
struct VOut6W38 {
    float4 pos [[position]];
    float4 v0;
    float3 v1;
    float2 v2;
    float  v3;
    int2   fi2 [[flat]];
    uint4  fu4 [[flat]];
};
vertex VOut6W38 vs_6varyings_w38(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };
    VOut6W38 o;
    o.pos = float4(p[vid], 0, 1);
    float2 uv = p[vid] * 0.5f + 0.5f;
    o.v0 = float4(uv.x, uv.y, 0.4f, 1.0f);
    o.v1 = float3(1.0f - uv.x, 0.5f, uv.y);
    o.v2 = uv;
    o.v3 = uv.x * 0.5f + 0.25f;
    o.fi2 = int2(-30, 70);
    o.fu4 = uint4(120u, 200u, 80u, 1u);
    return o;
}
fragment float4 fs_6varyings_w38(VOut6W38 in [[stage_in]]) {
    return float4(saturate(in.v0.x * 0.4f + in.v1.x * 0.3f + float(in.fi2.x + 50) / 150.0f * 0.3f),
                  saturate(in.v0.y * 0.4f + in.v2.y * 0.3f + float(in.fu4.y) / 255.0f * 0.3f),
                  saturate(in.v3 * 0.5f + float(in.fu4.z) / 255.0f * 0.5f), 1.0f);
}

// ---- 1400: 4-attachment MRT in scrambled order (sint, float16, uint, unorm8) ----
struct Mrt4ScrambledW38 {
    int4   c0 [[color(0)]];
    float4 c1 [[color(1)]];
    uint4  c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment Mrt4ScrambledW38 fs_mrt4_scrambled_w38(VOut in [[stage_in]]) {
    Mrt4ScrambledW38 o;
    o.c0 = int4(int(in.uv.x * 800.0f) - 400, int(in.uv.y * 800.0f) - 400, -150, 1);
    o.c1 = float4(in.uv.x * 2.0f - 0.5f, in.uv.y * 2.0f - 0.5f, 0.8f, 1.0f);
    o.c2 = uint4(uint(in.uv.x * 900.0f), uint(in.uv.y * 900.0f), 350u, 1u);
    o.c3 = float4(1.0f - in.uv.x, 1.0f - in.uv.y, 0.6f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_scrambled_comp_w38(VOut in [[stage_in]],
                                           texture2d<int>   t0 [[texture(0)]],
                                           texture2d<float> t1 [[texture(1)]],
                                           texture2d<uint>  t2 [[texture(2)]],
                                           texture2d<float> t3 [[texture(3)]],
                                           sampler s [[sampler(0)]]) {
    uint2 p = uint2(min(uint(in.pos.x), 63u), min(uint(in.pos.y), 63u));
    int4   a = t0.read(p);
    float4 b = t1.sample(s, in.uv);
    uint4  c = t2.read(p);
    float4 d = t3.sample(s, in.uv);
    return float4(saturate(float(a.r + 400) / 3200.0f + saturate(b.r * 0.5f + 0.25f) * 0.25f + float(c.r) / 3600.0f + d.r * 0.25f),
                  saturate(float(a.g + 400) / 3200.0f + saturate(b.g * 0.5f + 0.25f) * 0.25f + float(c.g) / 3600.0f + d.g * 0.25f),
                  saturate(float(a.b + 400) / 1600.0f + b.b * 0.2f + float(c.b) / 1800.0f + d.b * 0.2f), 1.0f);
}

// ---- 1401: texture2d sample with diagonal gradient2d ----
fragment float4 fs_diag_grad_w38(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float k = (in.uv.x < 0.5f) ? 0.03f : 0.14f;
    return float4(saturate(t.sample(s, in.uv, gradient2d(float2(k, k * 0.5f), float2(-k * 0.5f, k))).rgb), 1.0f);
}

// ---- 1402: texture2d_array read across 3 slices x 3 mips ----
fragment float4 fs_t2da_read_mips_w38(VOut in [[stage_in]], texture2d_array<float> t [[texture(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    uint m  = min(uint(in.uv.y * 3.0f), 2u);
    uint sz = 16u >> m;
    uint2 p = uint2(min(uint(fract(in.uv.x * 3.0f) * float(sz)), sz - 1u),
                    min(uint(fract(in.uv.y * 3.0f) * float(sz)), sz - 1u));
    return float4(saturate(t.read(p, sl, m).rgb), 1.0f);
}

// ---- 1403: texturecube sample with bias & gradientcube ----
fragment float4 fs_cube_bias_grad_w38(VOut in [[stage_in]], texturecube<float> env [[texture(0)]], sampler s [[sampler(0)]]) {
    float3 d = float3(1.0f, (in.uv.y - 0.5f) * 1.2f, (in.uv.x - 0.5f) * 1.2f);
    float4 c = (in.uv.x < 0.5f)
        ? env.sample(s, d, bias(1.5f))
        : env.sample(s, d, gradientcube(float3(0.0f, 0.2f, 0.0f), float3(0.0f, 0.0f, 0.2f)));
    return float4(saturate(c.rgb), 1.0f);
}

// ---- 1404: texturecube_array sample 2 cubes (12 slices) ----
fragment float4 fs_cube_arr_w38(VOut in [[stage_in]], texturecube_array<float> env [[texture(0)]], sampler s [[sampler(0)]]) {
    uint cube_idx = (in.uv.x < 0.5f) ? 0u : 1u;
    float u = (fract(in.uv.x * 2.0f) * 2.0f - 1.0f) * 0.7f;
    float v = (in.uv.y * 2.0f - 1.0f) * 0.7f;
    float3 d = (in.uv.y < 0.5f) ? float3(1.0f, -v, -u) : float3(-1.0f, -v, u);
    return float4(saturate(env.sample(s, d, cube_idx).rgb), 1.0f);
}

// ---- 1406/1407: Sample R/RG snorm pair ----
fragment float4 fs_sample_snorm_pair_w38(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    float  r  = t0.sample(s, in.uv).r * 0.5f + 0.5f;
    float2 rg = t1.sample(s, in.uv).rg * 0.5f + 0.5f;
    return float4(saturate(r), saturate(rg.x), saturate(rg.y), 1.0f);
}

// ---- 1410: depth2d_array.read(uint2, slice) ----
fragment float4 fs_depth_arr_read_w38(VOut in [[stage_in]], depth2d_array<float> dt [[texture(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    float d = dt.read(p, sl);
    return float4(saturate(d), float(sl) * 0.35f + 0.15f, saturate(1.0f - d), 1.0f);
}

// ---- 1411: Char4Normalized & Short4Normalized signed vertex formats ----
struct VInSnorm4W38 {
    float2 pos  [[attribute(0)]];
    float4 c4n  [[attribute(1)]];
    float4 s4n  [[attribute(2)]];
};
vertex VOut vs_vfmt_snorm4_w38(VInSnorm4W38 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate((in.c4n.r * 0.5f + 0.5f) * 0.5f + (in.s4n.r * 0.5f + 0.5f) * 0.5f),
                   saturate((in.c4n.g * 0.5f + 0.5f) * 0.5f + (in.s4n.g * 0.5f + 0.5f) * 0.5f),
                   saturate((in.c4n.b * 0.5f + 0.5f) * 0.5f + (in.s4n.b * 0.5f + 0.5f) * 0.5f), 1.0f);
    return o;
}

// ---- 1412: 2 vertex buffers (per-vertex pos + per-instance offset & color) ----
struct VInInst1W38 {
    float2 pos  [[attribute(0)]];
    float2 off  [[attribute(1)]];
    float4 col  [[attribute(2)]];
};
vertex VOut vs_inst_rate1_w38(VInInst1W38 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos * 0.38f + in.off, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = in.col;
    return o;
}

// ---- 1419: CAS loop float atomic_add emulation ----
kernel void cs_cas_float_add_w38(device atomic_uint *acc [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= 16u) return;
    float addv = float(gid + 1u) * 0.25f;
    uint expected = atomic_load_explicit(&acc[0], memory_order_relaxed);
    for (int it = 0; it < 256; ++it) {
        float next_f = as_type<float>(expected) + addv;
        uint desired = as_type<uint>(next_f);
        if (atomic_compare_exchange_weak_explicit(&acc[0], &expected, desired, memory_order_relaxed, memory_order_relaxed))
            break;
    }
}

// ---- 1420: 8x8 tiled float matrix multiply in threadgroup memory ----
kernel void cs_tg_matmul_8x8_w38(device const float *A [[buffer(0)]],
                                 device const float *B [[buffer(1)]],
                                 device float       *C [[buffer(2)]],
                                 uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float As[8][8];
    threadgroup float Bs[8][8];
    As[lid.y][lid.x] = A[lid.y * 8u + lid.x];
    Bs[lid.y][lid.x] = B[lid.y * 8u + lid.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float sum = 0.0f;
    for (uint k = 0u; k < 8u; ++k) sum += As[lid.y][k] * Bs[k][lid.x];
    C[lid.y * 8u + lid.x] = sum;
}

// ---- 1421: simd_min/max/sum on signed int with negatives (4-thread TG) ----
kernel void cs_simd_sint_w38(device int *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    int v = int(lid) * 25 - 40; // -40, -15, 10, 35
    int s = simd_sum(v), mn = simd_min(v), mx = simd_max(v);
    if (lid == 0u) { out[0] = s; out[1] = mn; out[2] = mx; }
}

// ---- 1422: simd_prefix_inclusive/exclusive_sum on float (4-thread TG) ----
kernel void cs_simd_fprefix_w38(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    if (lid >= 4u) return;
    float v = float(lid + 1u) * 1.5f; // 1.5, 3.0, 4.5, 6.0
    out[lid]      = uint(simd_prefix_inclusive_sum(v) * 10.0f + 0.5f);
    out[lid + 4u] = uint(simd_prefix_exclusive_sum(v) * 10.0f + 0.5f);
}

// ---- 1423: Compute device ptr select ping-pong inside loop ----
kernel void cs_ptr_pingpong_w38(device uint *a [[buffer(0)]],
                                device uint *b [[buffer(1)]],
                                device uint *out [[buffer(2)]],
                                uint gid [[thread_position_in_grid]]) {
    if (gid >= 8u) return;
    uint acc = 0u;
    for (uint it = 0u; it < 4u; ++it) {
        device uint *p = ((it & 1u) == 0u) ? a : b;
        acc += p[gid] + it * 10u;
    }
    out[gid] = acc;
}

// ---- 1424: Compute write R16Unorm & RG16Unorm ----
kernel void cs_write_unorm16_w38(texture2d<float, access::write> t0 [[texture(0)]],
                                 texture2d<float, access::write> t1 [[texture(1)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    float u = float(gid.x) / 31.0f, v = float(gid.y) / 31.0f;
    t0.write(float4(u, 0.0f, 0.0f, 1.0f), gid);
    t1.write(float4(v, (u + v) * 0.5f, 0.0f, 1.0f), gid);
}

// ---- 1425: Compute read_write R32Sint in-place (negative values) ----
kernel void cs_rw_r32s_w38(texture2d<int, access::read_write> t [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
    if (gid.x >= 32u || gid.y >= 32u) return;
    int v = t.read(gid).r;
    t.write(int4(v * 2 - 500 + int(gid.x) * 30, 0, 0, 1), gid);
}
fragment float4 fs_read_r32s_single_w38(VOut in [[stage_in]], texture2d<int> t [[texture(0)]]) {
    uint2 p = uint2(min(uint(in.uv.x * 32.0f), 31u), min(uint(in.uv.y * 32.0f), 31u));
    int v = t.read(p).r;
    return float4(saturate(float(v + 3000) / 6000.0f), 0.4f, saturate(1.0f - float(v + 3000) / 6000.0f), 1.0f);
}

// ---- 1426: Two dynamic threadgroup memory arguments (index 0 & 1) ----
kernel void cs_two_dyn_tg_w38(device uint      *out [[buffer(0)]],
                              threadgroup uint *s0  [[threadgroup(0)]],
                              threadgroup uint *s1  [[threadgroup(1)]],
                              uint lid [[thread_position_in_threadgroup]]) {
    if (lid < 16u) {
        s0[lid] = lid * 3u + 1u;
        s1[lid] = (15u - lid) * 5u + 2u;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (lid < 16u) out[lid] = s0[15u - lid] + s1[lid];
}

// ---- 1427: threads_per_grid & threads_per_threadgroup builtins ----
kernel void cs_tpg_tptg_w38(device uint *out [[buffer(0)]],
                            uint2 gid  [[thread_position_in_grid]],
                            uint2 tpg  [[threads_per_grid]],
                            uint2 tptg [[threads_per_threadgroup]]) {
    if (gid.x == 0u && gid.y == 0u) {
        out[0] = tpg.x; out[1] = tpg.y; out[2] = tptg.x; out[3] = tptg.y;
    }
    uint idx = gid.y * tpg.x + gid.x;
    if (idx < 24u) out[4u + idx] = gid.y * 10u + gid.x + 1u;
}

// ---- 1428: E2E Compute 2D-rotated skinned quads -> depth + Lambertian render ----
struct SkinVtxW38 { float4 pos; float4 col; };
kernel void cs_skin_quads_w38(device SkinVtxW38 *vtx [[buffer(0)]], uint gid [[thread_position_in_grid]]) {
    if (gid >= 3u) return;
    float sc = 0.25f + 0.0625f * float(gid);
    float cx = (float(gid) - 1.0f) * 0.375f;
    float cy = (float(gid) - 1.0f) * 0.125f;
    float z  = 0.7f - float(gid) * 0.2f;
    float4 col = (gid == 0u) ? float4(0.9f, 0.25f, 0.2f, 1.0f)
               : ((gid == 1u) ? float4(0.2f, 0.85f, 0.35f, 1.0f) : float4(0.25f, 0.45f, 0.95f, 1.0f));
    float2 q[6] = { float2(-1,-1), float2(1,-1), float2(1,1),
                    float2(-1,-1), float2(1,1),  float2(-1,1) };
    for (uint i = 0u; i < 6u; ++i) {
        float2 rp = q[i] * sc + float2(cx, cy);
        vtx[gid * 6u + i].pos = float4(rp, z, 1.0f);
        vtx[gid * 6u + i].col = col * (0.65f + 0.35f * (q[i].y * 0.5f + 0.5f));
    }
}
vertex VOut vs_skin_w38(const device SkinVtxW38 *vtx [[buffer(0)]], uint vid [[vertex_id]]) {
    VOut o;
    o.pos = vtx[vid].pos;
    o.uv  = vtx[vid].pos.xy * 0.5f + 0.5f;
    o.col = vtx[vid].col;
    return o;
}
fragment float4 fs_skin_w38(VOut in [[stage_in]]) {
    return float4(saturate(in.col.rgb), 1.0f);
}

// ============================================================================
// Wave 39 (1429..1468): 40 differential tests (1,480 total)
// ============================================================================

// 1429: Narrow int vector abs / clamp / min / max (char4, short4, uchar4, ushort4)
fragment float4 fs_narrow_vec_minmax_w39(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    char4 c4 = char4((ix * 7 - 90), (iy * 5 - 110), ((ix - iy) * 4), -(ix + iy));
    char4 c_abs = abs(c4);
    char4 c_cl = clamp(c4, char4(-40), char4(50));
    short4 s4 = short4(ix * 300 - 9000, iy * 400 - 12000, (ix - iy) * 500, -10000 + ix * 100);
    short4 s_mm = min(max(s4, short4(-5000)), short4(6000));
    uchar4 uc4 = uchar4(uint(ix * 4 + 10), uint(iy * 4 + 20), uint((ix + iy) * 2), uint(250 - ix * 3));
    uchar4 uc_cl = clamp(uc4, uchar4(30), uchar4(200));
    ushort4 us4 = ushort4(uint(ix * 900), uint(iy * 900), uint((ix ^ iy) * 800), uint(60000 - ix * 500));
    ushort4 us_mm = min(max(us4, ushort4(4000)), ushort4(50000));
    float r = float(c_abs.x + c_abs.y) / 256.0f + float(c_cl.z + 40) / 180.0f;
    float g = float(s_mm.x + s_mm.y + 10000) / 22000.0f;
    float b = float(uc_cl.x + uc_cl.w) / 400.0f + float(us_mm.z) / 100000.0f;
    return float4(saturate(r * 0.5f), saturate(g), saturate(b * 0.5f), 1.0f);
}

// 1430: Narrow int vector div / mod signed & unsigned
fragment float4 fs_narrow_vec_divmod_w39(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    char4 ca = char4(ix * 3 - 95, iy * 3 - 95, (ix - iy) * 2, 100 - ix * 3);
    char4 cb = char4(7, -5, 9, -6);
    char4 cq = ca / cb;
    char4 cr = ca % cb;
    short4 sa = short4(ix * 400 - 12000, iy * 400 - 12000, (ix - iy) * 300, 15000 - ix * 400);
    short4 sb = short4(130, -90, 75, -110);
    short4 sq = sa / sb;
    uchar4 ua = uchar4(uint(ix * 3 + 50), uint(iy * 3 + 50), uint((ix + iy) * 2 + 1), uint(255 - ix * 2));
    uchar4 ub = uchar4(11, 13, 17, 19);
    uchar4 uq = ua / ub;
    uchar4 ur = ua % ub;
    float r = float(cq.x + cq.y + 40) / 80.0f;
    float g = float(cr.z + sq.w + 160) / 320.0f;
    float b = float(uq.x + ur.y + uq.z) / 60.0f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1431: Scalar narrow div / mod / shifts (char, short, uchar, ushort)
fragment float4 fs_narrow_scalar_divshift_w39(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    char c = char(ix * 3 - 100);
    char cd = c / char(7);
    char cm = c % char(7);
    char cs = char(c >> 2);
    short s = short(iy * 500 - 15000);
    short sd = s / short(-13);
    short sm = s % short(17);
    short ss = short(s >> 4);
    uchar uc = uchar(ix * 4 + 3);
    uchar uq = uc / uchar(9);
    uchar us = uchar((uc << 2) >> 3);
    ushort uw = ushort(iy * 900 + 123);
    ushort uwq = uw / ushort(251);
    ushort uws = ushort(uw >> 5);
    float r = float(int(cd) + int(cm) + int(cs) + 60) / 120.0f;
    float g = float(int(sd) + int(sm) + int(ss) + 2000) / 4000.0f;
    float b = float(uint(uq) + uint(us) + uint(uwq) + uint(uws)) / 2500.0f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1432: Narrow int vector shifts (arithmetic & logical)
fragment float4 fs_narrow_vec_shift_w39(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    char4 c4 = char4(ix * 3 - 96, iy * 3 - 96, -120 + ix * 2, 120 - iy * 2);
    char4 csh = c4 >> char4(1, 2, 3, 4);
    short4 s4 = short4(ix * 400 - 12000, iy * 400 - 12000, -24000 + ix * 300, 24000 - iy * 300);
    short4 ssh = s4 >> short4(2, 4, 6, 3);
    uchar4 u4 = uchar4(uint(ix * 4), uint(iy * 4), uint(255 - ix * 3), uint(255 - iy * 3));
    uchar4 ush = (u4 >> uchar4(1, 2, 3, 2)) | (u4 << uchar4(4, 3, 2, 1));
    ushort4 w4 = ushort4(uint(ix * 900), uint(iy * 900), uint(65000 - ix * 800), uint(65000 - iy * 800));
    ushort4 wsh = w4 >> ushort4(4, 5, 6, 7);
    float r = float(csh.x + csh.y + csh.z + csh.w + 128) / 256.0f;
    float g = float(ssh.x + ssh.y + 8000) / 16000.0f;
    float b = float(uint(ush.x) + uint(ush.z) + uint(wsh.y) / 16u) / 600.0f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1433: Packed narrow & 32-bit integer vectors in constant buffer
struct PackedIntCbufW39 {
    packed_char3 pc3;
    uchar pad0;
    packed_uchar3 puc3;
    uchar pad1;
    packed_short3 ps3;
    ushort pad2;
    packed_ushort3 pus3;
    ushort pad3;
    packed_int3 pi3;
    int pad4;
    packed_uint3 pui3;
    uint pad5;
};
fragment float4 fs_packed_int_cbuf_w39(VOut in [[stage_in]], constant PackedIntCbufW39 &u [[buffer(0)]]) {
    float r = float(int(u.pc3.x) + int(u.pc3.y) + int(u.pc3.z) + 150) / 300.0f;
    float g = float(int(u.ps3.x) + int(u.ps3.y) + int(u.ps3.z) + 10000) / 20000.0f;
    float b = float(uint(u.puc3.x) + uint(u.pus3.y) / 256u + uint(u.pui3.z % 256u)) / 512.0f;
    float m = float(u.pi3.x + u.pi3.y + u.pi3.z + 500) / 1000.0f;
    return float4(saturate(r * 0.5f + in.uv.x * 0.5f), saturate(g * 0.5f + m * 0.5f), saturate(b * 0.5f + in.uv.y * 0.5f), 1.0f);
}

// 1434: insert_bits & extract_bits signed and unsigned
fragment float4 fs_bitfield_ie_w39(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x);
    uint iy = uint(in.pos.y);
    uint off = (ix & 7u) + 2u;
    uint cnt = (iy & 7u) + 3u;
    int si = int(0xA55A1234u ^ (ix * 0x01010101u));
    uint ui = 0x5AA54321u ^ (iy * 0x01010101u);
    int es = extract_bits(si, off, cnt);
    uint eu = extract_bits(ui, off, cnt);
    int is_val = insert_bits(si, int(ix - 32u), off, cnt);
    uint iu_val = insert_bits(ui, iy, off, cnt);
    int2 v2 = int2(si, -si);
    int2 ev2 = extract_bits(v2, off, 6u);
    uint2 u2 = uint2(ui, ui >> 3u);
    uint2 iu2 = insert_bits(u2, uint2(ix, iy), 4u, 6u);
    float r = float(es + 512) / 1024.0f;
    float g = float((eu & 255u) + uint(ev2.x + 64)) / 384.0f;
    float b = float(((uint(is_val) ^ iu_val ^ iu2.x ^ iu2.y) & 255u)) / 255.0f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1435: clz, ctz, popcount, reverse_bits on narrow & vector types
fragment float4 fs_bitops_narrow_vec_w39(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x);
    uint iy = uint(in.pos.y);
    uchar uc = uchar((ix * 3u + 1u) & 255u);
    ushort us = ushort((iy * 517u + 3u) & 65535u);
    uint u = (ix * 0x010101u) ^ (iy * 0x001001u) ^ 0x80000001u;
    uint2 u2 = uint2(u, u >> 5u);
    uint r_clz = uint(clz(uc)) + uint(clz(us)) + clz(u2.x) + clz(u2.y);
    uint r_ctz = uint(ctz(uc)) + uint(ctz(us)) + ctz(u2.x);
    uint r_pop = uint(popcount(uc)) + uint(popcount(us)) + popcount(u2.x) + popcount(u2.y);
    uint r_rev = uint(reverse_bits(uc)) + (uint(reverse_bits(us)) >> 8u) + (reverse_bits(u) >> 24u);
    return float4(saturate(float(r_clz) / 48.0f),
                  saturate(float(r_ctz + r_pop) / 64.0f),
                  saturate(float(r_rev) / 768.0f), 1.0f);
}

// 1436: mulhi, mul24, mad24 signed & unsigned
fragment float4 fs_mulhi_mad24_w39(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    int sa = (ix - 32) * 0x01010101;
    int sb = (iy - 32) * 0x02020203;
    int smh = mulhi(sa, sb);
    uint ua = uint(ix + 1) * 0x03050709u;
    uint ub = uint(iy + 1) * 0x0507090Bu;
    uint umh = mulhi(ua, ub);
    int m24s = mul24(ix - 32, iy - 32);
    int md24s = mad24(ix - 16, iy - 16, 500);
    uint md24u = mad24(uint(ix), uint(iy), 100u);
    float r = float((smh >> 16) + 128) / 256.0f;
    float g = float((umh >> 24) & 255u) / 255.0f;
    float b = float((m24s + md24s + int(md24u)) & 255) / 255.0f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1437: saturate, fma, copysign, fdim, fmod on half/half4 and float/float4
fragment float4 fs_half_float_extmath_w39(VOut in [[stage_in]]) {
    float2 uv = in.uv;
    half4 ha = half4(half(uv.x * 2.0f - 1.0f), half(uv.y * 2.0f - 1.0f), half(0.75f), half(-0.5f));
    half4 hb = half4(half(0.4f), half(-0.6f), half(0.3f), half(0.8f));
    half4 hc = fma(ha, hb, half4(0.5h));
    half4 hd = copysign(fdim(hc, half4(0.2h)), ha);
    float4 fa = float4(uv.x * 3.5f - 1.2f, uv.y * 3.5f - 1.2f, uv.x + uv.y, 1.5f);
    float4 fb = float4(0.7f, 0.9f, 0.6f, 0.5f);
    float4 fm = fmod(fa, fb);
    float4 res = saturate(float4(hd) * 0.5f + fm * 0.5f + 0.5f);
    return float4(res.rgb, 1.0f);
}

// 1438: Nested switch inside for loop with continue & break
fragment float4 fs_nested_switch_loop_w39(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    float3 acc = float3(0.0f);
    for (int i = 0; i < 8; ++i) {
        int sel = (ix + iy + i) & 7;
        if (sel == 6) continue;
        switch (sel) {
            case 0:
            case 1:
                acc.r += 0.14f;
                break;
            case 2:
                acc.g += 0.16f;
                switch (i & 3) {
                    case 0: acc.b += 0.08f; break;
                    case 1: acc.r += 0.06f; break;
                    default: acc.g += 0.05f; break;
                }
                break;
            case 3:
            case 4:
                acc.b += 0.15f;
                break;
            case 5:
                acc += float3(0.05f, 0.08f, 0.04f);
                break;
            default:
                break;
        }
        if (i == 6 && ((ix & 3) == 0)) break;
    }
    return float4(saturate(acc), 1.0f);
}

// 1439: Bitcast half <-> short/ushort, half2 <-> short2, float <-> int
fragment float4 fs_bitcast_half_short_w39(VOut in [[stage_in]]) {
    half h = half(in.uv.x * 1.5f - 0.5f);
    ushort hu = as_type<ushort>(h);
    short hs = as_type<short>(h);
    half h_back = as_type<half>(ushort(hu ^ 0x8000u)); // negate via sign bit flip
    half2 h2 = half2(half(in.uv.x), half(in.uv.y));
    short2 s2 = as_type<short2>(h2);
    half2 h2_back = as_type<half2>(short2(s2.x, short(s2.y & 0x7FFF)));
    int fi = as_type<int>(in.uv.x + 1.0f);
    float f_back = as_type<float>(fi & 0x7FFFFFFF);
    return float4(saturate(float(h_back) * 0.5f + 0.5f),
                  saturate(float(h2_back.x + h2_back.y) * 0.5f),
                  saturate(float(hs & 255) / 255.0f * 0.5f + (f_back - 1.0f) * 0.5f), 1.0f);
}

// 1440: 4-attachment MRT with checkerboard discard and selective write masks
struct MRT4W39 {
    float4 c0 [[color(0)]];
    half4  c1 [[color(1)]];
    uint4  c2 [[color(2)]];
    int4   c3 [[color(3)]];
};
fragment MRT4W39 fs_mrt4_discard_mask_w39(VOut in [[stage_in]]) {
    int cx = int(in.pos.x) / 8;
    int cy = int(in.pos.y) / 8;
    if (((cx + cy) & 1) == 1) discard_fragment();
    MRT4W39 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.85f, 0.9f);
    o.c1 = half4(0.9h, 0.2h, half(in.uv.x), 0.75h);
    o.c2 = uint4(uint(in.pos.x) * 3u, uint(in.pos.y) * 3u, 180u, 255u);
    o.c3 = int4(-40 + int(in.pos.x), 80 - int(in.pos.y), 60, 100);
    return o;
}
fragment float4 fs_mrt4_discard_comp_w39(VOut in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
    texture2d<uint>  t2 [[texture(2)]], texture2d<int>   t3 [[texture(3)]],
    sampler s [[sampler(0)]]) {
    uint2 p = uint2(in.pos.xy);
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return float4(t0.sample(s, in.uv * 2.0f).rgb, 1.0f);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) {
        float4 v = t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y * 2.0f));
        return float4(v.r, v.b, v.a, 1.0f);
    }
    if (in.uv.x < 0.5f) {
        uint4 v = t2.read(uint2(p.x * 2u, (p.y - 32u) * 2u));
        return float4(float3(v.r, v.g, v.b) / 255.0f, 1.0f);
    }
    int4 v = t3.read(uint2((p.x - 32u) * 2u, (p.y - 32u) * 2u));
    return float4(saturate(float3(v.r + 128, v.g + 128, v.b + 128) / 256.0f), 1.0f);
}

// 1441: Texture view sub-mip + swizzle sample
fragment float4 fs_tex_view_submip_w39(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.5f) ? 0.0f : 1.0f;
    return t.sample(s, in.uv, level(lod));
}

// 1443: Cube viewed as 2D array (6 slices)
fragment float4 fs_cube_as_2da_w39(VOut in [[stage_in]], texture2d_array<float> ta [[texture(0)]]) {
    uint col = min(uint(in.uv.x * 3.0f), 2u);
    uint row = min(uint(in.uv.y * 2.0f), 1u);
    uint sl = row * 3u + col;
    uint2 p = uint2(fract(in.uv * float2(3.0f, 2.0f)) * 8.0f);
    return ta.read(min(p, uint2(7u)), sl);
}

// 1444: RG11B10Float RT write
fragment float4 fs_rg11b10f_w39(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.9f + 0.05f, in.uv.y * 0.85f + 0.05f, (1.0f - in.uv.x) * 0.8f + 0.1f, 1.0f);
}

// 1446 & 1447: R32Uint/RG32Uint and R32Sint/RG32Sint RT & read
fragment uint4 fs_r32u_w39(VOut in [[stage_in]]) {
    return uint4(uint(in.pos.x) * 4u, uint(in.pos.y) * 4u, 0u, 0u);
}
fragment float4 fs_read_u32_pair_w39(VOut in [[stage_in]], texture2d<uint> t0 [[texture(0)]], texture2d<uint> t1 [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint r = t0.read(p).x;
    uint2 rg = t1.read(p).xy;
    return float4(saturate(float(r) / 128.0f), saturate(float(rg.x) / 128.0f), saturate(float(rg.y) / 128.0f), 1.0f);
}
fragment int4 fs_r32s_w39(VOut in [[stage_in]]) {
    return int4(int(in.pos.x) * 4 - 64, int(in.pos.y) * 4 - 64, 0, 0);
}
fragment float4 fs_read_s32_pair_w39(VOut in [[stage_in]], texture2d<int> t0 [[texture(0)]], texture2d<int> t1 [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    int r = t0.read(p).x;
    int2 rg = t1.read(p).xy;
    return float4(saturate(float(r + 64) / 128.0f), saturate(float(rg.x + 64) / 128.0f), saturate(float(rg.y + 64) / 128.0f), 1.0f);
}

// 1448: texture3d sample with level & int3 offset
fragment float4 fs_tex3d_off_lod_w39(VOut in [[stage_in]], texture3d<float> t3 [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.y < 0.5f) ? 0.0f : 1.0f;
    float3 tc = float3(in.uv.x, fract(in.uv.y * 2.0f), 0.375f);
    return t3.sample(s, tc, level(lod), int3(1, -1, 1));
}

// 1449: depth2d gather_compare
fragment float4 fs_depth_gather_cmp_w39(VOut in [[stage_in]], depth2d<float> dt [[texture(0)]], sampler cs [[sampler(0)]]) {
    float4 g = dt.gather_compare(cs, in.uv, 0.5f);
    float avg = (g.x + g.y + g.z + g.w) * 0.25f;
    return float4(g.x * 0.8f, g.y * 0.8f, avg, 1.0f);
}

// 1450: 3 border color samplers (TransparentBlack, OpaqueBlack, OpaqueWhite)
fragment float4 fs_border_colors_w39(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],
    sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]], sampler s2 [[sampler(2)]]) {
    float2 uv = float2(fract(in.uv.x * 3.0f), in.uv.y) * 2.0f - 0.5f;
    if (in.uv.x < 1.0f / 3.0f) {
        float4 c = t.sample(s0, uv);
        return float4(c.rgb, 1.0f) * c.a + float4(0.15f, 0.05f, 0.25f, 1.0f) * (1.0f - c.a);
    } else if (in.uv.x < 2.0f / 3.0f) {
        float4 c = t.sample(s1, uv);
        return float4(c.r, c.g, c.a * 0.5f + c.b * 0.5f, 1.0f);
    } else {
        float4 c = t.sample(s2, uv);
        return float4(c.rgb, 1.0f);
    }
}

// 1451: UShort4Normalized, UChar4Normalized, Half4 vertex formats
struct VInFmt3W39 {
    float2 pos [[attribute(0)]];
    float4 us4 [[attribute(1)]];
    float4 uc4 [[attribute(2)]];
    half4  h4  [[attribute(3)]];
};
vertex VOut vs_vfmt_unorm_half_w39(VInFmt3W39 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate((in.us4.r + in.uc4.r + float(in.h4.r)) / 3.0f),
                   saturate((in.us4.g + in.uc4.g + float(in.h4.g)) / 3.0f),
                   saturate((in.us4.b + in.uc4.b + float(in.h4.b)) / 3.0f), 1.0f);
    return o;
}

// 1452: Int1010102Normalized & UInt1010102Normalized vertex formats
struct VIn1010102W39 {
    float2 pos [[attribute(0)]];
    float4 s10 [[attribute(1)]];
    float4 u10 [[attribute(2)]];
};
vertex VOut vs_vfmt_1010102_w39(VIn1010102W39 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate((in.s10.r * 0.5f + 0.5f) * 0.5f + in.u10.r * 0.5f),
                   saturate((in.s10.g * 0.5f + 0.5f) * 0.5f + in.u10.g * 0.5f),
                   saturate((in.s10.b * 0.5f + 0.5f) * 0.5f + in.u10.b * 0.5f), 1.0f);
    return o;
}

// 1453: Base vertex + base instance indexed draw
struct InstB39 { float2 off; float4 col; };
vertex VOut vs_base_vi_w39(const device float2 *pos [[buffer(0)]],
                           const device InstB39 *inst [[buffer(1)]],
                           uint vid [[vertex_id]], uint iid [[instance_id]]) {
    VOut o;
    o.pos = float4(pos[vid] * 0.25f + inst[iid].off, 0.0f, 1.0f);
    o.uv  = pos[vid] * 0.5f + 0.5f;
    o.col = inst[iid].col;
    return o;
}

// 1454: Point size & point_coord circular disc
struct PtOutW39 {
    float4 pos [[position]];
    float  psize [[point_size]];
    float3 col;
};
vertex PtOutW39 vs_point_w39(uint vid [[vertex_id]]) {
    float2 centers[4] = { float2(-0.5f,-0.5f), float2(0.5f,-0.5f), float2(-0.5f,0.5f), float2(0.5f,0.5f) };
    float3 cols[4]    = { float3(0.95f,0.25f,0.2f), float3(0.2f,0.9f,0.3f), float3(0.25f,0.45f,0.95f), float3(0.95f,0.85f,0.2f) };
    PtOutW39 o;
    o.pos   = float4(centers[vid], 0.0f, 1.0f);
    o.psize = (vid < 2u) ? 10.0f : 14.0f;
    o.col   = cols[vid];
    return o;
}
fragment float4 fs_point_w39(PtOutW39 in [[stage_in]], float2 pc [[point_coord]]) {
    float2 d = pc * 2.0f - 1.0f;
    float r2 = dot(d, d);
    if (r2 > 0.85f) discard_fragment();
    return float4(in.col * (1.0f - r2 * 0.4f), 1.0f);
}

// 1458: Sample 4 mips of a generated-mipmap texture
fragment float4 fs_4mips_quad_w39(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.5f) ? ((in.uv.y < 0.5f) ? 0.0f : 2.0f) : ((in.uv.y < 0.5f) ? 1.0f : 3.0f);
    return t.sample(s, fract(in.uv * 2.0f), level(lod));
}

// 1459: Atomic min/max/and/or/xor on signed & unsigned
kernel void cs_atomics_all_w39(device atomic_int *si [[buffer(0)]],
                               device atomic_uint *ui [[buffer(1)]],
                               uint tid [[thread_position_in_grid]]) {
    int sv = int(tid) * 7 - 40;
    uint uv = tid * 11u + 5u;
    atomic_fetch_min_explicit(&si[0], sv, memory_order_relaxed);
    atomic_fetch_max_explicit(&si[1], sv, memory_order_relaxed);
    atomic_fetch_and_explicit(&si[2], ~(1 << (tid & 7u)), memory_order_relaxed);
    atomic_fetch_or_explicit (&si[3],  (1 << (tid & 15u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&si[4],  (int(tid) + 1) * 3, memory_order_relaxed);
    atomic_fetch_min_explicit(&ui[0], uv, memory_order_relaxed);
    atomic_fetch_max_explicit(&ui[1], uv, memory_order_relaxed);
    atomic_fetch_and_explicit(&ui[2], ~(1u << (tid & 7u)), memory_order_relaxed);
    atomic_fetch_or_explicit (&ui[3],  (1u << (tid & 15u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&ui[4],  (tid + 1u) * 5u, memory_order_relaxed);
}

// 1460: Atomic exchange, store, load
kernel void cs_atomic_xchg_w39(device atomic_uint *buf [[buffer(0)]],
                               device uint *out [[buffer(1)]],
                               uint tid [[thread_position_in_grid]]) {
    atomic_store_explicit(&buf[tid], tid * 10u + 7u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device);
    uint prev = atomic_exchange_explicit(&buf[(tid + 1u) & 15u], tid * 100u + 3u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device);
    uint cur = atomic_load_explicit(&buf[tid], memory_order_relaxed);
    out[tid] = prev + cur;
}

// 1461: 64-thread threadgroup parallel reduction (sum, smin, smax)
kernel void cs_tg_reduce64_w39(const device int *inp [[buffer(0)]],
                               device int *out [[buffer(1)]],
                               uint tid [[thread_position_in_threadgroup]]) {
    threadgroup int s_sum[64];
    threadgroup int s_min[64];
    threadgroup int s_max[64];
    int v = inp[tid];
    s_sum[tid] = v; s_min[tid] = v; s_max[tid] = v;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint stride = 32u; stride > 0u; stride >>= 1u) {
        if (tid < stride) {
            s_sum[tid] += s_sum[tid + stride];
            s_min[tid] = min(s_min[tid], s_min[tid + stride]);
            s_max[tid] = max(s_max[tid], s_max[tid + stride]);
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (tid == 0u) {
        out[0] = s_sum[0];
        out[1] = s_min[0];
        out[2] = s_max[0];
    }
}

// 1462: 16-thread bitonic sort of signed ints in threadgroup memory
kernel void cs_tg_bitonic16_w39(const device int *inp [[buffer(0)]],
                                device int *out [[buffer(1)]],
                                uint tid [[thread_position_in_threadgroup]]) {
    threadgroup int a[16];
    a[tid] = inp[tid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint k = 2u; k <= 16u; k <<= 1u) {
        for (uint j = k >> 1u; j > 0u; j >>= 1u) {
            uint ixj = tid ^ j;
            if (ixj > tid) {
                bool asc = ((tid & k) == 0u);
                int vi = a[tid];
                int vj = a[ixj];
                if ((asc && vi > vj) || (!asc && vi < vj)) {
                    a[tid] = vj;
                    a[ixj] = vi;
                }
            }
            threadgroup_barrier(mem_flags::mem_threadgroup);
        }
    }
    out[tid] = a[tid];
}

// 1463: simd_shuffle_xor, simd_shuffle_up, simd_shuffle_down, simd_broadcast
kernel void cs_simd_shuffles_w39(device uint *out [[buffer(0)]],
                                 uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 1u) * 2.5f;
    int   iv = int(lid) * 10 - 15;
    float fx = simd_shuffle_xor(fv, 1u);
    float fb = simd_broadcast(fv, 2u);
    int   iu = simd_shuffle_up(iv, 1u);
    int   id = simd_shuffle_down(iv, 1u);
    if (lid < 4u) {
        out[lid * 4u + 0u] = uint(fx * 10.0f + 0.5f);
        out[lid * 4u + 1u] = uint(fb * 10.0f + 0.5f);
        out[lid * 4u + 2u] = uint((lid > 0u ? iu : iv) + 100);
        out[lid * 4u + 3u] = uint((lid < 3u ? id : iv) + 100);
    }
}

// 1464: simd_any, simd_all, simd_ballot
kernel void cs_simd_vote_w39(device uint *out [[buffer(0)]],
                             uint lid [[thread_index_in_simdgroup]]) {
    bool p1 = (lid == 1u || lid == 3u);
    bool p2 = (lid < 4u);
    bool p3 = (lid == 99u);
    uint any1 = simd_any(p1) ? 1u : 0u;
    uint any3 = simd_any(p3) ? 1u : 0u;
    uint all1 = simd_all(p1) ? 1u : 0u;
    uint all2 = simd_all(p2) ? 1u : 0u;
    uint64_t b1 = (uint64_t)simd_ballot(p1);
    if (lid == 0u) {
        out[0] = any1;
        out[1] = any3;
        out[2] = all1;
        out[3] = all2;
        out[4] = uint(b1 & 0xFu);
    }
}

// 1465: Compute write texture2d_array (4 slices) + fragment sample
kernel void cs_write_t2da_w39(texture2d_array<float, access::write> dst [[texture(0)]],
                              uint3 gid [[thread_position_in_grid]]) {
    float2 uv = float2(gid.xy) / 15.0f;
    float4 c = (gid.z == 0u) ? float4(uv.x, 0.2f, 0.2f, 1.0f)
             : (gid.z == 1u) ? float4(0.2f, uv.y, 0.2f, 1.0f)
             : (gid.z == 2u) ? float4(0.2f, 0.3f, uv.x, 1.0f)
                             : float4(uv.x, uv.y, 0.2f, 1.0f);
    dst.write(c, gid.xy, gid.z);
}
fragment float4 fs_sample_t2da4_w39(VOut in [[stage_in]], texture2d_array<float> ta [[texture(0)]], sampler s [[sampler(0)]]) {
    uint sl = (in.uv.x >= 0.5f ? 1u : 0u) + (in.uv.y >= 0.5f ? 2u : 0u);
    return ta.sample(s, fract(in.uv * 2.0f), sl);
}

// 1466: Compute write texture3d (8x8x8) + fragment trilinear sample
kernel void cs_write_t3d_w39(texture3d<float, access::write> dst [[texture(0)]],
                             uint3 gid [[thread_position_in_grid]]) {
    float3 uvw = float3(gid) / 7.0f;
    dst.write(float4(uvw.x, uvw.y, uvw.z, 1.0f), gid);
}
fragment float4 fs_sample_t3d_w39(VOut in [[stage_in]], texture3d<float> t3 [[texture(0)]], sampler s [[sampler(0)]]) {
    float z = (in.uv.x < 0.5f) ? 0.25f : 0.75f;
    return t3.sample(s, float3(fract(in.uv.x * 2.0f), in.uv.y, z));
}

// 1467: Indirect dispatch args written by compute pass 1, consumed by compute pass 2
kernel void cs_write_indirect_args_w39(device uint *args [[buffer(0)]]) {
    args[0] = 4u; // threadgroupsPerGrid.x
    args[1] = 2u; // threadgroupsPerGrid.y
    args[2] = 1u; // threadgroupsPerGrid.z
}
kernel void cs_indirect_body_w39(device uint *out [[buffer(0)]],
                                 uint2 gid [[thread_position_in_grid]],
                                 uint2 tg [[threadgroup_position_in_grid]]) {
    uint idx = gid.y * 16u + gid.x;
    out[idx] = (tg.y * 4u + tg.x) * 100u + idx + 1u;
}

// 1468: E2E Deferred G-buffer MRT (albedo + normal + depth) -> Compute lighting pass
struct GBufferOutW39 {
    float4 albedo [[color(0)]];
    half4  normal [[color(1)]];
};
fragment GBufferOutW39 fs_gbuffer_w39(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float r2 = dot(p, p);
    float3 n = (r2 < 0.81f) ? normalize(float3(p.x, p.y, sqrt(max(0.01f, 0.81f - r2))))
                            : float3(0.0f, 0.0f, 1.0f);
    GBufferOutW39 o;
    o.albedo = (r2 < 0.81f) ? float4(0.85f, 0.35f, 0.25f, 1.0f) : float4(0.2f, 0.35f, 0.55f, 1.0f);
    o.normal = half4(half3(n * 0.5f + 0.5f), 1.0h);
    return o;
}
kernel void cs_deferred_light_w39(texture2d<float, access::read> albedo [[texture(0)]],
                                  texture2d<float, access::read> normal [[texture(1)]],
                                  depth2d<float, access::read>   depth  [[texture(2)]],
                                  texture2d<float, access::write> out   [[texture(3)]],
                                  uint2 gid [[thread_position_in_grid]]) {
    float3 alb = albedo.read(gid).rgb;
    float3 nrm = normalize(normal.read(gid).rgb * 2.0f - 1.0f);
    float  dep = depth.read(gid);
    float3 ldir = normalize(float3(0.5f, 0.6f, 0.7f));
    float  ndotl = max(dot(nrm, ldir), 0.0f);
    float3 col = alb * (0.2f + 0.8f * ndotl) * (1.1f - dep * 0.2f);
    out.write(float4(saturate(col), 1.0f), gid);
}

// ============================================================================
// Wave 40 (1469..1508): 40 differential tests (1,520 total — 1,500+ MILESTONE!)
// ============================================================================

// 1469: Narrow int vector comparisons (char4, short4, uchar4, ushort4) + select
fragment float4 fs_narrow_vec_cmp_w40(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    char4 ca = char4(ix * 3 - 96, iy * 3 - 96, (ix - iy) * 2, -50);
    char4 cb = char4(-20, 20, 0, ix - 80);
    char4 cs = select(char4(10), char4(90), ca < cb);
    short4 sa = short4(ix * 500 - 15000, iy * 500 - 15000, -10000, 10000);
    short4 sb = short4(0, -5000, ix * 300 - 15000, iy * 300);
    short4 ss = select(short4(-100), short4(200), sa >= sb);
    uchar4 ua = uchar4(uint(ix * 4), uint(iy * 4), uint(255 - ix * 3), 128u);
    uchar4 ub = uchar4(130u, 100u, 128u, uint(iy * 4));
    uchar4 us = select(uchar4(20), uchar4(220), ua > ub);
    ushort4 wa = ushort4(uint(ix * 1000), uint(iy * 1000), 35000u, 50000u);
    ushort4 wb = ushort4(32000u, 33000u, uint(ix * 1000), uint(iy * 1000));
    ushort4 ws = select(ushort4(50), ushort4(200), wa <= wb);
    float r = float(int(cs.x) + int(cs.y) + int(cs.z) + int(cs.w)) / 360.0f;
    float g = float(int(ss.x) + int(ss.y) + int(ss.z) + int(ss.w) + 400) / 1200.0f;
    float b = float(uint(us.x) + uint(us.w) + uint(ws.y) + uint(ws.z)) / 880.0f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1470: Scalar narrow comparisons crossing 0x80 / 0x8000
fragment float4 fs_narrow_scalar_cmp_w40(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    char c = char(ix * 4 - 128);
    uchar uc = uchar(ix * 4);
    short s = short(iy * 1024 - 32768);
    ushort us = ushort(iy * 1024);
    float r = (c < char(0) ? 0.45f : 0.1f) + (uc > uchar(128) ? 0.45f : 0.1f);
    float g = (s <= short(-1000) ? 0.45f : 0.1f) + (us >= ushort(32768) ? 0.45f : 0.1f);
    float b = (c != char(-128) ? 0.4f : 0.0f) + (uc == uchar(128) ? 0.5f : 0.15f);
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1471: Narrow int vector <-> float4 casts (including negative floats)
fragment float4 fs_narrow_vec_fcast_w40(VOut in [[stage_in]]) {
    float4 f = float4(in.uv.x * 200.0f - 100.0f, in.uv.y * 200.0f - 100.0f,
                      (in.uv.x - in.uv.y) * 120.0f, (in.uv.x + in.uv.y) * 100.0f);
    char4 c4 = char4(f);
    uchar4 u4 = uchar4(max(f + 100.0f, 0.0f));
    short4 s4 = short4(f * 100.0f);
    ushort4 w4 = ushort4(max((f + 100.0f) * 200.0f, 0.0f));
    float4 fc = float4(c4) / 200.0f + 0.5f;
    float4 fu = float4(u4) / 255.0f;
    float4 fs = float4(s4) / 20000.0f + 0.5f;
    float4 fw = float4(w4) / 60000.0f;
    return float4(saturate((fc.x + fs.y) * 0.5f),
                  saturate((fu.x + fw.y) * 0.5f),
                  saturate((fc.z + fu.w) * 0.5f), 1.0f);
}

// 1472: Casts between narrow widths (sext, zext, trunc)
fragment float4 fs_narrow_width_casts_w40(VOut in [[stage_in]]) {
    int ix = int(in.pos.x);
    int iy = int(in.pos.y);
    char4 c4 = char4(ix * 4 - 128, iy * 4 - 128, -100, 100);
    uchar4 u4 = uchar4(uint(ix * 4), uint(iy * 4), 200u, 50u);
    short4 s_from_c = short4(c4);
    ushort4 w_from_u = ushort4(u4);
    int4 i_from_s = int4(s_from_c);
    uint4 ui_from_w = uint4(w_from_u);
    char4 c_trunc = char4(i_from_s * 3 + 17);
    short4 s_trunc = short4(int4(ix * 1000, iy * 1000, -50000, 50000));
    float r = float(i_from_s.x + i_from_s.z + 256) / 512.0f;
    float g = float(ui_from_w.x + ui_from_w.z) / 512.0f;
    float b = float(int(c_trunc.y) + (int(s_trunc.x) / 256) + 256) / 512.0f;
    return float4(saturate(r), saturate(g), saturate(b), 1.0f);
}

// 1473: half4 comparisons, select, isfinite/isinf/isnan
fragment float4 fs_half_cmp_classify_w40(VOut in [[stage_in]]) {
    half4 ha = half4(half(in.uv.x), half(in.uv.y), half(in.uv.x - in.uv.y), half(0.5f));
    half4 hb = half4(0.5h, 0.3h, 0.0h, half(in.uv.x));
    half4 hs = select(ha, hb, ha < hb);
    float f_fin = isfinite(in.uv.x) ? 0.5f : 0.0f;
    float f_inf = isinf(1.0f / max(in.uv.x, 1e-6f)) ? 0.0f : 0.25f;
    float h_nan = isnan(ha.x) ? 0.0f : 0.25f;
    return float4(saturate(float(hs.x + hs.y)), saturate(float(hs.z) + 0.5f), saturate(f_fin + f_inf + h_nan), 1.0f);
}

// 1474: Hyperbolic & exp/log intrinsics
fragment float4 fs_hyperbolic_explog_w40(VOut in [[stage_in]]) {
    float x = in.uv.x * 1.4f - 0.7f;
    float y = in.uv.y * 1.4f + 1.05f; // >= 1.05 for acosh
    float r = saturate((sinh(x) + tanh(x) + asinh(x)) * 0.25f + 0.5f);
    float g = saturate((cosh(x) * 0.25f + acosh(y) * 0.25f + atanh(x * 0.8f) * 0.25f) + 0.25f);
    float b = saturate((exp2(in.uv.x) * 0.25f + log2(y) * 0.25f + exp10(in.uv.x * 0.5f) * 0.15f + log10(y) * 0.3f + powr(in.uv.y + 0.2f, 1.5f) * 0.2f));
    return float4(r, g, b, 1.0f);
}

// 1475: atan2, ldexp, frexp, modf, fract
fragment float4 fs_atan2_frexp_modf_w40(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float ang = atan2(p.y, p.x) / 6.2831853f + 0.5f;
    int exp_out = 0;
    float mant = frexp(in.uv.x * 6.0f + 0.5f, exp_out);
    float ld = ldexp(mant, clamp(exp_out - 2, -2, 2));
    float ipart = 0.0f;
    float fpart = modf(in.uv.y * 4.5f + 0.25f, ipart);
    float fr = fract(in.uv.x * 3.7f);
    return float4(saturate(ang), saturate(ld * 0.5f + fr * 0.5f), saturate(fpart * 0.6f + ipart * 0.08f), 1.0f);
}

// 1476: float3x3 & float4x4 transpose, determinant, mul
fragment float4 fs_mat34_ops_w40(VOut in [[stage_in]]) {
    float a = in.uv.x * 0.8f + 0.2f;
    float b = in.uv.y * 0.8f + 0.2f;
    float3x3 m3 = float3x3(float3(a, 0.2f, -0.1f), float3(-0.15f, b, 0.25f), float3(0.1f, -0.2f, 0.9f));
    float3x3 m3t = transpose(m3);
    float d3 = determinant(m3);
    float3 v3 = (m3 * m3t) * float3(in.uv.x, in.uv.y, 1.0f);
    float4x4 m4 = float4x4(
        float4(0.8f, 0.1f, 0.0f, 0.0f),
        float4(-0.1f, 0.85f, 0.05f, 0.0f),
        float4(0.0f, -0.05f, 0.9f, 0.0f),
        float4(0.1f, 0.15f, 0.05f, 1.0f)
    );
    float d4 = determinant(m4);
    float4 v4 = transpose(m4) * float4(in.uv, 0.5f, 1.0f);
    return float4(saturate(v3.x * 0.5f + d3 * 0.5f),
                  saturate(v3.y * 0.5f + v4.y * 0.5f),
                  saturate(v4.x * 0.5f + d4 * 0.5f), 1.0f);
}

// 1477: Non-square matrices float2x3 * float3x2, float2x4 * float4x2, float3x4 * float4
fragment float4 fs_mat_nonsq_w40(VOut in [[stage_in]]) {
    float2x3 m23 = float2x3(float3(0.8f, 0.2f, 0.4f), float3(0.1f, 0.9f, 0.3f));
    float3x2 m32 = float3x2(float2(in.uv.x, 0.3f), float2(0.4f, in.uv.y), float2(0.2f, 0.5f));
    float2x2 p22 = m32 * m23; // (3x2) * (2x3) -> 2x2? Wait: in MSL, floatCxR: cols x rows!
    // float3x2 has 3 cols, 2 rows; float2x3 has 2 cols, 3 rows -> m32 * m23 is 2 cols x 2 rows = float2x2!
    float2 r2 = p22 * float2(0.7f, 0.6f);
    float4x2 m42 = float4x2(float2(0.5f, 0.1f), float2(0.2f, 0.6f), float2(0.3f, 0.2f), float2(0.1f, 0.4f));
    float2x4 m24 = float2x4(float4(in.uv.x, 0.2f, 0.5f, 0.3f), float4(0.3f, in.uv.y, 0.2f, 0.6f));
    float2x2 q22 = m42 * m24;
    float2 q2 = q22 * float2(0.8f, 0.5f);
    return float4(saturate(r2.x), saturate(r2.y), saturate((q2.x + q2.y) * 0.5f), 1.0f);
}

// 1478: pack/unpack unorm4x8, snorm4x8, unorm2x16, snorm2x16
fragment float4 fs_pack_unpack_norm_w40(VOut in [[stage_in]]) {
    float4 v = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 0.75f);
    uint pu8 = pack_float_to_unorm4x8(v);
    float4 uu8 = unpack_unorm4x8_to_float(pu8);
    float4 sv = v * 2.0f - 1.0f;
    uint ps8 = pack_float_to_snorm4x8(sv);
    float4 us8 = unpack_snorm4x8_to_float(ps8) * 0.5f + 0.5f;
    uint pu16 = pack_float_to_unorm2x16(v.xy);
    float2 uu16 = unpack_unorm2x16_to_float(pu16);
    uint ps16 = pack_float_to_snorm2x16(sv.zw);
    float2 us16 = unpack_snorm2x16_to_float(ps16) * 0.5f + 0.5f;
    return float4(saturate((uu8.x + uu16.x) * 0.5f),
                  saturate((us8.y + uu16.y) * 0.5f),
                  saturate((us8.z + us16.x) * 0.5f), 1.0f);
}

// 1479: Helper functions with thread references & nested struct returns
struct HelperResW40 { float2 a; float2 b; };
static void accum_ref_w40(thread float4 &acc, thread int &cnt, float2 p) {
    acc.xy += p * 0.25f;
    acc.z  += dot(p, p) * 0.2f;
    cnt += 1;
}
static HelperResW40 make_pair_w40(float2 uv, int k) {
    HelperResW40 r;
    r.a = float2(uv.x * float(k) * 0.2f, uv.y * 0.5f);
    r.b = float2(1.0f - uv.y, uv.x) * 0.5f;
    return r;
}
fragment float4 fs_helper_refs_w40(VOut in [[stage_in]]) {
    float4 acc = float4(0.0f);
    int cnt = 0;
    for (int i = 1; i <= 3; ++i) {
        HelperResW40 hr = make_pair_w40(in.uv, i);
        accum_ref_w40(acc, cnt, hr.a + hr.b);
    }
    return float4(saturate(acc.rgb / float(cnt)), 1.0f);
}

// 1480: perspective vs noperspective vs flat interpolation on trapezoid
struct InterpOutW40 {
    float4 pos [[position]];
    float2 uv_persp [[center_perspective]];
    float2 uv_nopersp [[center_no_perspective]];
    uint   tag [[flat]];
};
vertex InterpOutW40 vs_interp_qual_w40(uint vid [[vertex_id]]) {
    // Axis-aligned square [-0.875, 0.875] with w=1 at bottom and w=3 at top (perspective vs noperspective!)
    float4 ps[6] = {
        float4(-0.875f,       -0.875f,       0.0f, 1.0f),
        float4( 0.875f,       -0.875f,       0.0f, 1.0f),
        float4( 0.875f * 3.0f, 0.875f * 3.0f, 0.0f, 3.0f),
        float4(-0.875f,       -0.875f,       0.0f, 1.0f),
        float4( 0.875f * 3.0f, 0.875f * 3.0f, 0.0f, 3.0f),
        float4(-0.875f * 3.0f, 0.875f * 3.0f, 0.0f, 3.0f),
    };
    float2 uvs[6] = { float2(0,0), float2(1,0), float2(1,1), float2(0,0), float2(1,1), float2(0,1) };
    InterpOutW40 o;
    o.pos = ps[vid];
    o.uv_persp = uvs[vid];
    o.uv_nopersp = uvs[vid];
    o.tag = (vid < 3u) ? 1u : 2u;
    return o;
}
fragment float4 fs_interp_qual_w40(InterpOutW40 in [[stage_in]]) {
    return float4(in.uv_persp.y, in.uv_nopersp.y, float(in.tag) * 0.4f, 1.0f);
}

// 1481: texture1d & texture1d_array sample & read + queries
fragment float4 fs_tex1d_and_arr_w40(VOut in [[stage_in]],
    texture1d<float> t1 [[texture(0)]], texture1d_array<float> t1a [[texture(1)]],
    sampler s [[sampler(0)]]) {
    uint w = t1.get_width();
    uint arr = t1a.get_array_size();
    if (in.uv.y < 0.35f) {
        return t1.sample(s, in.uv.x);
    } else if (in.uv.y < 0.7f) {
        uint sl = min(uint(in.uv.x * float(arr)), arr - 1u);
        return t1a.sample(s, fract(in.uv.x * float(arr)), sl);
    } else {
        uint x = min(uint(in.uv.x * float(w)), w - 1u);
        return t1a.read(x, 1u);
    }
}

// 1482: texture2d / texture2d_array / texture3d dimension & mip level queries
fragment float4 fs_tex_queries_w40(VOut in [[stage_in]],
    texture2d<float> t2 [[texture(0)]], texture2d_array<float> t2a [[texture(1)]], texture3d<float> t3 [[texture(2)]]) {
    uint w0 = t2.get_width(0), h1 = t2.get_height(1), nm = t2.get_num_mip_levels();
    uint asz = t2a.get_array_size();
    uint d0 = t3.get_depth(0), d1 = t3.get_depth(1);
    float r = float(w0 + h1) / 64.0f;          // (32 + 16)/64 = 0.75
    float g = float(nm * 10u + asz * 5u) / 64.0f; // (40 + 15)/64 = 0.859
    float b = float(d0 * 4u + d1 * 4u) / 64.0f;   // (32 + 16)/64 = 0.75
    return float4(saturate(r * in.uv.x + 0.1f), saturate(g * in.uv.y + 0.1f), saturate(b), 1.0f);
}

// 1483 & 1484: R8/RG8/RGBA8 Uint & Sint RT & read
fragment uint4 fs_int8u_w40(VOut in [[stage_in]]) {
    return uint4(uint(in.pos.x) * 4u, uint(in.pos.y) * 4u, uint((in.pos.x + in.pos.y) * 2.0f), 255u);
}
fragment float4 fs_read_u8_triple_w40(VOut in [[stage_in]],
    texture2d<uint> t0 [[texture(0)]], texture2d<uint> t1 [[texture(1)]], texture2d<uint> t2 [[texture(2)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint r = t0.read(p).x;
    uint2 rg = t1.read(p).xy;
    uint4 rgba = t2.read(p);
    return float4(float(r) / 255.0f, float(rg.y) / 255.0f, float(rgba.z) / 255.0f, 1.0f);
}
fragment int4 fs_int8s_w40(VOut in [[stage_in]]) {
    return int4(int(in.pos.x) * 4 - 64, int(in.pos.y) * 4 - 64, int(in.pos.x - in.pos.y) * 2, 100);
}
fragment float4 fs_read_s8_triple_w40(VOut in [[stage_in]],
    texture2d<int> t0 [[texture(0)]], texture2d<int> t1 [[texture(1)]], texture2d<int> t2 [[texture(2)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    int r = t0.read(p).x;
    int2 rg = t1.read(p).xy;
    int4 rgba = t2.read(p);
    return float4(saturate(float(r + 64) / 128.0f), saturate(float(rg.y + 64) / 128.0f), saturate(float(rgba.z + 64) / 128.0f), 1.0f);
}

// 1485: RGBA32Float HDR RT write & tone-map sample
fragment float4 fs_hdr32_write_w40(VOut in [[stage_in]]) {
    return float4(in.uv.x * 4.0f, in.uv.y * 3.0f, (1.0f - in.uv.x) * 2.5f, 1.0f);
}
fragment float4 fs_hdr32_tonemap_w40(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float3 hdr = t.sample(s, in.uv).rgb;
    float3 mapped = hdr / (1.0f + hdr);
    return float4(mapped, 1.0f);
}

// 1486: R16Float & RG16Float RT write & sample
fragment float4 fs_f16_pair_comp_w40(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    float r = t0.sample(s, in.uv).r;
    float2 gb = t1.sample(s, in.uv).rg;
    return float4(saturate(r), saturate(gb.x), saturate(gb.y), 1.0f);
}

// 1488: Sampler lodMinClamp & lodMaxClamp
fragment float4 fs_lod_clamp_w40(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],
    sampler s_min2 [[sampler(0)]], sampler s_max1 [[sampler(1)]]) {
    if (in.uv.x < 0.5f) return t.sample(s_min2, in.uv, level(0.0f)); // clamped up to mip 2
    return t.sample(s_max1, in.uv, level(3.0f));                      // clamped down to mip 1
}

// 1489: MirrorRepeat vs ClampToEdge vs Repeat
fragment float4 fs_addr_modes_w40(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],
    sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]], sampler s2 [[sampler(2)]]) {
    float2 uv = float2(fract(in.uv.x * 3.0f), in.uv.y) * 3.0f - 1.0f;
    if (in.uv.x < 1.0f / 3.0f) return t.sample(s0, uv);
    if (in.uv.x < 2.0f / 3.0f) return t.sample(s1, uv);
    return t.sample(s2, uv);
}

// 1490: gather all 4 components (x/y/z/w) with int2(1, 0) offset
fragment float4 fs_gather_rgba_off_w40(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 gx = t.gather(s, in.uv, int2(1, 0), component::x);
    float4 gy = t.gather(s, in.uv, int2(1, 0), component::y);
    float4 gz = t.gather(s, in.uv, int2(1, 0), component::z);
    float4 gw = t.gather(s, in.uv, int2(1, 0), component::w);
    return float4((gx.x + gx.y + gx.z + gx.w) * 0.25f,
                  (gy.x + gy.y + gy.z + gy.w) * 0.25f,
                  (gz.x + gz.y + gz.z + gz.w) * 0.25f,
                  (gw.x + gw.y + gw.z + gw.w) * 0.25f);
}

// 1499: Compute 64-bit int/uint arithmetic, shifts, bitwise, comparisons
kernel void cs_i64_ops_w40(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    int64_t  a = int64_t(tid + 1u) * 0x100000003LL - 0x400000000LL;
    int64_t  b = int64_t(tid + 2u) * 0x000010007LL;
    int64_t  s = (a + b) - (a >> 3);
    uint64_t u = (uint64_t(tid + 1u) * 0x123456789ULL) ^ (uint64_t(tid) << 33);
    uint64_t m = (uint64_t(tid + 3u) * 0x100000001ULL) & 0x00FFFFFFFFFFFFFFULL;
    uint cmp = (a < b ? 1u : 0u) | (u > m ? 2u : 0u);
    out[tid * 4u + 0u] = uint(uint64_t(s) & 0xFFFFFFFFULL);
    out[tid * 4u + 1u] = uint((uint64_t(s) >> 32) & 0xFFFFFFFFULL);
    out[tid * 4u + 2u] = uint((u ^ m) & 0xFFFFFFFFULL);
    out[tid * 4u + 3u] = cmp | (uint(((u ^ m) >> 32) & 0xFFFFFFFCULL));
}

// 1500: 16x16 threadgroup 2D 5-point stencil blur into storage texture
kernel void cs_tg_blur5_w40(texture2d<float, access::read>  src [[texture(0)]],
                            texture2d<float, access::write> dst [[texture(1)]],
                            uint2 gid [[thread_position_in_grid]],
                            uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float4 tile[16][16];
    tile[lid.y][lid.x] = src.read(gid);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint lx0 = (lid.x > 0u) ? (lid.x - 1u) : 0u;
    uint lx1 = (lid.x < 15u) ? (lid.x + 1u) : 15u;
    uint ly0 = (lid.y > 0u) ? (lid.y - 1u) : 0u;
    uint ly1 = (lid.y < 15u) ? (lid.y + 1u) : 15u;
    float4 avg = (tile[lid.y][lid.x] * 2.0f + tile[lid.y][lx0] + tile[lid.y][lx1] + tile[ly0][lid.x] + tile[ly1][lid.x]) / 6.0f;
    dst.write(float4(avg.rgb, 1.0f), gid);
}

// 1501: 32-thread Blelloch exclusive prefix scan in threadgroup memory
kernel void cs_tg_blelloch32_w40(const device uint *inp [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint tid [[thread_position_in_threadgroup]]) {
    threadgroup uint tmp[32];
    tmp[tid] = inp[tid];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint off = 1u; off < 32u; off <<= 1u) {
        uint idx = (tid + 1u) * (off << 1u) - 1u;
        if (idx < 32u) tmp[idx] += tmp[idx - off];
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    if (tid == 0u) tmp[31] = 0u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint off = 16u; off > 0u; off >>= 1u) {
        uint idx = (tid + 1u) * (off << 1u) - 1u;
        if (idx < 32u) {
            uint t = tmp[idx - off];
            tmp[idx - off] = tmp[idx];
            tmp[idx] += t;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out[tid] = tmp[tid];
}

// 1502: simd_prefix_inclusive_sum & simd_prefix_exclusive_sum on uint & int
kernel void cs_simd_prefix_ui_w40(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    uint uv = (lid + 1u) * 3u;
    int  iv = int(lid) * 5 - 7;
    uint ui = simd_prefix_inclusive_sum(uv);
    uint ue = simd_prefix_exclusive_sum(uv);
    int  si = simd_prefix_inclusive_sum(iv);
    int  se = simd_prefix_exclusive_sum(iv);
    if (lid < 4u) {
        out[lid * 4u + 0u] = ui;
        out[lid * 4u + 1u] = ue;
        out[lid * 4u + 2u] = uint(si + 100);
        out[lid * 4u + 3u] = uint(se + 100);
    }
}

// 1503: simd_product & simd_prefix_inclusive_product on float & int
kernel void cs_simd_prod_w40(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 2u) * 0.5f; // 1.0, 1.5, 2.0, 2.5 -> prod=7.5
    int   iv = int(lid + 1u) * (lid == 1u ? -1 : 1); // 1, -2, 3, 4 -> prod=-24
    float fp = simd_product(fv);
    float fpi = simd_prefix_inclusive_product(fv);
    int   ip = simd_product(iv);
    int   ipi = simd_prefix_inclusive_product(iv);
    if (lid < 4u) {
        out[lid * 4u + 0u] = uint(fp * 10.0f + 0.5f);
        out[lid * 4u + 1u] = uint(fpi * 10.0f + 0.5f);
        out[lid * 4u + 2u] = uint(ip + 100);
        out[lid * 4u + 3u] = uint(ipi + 100);
    }
}

// 1504: Compute read_write texture2d<half> (RGBA16Float) in-place
kernel void cs_rw_rgba16f_w40(texture2d<half, access::read_write> tex [[texture(0)]],
                              uint2 gid [[thread_position_in_grid]]) {
    half4 v = tex.read(gid);
    v.rgb = saturate(v.rgb * 0.6h + half3(0.3h, 0.15h, 0.25h));
    tex.write(v, gid);
}

// 1505: Compute write RGBA32Uint + fragment read
kernel void cs_write_rgba32u_w40(texture2d<uint, access::write> dst [[texture(0)]],
                                 uint2 gid [[thread_position_in_grid]]) {
    dst.write(uint4(gid.x * 8u, gid.y * 8u, (gid.x ^ gid.y) * 8u, 255u), gid);
}
fragment float4 fs_read_rgba32u_w40(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint4 v = t.read(p);
    return float4(float3(v.rgb) / 255.0f, 1.0f);
}

// 1506: Compute function constants (bool, int, uint, float)
constant bool  FC_ENABLE_W40 [[function_constant(400)]];
constant int   FC_BIAS_W40   [[function_constant(401)]];
constant uint  FC_SCALE_W40  [[function_constant(402)]];
constant float FC_GAIN_W40   [[function_constant(403)]];
kernel void cs_func_const_w40(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    int base = int(tid * FC_SCALE_W40) + FC_BIAS_W40;
    float f = float(base) * (FC_ENABLE_W40 ? FC_GAIN_W40 : 1.0f);
    out[tid] = uint(max(f, 0.0f) + 0.5f);
}

// 1507: Fragment function constants
constant bool   FR_INV_W40   [[function_constant(410)]];
constant float  FR_GAIN_W40  [[function_constant(411)]];
constant uint   FR_CH_W40    [[function_constant(412)]];
fragment float4 fs_func_const_w40(VOut in [[stage_in]]) {
    float2 uv = FR_INV_W40 ? (1.0f - in.uv) : in.uv;
    float3 c = float3(uv.x, uv.y, (FR_CH_W40 == 1u) ? 0.85f : 0.25f) * FR_GAIN_W40;
    return float4(saturate(c), 1.0f);
}

// 1508: E2E Shadow Mapping (Pass 1 depth caster -> Pass 2 PCF sample_compare + gather_compare)
fragment float4 fs_shadow_lit_w40(VOut in [[stage_in]], depth2d<float> smap [[texture(0)]], sampler cs [[sampler(0)]]) {
    // Receiver depth varies linearly from 0.2 to 0.8 across X; caster in shadow map is at z=0.45 in center box
    float rec_z = 0.48f;
    float vis_s = smap.sample_compare(cs, in.uv, rec_z);
    float4 g = smap.gather_compare(cs, in.uv, rec_z);
    float vis = vis_s * 0.5f + (g.x + g.y + g.z + g.w) * 0.125f;
    float3 base = float3(0.3f + 0.5f * in.uv.x, 0.55f, 0.35f + 0.4f * in.uv.y);
    return float4(base * (0.25f + 0.75f * vis), 1.0f);
}

// ============================================================================
// Wave 41 (1509..1548): 40 differential tests (1,560 total)
// ============================================================================

// 1509: select & ternary across all int/half/float vector widths
fragment float4 fs_vec_select_all_w41(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    bool4 m = bool4(ix < 32, iy < 32, ((ix + iy) & 1) == 0, ix > iy);
    char4 c4 = select(char4(-40, 20, -10, 50), char4(60, -30, 80, -20), m);
    uchar4 u4 = select(uchar4(20, 40, 60, 80), uchar4(200, 180, 160, 240), m);
    short4 s4 = select(short4(-1000, 2000, -3000, 4000), short4(5000, -4000, 3000, -2000), m);
    int4 i4 = (ix < 32) ? int4(10, 20, 30, 40) : int4(-10, 40, -20, 60);
    half4 h4 = select(half4(0.2h, 0.4h, 0.6h, 0.8h), half4(0.9h, 0.1h, 0.8h, 0.3h), m);
    float r = saturate(float(int(c4.x) + int(c4.y) + 100) / 200.0f * 0.5f + float(h4.x) * 0.5f);
    float g = saturate(float(uint(u4.z) + uint(u4.w)) / 480.0f * 0.5f + float(int(s4.x) + 5000) / 10000.0f * 0.5f);
    float b = saturate(float(i4.x + i4.w + 40) / 140.0f * 0.5f + float(h4.z) * 0.5f);
    return float4(r, g, b, 1.0f);
}

// 1510: Scalar narrow unary -, ~, abs, popcount, clz, ctz (incl. -128 / -32768)
fragment float4 fs_narrow_unary_w41(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    char c = char(ix * 4 - 128);
    char c_neg = char(-c);
    char c_abs = abs(c);
    uchar uc = uchar(~uchar(ix * 4));
    short s = short(iy * 1024 - 32768);
    short s_neg = short(-s);
    ushort us = ushort(~ushort(iy * 1024));
    uint bits = uint(popcount(uc)) + uint(clz(us)) + uint(ctz(ushort(us | 1u)));
    float r = saturate(float(int(c_neg) + int(c_abs) + 128) / 384.0f);
    float g = saturate(float(int(s_neg) / 256 + 128) / 256.0f);
    float b = saturate(float(bits) / 40.0f);
    return float4(r, g, b, 1.0f);
}

// 1511: Boolean vector any/all/not/and/or/xor
fragment float4 fs_bool_vec_ops_w41(VOut in [[stage_in]]) {
    float2 uv = in.uv;
    bool4 a = bool4(uv.x > 0.25f, uv.x > 0.5f, uv.x > 0.75f, uv.y > 0.5f);
    bool4 b = bool4(uv.y > 0.25f, uv.y > 0.5f, uv.y > 0.75f, uv.x > 0.5f);
    bool4 c = (a && !b) || (!a && b); // XOR via logical ops
    bool4 d = a && b;
    float r = (any(c) ? 0.5f : 0.0f) + (all(a) ? 0.45f : 0.0f);
    float g = (any(d) ? 0.5f : 0.0f) + (all(d) ? 0.45f : 0.0f);
    float bl = (c.x ? 0.25f : 0.0f) + (c.y ? 0.25f : 0.0f) + (c.z ? 0.25f : 0.0f) + (c.w ? 0.25f : 0.0f);
    return float4(saturate(r), saturate(g), saturate(bl), 1.0f);
}

// 1512: Vector swizzle write masks on int4/uint4/short4/half4/float4
fragment float4 fs_vec_swizzle_wr_w41(VOut in [[stage_in]]) {
    int4 iv = int4(int(in.pos.x), int(in.pos.y), 10, 20);
    iv.zw = iv.yx + int2(5, 15);
    iv.xz = iv.zx;
    short4 sv = short4(10, 20, 30, 40);
    sv.yw = short2(int(in.pos.x), int(in.pos.y));
    half4 hv = half4(0.1h, 0.2h, 0.3h, 0.4h);
    hv.rg = half2(half(in.uv.y), half(in.uv.x));
    float4 fv = float4(0.0f);
    fv.rgb = float3(float(iv.x + iv.z) / 160.0f, float(sv.y + sv.w) / 140.0f, float(hv.r + hv.g) * 0.5f);
    fv.a = 1.0f;
    return saturate(fv);
}

// 1513: rsqrt, sqrt, length_squared, distance_squared, normalize (float & half)
fragment float4 fs_geom_fast_w41(VOut in [[stage_in]]) {
    float3 p = float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.6f);
    float3 q = float3(0.3f, -0.4f, 0.5f);
    float ls = length_squared(p);
    float ds = distance_squared(p, q);
    float rs = rsqrt(max(ls, 0.05f));
    float3 n = normalize(p);
    half3 hn = normalize(half3(half(p.x), half(p.y), 0.6h));
    return float4(saturate(n.x * 0.5f + 0.5f),
                  saturate(float(hn.y) * 0.5f + 0.5f),
                  saturate(sqrt(ds) * 0.4f + rs * 0.25f), 1.0f);
}

// 1514: round, rint, floor, ceil, trunc, fract on negative & positive values
fragment float4 fs_round_all_w41(VOut in [[stage_in]]) {
    float x = in.uv.x * 6.0f - 3.0f; // [-3, 3]
    float y = in.uv.y * 6.0f - 3.0f;
    float r = saturate((round(x) + rint(y) + 6.0f) / 12.0f);
    float g = saturate((floor(x) + ceil(y) + 6.0f) / 12.0f);
    float b = saturate((trunc(x) + 3.0f) / 6.0f * 0.5f + fract(y) * 0.5f);
    return float4(r, g, b, 1.0f);
}

// 1515: sincos (out-ref intrinsic), pow, exp, log, tan
fragment float4 fs_sincos_trans_w41(VOut in [[stage_in]]) {
    float a = in.uv.x * 4.0f - 2.0f;
    float c = 0.0f;
    float s = sincos(a, c);
    float2 a2 = float2(in.uv.x * 2.5f, in.uv.y * 2.5f);
    float2 c2 = float2(0.0f);
    float2 s2 = sincos(a2, c2);
    float t = clamp(tan(in.uv.y * 1.2f - 0.6f), -2.0f, 2.0f);
    float p = pow(in.uv.x + 0.1f, 1.7f) + log(in.uv.y + 1.0f) * 0.5f + exp(in.uv.x * 0.5f) * 0.2f;
    return float4(saturate(s * 0.5f + 0.5f),
                  saturate((c + s2.x + c2.y) * 0.2f + 0.5f),
                  saturate(t * 0.25f + p * 0.25f + 0.25f), 1.0f);
}

// 1516: dfdx, dfdy, fwidth on float/float2/float3/float4
fragment float4 fs_derivs_vec_w41(VOut in [[stage_in]]) {
    float f = sin(in.uv.x * 6.28318f) * cos(in.uv.y * 6.28318f);
    float2 v2 = float2(in.uv.x * in.uv.x, in.uv.y * in.uv.y);
    float3 v3 = float3(f, v2.x + v2.y, in.uv.x - in.uv.y);
    float d1 = fwidth(f) * 4.0f;
    float2 d2 = abs(dfdx(v2)) * 20.0f + abs(dfdy(v2)) * 20.0f;
    float3 d3 = fwidth(v3) * 8.0f;
    return float4(saturate(d1), saturate(d2.x + d2.y), saturate((d3.x + d3.y + d3.z) * 0.33f), 1.0f);
}

// 1517: front_facing + pos.z + pos.w
fragment float4 fs_front_facing_w41(VOut in [[stage_in]], bool ff [[front_facing]]) {
    return float4(ff ? 0.9f : 0.2f, ff ? 0.3f : 0.85f, saturate(in.pos.z + 0.2f), 1.0f);
}

// 1518: Fragment depth output [[depth(greater)]] & [[depth(less)]]
struct FragDepthGrW41 { float4 col [[color(0)]]; float z [[depth(greater)]]; };
struct FragDepthLsW41 { float4 col [[color(0)]]; float z [[depth(less)]]; };
fragment FragDepthGrW41 fs_depth_gr_w41(VOut in [[stage_in]]) {
    FragDepthGrW41 o;
    o.col = float4(0.9f, 0.25f, 0.2f, 1.0f);
    o.z = max(in.pos.z, in.uv.x); // >= rasterized z (0.2)
    return o;
}
fragment FragDepthLsW41 fs_depth_ls_w41(VOut in [[stage_in]]) {
    FragDepthLsW41 o;
    o.col = float4(0.2f, 0.85f, 0.35f, 1.0f);
    o.z = min(in.pos.z, in.uv.y); // <= rasterized z (0.8)
    return o;
}

// 1519: Dynamic loop over cbuf array of structs
struct LightW41 { float4 pos; float4 col; float radius; int kind; float2 pad; };
struct SceneLightsW41 { LightW41 lights[8]; int count; int pad0; int pad1; int pad2; };
fragment float4 fs_cbuf_light_arr_w41(VOut in [[stage_in]], constant SceneLightsW41 &sc [[buffer(0)]]) {
    float3 acc = float3(0.05f);
    for (int i = 0; i < sc.count; ++i) {
        float2 d = in.uv - sc.lights[i].pos.xy;
        float dist = length(d);
        float att = saturate(1.0f - dist / sc.lights[i].radius);
        float w = (sc.lights[i].kind == 1) ? (att * att) : att;
        acc += sc.lights[i].col.rgb * w * 0.45f;
    }
    return float4(saturate(acc), 1.0f);
}

// 1520: 4-attachment MRT with independent blend per attachment
struct MRT4F4W41 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
fragment MRT4F4W41 fs_mrt4_indep_blend_w41(VOut in [[stage_in]]) {
    MRT4F4W41 o;
    o.c0 = float4(0.8f, 0.3f, 0.2f, 0.5f);
    o.c1 = float4(0.2f, 0.9f, 0.4f, 0.5f);
    o.c2 = float4(0.2f, 0.3f, 0.4f, 1.0f);
    o.c3 = float4(0.85f, 0.25f, 0.75f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_quad_comp_w41(VOut in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
    texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]], sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f);
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return t0.sample(s, q);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return t1.sample(s, q);
    if (in.uv.x < 0.5f) return t2.sample(s, q);
    return t3.sample(s, q);
}

// 1527: Sample all 6 faces of a rendered cubemap
fragment float4 fs_sample_cube6_w41(VOut in [[stage_in]], texturecube<float> cube [[texture(0)]], sampler s [[sampler(0)]]) {
    uint col = min(uint(in.uv.x * 3.0f), 2u);
    uint row = min(uint(in.uv.y * 2.0f), 1u);
    uint f = row * 3u + col;
    float2 p = fract(in.uv * float2(3.0f, 2.0f)) * 1.4f - 0.7f;
    float3 d = (f == 0u) ? float3( 1.0f, -p.y, -p.x)
             : (f == 1u) ? float3(-1.0f, -p.y,  p.x)
             : (f == 2u) ? float3( p.x,  1.0f,  p.y)
             : (f == 3u) ? float3( p.x, -1.0f, -p.y)
             : (f == 4u) ? float3( p.x, -p.y,  1.0f)
                         : float3(-p.x, -p.y, -1.0f);
    return cube.sample(s, d);
}

// 1528: Sample 3 mips (0, 1, 2) in 3 vertical strips
fragment float4 fs_3mips_strip_w41(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 1.0f / 3.0f) ? 0.0f : ((in.uv.x < 2.0f / 3.0f) ? 1.0f : 2.0f);
    return t.sample(s, float2(fract(in.uv.x * 3.0f), in.uv.y), level(lod));
}

// 1529: Unnormalized pixel-coordinate sampler
fragment float4 fs_unnorm_smp_w41(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return t.sample(s, in.uv * 16.0f);
}

// 1531: Non-normalized integer vertex attributes (Int2, UInt2, Short2, UShort2, Char2, UChar2)
struct VInIntAttrW41 {
    float2  pos [[attribute(0)]];
    int2    i2  [[attribute(1)]];
    uint2   u2  [[attribute(2)]];
    short2  s2  [[attribute(3)]];
    ushort2 w2  [[attribute(4)]];
    char2   c2  [[attribute(5)]];
    uchar2  b2  [[attribute(6)]];
};
vertex VOut vs_int_attrs_w41(VInIntAttrW41 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    float r = saturate(float(in.i2.x + int(in.s2.x) + int(in.c2.x) + 100) / 300.0f);
    float g = saturate(float(in.u2.y + uint(in.w2.y) + uint(in.b2.y)) / 300.0f);
    float b = saturate(float(in.i2.y + int(in.c2.y) + int(in.u2.x)) / 250.0f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// 1539: Compute setBufferOffset (including non-256B aligned offsets)
kernel void cs_buf_off_w41(const device uint *inp [[buffer(0)]],
                           device uint *out [[buffer(1)]],
                           uint tid [[thread_position_in_grid]]) {
    out[tid] = inp[tid] * 3u + tid + 1u;
}

// 1540: Compute CAS-loop lock-free max + atomic histogram
kernel void cs_cas_hist_w41(const device uint *inp [[buffer(0)]],
                            device atomic_uint *hist [[buffer(1)]],
                            device atomic_uint *maxv [[buffer(2)]],
                            uint tid [[thread_position_in_grid]]) {
    uint v = inp[tid];
    atomic_fetch_add_explicit(&hist[v & 7u], 1u, memory_order_relaxed);
    uint cur = atomic_load_explicit(&maxv[0], memory_order_relaxed);
    while (v > cur) {
        if (atomic_compare_exchange_weak_explicit(&maxv[0], &cur, v, memory_order_relaxed, memory_order_relaxed)) break;
    }
}

// 1541: 8x8 threadgroup matrix transpose with +1 padding
kernel void cs_tg_transpose8_w41(const device uint *inp [[buffer(0)]],
                                 device uint *out [[buffer(1)]],
                                 uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup uint tile[8][9];
    tile[lid.y][lid.x] = inp[lid.y * 8u + lid.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[lid.y * 8u + lid.x] = tile[lid.x][lid.y];
}

// 1542: simd_and, simd_or, simd_xor, simd_sum on uint
kernel void cs_simd_bit_w41(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    uint v = (lid == 0u) ? 0x0Fu : ((lid == 1u) ? 0x3Eu : ((lid == 2u) ? 0x5Au : 0x7Eu));
    uint a = simd_and(v);
    uint o = simd_or(v);
    uint x = simd_xor(v);
    uint s = simd_sum(v);
    if (lid == 0u) { out[0] = a; out[1] = o; out[2] = x; out[3] = s; }
}

// 1543: quad_shuffle, quad_shuffle_xor, quad_broadcast
kernel void cs_quad_ops_w41(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 1u) * 3.0f;
    uint  uv = (lid + 1u) * 11u;
    float fs = quad_shuffle(fv, (3u - (lid & 3u)));
    uint  ux = quad_shuffle_xor(uv, 2u);
    uint  ub = quad_broadcast(uv, 1u);
    if (lid < 4u) {
        out[lid * 3u + 0u] = uint(fs + 0.5f);
        out[lid * 3u + 1u] = ux;
        out[lid * 3u + 2u] = ub;
    }
}

// 1544: Compute write R32Float & RG32Float
kernel void cs_write_f32_pair_w41(texture2d<float, access::write> t0 [[texture(0)]],
                                  texture2d<float, access::write> t1 [[texture(1)]],
                                  uint2 gid [[thread_position_in_grid]]) {
    float2 uv = float2(gid) / 31.0f;
    t0.write(float4(uv.x, 0.0f, 0.0f, 1.0f), gid);
    t1.write(float4(uv.y, 1.0f - uv.x * 0.5f, 0.0f, 1.0f), gid);
}

// 1545: Compute read_write R32Uint in-place accumulation
kernel void cs_rw_r32u_w41(texture2d<uint, access::read_write> t [[texture(0)]],
                           constant uint &addv [[buffer(0)]],
                           uint2 gid [[thread_position_in_grid]]) {
    uint v = t.read(gid).x;
    t.write(uint4(v + gid.x * 3u + gid.y * 2u + addv, 0u, 0u, 0u), gid);
}
fragment float4 fs_read_r32u_w41(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    uint v = t.read(p).x;
    return float4(saturate(float(v) / 255.0f), saturate(float(v % 128u) / 128.0f), 0.35f, 1.0f);
}

// 1546: Compute kernel sampling mipmapped texture2d with sampler
kernel void cs_sample_mip_w41(texture2d<float, access::sample> src [[texture(0)]],
                              texture2d<float, access::write>  dst [[texture(1)]],
                              sampler s [[sampler(0)]],
                              uint2 gid [[thread_position_in_grid]]) {
    float2 uv = (float2(gid) + 0.5f) / 64.0f;
    float lod = (uv.x < 0.5f) ? ((uv.y < 0.5f) ? 0.0f : 2.0f) : ((uv.y < 0.5f) ? 1.0f : 3.0f);
    dst.write(src.sample(s, fract(uv * 2.0f), level(lod)), gid);
}

// 1547: Compute constant struct array + mixed SSBO struct output
struct CfgItemW41 { float scale; int bias; float2 pad; };
struct OutRecW41  { half4 col; int2 tag; float sum; float pad; };
kernel void cs_mixed_struct_w41(constant CfgItemW41 *cfg [[buffer(0)]],
                                const device float *inp [[buffer(1)]],
                                device OutRecW41 *out [[buffer(2)]],
                                uint tid [[thread_position_in_grid]]) {
    CfgItemW41 c = cfg[tid & 3u];
    float v = inp[tid] * c.scale + float(c.bias);
    out[tid].col = half4(half(v * 0.1f), half(v * 0.2f), half(0.5f), half(1.0f));
    out[tid].tag = int2(int(tid) * 2 - 5, c.bias);
    out[tid].sum = v;
    out[tid].pad = 0.0f;
}

// 1548: E2E Compute particle simulation -> Instanced quad rendering
struct ParticleW41 { float2 pos; float2 vel; float4 col; };
kernel void cs_sim_particles_w41(device ParticleW41 *ps [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    // 4x4 grid of particles, stepped forward by vel * 0.5 -> exact grid positions
    uint gx = tid & 3u, gy = tid >> 2;
    float2 p0 = float2(-0.625f + float(gx) * 0.375f, -0.625f + float(gy) * 0.375f);
    float2 v  = float2(0.125f, 0.125f);
    ps[tid].pos = p0 + v * 0.5f;
    ps[tid].vel = v;
    ps[tid].col = float4(0.2f + 0.25f * float(gx), 0.2f + 0.25f * float(gy), 0.85f - 0.15f * float(gx), 1.0f);
}
vertex VOut vs_particle_inst_w41(const device float2 *quad [[buffer(0)]],
                                 const device ParticleW41 *ps [[buffer(1)]],
                                 uint vid [[vertex_id]], uint iid [[instance_id]]) {
    VOut o;
    o.pos = float4(quad[vid] * 0.125f + ps[iid].pos, 0.0f, 1.0f);
    o.uv  = quad[vid] * 0.5f + 0.5f;
    o.col = ps[iid].col;
    return o;
}

// ============================================================================
// Wave 42 (1549..1588): 40 differential tests (1,600 TOTAL MILESTONE!)
// ============================================================================

// 1549: rotate & absdiff on signed/unsigned scalar & vector types
fragment float4 fs_rotate_absdiff_w42(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x), iy = uint(in.pos.y);
    uint ur = rotate(ix * 0x01010101u + 0x12345678u, (iy & 15u) + 1u);
    uchar ucr = rotate(uchar(ix * 4u + 3u), uchar((iy & 7u)));
    ushort usr = rotate(ushort(iy * 517u + 7u), ushort(ix & 15u));
    int da = int(ix) * 3 - 90, db = int(iy) * 3 - 80;
    uint ad_s = absdiff(da, db);
    uint ad_u = absdiff(ix * 4u, iy * 4u);
    int2 v2a = int2(da, -db), v2b = int2(-da / 2, db);
    uint2 ad_v2 = absdiff(v2a, v2b);
    float r = saturate(float((ur & 255u) + uint(ucr)) / 510.0f);
    float g = saturate(float((uint(usr) >> 8u) + ad_s) / 450.0f);
    float b = saturate(float(ad_u + (ad_v2.x & 255u) + (ad_v2.y & 255u)) / 765.0f);
    return float4(r, g, b, 1.0f);
}

// 1550: addsat, subsat, hadd, rhadd on signed & unsigned ints
fragment float4 fs_sat_hadd_w42(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    char ca = char(ix * 4 - 128), cb = char(iy * 4 - 128);
    char c_add = addsat(ca, cb);
    char c_sub = subsat(ca, cb);
    char c_ha  = hadd(ca, cb);
    char c_rha = rhadd(ca, cb);
    uchar ua = uchar(ix * 4), ub = uchar(iy * 4);
    uchar u_add = addsat(ua, ub);
    uchar u_sub = subsat(ua, ub);
    uchar u_rha = rhadd(ua, ub);
    short sa = short(ix * 1000 - 30000), sb = short(iy * 1000 - 30000);
    short s_add = addsat(sa, sb);
    short s_ha  = hadd(sa, sb);
    float r = saturate(float(int(c_add) + int(c_sub) + 256) / 512.0f);
    float g = saturate(float(int(c_ha) + int(c_rha) + int(s_add) / 256 + int(s_ha) / 256 + 512) / 1024.0f);
    float b = saturate(float(uint(u_add) + uint(u_sub) + uint(u_rha)) / 765.0f);
    return float4(r, g, b, 1.0f);
}

// 1551: half/half2/half3/half4 min, max, clamp, mix, step, smoothstep
fragment float4 fs_half_mix_smooth_w42(VOut in [[stage_in]]) {
    half2 uv = half2(half(in.uv.x), half(in.uv.y));
    half4 a = half4(uv.x, uv.y, 1.0h - uv.x, 0.5h);
    half4 b = half4(0.8h, 0.2h, 0.6h, 0.9h);
    half4 m = mix(a, b, half4(uv.x));
    half4 c = clamp(min(max(m, half4(0.15h)), half4(0.85h)), half4(0.1h), half4(0.9h));
    half st = step(0.4h, uv.x);
    half sm = smoothstep(0.15h, 0.85h, uv.y);
    return float4(saturate(float(c.x) * 0.5f + float(st) * 0.5f),
                  saturate(float(c.y) * 0.5f + float(sm) * 0.5f),
                  saturate(float(c.z)), 1.0f);
}

// 1552: half & half2 trig, exp, log, pow, sqrt, rsqrt
fragment float4 fs_half_trans_w42(VOut in [[stage_in]]) {
    half x = half(in.uv.x * 2.0f + 0.2f);
    half y = half(in.uv.y * 2.0f + 0.2f);
    half2 v2 = half2(x, y);
    half2 s2 = sin(v2);
    half2 c2 = cos(v2);
    half r = saturate(float(s2.x + c2.y) * 0.25f + 0.5f);
    half g = saturate(float(exp2(half(in.uv.x)) * 0.25h + log2(x + 1.0h) * 0.35h));
    half b = saturate(float(sqrt(x) * 0.3h + rsqrt(y + 0.5h) * 0.3h + pow(half(in.uv.x + 0.2f), 1.5h) * 0.25h));
    return float4(float(r), float(g), float(b), 1.0f);
}

// 1553: 3-lane integer vectors (int3, uint3, short3, ushort3, char3, uchar3)
fragment float4 fs_int_vec3_all_w42(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    int3 i3 = int3(ix - 32, iy - 32, ix - iy);
    int3 i3r = (i3 * int3(3, -2, 5)) + int3(10, 20, -15);
    uint3 u3 = uint3(uint(ix), uint(iy), uint(ix + iy)) ^ uint3(0x15u, 0x2Au, 0x33u);
    short3 s3 = short3(ix * 200 - 6000, iy * 200 - 6000, (ix - iy) * 150);
    short3 s3c = clamp(s3, short3(-3000), short3(3000));
    uchar3 b3 = uchar3(uint(ix * 4), uint(iy * 4), uint(255 - ix * 3));
    uchar3 b3s = select(b3, uchar3(200, 150, 100), b3 < uchar3(128));
    float r = saturate(float(i3r.x + i3r.y + i3r.z + 300) / 600.0f);
    float g = saturate(float(int(s3c.x) + int(s3c.y) + int(s3c.z) + 9000) / 18000.0f);
    float b = saturate(float(u3.x + uint(b3s.y) + uint(b3s.z)) / 600.0f);
    return float4(r, g, b, 1.0f);
}

// 1554: Local 2D array dynamic read/write in nested loops
fragment float4 fs_local_2d_dyn_w42(VOut in [[stage_in]]) {
    int grid[4][4];
    int ix = int(in.pos.x) & 3, iy = int(in.pos.y) & 3;
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            grid[y][x] = (x + 1) * 17 + (y + 1) * 23 + ix * 3 - iy * 2;
        }
    }
    int v0 = grid[iy][ix];
    int v1 = grid[(iy + 1) & 3][(ix + 2) & 3];
    float2 pts[3][3];
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 3; ++x)
            pts[y][x] = float2(in.uv.x * float(x + 1) * 0.3f, in.uv.y * float(y + 1) * 0.3f);
    float2 p = pts[iy % 3][ix % 3];
    return float4(saturate(float(v0) / 180.0f), saturate(float(v1) / 180.0f), saturate(p.x + p.y), 1.0f);
}

// 1555: do-while loop with nested break/continue & multiple phis
fragment float4 fs_dowhile_phi_w42(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    int i = 0;
    int icnt = 0;
    float acc = 0.0f;
    float4 v = float4(0.1f, 0.2f, 0.3f, 1.0f);
    do {
        i += 1;
        if (((ix + i) & 3) == 0) continue;
        acc += 0.12f * float(i);
        v.rg += float2(0.08f, 0.06f);
        icnt += 1;
        if (icnt >= 4 && ((iy & 1) == 0)) break;
    } while (i < 7);
    return float4(saturate(v.r + acc * 0.2f), saturate(v.g + float(icnt) * 0.1f), saturate(v.b + float(i) * 0.08f), 1.0f);
}

// 1556: packed_float2, packed_float3, packed_half2, packed_half3, packed_half4 in cbuf
struct PackedFloatHalfW42 {
    packed_float2 pf2;
    packed_float3 pf3;
    float pad0;
    packed_half2 ph2;
    packed_half3 ph3;
    half pad1;
    packed_half4 ph4;
};
fragment float4 fs_packed_fh_cbuf_w42(VOut in [[stage_in]], constant PackedFloatHalfW42 &u [[buffer(0)]]) {
    float r = saturate((u.pf2.x + u.pf3.x + float(u.ph2.x) + in.uv.x) * 0.25f);
    float g = saturate((u.pf2.y + u.pf3.y + float(u.ph3.y) + in.uv.y) * 0.25f);
    float b = saturate((u.pf3.z + float(u.ph3.z) + float(u.ph4.x) + float(u.ph4.z)) * 0.25f);
    return float4(r, g, b, 1.0f);
}

// 1557: MSAA4 [[sample_mask]] output
struct MaskOutW42 { float4 col [[color(0)]]; uint mask [[sample_mask]]; };
fragment MaskOutW42 fs_msaa4_mask_w42(VOut in [[stage_in]]) {
    MaskOutW42 o;
    o.col = float4(0.95f, 0.45f, 0.15f, 1.0f);
    o.mask = (in.uv.x < 0.25f) ? 0x1u : ((in.uv.x < 0.5f) ? 0x3u : ((in.uv.x < 0.75f) ? 0x7u : 0xFu));
    return o;
}

// 1558: MSAA4 alpha-to-coverage discrete bands (0%, 50%, 100% — vendor dithering independent)
fragment float4 fs_msaa4_a2c_w42(VOut in [[stage_in]]) {
    float a = (in.uv.x < 0.33f) ? 0.0f : ((in.uv.x < 0.66f) ? 0.5f : 1.0f);
    return float4(0.9f, 0.85f, 0.2f, a);
}

// 1559: [[early_fragment_tests]] with SSBO atomic counter
[[early_fragment_tests]]
fragment float4 fs_early_z_ssbo_w42(VOut in [[stage_in]], device atomic_uint *cnt [[buffer(0)]]) {
    atomic_fetch_add_explicit(cnt, 1u, memory_order_relaxed);
    return float4(0.2f, 0.9f, 0.3f, 1.0f);
}

// 1560: 4-attachment MRT mixed R32Float + RG16Float + RGBA8Unorm + RGBA16Uint
struct MRT4MixW42 {
    float  c0 [[color(0)]];
    half2  c1 [[color(1)]];
    float4 c2 [[color(2)]];
    uint4  c3 [[color(3)]];
};
fragment MRT4MixW42 fs_mrt4_mix_w42(VOut in [[stage_in]]) {
    MRT4MixW42 o;
    o.c0 = in.uv.x;
    o.c1 = half2(half(in.uv.y), half(1.0f - in.uv.x));
    o.c2 = float4(in.uv.x, 0.5f, in.uv.y, 1.0f);
    o.c3 = uint4(uint(in.pos.x) * 4u, uint(in.pos.y) * 4u, 200u, 255u);
    return o;
}
fragment float4 fs_mrt4_mix_comp_w42(VOut in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
    texture2d<float> t2 [[texture(2)]], texture2d<uint>  t3 [[texture(3)]], sampler s [[sampler(0)]]) {
    float2 q = fract(in.uv * 2.0f);
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) { float v = t0.sample(s, q).r; return float4(v, v * 0.5f, 0.2f, 1.0f); }
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) { float2 v = t1.sample(s, q).rg; return float4(v.x, v.y, 0.3f, 1.0f); }
    if (in.uv.x < 0.5f) return t2.sample(s, q);
    uint2 p = min(uint2(q * 32.0f), uint2(31u));
    uint4 u = t3.read(p);
    return float4(float3(u.rgb) / 255.0f, 1.0f);
}

// 1561: texture2d_ms<float> per-sample read + get_num_samples()
fragment float4 fs_msaa4_read_w42(VOut in [[stage_in]], texture2d_ms<float> ms [[texture(0)]]) {
    uint ns = ms.get_num_samples();
    uint2 p = uint2(in.pos.xy);
    float4 acc = float4(0.0f);
    for (uint s = 0u; s < ns; ++s) acc += ms.read(p, s);
    return float4((acc / float(ns)).rgb, 1.0f);
}

// 1565: RGBA32Uint & RGBA32Sint RT read composite
fragment float4 fs_read_rgba32_us_w42(VOut in [[stage_in]], texture2d<uint> tu [[texture(0)]], texture2d<int> ts [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 32.0f), uint2(31u));
    if (in.uv.x < 0.5f) {
        uint4 u = tu.read(p);
        return float4(saturate(float3(u.rgb) / 128.0f), 1.0f);
    }
    int4 s = ts.read(p);
    return float4(saturate(float3(s.rgb + 64) / 128.0f), 1.0f);
}

// 1566: sRGB view of linear RGBA8 & linear view of sRGB RGBA8
fragment float4 fs_srgb_view_pair_w42(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f) return t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y));
    return t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y));
}

// 1567: texture2d<int>.gather() & texture2d<uint>.gather()
fragment float4 fs_gather_int_uint_w42(VOut in [[stage_in]],
    texture2d<int> ti [[texture(0)]], texture2d<uint> tu [[texture(1)]], sampler s [[sampler(0)]]) {
    int4  gi = ti.gather(s, in.uv, int2(0), component::x);
    uint4 gu = tu.gather(s, in.uv, int2(0), component::y);
    float r = saturate(float(gi.x + gi.y + gi.z + gi.w + 400) / 800.0f);
    float g = saturate(float(gu.x + gu.y + gu.z + gu.w) / 1020.0f);
    return float4(r, g, 0.35f, 1.0f);
}

// 1568: depthcube<float>.sample_compare()
fragment float4 fs_depth_cube_cmp_w42(VOut in [[stage_in]], depthcube<float> dc [[texture(0)]], sampler cs [[sampler(0)]]) {
    uint col = min(uint(in.uv.x * 3.0f), 2u);
    uint row = min(uint(in.uv.y * 2.0f), 1u);
    uint f = row * 3u + col;
    float2 p = fract(in.uv * float2(3.0f, 2.0f)) * 1.4f - 0.7f;
    float3 d = (f == 0u) ? float3( 1.0f, -p.y, -p.x)
             : (f == 1u) ? float3(-1.0f, -p.y,  p.x)
             : (f == 2u) ? float3( p.x,  1.0f,  p.y)
             : (f == 3u) ? float3( p.x, -1.0f, -p.y)
             : (f == 4u) ? float3( p.x, -p.y,  1.0f)
                         : float3(-p.x, -p.y, -1.0f);
    float v = dc.sample_compare(cs, d, 0.5f);
    return float4(v * 0.9f, 0.3f + v * 0.5f, 0.85f - v * 0.5f, 1.0f);
}

// 1569: depth2d_array<float>.sample_compare()
fragment float4 fs_depth_arr_cmp_w42(VOut in [[stage_in]], depth2d_array<float> da [[texture(0)]], sampler cs [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float2 q = float2(fract(in.uv.x * 3.0f), in.uv.y);
    float v = da.sample_compare(cs, q, sl, 0.5f);
    return float4(v * 0.9f, 0.25f + float(sl) * 0.25f, 0.9f - v * 0.6f, 1.0f);
}

// 1570: texture3d.read(uint3, lod) across mips 0, 1, 2
fragment float4 fs_tex3d_read_mips_w42(VOut in [[stage_in]], texture3d<float> t3 [[texture(0)]]) {
    uint lod = (in.uv.x < 1.0f / 3.0f) ? 0u : ((in.uv.x < 2.0f / 3.0f) ? 1u : 2u);
    uint sz = 8u >> lod;
    uint x = min(uint(fract(in.uv.x * 3.0f) * float(sz)), sz - 1u);
    uint y = min(uint(in.uv.y * float(sz)), sz - 1u);
    uint z = sz / 2u;
    return t3.read(uint3(x, y, z), lod);
}

// 1571: Float3, Half2, Half3, UChar4, Char4 vertex formats
struct VInMixW42 {
    float3 pos [[attribute(0)]];
    half2  h2  [[attribute(1)]];
    half3  h3  [[attribute(2)]];
    uchar4 u4  [[attribute(3)]];
    char4  c4  [[attribute(4)]];
};
vertex VOut vs_vfmt_mix_w42(VInMixW42 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos.xy, 0.0f, 1.0f);
    o.uv  = in.pos.xy * 0.5f + 0.5f;
    float r = saturate((float(in.h2.x) + float(in.h3.x) + float(in.u4.x) / 255.0f) / 3.0f);
    float g = saturate((float(in.h2.y) + float(in.h3.y) + float(int(in.c4.y) + 128) / 255.0f) / 3.0f);
    float b = saturate((float(in.h3.z) + float(in.u4.z) / 255.0f + float(int(in.c4.z) + 128) / 255.0f) / 3.0f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// 1572: Per-instance stepRate=2 divisor
struct VInDiv2W42 {
    float2 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
};
vertex VOut vs_step_rate2_w42(VInDiv2W42 in [[stage_in]], uint iid [[instance_id]]) {
    float2 offs[4] = { float2(-0.5f,-0.5f), float2(0.5f,-0.5f), float2(-0.5f,0.5f), float2(0.5f,0.5f) };
    VOut o;
    o.pos = float4(in.pos * 0.35f + offs[iid], 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = in.col;
    return o;
}

// 1579: Dynamic threadgroup memory via setThreadgroupMemoryLength
kernel void cs_dyn_tgmem_w42(const device uint *inp [[buffer(0)]],
                             device uint *out [[buffer(1)]],
                             threadgroup uint *smem [[threadgroup(0)]],
                             uint tid [[thread_position_in_threadgroup]]) {
    smem[tid] = inp[tid] * 2u + 1u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    out[tid] = smem[tid] + smem[15u - tid];
}

// 1580: dispatchThreads non-multiple of threadgroup size (19x13 with 8x8 TG)
kernel void cs_non_mult_grid_w42(device uint *out [[buffer(0)]],
                                 uint2 gid [[thread_position_in_grid]],
                                 uint2 gsz [[threads_per_grid]]) {
    out[gid.y * gsz.x + gid.x] = gid.y * 100u + gid.x + 1u;
}

// 1581: atomic_fetch_sub & atomic_fetch_add with negative sint
kernel void cs_atomic_sub_sint_w42(device atomic_int *acc [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    atomic_fetch_sub_explicit(&acc[0], int(tid) + 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&acc[1], int(tid) * 3 - 20, memory_order_relaxed);
}

// 1582: simd_min & simd_max on float (with negatives) and uint
kernel void cs_simd_minmax_fu_w42(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid) * 2.5f - 4.0f; // -4.0, -1.5, 1.0, 3.5
    uint  uv = (lid == 0u) ? 500u : ((lid == 1u) ? 120u : ((lid == 2u) ? 900u : 340u));
    float fmn = simd_min(fv);
    float fmx = simd_max(fv);
    uint  umn = simd_min(uv);
    uint  umx = simd_max(uv);
    if (lid == 0u) {
        out[0] = uint(int(fmn * 10.0f) + 100);
        out[1] = uint(int(fmx * 10.0f) + 100);
        out[2] = umn;
        out[3] = umx;
    }
}

// 1583: simd_is_first & simd_broadcast_first
kernel void cs_simd_first_w42(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    uint isf = simd_is_first() ? 1u : 0u;
    uint bf  = simd_broadcast_first(lid * 17u + 42u);
    if (lid < 4u) {
        out[lid * 2u + 0u] = isf;
        out[lid * 2u + 1u] = bf;
    }
}

// 1584: texture2d_array<float, access::read_write> in-place compute
kernel void cs_rw_t2da_w42(texture2d_array<float, access::read_write> ta [[texture(0)]],
                           uint3 gid [[thread_position_in_grid]]) {
    float4 c = ta.read(gid.xy, gid.z);
    c.rgb = saturate(c.rgb * 0.5f + float3(0.1f * float(gid.z + 1u), 0.2f, 0.3f));
    ta.write(c, gid.xy, gid.z);
}

// 1585: Compute write RGBA16Sint & RGBA16Uint + fragment read
kernel void cs_write_i16_pair_w42(texture2d<int, access::write> ts [[texture(0)]],
                                  texture2d<uint, access::write> tu [[texture(1)]],
                                  uint2 gid [[thread_position_in_grid]]) {
    ts.write(int4(int(gid.x) * 4 - 64, int(gid.y) * 4 - 64, 30, 100), gid);
    tu.write(uint4(gid.x * 8u, gid.y * 8u, 150u, 255u), gid);
}

// 1586: 3-CB chain compute kernel
kernel void cs_chain_step_w42(const device uint *inp [[buffer(0)]],
                              device uint *out [[buffer(1)]],
                              constant uint &k [[buffer(2)]],
                              uint tid [[thread_position_in_grid]]) {
    out[tid] = inp[tid] * 2u + k + tid;
}

// 1587: Compute half4 & short4 SSBO read/write
kernel void cs_half4_short4_ssbo_w42(const device half4 *hi [[buffer(0)]],
                                     const device short4 *si [[buffer(1)]],
                                     device half4 *ho [[buffer(2)]],
                                     device short4 *so [[buffer(3)]],
                                     uint tid [[thread_position_in_grid]]) {
    ho[tid] = hi[tid] * 2.0h + half4(0.5h, -0.25h, 1.0h, 0.0h);
    so[tid] = si[tid] * short4(2, -1, 3, 1) + short4(10, -20, 30, -40);
}

// 1588: E2E HDR Bloom (Pass 1 HDR scene -> Pass 2 compute bright+blur -> Pass 3 tonemap composite)
fragment float4 fs_hdr_scene_w42(VOut in [[stage_in]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float r = length(p);
    float3 col = (r < 0.35f) ? float3(4.0f, 2.5f, 1.0f) : float3(0.2f, 0.3f + 0.3f * in.uv.y, 0.45f);
    return float4(col, 1.0f);
}
kernel void cs_bloom_blur_w42(texture2d<float, access::read>  hdr [[texture(0)]],
                              texture2d<float, access::write> blm [[texture(1)]],
                              uint2 gid [[thread_position_in_grid]]) {
    int2 sz = int2(hdr.get_width(), hdr.get_height());
    float3 acc = float3(0.0f);
    int2 offs[5] = { int2(0,0), int2(-2,0), int2(2,0), int2(0,-2), int2(0,2) };
    for (int i = 0; i < 5; ++i) {
        int2 c = clamp(int2(gid) + offs[i], int2(0), sz - int2(1));
        float3 v = max(hdr.read(uint2(c)).rgb - float3(1.0f), float3(0.0f));
        acc += v;
    }
    blm.write(float4(acc * 0.2f, 1.0f), gid);
}
fragment float4 fs_bloom_comp_w42(VOut in [[stage_in]],
    texture2d<float> hdr [[texture(0)]], texture2d<float> blm [[texture(1)]], sampler s [[sampler(0)]]) {
    float3 c = hdr.sample(s, in.uv).rgb + blm.sample(s, in.uv).rgb * 0.5f;
    float3 mapped = c / (1.0f + c);
    return float4(mapped, 1.0f);
}

// ============================================================================
// Wave 43 (1589..1628): 40 differential tests (1,640 total)
// ============================================================================

// 1589: Vector addsat, subsat, hadd, rhadd on char4, uchar4, short4, int4, uint4
fragment float4 fs_vec_sat_hadd_w43(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    char4 ca = char4(ix * 4 - 128, iy * 4 - 128, 100, -100);
    char4 cb = char4(iy * 4 - 128, ix * 4 - 128, 60, -60);
    char4 c_as = addsat(ca, cb);
    char4 c_ss = subsat(ca, cb);
    uchar4 ua = uchar4(uint(ix * 4), uint(iy * 4), 200u, 30u);
    uchar4 ub = uchar4(uint(iy * 4), uint(ix * 4), 100u, 80u);
    uchar4 u_as = addsat(ua, ub);
    uchar4 u_ss = subsat(ua, ub);
    int4 ia = int4(ix * 100 - 3000, iy * 100 - 3000, 1000, -1000);
    int4 ib = int4(iy * 100 - 3000, ix * 100 - 3000, 501, -501);
    int4 i_ha = hadd(ia, ib);
    int4 i_rha = rhadd(ia, ib);
    float r = saturate(float(int(c_as.x) + int(c_as.z) + int(c_ss.y) + 384) / 768.0f);
    float g = saturate(float(uint(u_as.x) + uint(u_as.z) + uint(u_ss.y)) / 765.0f);
    float b = saturate(float(i_ha.x + i_rha.z + 4000) / 8000.0f);
    return float4(r, g, b, 1.0f);
}

// 1590: Vector rotate & absdiff on uchar4, uint4, int4
fragment float4 fs_vec_rot_absdiff_w43(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x), iy = uint(in.pos.y);
    uint4 ua = uint4(ix * 0x010101u + 1u, iy * 0x010101u + 2u, (ix ^ iy) * 0x0303u, 0xA55A1234u);
    uint4 ur = rotate(ua, uint4(3u, 5u, 7u, 11u));
    int4 sa = int4(int(ix) * 3 - 90, int(iy) * 3 - 90, int(ix - iy) * 2, -50);
    int4 sb = int4(int(iy) * 2 - 60, int(ix) * 2 - 60, 40, int(ix) - 80);
    uint4 ad = absdiff(sa, sb);
    uchar4 ba = uchar4(uint(ix * 4u), uint(iy * 4u), 200u, 50u);
    uchar4 bb = uchar4(128u, 128u, uint(ix * 3u), uint(iy * 3u));
    uchar4 bad = absdiff(ba, bb);
    float r = saturate(float((ur.x & 255u) + (ur.y & 255u)) / 510.0f);
    float g = saturate(float((ad.x & 255u) + (ad.y & 255u)) / 510.0f);
    float b = saturate(float(uint(bad.x) + uint(bad.z) + uint(bad.w)) / 765.0f);
    return float4(r, g, b, 1.0f);
}

// 1591: Vector clz, ctz, popcount, reverse_bits on uint4
fragment float4 fs_vec_bitops4_w43(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x) + 1u, iy = uint(in.pos.y) + 1u;
    uint4 u = uint4(ix * 0x010101u, iy * 0x020202u, (ix ^ iy) | 1u, 0x80000001u ^ (ix << 4u));
    uint4 c1 = clz(u);
    uint4 c2 = ctz(u);
    uint4 p1 = popcount(u);
    uint4 r1 = reverse_bits(u);
    float r = saturate(float(c1.x + c1.y + c1.z + c1.w) / 96.0f);
    float g = saturate(float(c2.x + c2.y + p1.x + p1.w) / 64.0f);
    float b = saturate(float((r1.x >> 24u) + (r1.y >> 24u)) / 510.0f);
    return float4(r, g, b, 1.0f);
}

// 1592: Vector mulhi, mul24, mad24 on int4 & uint4
fragment float4 fs_vec_mulhi_mad24_w43(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    int4 sa = int4((ix - 32) * 0x01010101, (iy - 32) * 0x01010101, ix * 0x02020202, -iy * 0x02020202);
    int4 sb = int4(0x03030303, -0x02020203, 0x01050709, 0x01030507);
    int4 smh = mulhi(sa, sb);
    uint4 ua = uint4(uint(ix + 1) * 0x03050709u, uint(iy + 1) * 0x0507090Bu, 0x11223344u, 0x55667788u);
    uint4 ub = uint4(0x07090B0Du, 0x090B0D0Fu, uint(ix + 3) * 0x01010101u, uint(iy + 5) * 0x01010101u);
    uint4 umh = mulhi(ua, ub);
    int4 m24 = mad24(int4(ix - 32, iy - 32, ix, iy), int4(3, -4, 5, 6), int4(100, 200, -50, 75));
    float r = saturate(float((smh.x >> 20) + (smh.y >> 20) + 128) / 256.0f);
    float g = saturate(float(((umh.x >> 24u) + (umh.y >> 24u)) & 255u) / 255.0f);
    float b = saturate(float((m24.x + m24.y + m24.z + m24.w + 512) & 255) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1593: Vector extract_bits & insert_bits on int4 & uint4
fragment float4 fs_vec_bitfield4_w43(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x), iy = uint(in.pos.y);
    uint off = (ix & 7u) + 1u, cnt = (iy & 7u) + 3u;
    int4 si = int4(int(0xA55A1234u ^ (ix * 0x010101u)), -int(iy * 0x020202u + 5u), int(ix * 137u), -int(iy * 193u));
    uint4 ui = uint4(0x5AA54321u ^ (iy * 0x010101u), ix * 0x030303u, 0xF0F0F0F0u, 0x0F0F0F0Fu);
    int4 es = extract_bits(si, off, cnt);
    uint4 eu = extract_bits(ui, off, cnt);
    uint4 iu = insert_bits(ui, uint4(ix, iy, ix + iy, ix ^ iy), 4u, 6u);
    float r = saturate(float(es.x + es.y + 512) / 1024.0f);
    float g = saturate(float((eu.x & 255u) + (eu.y & 255u)) / 510.0f);
    float b = saturate(float(((iu.x ^ iu.y ^ iu.z ^ iu.w) & 255u)) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1594: half & half2 frexp, ldexp, modf, fmod, fract, rint, round
fragment float4 fs_half_frexp_modf_w43(VOut in [[stage_in]]) {
    half x = half(in.uv.x * 5.0f + 0.5f);
    half y = half(in.uv.y * 5.0f - 2.5f);
    int e = 0;
    half m = frexp(x, e);
    half ld = ldexp(m, clamp(e - 1, -2, 2));
    half ip = 0.0h;
    half fp = modf(x, ip);
    half fm = fmod(y, 0.9h);
    half r = saturate(float(ld) * 0.4f + float(fract(x)) * 0.4f);
    half g = saturate(float(fp) * 0.5f + float(ip) * 0.08f);
    half b = saturate((float(fm) + float(round(y)) * 0.15f + float(rint(y)) * 0.15f) * 0.5f + 0.5f);
    return float4(float(r), float(g), float(b), 1.0f);
}

// 1595: atan2, asin, acos, atan, sinh, cosh, tanh on float2 & half
fragment float4 fs_vec2_trig_hyp_w43(VOut in [[stage_in]]) {
    float2 p = in.uv * 1.6f - 0.8f; // [-0.8, 0.8]
    float2 a2 = atan2(p, float2(0.7f, -0.7f));
    float2 as = asin(p) + acos(p); // = pi/2
    float2 th = tanh(p) + sinh(p) * 0.5f;
    half h_at = atan(half(p.x));
    return float4(saturate((a2.x + a2.y) * 0.15f + 0.5f),
                  saturate((as.x * 0.3f + th.x * 0.25f + 0.25f)),
                  saturate(float(h_at) * 0.5f + 0.5f), 1.0f);
}

// 1596: Dynamic vector lane read & write (OpVectorExtractDynamic / OpVectorInsertDynamic)
fragment float4 fs_vec_dyn_idx_w43(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x) & 3u, iy = uint(in.pos.y) & 3u;
    float4 fv = float4(0.15f, 0.4f, 0.7f, 0.95f);
    fv[ix] = in.uv.x;
    int4 iv = int4(-40, 20, 80, 140);
    iv[iy] = int(in.pos.x) * 2 - 40;
    half4 hv = half4(0.2h, 0.5h, 0.8h, 0.3h);
    hv[ix] = half(in.uv.y);
    float r = saturate(fv[iy]);
    float g = saturate(float(iv[ix] + 64) / 220.0f);
    float b = saturate(float(hv[iy]));
    return float4(r, g, b, 1.0f);
}

// 1597: Dynamic column/row indexing on float4x4 & float3x3 in cbuf & local
struct MatDynW43 { float4x4 m4; float3x3 m3; };
fragment float4 fs_mat_dyn_col_w43(VOut in [[stage_in]], constant MatDynW43 &u [[buffer(0)]]) {
    uint c4 = uint(in.pos.x) & 3u;
    uint r4 = uint(in.pos.y) & 3u;
    uint c3 = uint(in.pos.x) % 3u;
    uint r3 = uint(in.pos.y) % 3u;
    float v4 = u.m4[c4][r4];
    float v3 = u.m3[c3][r3];
    float3x3 loc = u.m3;
    loc[c3][r3] = in.uv.x;
    return float4(saturate(v4), saturate(v3), saturate(loc[r3][c3]), 1.0f);
}

// 1598: 3-level nested for loops with conditional early return from innermost loop
fragment float4 fs_nested3_early_ret_w43(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    float3 acc = float3(0.05f);
    for (int a = 0; a < 3; ++a) {
        for (int b = 0; b < 3; ++b) {
            for (int c = 0; c < 3; ++c) {
                acc += float3(0.03f * float(a + 1), 0.025f * float(b + 1), 0.02f * float(c + 1));
                if (a == 1 && b == (ix & 3) && c == (iy & 3)) {
                    return float4(saturate(acc), 1.0f);
                }
            }
        }
    }
    return float4(saturate(acc * 0.5f), 1.0f);
}

// 1599: Tricky mixed-alignment constant buffer struct
struct MixedAlignW43 {
    bool  flag;
    char  cval;
    short sval;
    half  hval;
    int   ival;
    float fval;
    float3 v3;
    int2  i2;
};
fragment float4 fs_mixed_align_cbuf_w43(VOut in [[stage_in]], constant MixedAlignW43 &u [[buffer(0)]]) {
    float r = saturate((u.flag ? 0.3f : 0.0f) + float(int(u.cval) + 64) / 256.0f + float(u.hval) * 0.3f);
    float g = saturate(float(int(u.sval) + u.ival + 200) / 800.0f + u.fval * 0.2f);
    float b = saturate((u.v3.x + u.v3.y + u.v3.z) * 0.25f + float(u.i2.x + u.i2.y) / 200.0f);
    return float4(r, g, b, 1.0f);
}

// 1600: 4-attachment MRT with independent blend + writeMask combo (TEST #1600!)
struct MRT4W43 { float4 c0 [[color(0)]]; half4 c1 [[color(1)]]; half2 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
fragment MRT4W43 fs_mrt4_blend_mask_w43(VOut in [[stage_in]]) {
    MRT4W43 o;
    o.c0 = float4(0.9f, 0.2f, 0.8f, 0.5f);
    o.c1 = half4(0.8h, 0.4h, 0.9h, 0.5h);
    o.c2 = half2(half(in.uv.x), half(in.uv.y));
    o.c3 = float4(0.3f, 0.85f, 0.4f, 0.5f);
    return o;
}

// 1601: texture2d_array.gather() with offset & component
fragment float4 fs_t2da_gather_w43(VOut in [[stage_in]], texture2d_array<float> ta [[texture(0)]], sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float2 q = float2(fract(in.uv.x * 3.0f), in.uv.y);
    float4 gx = ta.gather(s, q, sl, int2(1, 0), component::x);
    float4 gy = ta.gather(s, q, sl, int2(1, 0), component::y);
    float4 gz = ta.gather(s, q, sl, int2(1, 0), component::z);
    return float4((gx.x + gx.y + gx.z + gx.w) * 0.25f,
                  (gy.x + gy.y + gy.z + gy.w) * 0.25f,
                  (gz.x + gz.y + gz.z + gz.w) * 0.25f, 1.0f);
}

// 1602: texturecube.gather() across 6 faces
fragment float4 fs_cube_gather_w43(VOut in [[stage_in]], texturecube<float> cube [[texture(0)]], sampler s [[sampler(0)]]) {
    uint col = min(uint(in.uv.x * 3.0f), 2u);
    uint row = min(uint(in.uv.y * 2.0f), 1u);
    uint f = row * 3u + col;
    float2 p = fract(in.uv * float2(3.0f, 2.0f)) * 1.2f - 0.6f;
    float3 d = (f == 0u) ? float3( 1.0f, -p.y, -p.x)
             : (f == 1u) ? float3(-1.0f, -p.y,  p.x)
             : (f == 2u) ? float3( p.x,  1.0f,  p.y)
             : (f == 3u) ? float3( p.x, -1.0f, -p.y)
             : (f == 4u) ? float3( p.x, -p.y,  1.0f)
                         : float3(-p.x, -p.y, -1.0f);
    float4 gx = cube.gather(s, d, component::x);
    float4 gy = cube.gather(s, d, component::y);
    float4 gz = cube.gather(s, d, component::z);
    return float4((gx.x + gx.y + gx.z + gx.w) * 0.25f,
                  (gy.x + gy.y + gy.z + gy.w) * 0.25f,
                  (gz.x + gz.y + gz.z + gz.w) * 0.25f, 1.0f);
}

// 1603: texture2d_array sample with gradient2d & bias
fragment float4 fs_t2da_grad_bias_w43(VOut in [[stage_in]], texture2d_array<float> ta [[texture(0)]], sampler s [[sampler(0)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    float2 q = float2(fract(in.uv.x * 3.0f), in.uv.y);
    if (in.uv.y < 0.5f) {
        return ta.sample(s, q, sl, gradient2d(float2(0.125f, 0.0f), float2(0.0f, 0.125f)));
    }
    return ta.sample(s, q, sl, bias(2.0f));
}

// 1604: texture3d sample with gradient3d
fragment float4 fs_t3d_grad_w43(VOut in [[stage_in]], texture3d<float> t3 [[texture(0)]], sampler s [[sampler(0)]]) {
    float g = (in.uv.x < 0.5f) ? 0.05f : 0.35f;
    return t3.sample(s, float3(fract(in.uv.x * 2.0f), in.uv.y, 0.5f), gradient3d(float3(g, 0, 0), float3(0, g, 0)));
}

// 1605: texture2d.read() on R8Snorm, RG8Snorm, RGBA8Snorm
fragment float4 fs_read_snorm8_triple_w43(VOut in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], texture2d<float> t2 [[texture(2)]]) {
    uint2 p = min(uint2(in.uv * 16.0f), uint2(15u));
    float  r = t0.read(p).x * 0.5f + 0.5f;
    float2 g = t1.read(p).xy * 0.5f + 0.5f;
    float4 b = t2.read(p) * 0.5f + 0.5f;
    return float4(saturate(r), saturate((g.x + g.y) * 0.5f), saturate((b.x + b.z) * 0.5f), 1.0f);
}

// 1606: RGB10A2Uint read
fragment float4 fs_read_rgb10a2u_w43(VOut in [[stage_in]], texture2d<uint> t [[texture(0)]]) {
    uint2 p = min(uint2(in.uv * 16.0f), uint2(15u));
    uint4 v = t.read(p);
    return float4(float(v.r) / 1023.0f, float(v.g) / 1023.0f, float(v.b) / 1023.0f, 1.0f);
}

// 1608: texture2d_array<int>.read() & texture2d_array<uint>.read() across 3 slices
fragment float4 fs_read_t2da_iu_w43(VOut in [[stage_in]],
    texture2d_array<int> ti [[texture(0)]], texture2d_array<uint> tu [[texture(1)]]) {
    uint sl = min(uint(in.uv.x * 3.0f), 2u);
    uint2 p = min(uint2(fract(in.uv.x * 3.0f) * 16.0f, in.uv.y * 16.0f), uint2(15u));
    if (in.uv.y < 0.5f) {
        int4 s = ti.read(p, sl);
        return float4(saturate(float3(s.rgb + 100) / 200.0f), 1.0f);
    }
    uint4 u = tu.read(p, sl);
    return float4(saturate(float3(u.rgb) / 255.0f), 1.0f);
}

// 1609: texture3d<int>.read() & texture3d<uint>.read()
fragment float4 fs_read_t3d_iu_w43(VOut in [[stage_in]],
    texture3d<int> ti [[texture(0)]], texture3d<uint> tu [[texture(1)]]) {
    uint3 p = uint3(min(uint(in.uv.x * 8.0f), 7u), min(uint(in.uv.y * 8.0f), 7u), (in.uv.x < 0.5f) ? 2u : 5u);
    if (in.uv.y < 0.5f) {
        int4 s = ti.read(p);
        return float4(saturate(float3(s.rgb + 100) / 200.0f), 1.0f);
    }
    uint4 u = tu.read(p);
    return float4(saturate(float3(u.rgb) / 255.0f), 1.0f);
}

// 1610: depth2d.sample_compare() with 4 comparison samplers (Less, LessEqual, Greater, GreaterEqual)
fragment float4 fs_depth_cmp4_w43(VOut in [[stage_in]], depth2d<float> dt [[texture(0)]],
    sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]], sampler s2 [[sampler(2)]], sampler s3 [[sampler(3)]]) {
    float2 q = fract(in.uv * 2.0f);
    float v = 0.0f;
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) v = dt.sample_compare(s0, q, 0.5f);
    else if (in.uv.x >= 0.5f && in.uv.y < 0.5f) v = dt.sample_compare(s1, q, 0.5f);
    else if (in.uv.x < 0.5f) v = dt.sample_compare(s2, q, 0.5f);
    else v = dt.sample_compare(s3, q, 0.5f);
    return float4(v * 0.9f, 0.25f + v * 0.5f, 0.85f - v * 0.5f, 1.0f);
}

// 1611: Vertex texture fetch (sample level 0 in vertex shader)
vertex VOut vs_vtex_fetch_w43(uint vid [[vertex_id]], texture2d<float> hmap [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 q[6] = { float2(-0.75f,-0.75f), float2(0.75f,-0.75f), float2(0.75f,0.75f),
                    float2(-0.75f,-0.75f), float2(0.75f,0.75f), float2(-0.75f,0.75f) };
    float2 uv = q[vid] * 0.5f + 0.5f;
    float4 c = hmap.sample(s, uv, level(0.0f));
    VOut o;
    o.pos = float4(q[vid], 0.0f, 1.0f);
    o.uv  = uv;
    o.col = c;
    return o;
}

// 1612: Vertex shader atomic_fetch_add on device atomic_uint
vertex VOut vs_vtx_atomic_w43(const device float4 *pos [[buffer(0)]],
                              device atomic_uint *cnt [[buffer(1)]],
                              uint vid [[vertex_id]]) {
    atomic_fetch_add_explicit(cnt, 1u, memory_order_relaxed);
    VOut o;
    o.pos = pos[vid];
    o.uv  = pos[vid].xy * 0.5f + 0.5f;
    o.col = float4(0.3f, 0.8f, 0.4f, 1.0f);
    return o;
}

// 1613: 2-component normalized vertex formats (UChar2Norm, Char2Norm, UShort2Norm, Short2Norm)
struct VInNorm2W43 {
    float2 pos [[attribute(0)]];
    float2 uc2 [[attribute(1)]];
    float2 c2  [[attribute(2)]];
    float2 us2 [[attribute(3)]];
    float2 s2  [[attribute(4)]];
};
vertex VOut vs_vfmt_norm2_w43(VInNorm2W43 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = float4(saturate((in.uc2.x + (in.c2.x * 0.5f + 0.5f)) * 0.5f),
                   saturate((in.us2.y + (in.s2.y * 0.5f + 0.5f)) * 0.5f),
                   saturate((in.uc2.y + in.us2.x) * 0.5f), 1.0f);
    return o;
}

// 1614: 4 separate vertex buffers (2 per-vertex + 2 per-instance stepRate=1 & stepRate=2)
struct VIn4BufW43 {
    float2 pos  [[attribute(0)]];
    float2 uv   [[attribute(1)]];
    float2 ioff [[attribute(2)]];
    float4 icol [[attribute(3)]];
};
vertex VOut vs_4vbufs_w43(VIn4BufW43 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos * 0.35f + in.ioff, 0.0f, 1.0f);
    o.uv  = in.uv;
    o.col = float4(in.icol.rgb * (0.5f + 0.5f * in.uv.x), 1.0f);
    return o;
}

// 1619: Threadgroup atomics (add, sub, min, max, and, or, xor, xchg) on uint & int
kernel void cs_tg_atomics_w43(device uint *out [[buffer(0)]], uint tid [[thread_position_in_threadgroup]]) {
    threadgroup atomic_uint ua[6];
    threadgroup atomic_int  sa[3];
    if (tid == 0u) {
        atomic_store_explicit(&ua[0], 0u, memory_order_relaxed);
        atomic_store_explicit(&ua[1], 1000u, memory_order_relaxed);
        atomic_store_explicit(&ua[2], 0u, memory_order_relaxed);
        atomic_store_explicit(&ua[3], 0xFFFFu, memory_order_relaxed);
        atomic_store_explicit(&ua[4], 0u, memory_order_relaxed);
        atomic_store_explicit(&ua[5], 0u, memory_order_relaxed);
        atomic_store_explicit(&sa[0], 100, memory_order_relaxed);
        atomic_store_explicit(&sa[1], 1000, memory_order_relaxed);
        atomic_store_explicit(&sa[2], -1000, memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);
    atomic_fetch_add_explicit(&ua[0], tid + 1u, memory_order_relaxed);
    atomic_fetch_min_explicit(&ua[1], tid * 7u + 13u, memory_order_relaxed);
    atomic_fetch_max_explicit(&ua[2], tid * 9u + 3u, memory_order_relaxed);
    atomic_fetch_and_explicit(&ua[3], ~(1u << (tid & 7u)), memory_order_relaxed);
    atomic_fetch_or_explicit (&ua[4],  (1u << (tid & 15u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&ua[5], (tid + 1u) * 5u, memory_order_relaxed);
    int sv = int(tid) * 5 - 30;
    atomic_fetch_sub_explicit(&sa[0], int(tid) + 1, memory_order_relaxed);
    atomic_fetch_min_explicit(&sa[1], sv, memory_order_relaxed);
    atomic_fetch_max_explicit(&sa[2], sv, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    if (tid == 0u) {
        for (uint i = 0u; i < 6u; ++i) out[i] = atomic_load_explicit(&ua[i], memory_order_relaxed);
        for (uint i = 0u; i < 3u; ++i) out[6u + i] = uint(atomic_load_explicit(&sa[i], memory_order_relaxed));
    }
}

// 1620: Compute char4 & uchar4 SSBO packed read/write
kernel void cs_char4_uchar4_ssbo_w43(const device char4 *ci [[buffer(0)]],
                                     const device uchar4 *ui [[buffer(1)]],
                                     device char4 *co [[buffer(2)]],
                                     device uchar4 *uo [[buffer(3)]],
                                     uint tid [[thread_position_in_grid]]) {
    co[tid] = ci[tid] * char4(2, -1, 1, 2) + char4(5, -5, 10, -10);
    uo[tid] = ui[tid] + uchar4(10, 20, 30, 40);
}

// 1621: simd_shuffle_rotate_up & simd_shuffle_rotate_down on float & uint
kernel void cs_simd_rot_w43(device uint *out [[buffer(0)]],
                            uint gid [[thread_position_in_grid]],
                            uint lid [[thread_index_in_simdgroup]]) {
    float fv = float((lid & 3u) + 1u) * 2.0f;
    uint  uv = ((lid & 3u) + 1u) * 10u;
    float fu = simd_shuffle_rotate_up(fv, 1u);
    uint  ud = simd_shuffle_rotate_down(uv, 1u);
    if (gid < 4u) {
        out[gid * 2u + 0u] = uint(fu + 0.5f);
        out[gid * 2u + 1u] = ud;
    }
}

// 1622: quad_sum & quad_product on float & int
kernel void cs_quad_sum_prod_w43(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 1u) * 0.5f; // 0.5, 1.0, 1.5, 2.0 -> sum=5.0, prod=1.5
    int   iv = int(lid + 1u) * (lid == 2u ? -1 : 1); // 1, 2, -3, 4 -> sum=4, prod=-24
    float fs = quad_sum(fv);
    float fp = quad_product(fv);
    int   is_v = quad_sum(iv);
    int   ip = quad_product(iv);
    if (lid == 0u) {
        out[0] = uint(fs * 10.0f + 0.5f);
        out[1] = uint(fp * 10.0f + 0.5f);
        out[2] = uint(is_v + 100);
        out[3] = uint(ip + 100);
    }
}

// 1623: Compute write texture1d & texture1d_array
kernel void cs_write_t1d_w43(texture1d<float, access::write> t1 [[texture(0)]],
                             texture1d_array<float, access::write> t1a [[texture(1)]],
                             uint gid [[thread_position_in_grid]]) {
    float x = float(gid) / 15.0f;
    t1.write(float4(x, 1.0f - x, 0.5f, 1.0f), gid);
    t1a.write(float4(x, 0.2f, 0.2f, 1.0f), gid, 0u);
    t1a.write(float4(0.2f, x, 0.2f, 1.0f), gid, 1u);
    t1a.write(float4(0.2f, 0.3f, x, 1.0f), gid, 2u);
}

// 1624: Compute write texturecube (6 faces)
kernel void cs_write_cube_w43(texturecube<float, access::write> cube [[texture(0)]],
                              uint3 gid [[thread_position_in_grid]]) {
    float3 cols[6] = { float3(0.9f,0.2f,0.2f), float3(0.2f,0.9f,0.2f), float3(0.2f,0.3f,0.95f),
                       float3(0.9f,0.9f,0.2f), float3(0.9f,0.2f,0.9f), float3(0.2f,0.9f,0.9f) };
    cube.write(float4(cols[gid.z], 1.0f), gid.xy, gid.z);
}

// 1625: Compute write texture3d<int> & texture3d<uint>
kernel void cs_write_t3d_iu_w43(texture3d<int, access::write> ti [[texture(0)]],
                                texture3d<uint, access::write> tu [[texture(1)]],
                                uint3 gid [[thread_position_in_grid]]) {
    ti.write(int4(int(gid.x) * 20 - 70, int(gid.y) * 20 - 70, int(gid.z) * 15 - 50, 100), gid);
    tu.write(uint4(gid.x * 32u, gid.y * 32u, gid.z * 32u, 255u), gid);
}

// 1626: 3D non-multiple dispatchThreads
kernel void cs_non_mult_3d_w43(device uint *out [[buffer(0)]],
                               uint3 gid [[thread_position_in_grid]],
                               uint3 gsz [[threads_per_grid]]) {
    uint idx = (gid.z * gsz.y + gid.y) * gsz.x + gid.x;
    out[idx] = gid.z * 100u + gid.y * 10u + gid.x + 1u;
}

// 1627: 2 static threadgroup arrays (float4 + int2)
kernel void cs_2tg_arrs_w43(device uint *out [[buffer(0)]], uint tid [[thread_position_in_threadgroup]]) {
    threadgroup float4 fa[16];
    threadgroup int2   ib[16];
    fa[tid] = float4(float(tid), float(tid) * 2.0f, float(tid) * 3.0f, 1.0f);
    ib[tid] = int2(int(tid) - 8, int(tid) * 4);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint rev = 15u - tid;
    float s = fa[rev].x + fa[rev].y + float(ib[rev].x + ib[rev].y);
    out[tid] = uint(int(s) + 100);
}

// 1628: E2E GPU frustum culling -> atomic append indices + indirect drawIndexed
kernel void cs_cull_indirect_w43(device uint *iargs [[buffer(0)]],
                                 device uint *out_idx [[buffer(1)]],
                                 uint tid [[thread_position_in_grid]]) {
    // 4 quads (tid=0..3); keep tid=0 and tid=2, cull tid=1 and tid=3
    bool keep = ((tid & 1u) == 0u);
    if (keep) {
        device atomic_uint *acnt = (device atomic_uint *)iargs;
        uint base = atomic_fetch_add_explicit(&acnt[0], 6u, memory_order_relaxed);
        uint vbase = tid * 4u;
        out_idx[base + 0u] = vbase + 0u; out_idx[base + 1u] = vbase + 1u; out_idx[base + 2u] = vbase + 2u;
        out_idx[base + 3u] = vbase + 0u; out_idx[base + 4u] = vbase + 2u; out_idx[base + 5u] = vbase + 3u;
    }
}


// ==================== WAVE 44 (1629..1668) ====================

// 1629: Local float4x4 & float2x2 memcpy from cbuf + dynamic column/row write
struct Mat42W44 { float4x4 m4; float2x2 m2; };
fragment float4 fs_local_mat42_w44(VOut in [[stage_in]], constant Mat42W44 &u [[buffer(0)]]) {
    uint c4 = uint(in.pos.x) & 3u, r4 = uint(in.pos.y) & 3u;
    uint c2 = uint(in.pos.x) & 1u, r2 = uint(in.pos.y) & 1u;
    float4x4 l4 = u.m4;
    float2x2 l2 = u.m2;
    l4[c4][r4] = in.uv.x * 0.9f;
    l2[c2][r2] = in.uv.y * 0.8f;
    return float4(saturate(l4[r4][c4]), saturate(l2[r2][c2]), saturate(l4[c4][r4] * 0.5f + l2[c2][r2] * 0.5f), 1.0f);
}

// 1630: Local array of structs copy from cbuf & dynamic index/modify
struct PairW44 { float2 a; int2 b; };
struct PairArrW44 { PairW44 items[4]; };
fragment float4 fs_local_struct_arr_w44(VOut in [[stage_in]], constant PairArrW44 &u [[buffer(0)]]) {
    PairW44 loc[4];
    for (int i = 0; i < 4; ++i) loc[i] = u.items[i];
    uint ix = uint(in.pos.x) & 3u;
    uint iy = uint(in.pos.y) & 3u;
    loc[ix].a.x = loc[ix].a.x * 0.5f + in.uv.x * 0.5f;
    loc[ix].b.y = loc[ix].b.y + int(iy) * 10;
    float r = saturate(loc[iy].a.x);
    float g = saturate(loc[ix].a.y);
    float b = saturate(float(loc[iy].b.x + loc[ix].b.y) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1631: Full 4-lane short4 & ushort4 arithmetic, div/rem, shifts, comparisons
fragment float4 fs_short4_arith_w44(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    short4 sa = short4(short(ix * 40 - 1200), short(iy * 35 - 1000), short((ix - iy) * 25), short(ix + iy - 64));
    short4 sb = short4(short(3 + (ix & 7)), short(4 + (iy & 7)), short(-5 - (ix & 3)), short(7));
    short4 sadd = sa + sb * short4(3, -2, 4, 1);
    short4 sdiv = sa / sb;
    short4 srem = sa % sb;
    short4 ssh  = (sa >> short4(1, 2, 3, 1)) + (sb << short4(2, 1, 0, 3));
    ushort4 ua  = ushort4(ushort(ix * 500u + 100u), ushort(iy * 400u + 200u), ushort((ix ^ iy) * 300u), ushort(60000u - uint(ix) * 100u));
    ushort4 ub  = ushort4(ushort(5u + (uint(ix) & 7u)), ushort(7u), ushort(3u + (uint(iy) & 3u)), ushort(11u));
    ushort4 ures = (ua / ub) + (ua % ub) + (ua >> ushort4(2u, 3u, 1u, 4u));
    bool4 cmps = (sa < sb) || (sadd == ssh);
    float r = saturate(float((int(sdiv.x) + int(sdiv.y) + int(srem.z) + int(srem.w)) & 255) / 255.0f);
    float g = saturate(float((uint(ures.x) + uint(ures.y) + uint(ures.z) + uint(ures.w)) & 255u) / 255.0f);
    float b = saturate(float((int(cmps.x) + int(cmps.y) * 2 + int(cmps.z) * 4 + int(cmps.w) * 8) * 16) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1632: Full 4-lane char4 & uchar4 arithmetic, div/rem, shifts, comparisons
fragment float4 fs_char4_arith_w44(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    char4 ca = char4(char(ix * 2 - 64), char(iy * 2 - 64), char((ix - iy)), char(60 - ix));
    char4 cb = char4(char(3 + (ix & 3)), char(-2 - (iy & 3)), char(5), char(4));
    char4 cadd = ca + cb;
    char4 cdiv = ca / cb;
    char4 crem = ca % cb;
    char4 csh  = (ca >> char4(1, 2, 1, 2));
    uchar4 ua  = uchar4(uchar(ix * 3u + 10u), uchar(iy * 3u + 20u), uchar((ix + iy) * 2u), uchar(250u - uint(ix) * 2u));
    uchar4 ub  = uchar4(uchar(3u + (uint(ix) & 3u)), uchar(5u), uchar(7u), uchar(4u));
    uchar4 ures = (ua / ub) + (ua % ub) + (ua >> uchar4(1u, 2u, 3u, 1u));
    bool4 cmpc = (ca > cb) && (cadd != csh);
    float r = saturate(float((int(cdiv.x) + int(cdiv.y) + int(crem.z) + int(crem.w) + 128) & 255) / 255.0f);
    float g = saturate(float((uint(ures.x) + uint(ures.y) + uint(ures.z) + uint(ures.w)) & 255u) / 255.0f);
    float b = saturate(float((int(cmpc.x) + int(cmpc.y) * 2 + int(cmpc.z) * 4 + int(cmpc.w) * 8) * 16) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1633: 64-bit integer (long & ulong) arith, shifts, bitops, cmp in FRAGMENT stage
fragment float4 fs_i64_frag_w44(VOut in [[stage_in]]) {
    ulong ux = ulong(uint(in.pos.x)) + 1ul;
    ulong uy = ulong(uint(in.pos.y)) + 1ul;
    ulong a = (ux << 33ul) | (uy * 0x1234567ul);
    ulong b = (uy << 32ul) | (ux * 0x7654321ul);
    ulong s = (a + b) ^ ((a >> 17ul) | (b << 5ul));
    long sa = long(a) - (1l << 38);
    long sb = long(b) - (1l << 37);
    long sd = (sa >> 12) + (sb > sa ? 1000l : -1000l);
    float r = saturate(float((s >> 32ul) & 255ul) / 255.0f);
    float g = saturate(float((s >> 8ul) & 255ul) / 255.0f);
    float b_c = saturate(float(uint(sd) & 255u) / 255.0f);
    return float4(r, g, b_c, 1.0f);
}

// 1634: half2, half3, half4 fma, clamp, mix, step, smoothstep, saturate
fragment float4 fs_half_vecs_math_w44(VOut in [[stage_in]]) {
    half2 h2 = half2(half(in.uv.x), half(in.uv.y));
    half2 f2 = fma(h2, half2(0.8h, 0.6h), half2(0.1h, 0.2h));
    half3 h3 = half3(f2.x, f2.y, half(0.5h));
    half3 s3 = smoothstep(half3(0.1h, 0.2h, 0.0h), half3(0.9h, 0.8h, 1.0h), h3);
    half4 h4 = half4(s3, half(1.0h));
    half4 m4 = mix(clamp(h4, half4(0.05h), half4(0.95h)), step(half4(0.5h), h4), half4(0.25h));
    return float4(saturate(m4));
}

// 1635: Switch fallthrough + default inside for loop with continue & break
fragment float4 fs_switch_fallthrough_loop_w44(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    float3 acc = float3(0.05f);
    for (int i = 0; i < 6; ++i) {
        int key = (ix + iy + i) % 7;
        switch (key) {
            case 0:
                acc.x += 0.12f;
                [[fallthrough]];
            case 1:
                acc.y += 0.10f;
                break;
            case 2:
                acc.z += 0.15f;
                continue;
            case 3:
            case 4:
                acc.x += 0.08f;
                acc.z += 0.07f;
                break;
            case 5:
                acc.y += 0.20f;
                break;
            default:
                acc += float3(0.04f, 0.03f, 0.05f);
                break;
        }
        if (acc.x > 0.65f) break;
    }
    return float4(saturate(acc), 1.0f);
}

// 1636: Helper function returning struct + thread out-param reference
struct HelperResW44 { float3 c; float w; };
static __attribute__((noinline)) HelperResW44 helper_eval_w44(float2 uv, thread float &accum) {
    HelperResW44 r;
    r.c = float3(uv.x * 0.7f + 0.1f, uv.y * 0.6f + 0.2f, (uv.x + uv.y) * 0.4f);
    r.w = uv.x * uv.y;
    accum += r.w * 0.5f + 0.1f;
    return r;
}
fragment float4 fs_helper_struct_out_w44(VOut in [[stage_in]]) {
    float acc = 0.05f;
    HelperResW44 r1 = helper_eval_w44(in.uv, acc);
    HelperResW44 r2 = helper_eval_w44(float2(1.0f - in.uv.y, in.uv.x), acc);
    float3 col = mix(r1.c, r2.c, saturate(acc));
    return float4(saturate(col), 1.0f);
}

// 1637: Fragment atomic_fetch_add with discard_fragment() before atomic
fragment float4 fs_frag_atomic_discard_w44(VOut in [[stage_in]], device atomic_uint *cnt [[buffer(0)]]) {
    if (in.pos.x >= 32.0f) discard_fragment();
    atomic_fetch_add_explicit(&cnt[0], 1u, memory_order_relaxed);
    return float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
}

// 1638: Fragment depth output [[depth(any)]] + stencil write
struct FragDepthW44 { float4 col [[color(0)]]; float depth [[depth(any)]]; };
fragment FragDepthW44 fs_depth_out_w44(VOut in [[stage_in]], constant float4 &u [[buffer(0)]]) {
    FragDepthW44 o;
    o.col = float4(u.xyz, 1.0f);
    o.depth = saturate(u.w + in.uv.x * 0.5f);
    return o;
}

// 1639: Dual-source blending shader (validated by spirv-val) + advanced blend factors shader
struct DualSrcW44 { float4 c0 [[color(0), index(0)]]; float4 c1 [[color(0), index(1)]]; };
fragment DualSrcW44 fs_dual_src_w44(VOut in [[stage_in]]) {
    DualSrcW44 o;
    o.c0 = float4(in.uv.x * 0.8f + 0.1f, in.uv.y * 0.7f + 0.1f, 0.6f, 1.0f);
    o.c1 = float4(0.3f + 0.4f * in.uv.y, 0.5f, 0.2f + 0.5f * in.uv.x, 0.8f);
    return o;
}
fragment float4 fs_blend_sat_w44(VOut in [[stage_in]]) {
    return float4(in.uv.x * 0.8f + 0.1f, in.uv.y * 0.7f + 0.1f, 0.6f, 0.35f + 0.5f * in.uv.x);
}

// 1640: 4-attachment MRT mixing RGBA8Unorm, RGBA16Float, RGBA16Uint, RGBA16Sint
struct Mrt4MixTypesW44 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    uint4  c2 [[color(2)]];
    int4   c3 [[color(3)]];
};
fragment Mrt4MixTypesW44 fs_mrt4_mixtypes_w44(VOut in [[stage_in]]) {
    Mrt4MixTypesW44 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.4f, 1.0f);
    o.c1 = float4(in.uv.x * 2.0f, in.uv.y * 1.5f, 0.5f, 1.0f);
    o.c2 = uint4(uint(in.uv.x * 200.0f), uint(in.uv.y * 200.0f), 120u, 255u);
    o.c3 = int4(int(in.uv.x * 200.0f) - 100, int(in.uv.y * 200.0f) - 100, 50, 100);
    return o;
}
fragment float4 fs_mrt4_mixtypes_comp_w44(VOut in [[stage_in]],
                                          texture2d<float> t0 [[texture(0)]],
                                          texture2d<float> t1 [[texture(1)]],
                                          texture2d<uint>  t2 [[texture(2)]],
                                          texture2d<int>   t3 [[texture(3)]],
                                          sampler s [[sampler(0)]]) {
    uint2 p = uint2(in.uv * 32.0f);
    p = min(p, uint2(31u));
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return float4(t0.sample(s, in.uv * 2.0f).rgb, 1.0f);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return float4(saturate(t1.sample(s, (in.uv - float2(0.5f, 0.0f)) * 2.0f).rgb * 0.5f), 1.0f);
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) {
        uint2 q = min(uint2((in.uv - float2(0.0f, 0.5f)) * 64.0f), uint2(31u));
        uint4 v = t2.read(q);
        return float4(float3(v.xyz) / 255.0f, 1.0f);
    }
    uint2 q = min(uint2((in.uv - float2(0.5f, 0.5f)) * 64.0f), uint2(31u));
    int4 v = t3.read(q);
    return float4(saturate((float3(v.xyz) + 100.0f) / 200.0f), 1.0f);
}

// 1641: Swizzle views sample (2 textures side-by-side)
fragment float4 fs_swizzle_pair_w44(VOut in [[stage_in]],
                                    texture2d<float> t0 [[texture(0)]],
                                    texture2d<float> t1 [[texture(1)]],
                                    sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f) return t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y));
    return t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y));
}

// 1642 & 1643: R16/RG16/RGBA16 Unorm & Snorm 3-texture sample
fragment float4 fs_sample_3tex_w44(VOut in [[stage_in]],
                                   texture2d<float> t0 [[texture(0)]],
                                   texture2d<float> t1 [[texture(1)]],
                                   texture2d<float> t2 [[texture(2)]],
                                   sampler s [[sampler(0)]],
                                   constant uint &is_signed [[buffer(0)]]) {
    float4 c;
    if (in.uv.x < 0.333f)      c = float4(t0.sample(s, float2(in.uv.x * 3.0f, in.uv.y)).r, 0.2f, 0.2f, 1.0f);
    else if (in.uv.x < 0.666f) c = float4(t1.sample(s, float2((in.uv.x - 0.333f) * 3.0f, in.uv.y)).rg, 0.3f, 1.0f);
    else                       c = t2.sample(s, float2((in.uv.x - 0.666f) * 3.0f, in.uv.y));
    if (is_signed) c.rgb = c.rgb * 0.5f + 0.5f;
    return float4(saturate(c.rgb), 1.0f);
}

// 1644 & 1645: Render HDR/RGB10A2 target & tonemap sample
fragment float4 fs_hdr_pattern_w44(VOut in [[stage_in]], constant float &scale [[buffer(0)]]) {
    return float4(in.uv.x * scale, in.uv.y * scale, (1.0f - in.uv.x) * scale * 0.8f, 1.0f);
}
fragment float4 fs_tonemap_sample_w44(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],
                                      sampler s [[sampler(0)]], constant float &inv_scale [[buffer(0)]]) {
    float3 c = t.sample(s, in.uv).rgb * inv_scale;
    return float4(saturate(c), 1.0f);
}

// 1646: Render to 6 cube faces with per-face color
fragment float4 fs_face_color_w44(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) {
    return float4(saturate(col.rgb * (0.4f + 0.6f * in.uv.x)), 1.0f);
}

// 1649: sample(s, uv, bias(b), min_lod_clamp(m))
fragment float4 fs_sample_bias_minlod_w44(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float b = (in.uv.x < 0.5f) ? 1.0f : 3.0f;
    float m = (in.uv.y < 0.5f) ? 0.0f : 2.0f;
    return float4(t.sample(s, in.uv, bias(b), min_lod_clamp(m)).rgb, 1.0f);
}

// 1650: Anisotropic + 3 border color modes
fragment float4 fs_aniso_border_w44(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],
                                    sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]], sampler s2 [[sampler(2)]]) {
    float2 uv = in.uv * 2.0f - 0.5f; // [-0.5, 1.5] hits border!
    if (in.uv.x < 0.333f)      return float4(t.sample(s0, uv).rgb, 1.0f);
    else if (in.uv.x < 0.666f) return float4(t.sample(s1, uv).rgb, 1.0f);
    return float4(t.sample(s2, uv).rgb, 1.0f);
}

// 1651: Non-atomic vertex SSBO structured float4 write
vertex VOut vs_vtx_ssbo_write_w44(const device float4 *pos [[buffer(0)]],
                                  device float4 *out_buf [[buffer(1)]],
                                  uint vid [[vertex_id]]) {
    float4 p = pos[vid];
    out_buf[vid] = float4(p.x + 1.0f, p.y + 2.0f, float(vid) * 0.25f, 1.0f);
    VOut o;
    o.pos = p;
    o.uv  = p.xy * 0.5f + 0.5f;
    o.col = float4(0.2f, 0.7f, 0.9f, 1.0f);
    return o;
}

// 1652: Int1010102Norm, UInt1010102Norm, Half4 vertex formats
struct VIn1010102W44 {
    float2 pos   [[attribute(0)]];
    float4 i10   [[attribute(1)]];
    float4 u10   [[attribute(2)]];
    half4  h4    [[attribute(3)]];
};
vertex VOut vs_vfmt_1010102_w44(VIn1010102W44 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    float3 c = saturate((in.i10.rgb * 0.5f + 0.5f) * 0.34f + in.u10.rgb * 0.33f + float3(in.h4.rgb) * 0.33f);
    o.col = float4(c, 1.0f);
    return o;
}

// 1654: Indexed draw with baseVertex + baseInstance + stage_in + vertex_id/instance_id
struct VInBaseW44 {
    float2 pos  [[attribute(0)]];
    float4 col  [[attribute(1)]];
    float2 ioff [[attribute(2)]];
    float4 icol [[attribute(3)]];
};
vertex VOut vs_base_vi_w44(VInBaseW44 in [[stage_in]], uint vid [[vertex_id]], uint iid [[instance_id]]) {
    VOut o;
    o.pos = float4(in.pos + in.ioff, 0.0f, 1.0f);
    o.uv  = float2(float(vid) * 0.1f, float(iid) * 0.2f);
    o.col = float4(saturate(in.col.rgb * 0.5f + in.icol.rgb * 0.5f), 1.0f);
    return o;
}

// 1660: Signed atomic_int min/max/and/or/xor/exchange
kernel void cs_atomic_sint_all_w44(device atomic_int *a [[buffer(0)]],
                                   device uint *out [[buffer(1)]],
                                   uint tid [[thread_position_in_grid]]) {
    int vals[4] = {-50, 20, -120, 85};
    int v = vals[tid & 3u];
    atomic_fetch_min_explicit(&a[0], v, memory_order_relaxed);
    atomic_fetch_max_explicit(&a[1], v, memory_order_relaxed);
    atomic_fetch_and_explicit(&a[2], ~(1 << int(tid)), memory_order_relaxed);
    atomic_fetch_or_explicit(&a[3], (1 << int(tid * 2u)), memory_order_relaxed);
    atomic_fetch_xor_explicit(&a[4], (0x15 << int(tid)), memory_order_relaxed);
    if (tid == 0u) {
        int prev = atomic_exchange_explicit(&a[5], -777, memory_order_relaxed);
        out[6] = uint(prev + 1000);
    }
    threadgroup_barrier(mem_flags::mem_device);
    if (tid == 0u) {
        out[0] = uint(atomic_load_explicit(&a[0], memory_order_relaxed) + 1000);
        out[1] = uint(atomic_load_explicit(&a[1], memory_order_relaxed) + 1000);
        out[2] = uint(atomic_load_explicit(&a[2], memory_order_relaxed));
        out[3] = uint(atomic_load_explicit(&a[3], memory_order_relaxed));
        out[4] = uint(atomic_load_explicit(&a[4], memory_order_relaxed));
        out[5] = uint(atomic_load_explicit(&a[5], memory_order_relaxed) + 1000);
    }
}

// 1661: CAS weak loop on atomic_uint (float add) & atomic_int (signed clamp add)
kernel void cs_atomic_cas_loop_w44(device atomic_uint *fu [[buffer(0)]],
                                   device atomic_int  *si [[buffer(1)]],
                                   device uint *out [[buffer(2)]],
                                   uint tid [[thread_position_in_grid]]) {
    // Float atomic add via CAS loop
    float add_val = float(tid + 1u) * 0.5f; // 0.5+1.0+1.5+2.0+2.5+3.0+3.5+4.0 = 18.0
    uint expected = atomic_load_explicit(&fu[0], memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&fu[0], &expected,
                                                  as_type<uint>(as_type<float>(expected) + add_val),
                                                  memory_order_relaxed, memory_order_relaxed)) {}
    // Signed int atomic clamped add via CAS loop
    int sdelta = (tid & 1u) ? 7 : -3; // 4*7 - 4*3 = +16
    int sexpected = atomic_load_explicit(&si[0], memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(&si[0], &sexpected,
                                                  clamp(sexpected + sdelta, -100, 100),
                                                  memory_order_relaxed, memory_order_relaxed)) {}
    threadgroup_barrier(mem_flags::mem_device);
    if (tid == 0u) {
        out[0] = uint(as_type<float>(atomic_load_explicit(&fu[0], memory_order_relaxed)) * 10.0f + 0.5f);
        out[1] = uint(atomic_load_explicit(&si[0], memory_order_relaxed) + 1000);
    }
}

// 1662: simd_prefix_inclusive_product & simd_prefix_exclusive_product (4-lane safe)
kernel void cs_simd_prefix_prod_w44(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 1u); // 1, 2, 3, 4 -> inc: 1, 2, 6, 24; exc: 1, 1, 2, 6
    int   iv = int(lid + 2u);   // 2, 3, 4, 5 -> inc: 2, 6, 24, 120; exc: 1, 2, 6, 24
    float fi = simd_prefix_inclusive_product(fv);
    float fe = simd_prefix_exclusive_product(fv);
    int   ii = simd_prefix_inclusive_product(iv);
    int   ie = simd_prefix_exclusive_product(iv);
    if (lid < 4u) {
        out[lid * 4u + 0u] = uint(fi + 0.5f);
        out[lid * 4u + 1u] = uint(fe + 0.5f);
        out[lid * 4u + 2u] = uint(ii);
        out[lid * 4u + 3u] = uint(ie);
    }
}

// 1663: quad_shuffle_up, quad_shuffle_down, quad_shuffle_xor, quad_broadcast
kernel void cs_quad_shuf_all_w44(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 1u) * 3.0f; // 3, 6, 9, 12
    uint  uv = (lid + 1u) * 10u;       // 10, 20, 30, 40
    float fu = quad_shuffle_up(fv, 1u);
    float fd = quad_shuffle_down(fv, 1u);
    uint  ux = quad_shuffle_xor(uv, 1u);
    uint  ub = quad_broadcast(uv, 2u);
    if (lid < 4u) {
        // Non-OOB lanes for up/down: lid>=1 for up, lid<=2 for down
        out[lid * 4u + 0u] = (lid >= 1u) ? uint(fu + 0.5f) : 99u;
        out[lid * 4u + 1u] = (lid <= 2u) ? uint(fd + 0.5f) : 99u;
        out[lid * 4u + 2u] = ux;
        out[lid * 4u + 3u] = ub;
    }
}

// 1664: Compute function constants (bool, int, uint, float, is_function_constant_defined)
constant bool  FC_FLAG_W44  [[function_constant(440)]];
constant int   FC_OFF_W44   [[function_constant(441)]];
constant uint  FC_MUL_W44   [[function_constant(442)]];
constant float FC_GAIN_W44  [[function_constant(443)]];
constant uint  FC_OPT_W44   [[function_constant(444)]];
constant bool  FC_OPT_DEF_W44 = is_function_constant_defined(FC_OPT_W44);

kernel void cs_func_const_w44(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    int base = int(tid * FC_MUL_W44) + FC_OFF_W44;
    if (FC_FLAG_W44) base *= 2;
    if (FC_OPT_DEF_W44) base += int(FC_OPT_W44);
    float scaled = float(base) * FC_GAIN_W44;
    out[tid] = uint(int(scaled + 0.5f) + 500);
}

// 1665: Compute write R16Float, RG16Float, RGBA16Float textures
kernel void cs_write_f16_3tex_w44(texture2d<float, access::write> t0 [[texture(0)]],
                                  texture2d<float, access::write> t1 [[texture(1)]],
                                  texture2d<float, access::write> t2 [[texture(2)]],
                                  uint2 gid [[thread_position_in_grid]]) {
    float2 uv = (float2(gid) + 0.5f) / 16.0f;
    t0.write(float4(uv.x, 0.0f, 0.0f, 1.0f), gid);
    t1.write(float4(uv.x, uv.y, 0.0f, 1.0f), gid);
    t2.write(float4(uv.x, uv.y, 1.0f - uv.x, 1.0f), gid);
}

// 1666: Compute read_write texture3d<float> in-place
kernel void cs_rw_tex3d_w44(texture3d<float, access::read_write> t [[texture(0)]],
                            uint3 gid [[thread_position_in_grid]]) {
    float4 c = t.read(gid);
    float4 n = float4(saturate(1.0f - c.r), saturate(c.g * 0.5f + float(gid.z) * 0.12f), saturate(c.b + 0.2f), 1.0f);
    t.write(n, gid);
}

// 1667: Indirect dispatch at non-zero byte offset
kernel void cs_ind_off_w44(device uint *out [[buffer(0)]], uint3 gid [[thread_position_in_grid]]) {
    uint idx = gid.y * 8u + gid.x;
    out[idx] = (gid.y + 1u) * 100u + gid.x + 1u;
}

// 1668: E2E compute particle physics update (2 steps ping-pong) -> instanced depth+alpha render
struct ParticleW44 { float4 pos_vel; float4 col_sz; };
kernel void cs_particle_step_w44(const device ParticleW44 *src [[buffer(0)]],
                                 device ParticleW44 *dst [[buffer(1)]],
                                 constant float &dt [[buffer(2)]],
                                 uint tid [[thread_position_in_grid]]) {
    ParticleW44 p = src[tid];
    p.pos_vel.xy += p.pos_vel.zw * dt;
    p.pos_vel.w  -= 0.25f * dt; // gravity
    dst[tid] = p;
}
vertex VOut vs_particle_w44(const device float2 *quad [[buffer(0)]],
                            const device ParticleW44 *parts [[buffer(1)]],
                            uint vid [[vertex_id]], uint iid [[instance_id]]) {
    ParticleW44 p = parts[iid];
    float2 wp = p.pos_vel.xy + quad[vid] * p.col_sz.w;
    float z = 0.2f + float(iid) * 0.08f;
    VOut o;
    o.pos = float4(wp, z, 1.0f);
    o.uv  = quad[vid] * 0.5f + 0.5f;
    o.col = float4(p.col_sz.rgb, 0.75f);
    return o;
}


// ==================== WAVE 45 (1669..1708) ====================

// 1669: Local int4[4] & uint4[4] memcpy from cbuf + dynamic modify
struct IVecArrW45 { int4 ia[4]; uint4 ua[4]; };
fragment float4 fs_local_ivec4_arr_w45(VOut in [[stage_in]], constant IVecArrW45 &u [[buffer(0)]]) {
    int4  li[4];
    uint4 lu[4];
    for (int i = 0; i < 4; ++i) { li[i] = u.ia[i]; lu[i] = u.ua[i]; }
    uint ix = uint(in.pos.x) & 3u, iy = uint(in.pos.y) & 3u;
    li[ix] += int4(int(iy) * 5, -int(ix) * 3, 10, 0);
    lu[iy] ^= uint4(ix * 17u, iy * 13u, 0x33u, 0u);
    int4  ri = li[iy];
    uint4 ru = lu[ix];
    float r = saturate(float((ri.x + ri.y + 128) & 255) / 255.0f);
    float g = saturate(float((ru.x + ru.y) & 255u) / 255.0f);
    float b = saturate(float((ri.z + int(ru.z & 127u)) & 255) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1670: Cbuf struct mixing packed_float3, float3x3, packed_half2, packed_short2, uint
struct PackedMixW45 {
    packed_float3 p3;
    uint tag;
    float3x3 m3;
    packed_half2 ph2;
    packed_short2 ps2;
};
fragment float4 fs_packed_mix_cbuf_w45(VOut in [[stage_in]], constant PackedMixW45 &u [[buffer(0)]]) {
    float3 v = u.m3 * float3(u.p3);
    float2 h = float2(u.ph2);
    float2 s = float2(u.ps2) / 1000.0f;
    float r = saturate(v.x * 0.5f + h.x * 0.5f);
    float g = saturate(v.y * 0.5f + h.y * 0.5f);
    float b = saturate(v.z * 0.4f + s.x * 0.3f + s.y * 0.3f + float(u.tag & 15u) / 32.0f);
    return float4(r, g, b, 1.0f);
}

// 1671: Nested ternary + short-circuit && / || with side effects
fragment float4 fs_short_circuit_w45(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    int cnt = 0;
    bool a = ((ix & 3) == 0) && (++cnt > 0);
    bool b = ((iy & 3) == 0) || (++cnt > 0);
    int  c = a ? (b ? (++cnt, 3) : 2) : (b ? 1 : (++cnt, 0));
    float r = saturate(float(cnt) / 4.0f);
    float g = saturate(float(c) / 3.0f);
    float bl = saturate(float((int(a) * 2 + int(b))) / 3.0f);
    return float4(r, g, bl, 1.0f);
}

// 1672: float & float2 isnan, isinf, isfinite, signbit, copysign
fragment float4 fs_float_classify_w45(VOut in [[stage_in]]) {
    float x = in.uv.x - 0.5f;
    float y = in.uv.y - 0.5f;
    float zero = float(uint(in.pos.x) == 9999u); // runtime 0.0
    float inf_v = (in.uv.x > 0.75f) ? (1.0f / zero) : x;
    float nan_v = (in.uv.y > 0.75f) ? (zero / zero) : y;
    float2 v2 = float2(inf_v, nan_v);
    bool2 bn = isnan(v2), bi = isinf(v2), bf = isfinite(v2), bs = signbit(float2(x, y));
    float cs = copysign(0.6f, x) * 0.5f + 0.5f;
    float r = (bn.x ? 0.5f : 0.0f) + (bn.y ? 0.5f : 0.0f);
    float g = (bi.x ? 0.5f : 0.0f) + (bf.y ? 0.5f : 0.0f);
    float b = (bs.x ? 0.3f : 0.0f) + (bs.y ? 0.3f : 0.0f) + cs * 0.4f;
    return float4(r, g, b, 1.0f);
}

// 1673: half & half2 isnan, isinf, isfinite, signbit, copysign
fragment float4 fs_half_classify_w45(VOut in [[stage_in]]) {
    half x = half(in.uv.x - 0.5f);
    half y = half(in.uv.y - 0.5f);
    half zero = half(uint(in.pos.x) == 9999u);
    half inf_v = (in.uv.x > 0.75f) ? (1.0h / zero) : x;
    half nan_v = (in.uv.y > 0.75f) ? (zero / zero) : y;
    half2 h2 = half2(inf_v, nan_v);
    bool2 bn = isnan(h2), bi = isinf(h2), bf = isfinite(h2), bs = signbit(half2(x, y));
    half cs = copysign(0.6h, y) * 0.5h + 0.5h;
    float r = (bn.x ? 0.5f : 0.0f) + (bn.y ? 0.5f : 0.0f);
    float g = (bi.x ? 0.5f : 0.0f) + (bf.y ? 0.5f : 0.0f);
    float b = (bs.x ? 0.3f : 0.0f) + (bs.y ? 0.3f : 0.0f) + float(cs) * 0.4f;
    return float4(r, g, b, 1.0f);
}

// 1674: as_type bitcast round-trips across float/uint/int/half2/short2/uchar4/char4
fragment float4 fs_bitcast_all_w45(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x), iy = uint(in.pos.y);
    uint u = (ix << 24u) | (iy << 16u) | ((ix ^ iy) << 8u) | 0x5Au;
    uchar4 uc = as_type<uchar4>(u);
    char4  sc = as_type<char4>(int(u));
    short2 s2 = as_type<short2>(u);
    half2  h2 = half2(half(in.uv.x), half(in.uv.y));
    uint   hu = as_type<uint>(h2);
    half2  h2b = as_type<half2>(hu);
    float  r = saturate(float(uint(uc.x) + uint(uc.y) + uint(int(sc.z) & 255)) / 512.0f);
    float  g = saturate(float((int(s2.x) ^ int(s2.y)) & 255) / 255.0f);
    float  b = saturate(float(h2b.x + h2b.y) * 0.5f);
    return float4(r, g, b, 1.0f);
}

// 1675: Non-square matrix multiplications (2x3*3x2, 4x3*3x4, 3x4*4x3)
fragment float4 fs_nonsq_matmul_w45(VOut in [[stage_in]]) {
    float u = in.uv.x, v = in.uv.y;
    float2x3 m23 = float2x3(float3(u, 0.2f, 0.3f), float3(0.4f, v, 0.1f));
    float3x2 m32 = float3x2(float2(0.5f, u), float2(v, 0.4f), float2(0.2f, 0.6f));
    float3x3 p33 = m23 * m32;
    float3x2 a32 = float3x2(float2(u, 0.3f), float2(0.2f, v), float2(0.4f, 0.5f));
    float2x3 b23 = float2x3(float3(0.5f, u, 0.2f), float3(v, 0.4f, 0.6f));
    float2x2 r22 = a32 * b23;
    float4x3 a43 = float4x3(float3(u,0.1f,0.2f), float3(0.2f,v,0.1f), float3(0.1f,0.2f,0.5f), float3(0.3f,0.1f,0.2f));
    float3x4 b34 = float3x4(float4(0.3f,0.2f,0.1f,u), float4(0.1f,0.4f,v,0.2f), float4(0.2f,0.1f,0.3f,0.4f));
    float3x3 r33 = a43 * b34;
    float r = saturate(r22[0][0] + r22[1][1]);
    float g = saturate(r33[0][0] + r33[1][1] + r33[2][2]);
    float b = saturate(p33[0][0] * 0.5f + r33[2][0]);
    return float4(r, g, b, 1.0f);
}

// 1676: dfdx, dfdy, fwidth on float, float2, float3, float4
fragment float4 fs_derivs_all_w45(VOut in [[stage_in]]) {
    float  s1 = in.uv.x * 16.0f;
    float2 s2 = float2(in.uv.x * 12.0f, in.uv.y * 20.0f);
    float3 s3 = float3(in.uv.x * 8.0f + in.uv.y * 8.0f, in.uv.y * 16.0f, in.uv.x * 24.0f);
    float4 s4 = float4(s2, s1, in.uv.y * 10.0f);
    float  d1 = abs(dfdx(s1)) + abs(dfdy(s1));
    float2 d2 = fwidth(s2);
    float3 d3 = abs(dfdx(s3)) + abs(dfdy(s3));
    float4 d4 = fwidth(s4);
    return float4(saturate(d1 + d2.x), saturate(d2.y + d3.x), saturate(d3.y + d4.z + d4.w), 1.0f);
}

// 1677: Dynamic-bound loop with 2 continue paths & 2 break paths
fragment float4 fs_dyn_loop_bc_w45(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    int limit = 4 + (ix & 7);
    float3 acc = float3(0.05f);
    for (int i = 0; i < limit; ++i) {
        if (((i + iy) & 3) == 1) { acc.x += 0.04f; continue; }
        if (i == 5 && (ix & 1) == 0) { acc.y += 0.08f; continue; }
        acc += float3(0.06f, 0.07f, 0.09f);
        if (acc.y > 0.55f) break;
        if (i == (iy & 7) + 2) break;
    }
    return float4(saturate(acc), 1.0f);
}

// 1678: 3-level noinline call chain f1 -> f2 -> f3 with thread pointers
static __attribute__((noinline)) float3 f3_w45(float3 a, int2 k, thread float *out_w) {
    *out_w = float((k.x + k.y) & 15) / 16.0f;
    return float3(a.y * 0.8f + 0.1f, a.z * 0.7f + 0.15f, a.x * 0.9f + 0.05f);
}
static __attribute__((noinline)) float3 f2_w45(float2 uv, int2 k, thread float *out_w) {
    float w = 0.0f;
    float3 c = f3_w45(float3(uv.x, uv.y, uv.x * uv.y), k + int2(1, 2), &w);
    *out_w = w * 0.5f + 0.25f;
    return c * 0.85f + float3(0.05f);
}
static __attribute__((noinline)) float3 f1_w45(float2 uv, int2 k) {
    float w = 0.0f;
    float3 c = f2_w45(uv, k, &w);
    return mix(c, float3(uv.x, uv.y, 0.5f), w);
}
fragment float4 fs_3level_noinline_w45(VOut in [[stage_in]]) {
    return float4(saturate(f1_w45(in.uv, int2(int(in.pos.x), int(in.pos.y)))), 1.0f);
}

// 1679: Point sprites with [[point_size]] & [[point_coord]]
struct VPtOutW45 {
    float4 pos [[position]];
    float  psize [[point_size]];
    float4 col;
};
vertex VPtOutW45 vs_pt_sprite_w45(const device float4 *pts [[buffer(0)]], uint vid [[vertex_id]]) {
    VPtOutW45 o;
    o.pos = float4(pts[vid].xy, 0.0f, 1.0f);
    o.psize = pts[vid].z;
    o.col = float4(pts[vid].w, 1.0f - pts[vid].w, 0.5f, 1.0f);
    return o;
}
fragment float4 fs_pt_sprite_w45(VPtOutW45 in [[stage_in]], float2 pc [[point_coord]]) {
    float d = length(pc - float2(0.5f));
    if (d > 0.45f) discard_fragment();
    return float4(saturate(in.col.rgb * (1.0f - d)), 1.0f);
}

// 1680: 2-pass 4-MRT Clear / Load / DontCare combo
struct Mrt4OutW45 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
fragment Mrt4OutW45 fs_mrt4_pass_w45(VOut in [[stage_in]], constant float &phase [[buffer(0)]]) {
    Mrt4OutW45 o;
    o.c0 = float4(in.uv.x, phase, 0.3f, 1.0f);
    o.c1 = float4(phase, in.uv.y, 0.6f, 1.0f);
    o.c2 = float4(0.2f, in.uv.x, phase, 1.0f);
    o.c3 = float4(phase * 0.8f, 0.4f, in.uv.y, 1.0f);
    return o;
}

// 1681: Format reinterpret views (RGBA8Unorm -> RGBA8Uint, R32Float -> R32Uint)
fragment float4 fs_reinterpret_view_w45(VOut in [[stage_in]],
                                        texture2d<uint> tu8 [[texture(0)]],
                                        texture2d<uint> tu32 [[texture(1)]]) {
    uint2 p = min(uint2(in.uv * 16.0f), uint2(15u));
    uint4 v8 = tu8.read(p);
    uint  v32 = tu32.read(p).r;
    float r = saturate(float(v8.r) / 255.0f);
    float g = saturate(float(v8.g) / 255.0f);
    float b = saturate(float((v32 >> 20u) & 255u) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1682: Sub-mip view sampling mip 0, 1, 2
fragment float4 fs_submip_view_w45(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.333f) ? 0.0f : ((in.uv.x < 0.666f) ? 1.0f : 2.0f);
    return float4(t.sample(s, in.uv, level(lod)).rgb, 1.0f);
}

// 1684: Mipmapped cube explicit LOD (4 mips across 4 quadrants, sampling +X/+Y/+Z/-X)
fragment float4 fs_cube_mips_w45(VOut in [[stage_in]], texturecube<float> tc [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = floor(in.uv.x * 4.0f);
    float3 dir = (in.uv.y < 0.25f) ? float3(1, 0, 0) :
                 ((in.uv.y < 0.5f) ? float3(0, 1, 0) :
                  ((in.uv.y < 0.75f) ? float3(0, 0, 1) : float3(-1, 0, 0)));
    return float4(tc.sample(s, dir, level(lod)).rgb, 1.0f);
}

// 1685: Mipmapped 3D texture explicit LOD (0, 1, 2)
fragment float4 fs_t3d_mips_w45(VOut in [[stage_in]], texture3d<float> t3 [[texture(0)]], sampler s [[sampler(0)]]) {
    float lod = (in.uv.x < 0.333f) ? 0.0f : ((in.uv.x < 0.666f) ? 1.0f : 2.0f);
    return float4(t3.sample(s, float3(in.uv.x, in.uv.y, 0.5f), level(lod)).rgb, 1.0f);
}

// 1686: Render to R32F/RG32F/RGBA32F with negative & >1.0 HDR values
fragment float4 fs_hdr_f32_w45(VOut in [[stage_in]]) {
    return float4(in.uv.x * 4.0f - 1.5f, in.uv.y * 3.0f - 1.0f, (1.0f - in.uv.x) * 2.5f, 1.0f);
}
fragment float4 fs_sample_3f32_w45(VOut in [[stage_in]],
                                   texture2d<float> t0 [[texture(0)]],
                                   texture2d<float> t1 [[texture(1)]],
                                   texture2d<float> t2 [[texture(2)]],
                                   sampler s [[sampler(0)]]) {
    float3 c;
    if (in.uv.x < 0.333f)      c = float3((t0.sample(s, float2(in.uv.x * 3.0f, in.uv.y)).r + 1.5f) / 4.0f, 0.2f, 0.3f);
    else if (in.uv.x < 0.666f) c = float3((t1.sample(s, float2((in.uv.x - 0.333f) * 3.0f, in.uv.y)).rg + float2(1.5f, 1.0f)) / float2(4.0f, 3.0f), 0.4f);
    else                       c = (t2.sample(s, float2((in.uv.x - 0.666f) * 3.0f, in.uv.y)).rgb + float3(1.5f, 1.0f, 0.0f)) / float3(4.0f, 3.0f, 2.5f);
    return float4(saturate(c), 1.0f);
}

// 1687: Depth16Unorm sample_compare
fragment float4 fs_depth16_cmp_w45(VOut in [[stage_in]], depth2d<float> dt [[texture(0)]], sampler cs [[sampler(0)]]) {
    float c1 = dt.sample_compare(cs, in.uv, 0.35f);
    float c2 = dt.sample_compare(cs, in.uv, 0.65f);
    return float4(c1, c2, 0.5f * (c1 + c2), 1.0f);
}

// 1688: gather with int2 offset & all 4 components
fragment float4 fs_gather_off4_w45(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 gx = t.gather(s, in.uv, int2(1, -1), component::x);
    float4 gy = t.gather(s, in.uv, int2(1, -1), component::y);
    float4 gz = t.gather(s, in.uv, int2(1, -1), component::z);
    float4 gw = t.gather(s, in.uv, int2(1, -1), component::w);
    return float4(saturate(dot(gx, float4(0.25f))), saturate(dot(gy, float4(0.25f))),
                  saturate(dot(gz, float4(0.25f)) * 0.5f + dot(gw, float4(0.25f)) * 0.5f), 1.0f);
}

// 1689: texture2d read(coord, lod) + get_width/get_height/get_num_mip_levels
fragment float4 fs_read_mip_query_w45(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {
    uint nm = t.get_num_mip_levels();
    uint lod = (in.uv.x < 0.5f) ? 0u : min(2u, nm - 1u);
    uint w = t.get_width(lod), h = t.get_height(lod);
    uint2 p = min(uint2(in.uv * float2(float(w), float(h))), uint2(w - 1u, h - 1u));
    float3 c = t.read(p, lod).rgb;
    return float4(saturate(c * 0.8f + float3(float(nm) / 16.0f, float(w) / 64.0f, float(h) / 64.0f) * 0.2f), 1.0f);
}

// 1690: texture1d & texture1d_array linear sample with Repeat & MirrorRepeat
fragment float4 fs_t1d_wrap_w45(VOut in [[stage_in]],
                                texture1d<float> t1 [[texture(0)]],
                                texture1d_array<float> t1a [[texture(1)]],
                                sampler s_rep [[sampler(0)]],
                                sampler s_mir [[sampler(1)]]) {
    float u = in.uv.x * 2.5f - 0.5f;
    if (in.uv.y < 0.5f) return float4(t1.sample(s_rep, u).rgb, 1.0f);
    uint slice = (in.uv.y < 0.75f) ? 0u : 1u;
    return float4(t1a.sample(s_mir, u, slice).rgb, 1.0f);
}

// 1691: Vertex shader clip_distance[2] diagonal clipping
struct VClip2W45 {
    float4 pos [[position]];
    float  clip [[clip_distance]] [2];
    float4 col;
};
vertex VClip2W45 vs_clip2_w45(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1, -1), float2(3, -1), float2(-1, 3) };
    VClip2W45 o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.clip[0] = p[vid].x + p[vid].y + 0.35f; // clip where x+y < -0.35
    o.clip[1] = 0.55f - p[vid].x + p[vid].y; // clip where x-y > 0.55
    o.col = float4(p[vid].x * 0.3f + 0.5f, p[vid].y * 0.3f + 0.5f, 0.7f, 1.0f);
    return o;
}
struct FClip2W45 {
    float4 pos [[position]];
    float4 col;
};
fragment float4 fs_clip2_w45(FClip2W45 in [[stage_in]]) { return float4(saturate(in.col.rgb), 1.0f); }

// 1695: Unnormalized integer vertex attributes (Int2, UInt2, Short4, UShort4)
struct VInIntW45 {
    float2  pos [[attribute(0)]];
    int2    i2  [[attribute(1)]];
    uint2   u2  [[attribute(2)]];
    short4  s4  [[attribute(3)]];
    ushort4 us4 [[attribute(4)]];
};
vertex VOut vs_vfmt_int_w45(VInIntW45 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    float r = saturate(float(in.i2.x + in.i2.y + 100) / 200.0f);
    float g = saturate(float(in.u2.x + in.u2.y) / 255.0f);
    float b = saturate(float(int(in.s4.x) + int(in.s4.y) + int(in.us4.z) + int(in.us4.w)) / 512.0f);
    o.col = float4(r, g, b, 1.0f);
    return o;
}

// 1700: 64-thread threadgroup barrier ring shift (4 rounds)
kernel void cs_tg_ring64_w45(device uint *out [[buffer(0)]], uint tid [[thread_position_in_threadgroup]]) {
    threadgroup uint ring[64];
    ring[tid] = (tid + 1u) * 7u;
    threadgroup_barrier(mem_flags::mem_threadgroup);
    for (uint r = 0; r < 4u; ++r) {
        uint left  = ring[(tid + 63u) & 63u];
        uint right = ring[(tid + 1u) & 63u];
        threadgroup_barrier(mem_flags::mem_threadgroup);
        ring[tid] = (left + ring[tid] * 2u + right) >> 2u;
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }
    out[tid] = ring[tid];
}

// 1701: 64-thread 8-bin atomic histogram + global sum
kernel void cs_hist8_w45(device atomic_uint *bins [[buffer(0)]],
                         uint tid [[thread_position_in_grid]]) {
    uint b = ((tid * 5u + 3u) ^ (tid >> 2u)) & 7u;
    atomic_fetch_add_explicit(&bins[b], 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&bins[8], tid + 1u, memory_order_relaxed);
}

// 1702: simd_all, simd_any, simd_ballot, simd_prefix_inclusive/exclusive_sum
kernel void cs_simd_vote_scan_w45(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    bool cond_all = (lid < 4u);
    bool cond_any = (lid == 2u);
    uint a = simd_all(cond_all) ? 1u : 0u;
    uint b = simd_any(cond_any) ? 1u : 0u;
    uint bal = uint(uint64_t(simd_ballot((lid & 1u) == 0u)) & 0xFu);
    float fs = simd_prefix_inclusive_sum(float(lid + 1u) * 2.0f);
    int   is_v = simd_prefix_exclusive_sum(int(lid + 1u) * 3);
    if (lid < 4u) {
        out[lid * 4u + 0u] = a * 10u + b;
        out[lid * 4u + 1u] = bal;
        out[lid * 4u + 2u] = uint(fs + 0.5f);
        out[lid * 4u + 3u] = uint(is_v);
    }
}

// 1703: simd_broadcast, simd_shuffle, simd_shuffle_xor on float, uint, int
kernel void cs_simd_shuf_types_w45(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 1u) * 2.5f;
    uint  uv = (lid + 1u) * 11u;
    int   iv = int(lid) * 10 - 15;
    float fb = simd_broadcast(fv, 2u);
    uint  us = simd_shuffle(uv, (3u - lid) & 3u);
    int   ix = simd_shuffle_xor(iv, 1u);
    if (lid < 4u) {
        out[lid * 3u + 0u] = uint(fb * 10.0f + 0.5f);
        out[lid * 3u + 1u] = us;
        out[lid * 3u + 2u] = uint(ix + 100);
    }
}

// 1704: Subword scalar uchar, char, short, ushort SSBO RMW at unaligned offsets
kernel void cs_subword_scalar_w45(device uchar *bu [[buffer(0)]],
                                  device char  *bc [[buffer(1)]],
                                  device short *bs [[buffer(2)]],
                                  device ushort *bus [[buffer(3)]],
                                  uint tid [[thread_position_in_grid]]) {
    bu[tid]  = uchar(bu[tid] + uchar(tid * 7u + 3u));
    bc[tid]  = char(bc[tid] - char(tid * 3 + 1));
    bs[tid]  = short(bs[tid] * short(2) + short(tid) - short(5));
    bus[tid] = ushort(bus[tid] + ushort(tid * 100u + 50u));
}

// 1705: Compute write R8Unorm, RG8Unorm, RGBA8Snorm + sample
kernel void cs_write_8bit_3tex_w45(texture2d<float, access::write> t0 [[texture(0)]],
                                   texture2d<float, access::write> t1 [[texture(1)]],
                                   texture2d<float, access::write> t2 [[texture(2)]],
                                   uint2 gid [[thread_position_in_grid]]) {
    float2 uv = (float2(gid) + 0.5f) / 16.0f;
    t0.write(float4(uv.x, 0.0f, 0.0f, 1.0f), gid);
    t1.write(float4(uv.x, uv.y, 0.0f, 1.0f), gid);
    t2.write(float4(uv.x * 2.0f - 1.0f, uv.y * 2.0f - 1.0f, 0.5f - uv.x, 1.0f), gid);
}
fragment float4 fs_sample_8bit_3tex_w45(VOut in [[stage_in]],
                                        texture2d<float> t0 [[texture(0)]],
                                        texture2d<float> t1 [[texture(1)]],
                                        texture2d<float> t2 [[texture(2)]],
                                        sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.333f)      return float4(t0.sample(s, float2(in.uv.x * 3.0f, in.uv.y)).r, 0.2f, 0.3f, 1.0f);
    else if (in.uv.x < 0.666f) return float4(t1.sample(s, float2((in.uv.x - 0.333f) * 3.0f, in.uv.y)).rg, 0.4f, 1.0f);
    return float4(saturate(t2.sample(s, float2((in.uv.x - 0.666f) * 3.0f, in.uv.y)).rgb * 0.5f + 0.5f), 1.0f);
}

// 1706: Compute write & read R32Float & RGBA32Float
kernel void cs_rw_f32_tex_w45(texture2d<float, access::write> t0 [[texture(0)]],
                              texture2d<float, access::write> t1 [[texture(1)]],
                              uint2 gid [[thread_position_in_grid]]) {
    float x = float(gid.x) - 3.5f, y = float(gid.y) - 3.5f;
    t0.write(float4(x * 1.5f, 0, 0, 1), gid);
    t1.write(float4(x * 0.5f, y * 0.5f, x + y, 2.5f), gid);
}
kernel void cs_read_f32_tex_w45(texture2d<float, access::read> t0 [[texture(0)]],
                                texture2d<float, access::read> t1 [[texture(1)]],
                                device uint *out [[buffer(0)]],
                                uint2 gid [[thread_position_in_grid]]) {
    float  r0 = t0.read(gid).r;
    float4 r1 = t1.read(gid);
    uint idx = gid.y * 4u + gid.x;
    out[idx] = uint(int((r0 + r1.x + r1.y + r1.z + r1.w) * 10.0f + 500.5f));
}

// 1707: 8 SSBOs bound simultaneously (4 read + 4 write)
kernel void cs_8ssbo_w45(const device uint *i0 [[buffer(0)]], const device uint *i1 [[buffer(1)]],
                         const device uint *i2 [[buffer(2)]], const device uint *i3 [[buffer(3)]],
                         device uint *o0 [[buffer(4)]], device uint *o1 [[buffer(5)]],
                         device uint *o2 [[buffer(6)]], device uint *o3 [[buffer(7)]],
                         uint tid [[thread_position_in_grid]]) {
    o0[tid] = i0[tid] + i1[tid];
    o1[tid] = i1[tid] * 2u + i2[tid];
    o2[tid] = i2[tid] ^ i3[tid];
    o3[tid] = i0[tid] + i1[tid] + i2[tid] + i3[tid];
}

// 1708: E2E Deferred G-buffer MRT-3 -> Compute lighting -> Fragment tonemap
struct GbufOutW45 { float4 alb [[color(0)]]; float4 nrm [[color(1)]]; float4 pos [[color(2)]]; };
fragment GbufOutW45 fs_gbuf_w45(VOut in [[stage_in]]) {
    GbufOutW45 o;
    o.alb = float4(in.uv.x * 0.8f + 0.1f, in.uv.y * 0.7f + 0.2f, 0.5f, 1.0f);
    float3 n = normalize(float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 1.2f));
    o.nrm = float4(n * 0.5f + 0.5f, 1.0f);
    o.pos = float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.5f, 1.0f);
    return o;
}
kernel void cs_deferred_lit_w45(texture2d<float, access::read> alb [[texture(0)]],
                                texture2d<float, access::read> nrm [[texture(1)]],
                                texture2d<float, access::read> pos [[texture(2)]],
                                texture2d<float, access::write> hdr [[texture(3)]],
                                uint2 gid [[thread_position_in_grid]]) {
    float3 a = alb.read(gid).rgb;
    float3 n = normalize(nrm.read(gid).rgb * 2.0f - 1.0f);
    float3 p = pos.read(gid).xyz;
    float3 ldir = normalize(float3(0.4f, 0.5f, 1.5f) - p);
    float ndl = max(dot(n, ldir), 0.1f);
    hdr.write(float4(a * ndl * 1.8f, 1.0f), gid);
}


// ==================== WAVE 46 (1709..1748) ====================

// 1709: Local half4[4] & short4[4] memcpy from cbuf + dynamic modify
struct HS4ArrW46 { half4 ha[4]; short4 sa[4]; };
fragment float4 fs_local_hs4_arr_w46(VOut in [[stage_in]], constant HS4ArrW46 &u [[buffer(0)]]) {
    half4  lh[4];
    short4 ls[4];
    for (int i = 0; i < 4; ++i) { lh[i] = u.ha[i]; ls[i] = u.sa[i]; }
    uint ix = uint(in.pos.x) & 3u, iy = uint(in.pos.y) & 3u;
    lh[ix] = lh[ix] * half4(0.5h) + half4(half(in.uv.x * 0.5f));
    ls[iy] = ls[iy] + short4(short(ix * 10), short(-int(iy) * 5), short(20), short(0));
    half4  rh = lh[iy];
    short4 rs = ls[ix];
    float r = saturate(float(rh.x + rh.y) * 0.5f);
    float g = saturate(float(rh.z + rh.w) * 0.5f);
    float b = saturate(float((int(rs.x) + int(rs.y) + int(rs.z) + 128) & 255) / 255.0f);
    return float4(r, g, b, 1.0f);
}

// 1710: Static constant address-space lookup tables (float, float4, int, uint)
constant float  kLutF_w46[8]  = {0.1f, 0.25f, 0.4f, 0.55f, 0.7f, 0.82f, 0.91f, 0.98f};
constant float4 kLutV_w46[4]  = {
    float4(0.9f, 0.2f, 0.1f, 1.0f), float4(0.2f, 0.85f, 0.3f, 1.0f),
    float4(0.15f, 0.35f, 0.95f, 1.0f), float4(0.9f, 0.8f, 0.2f, 1.0f)
};
constant int    kLutI_w46[4]  = {-40, 25, -15, 60};
constant uint   kLutU_w46[4]  = {30u, 90u, 150u, 210u};
fragment float4 fs_const_lut_all_w46(VOut in [[stage_in]]) {
    uint ix = uint(in.pos.x), iy = uint(in.pos.y);
    float  f = kLutF_w46[(ix + iy) & 7u];
    float4 v = kLutV_w46[(ix >> 4u) & 3u];
    int    iv = kLutI_w46[(iy >> 4u) & 3u];
    uint   uv = kLutU_w46[((ix + iy) >> 3u) & 3u];
    return float4(saturate(v.r * f), saturate(v.g * float(uv) / 255.0f), saturate(v.b + float(iv) / 255.0f), 1.0f);
}

// 1711: select() on float2/3/4, int2/3/4, half4
fragment float4 fs_select_all_w46(VOut in [[stage_in]]) {
    bool2 b2 = bool2(in.uv.x > 0.5f, in.uv.y > 0.5f);
    bool3 b3 = bool3(in.uv.x > 0.3f, in.uv.y > 0.6f, (in.uv.x + in.uv.y) > 1.0f);
    bool4 b4 = bool4(b2, !b2);
    float2 f2 = select(float2(0.1f, 0.2f), float2(0.8f, 0.9f), b2);
    float3 f3 = select(float3(0.2f, 0.3f, 0.4f), float3(0.7f, 0.8f, 0.9f), b3);
    float4 f4 = select(float4(0.1f), float4(0.9f), b4);
    int2   i2 = select(int2(-10, 20), int2(50, -30), b2);
    int3   i3 = select(int3(10, 20, 30), int3(100, 120, 140), b3);
    int4   i4 = select(int4(5), int4(45), b4);
    half4  h4 = select(half4(0.2h), half4(0.8h), b4);
    float r = saturate((f2.x + f3.x + f4.x + float(h4.x)) * 0.25f);
    float g = saturate((f2.y + f3.y + f4.y + float(h4.y)) * 0.25f);
    float b = saturate(float(i2.x + i2.y + i3.x + i3.z + i4.w + 100) / 400.0f);
    return float4(r, g, b, 1.0f);
}

// 1712: distance, length, normalize, reflect, refract, cross, faceforward on float3 & half3
fragment float4 fs_geom_all_w46(VOut in [[stage_in]]) {
    float3 a = normalize(float3(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.8f));
    float3 n = normalize(float3(0.2f, -0.3f, 1.0f));
    float3 rf = reflect(a, n);
    float3 rr = refract(a, n, 0.75f);
    float3 cr = cross(a, n);
    float3 ff = faceforward(n, a, float3(0.0f, 0.0f, 1.0f));
    half3  ha = normalize(half3(half(in.uv.x), half(in.uv.y), 0.5h));
    half3  hb = normalize(half3(0.3h, 0.7h, 0.6h));
    float  hd = float(distance(ha, hb)) + float(length(cross(ha, hb)));
    float r = saturate(rf.x * 0.5f + 0.5f);
    float g = saturate((rr.y + cr.z) * 0.25f + 0.5f);
    float b = saturate((ff.z * 0.5f + 0.5f) * 0.5f + hd * 0.25f);
    return float4(r, g, b, 1.0f);
}

// 1713: fast:: math builtins
fragment float4 fs_fast_math_w46(VOut in [[stage_in]]) {
    float x = in.uv.x * 2.0f + 0.25f;
    float y = in.uv.y * 2.0f + 0.25f;
    float r = saturate(fast::sin(x) * 0.3f + fast::cos(y) * 0.3f + 0.4f);
    float g = saturate(fast::log2(fast::exp2(in.uv.x) + 1.0f) * 0.5f);
    float b = saturate(fast::powr(x * 0.4f, 1.5f) * 0.5f + fast::rsqrt(y) * fast::sqrt(x) * 0.25f);
    return float4(r, g, b, 1.0f);
}

// 1714: Hyperbolic & inverse hyperbolic on float3
fragment float4 fs_hyp_vec3_w46(VOut in [[stage_in]]) {
    float3 v = float3(in.uv.x * 0.8f + 0.05f, in.uv.y * 0.8f + 0.05f, (in.uv.x + in.uv.y) * 0.35f + 0.05f);
    float3 sh = sinh(v), ch = cosh(v), th = tanh(v);
    float3 ash = asinh(v), ach = acosh(v + float3(1.1f)), ath = atanh(v * 0.8f);
    float r = saturate((sh.x + ash.x) * 0.35f);
    float g = saturate((ch.y - 1.0f + ach.y) * 0.4f);
    float b = saturate((th.z + ath.z) * 0.4f);
    return float4(r, g, b, 1.0f);
}

// 1715: All 8 pack/unpack norm4x8 & norm2x16 builtins
fragment float4 fs_pack_unpack_8_w46(VOut in [[stage_in]]) {
    float4 c = float4(in.uv.x, in.uv.y, 1.0f - in.uv.x, 0.75f);
    float4 s = c * 2.0f - 1.0f;
    uint pu4 = pack_float_to_unorm4x8(c);
    uint ps4 = pack_float_to_snorm4x8(s);
    uint pu2 = pack_float_to_unorm2x16(c.xy);
    uint ps2 = pack_float_to_snorm2x16(s.zw);
    float4 u4 = unpack_unorm4x8_to_float(pu4);
    float4 s4 = unpack_snorm4x8_to_float(ps4) * 0.5f + 0.5f;
    float2 u2 = unpack_unorm2x16_to_float(pu2);
    float2 s2 = unpack_snorm2x16_to_float(ps2) * 0.5f + 0.5f;
    return float4(saturate((u4.x + s4.x + u2.x) / 3.0f),
                  saturate((u4.y + s4.y + u2.y) / 3.0f),
                  saturate((u4.z + s4.z + s2.x + s2.y) / 4.0f), 1.0f);
}

// 1716: fma, clamp, saturate, step, smoothstep, mix on float4
fragment float4 fs_vec4_interp_w46(VOut in [[stage_in]]) {
    float4 a = float4(in.uv.x, in.uv.y, in.uv.x * in.uv.y, 1.0f - in.uv.y);
    float4 f = fma(a, float4(0.8f, 0.7f, 0.9f, 0.6f), float4(0.1f));
    float4 c = clamp(f, float4(0.15f), float4(0.85f));
    float4 sm = smoothstep(float4(0.1f), float4(0.9f), c);
    float4 st = step(float4(0.5f), f);
    float4 m = mix(sm, st, float4(0.25f));
    return float4(saturate(m.rgb), 1.0f);
}

// 1717: Nested do-while loops with continue & break
fragment float4 fs_nested_dowhile_w46(VOut in [[stage_in]]) {
    int ix = int(in.pos.x), iy = int(in.pos.y);
    float3 acc = float3(0.05f);
    int i = 0;
    do {
        int j = 0;
        do {
            j++;
            if (((i + j + ix) & 3) == 0) continue;
            acc += float3(0.05f, 0.04f, 0.06f);
            if (j >= 2 + (iy & 3)) break;
        } while (j < 5);
        i++;
        if (acc.z > 0.75f) break;
    } while (i < 4);
    return float4(saturate(acc), 1.0f);
}

// 1718: Deeply nested cbuf struct with inner struct array
struct InnerW46 { float2 v; int k; int pad; };
struct OuterW46 { InnerW46 arr[3]; float4 tint; };
fragment float4 fs_nested_struct_cbuf_w46(VOut in [[stage_in]], constant OuterW46 &u [[buffer(0)]]) {
    uint idx = (uint(in.pos.x) + uint(in.pos.y)) % 3u;
    InnerW46 it = u.arr[idx];
    float3 c = float3(it.v.x * u.tint.r, it.v.y * u.tint.g, saturate(float(it.k) / 100.0f) * u.tint.b);
    return float4(saturate(c), 1.0f);
}

// 1719: Non-atomic fragment SSBO write (one uint per pixel in 8x8 render target)
fragment float4 fs_frag_ssbo_write_w46(VOut in [[stage_in]], device uint *out_buf [[buffer(0)]]) {
    uint x = uint(in.pos.x), y = uint(in.pos.y);
    if (x < 8u && y < 8u) {
        out_buf[y * 8u + x] = y * 100u + x * 7u + 13u;
    }
    return float4(in.uv.x, in.uv.y, 0.5f, 1.0f);
}

// 1720: 4-MRT RGBA16Unorm + RGBA16Snorm + RG16Float + RGBA8Unorm
struct Mrt4FmtW46 { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float2 c2 [[color(2)]]; float4 c3 [[color(3)]]; };
fragment Mrt4FmtW46 fs_mrt4_fmts_w46(VOut in [[stage_in]]) {
    Mrt4FmtW46 o;
    o.c0 = float4(in.uv.x, in.uv.y, 0.6f, 1.0f);
    o.c1 = float4(in.uv.x * 2.0f - 1.0f, in.uv.y * 2.0f - 1.0f, 0.5f - in.uv.x, 1.0f);
    o.c2 = float2(in.uv.x * 2.0f, in.uv.y * 2.0f);
    o.c3 = float4(1.0f - in.uv.x, in.uv.y, 0.4f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_fmts_comp_w46(VOut in [[stage_in]],
                                      texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
                                      texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]],
                                      sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return float4(t0.sample(s, in.uv * 2.0f).rgb, 1.0f);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return float4(saturate(t1.sample(s, (in.uv - float2(0.5f,0)).xy * 2.0f).rgb * 0.5f + 0.5f), 1.0f);
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) return float4(saturate(t2.sample(s, (in.uv - float2(0,0.5f)).xy * 2.0f).rg * 0.5f), 0.3f, 1.0f);
    return float4(t3.sample(s, (in.uv - float2(0.5f,0.5f)) * 2.0f).rgb, 1.0f);
}

// 1721..1726: Integer render targets (Sint/Uint 8/16/32) write & read
fragment int4  fs_rt_sint_w46(VOut in [[stage_in]], constant int &scale [[buffer(0)]]) {
    int x = int(in.uv.x * 2.0f * float(scale)) - scale;
    int y = int(in.uv.y * 2.0f * float(scale)) - scale;
    return int4(x, y, (x - y) / 2, scale / 2);
}
fragment uint4 fs_rt_uint_w46(VOut in [[stage_in]], constant uint &scale [[buffer(0)]]) {
    uint x = uint(in.uv.x * float(scale));
    uint y = uint(in.uv.y * float(scale));
    return uint4(x, y, (x + y) / 2u, scale);
}
fragment float4 fs_read_3sint_w46(VOut in [[stage_in]],
                                  texture2d<int> t0 [[texture(0)]], texture2d<int> t1 [[texture(1)]],
                                  texture2d<int> t2 [[texture(2)]], constant float &inv [[buffer(0)]]) {
    uint2 p = min(uint2(in.uv * float2(96.0f, 32.0f)) % uint2(32u, 32u), uint2(31u));
    float3 c;
    if (in.uv.x < 0.333f)      c = float3(float(t0.read(p).r) * inv * 0.5f + 0.5f, 0.25f, 0.35f);
    else if (in.uv.x < 0.666f) c = float3(float2(t1.read(p).rg) * inv * 0.5f + 0.5f, 0.45f);
    else                       c = float3(t2.read(p).rgb) * inv * 0.5f + 0.5f;
    return float4(saturate(c), 1.0f);
}
fragment float4 fs_read_3uint_w46(VOut in [[stage_in]],
                                  texture2d<uint> t0 [[texture(0)]], texture2d<uint> t1 [[texture(1)]],
                                  texture2d<uint> t2 [[texture(2)]], constant float &inv [[buffer(0)]]) {
    uint2 p = min(uint2(in.uv * float2(96.0f, 32.0f)) % uint2(32u, 32u), uint2(31u));
    float3 c;
    if (in.uv.x < 0.333f)      c = float3(float(t0.read(p).r) * inv, 0.25f, 0.35f);
    else if (in.uv.x < 0.666f) c = float3(float2(t1.read(p).rg) * inv, 0.45f);
    else                       c = float3(t2.read(p).rgb) * inv;
    return float4(saturate(c), 1.0f);
}

// 1727: depth2d_array sample_compare across 4 slices
fragment float4 fs_depth2da_cmp_w46(VOut in [[stage_in]], depth2d_array<float> dta [[texture(0)]], sampler cs [[sampler(0)]]) {
    uint sl = (in.uv.x < 0.5f ? 0u : 1u) + (in.uv.y < 0.5f ? 0u : 2u);
    float2 u = fract(in.uv * 2.0f);
    float c1 = dta.sample_compare(cs, u, sl, 0.35f);
    float c2 = dta.sample_compare(cs, u, sl, 0.65f);
    return float4(c1, c2, float(sl) / 3.0f, 1.0f);
}

// 1728: texturecube_array (2 cubes x 6 faces)
fragment float4 fs_cube_arr2_w46(VOut in [[stage_in]], texturecube_array<float> tca [[texture(0)]], sampler s [[sampler(0)]]) {
    uint ci = (in.uv.y < 0.5f) ? 0u : 1u;
    int f = clamp(int(in.uv.x * 6.0f), 0, 5);
    float3 dirs[6] = {float3(1,0,0), float3(-1,0,0), float3(0,1,0), float3(0,-1,0), float3(0,0,1), float3(0,0,-1)};
    return float4(tca.sample(s, dirs[f], ci).rgb, 1.0f);
}

// 1729: Sampler lodMinClamp/lodMaxClamp + bias
fragment float4 fs_lod_clamp_bias_w46(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float b = (in.uv.x < 0.5f) ? 0.5f : 4.0f;
    return float4(t.sample(s, in.uv, bias(b)).rgb, 1.0f);
}

// 1731: UChar4Norm, Char4Norm, UShort4Norm, Short4Norm vertex formats
struct VInNorm4W46 {
    float2 pos [[attribute(0)]];
    float4 uc4 [[attribute(1)]];
    float4 c4  [[attribute(2)]];
    float4 us4 [[attribute(3)]];
    float4 s4  [[attribute(4)]];
};
vertex VOut vs_vfmt_norm4_w46(VInNorm4W46 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    float3 c = saturate(in.uc4.rgb * 0.25f + (in.c4.rgb * 0.5f + 0.5f) * 0.25f +
                        in.us4.rgb * 0.25f + (in.s4.rgb * 0.5f + 0.5f) * 0.25f);
    o.col = float4(c, 1.0f);
    return o;
}

// 1732: 3 vertex streams with mixed strides
struct VIn3StrW46 {
    float3 pos [[attribute(0)]];
    float4 col [[attribute(1)]];
    half2  h2  [[attribute(2)]];
    uchar4 u4  [[attribute(3)]];
};
vertex VOut vs_3streams_w46(VIn3StrW46 in [[stage_in]]) {
    VOut o;
    o.pos = float4(in.pos.xy, 0.0f, 1.0f);
    o.uv  = float2(in.h2);
    o.col = float4(saturate(in.col.rgb * 0.5f + float3(in.u4.rgb) / 510.0f), 1.0f);
    return o;
}

// 1733: 512-byte inline vertex & fragment bytes
struct BigInlineW46 { float4 items[32]; };
vertex VOut vs_big_inline_w46(constant BigInlineW46 &vb [[buffer(0)]], uint vid [[vertex_id]]) {
    VOut o;
    o.pos = vb.items[vid];
    o.uv  = vb.items[vid + 16u].xy;
    o.col = vb.items[vid + 28u];
    return o;
}
fragment float4 fs_big_inline_w46(VOut in [[stage_in]], constant BigInlineW46 &fb [[buffer(0)]]) {
    uint idx = (uint(in.pos.x) + uint(in.pos.y)) & 31u;
    return float4(saturate(in.col.rgb * 0.5f + fb.items[idx].rgb * 0.5f), 1.0f);
}

// 1735: Per-instance stepRate=3 + baseInstance=1
struct VInStep3W46 {
    float2 pos  [[attribute(0)]];
    float2 ioff [[attribute(1)]];
    float4 icol [[attribute(2)]];
};
vertex VOut vs_step3_w46(VInStep3W46 in [[stage_in]], uint iid [[instance_id]]) {
    VOut o;
    float gx = float(iid % 3u) * 0.6f - 0.6f;
    float gy = float(iid / 3u) * 0.8f - 0.4f;
    o.pos = float4(in.pos * 0.22f + float2(gx, gy) + in.ioff * 0.05f, 0.0f, 1.0f);
    o.uv  = in.pos * 0.5f + 0.5f;
    o.col = in.icol;
    return o;
}

// 1738: Sample mip 2 of 2DArray & Cube side by side
fragment float4 fs_mip2_arr_cube_w46(VOut in [[stage_in]],
                                     texture2d_array<float> ta [[texture(0)]],
                                     texturecube<float> tc [[texture(1)]],
                                     sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f) {
        uint sl = clamp(uint(in.uv.y * 4.0f), 0u, 3u);
        return float4(ta.sample(s, float2(in.uv.x * 2.0f, fract(in.uv.y * 4.0f)), sl, level(2.0f)).rgb, 1.0f);
    }
    int f = clamp(int(in.uv.y * 6.0f), 0, 5);
    float3 dirs[6] = {float3(1,0,0), float3(-1,0,0), float3(0,1,0), float3(0,-1,0), float3(0,0,1), float3(0,0,-1)};
    return float4(tc.sample(s, dirs[f], level(2.0f)).rgb, 1.0f);
}

// 1740: Concurrent scalar half SSBO RMW (tests atomic subword half store!)
kernel void cs_subword_half_w46(device half *bh [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    bh[tid] = bh[tid] + half(float(tid + 1u) * 0.25f);
}

// 1741: 64-bit long/ulong mul, div, rem, ashr, cmp in compute
kernel void cs_i64_divmul_w46(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    ulong a = (ulong(tid + 3u) << 33ul) | (ulong(tid + 1u) * 9876543ul);
    ulong b = ulong(tid + 5u) * 12345ul + 7ul;
    ulong q = a / b;
    ulong r = a % b;
    long  sa = -long(a >> 20ul);
    long  sb = long(tid + 3u) * 17l;
    long  sq = sa / sb;
    long  sr = sa % sb;
    long  sh = sa >> 9;
    out[tid * 4u + 0u] = uint(q & 0xFFFFFFFFul);
    out[tid * 4u + 1u] = uint(r & 0xFFFFFFFFul);
    out[tid * 4u + 2u] = uint((sq + sr) & 0xFFFFFFFFl);
    out[tid * 4u + 3u] = uint(sh & 0xFFFFFFFFl);
}

// 1742: threadgroup short[32] & half[32] arrays + barrier
kernel void cs_tg_short_half_w46(device uint *out [[buffer(0)]], uint tid [[thread_position_in_threadgroup]]) {
    threadgroup short sa[32];
    threadgroup half  ha[32];
    sa[tid] = short(int(tid) * 10 - 150);
    ha[tid] = half(float(tid + 1u) * 0.5f);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uint rev = 31u - tid;
    float v = float(sa[rev]) + float(ha[rev]) * 10.0f;
    out[tid] = uint(int(v + 500.5f));
}

// 1743: simd_prefix_inclusive_sum & simd_prefix_exclusive_sum on uint & float
kernel void cs_simd_prefix_uf_w46(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    uint  uv = (lid + 1u) * 10u;
    float fv = float(lid + 1u) * 1.5f;
    uint  ui = simd_prefix_inclusive_sum(uv);
    uint  ue = simd_prefix_exclusive_sum(uv);
    float fi = simd_prefix_inclusive_sum(fv);
    float fe = simd_prefix_exclusive_sum(fv);
    if (lid < 4u) {
        out[lid * 4u + 0u] = ui;
        out[lid * 4u + 1u] = ue;
        out[lid * 4u + 2u] = uint(fi * 10.0f + 0.5f);
        out[lid * 4u + 3u] = uint(fe * 10.0f + 0.5f);
    }
}

// 1744: quad_broadcast(0..3) & quad_shuffle_xor(2, 3) on float & int
kernel void cs_quad_bcast_xor_w46(device uint *out [[buffer(0)]], uint lid [[thread_index_in_simdgroup]]) {
    float fv = float(lid + 1u) * 4.0f;
    int   iv = int(lid) * 20 - 30;
    float b0 = quad_broadcast(fv, 0u);
    float b3 = quad_broadcast(fv, 3u);
    int   x2 = quad_shuffle_xor(iv, 2u);
    int   x3 = quad_shuffle_xor(iv, 3u);
    if (lid < 4u) {
        out[lid * 4u + 0u] = uint(b0 + 0.5f);
        out[lid * 4u + 1u] = uint(b3 + 0.5f);
        out[lid * 4u + 2u] = uint(x2 + 100);
        out[lid * 4u + 3u] = uint(x3 + 100);
    }
}

// 1745: Compute write texture2d_array<float> (RGBA16Float, 4 slices)
kernel void cs_write_t2da_f16_w46(texture2d_array<float, access::write> ta [[texture(0)]],
                                  uint3 gid [[thread_position_in_grid]]) {
    float2 uv = (float2(gid.xy) + 0.5f) / 16.0f;
    float s = float(gid.z) / 3.0f;
    ta.write(float4(uv.x * (1.0f - s * 0.5f), uv.y, s, 1.0f), gid.xy, gid.z);
}

// 1746: Compute read_write R32Uint & R32Sint in-place
kernel void cs_rw_r32iu_w46(texture2d<uint, access::read_write> tu [[texture(0)]],
                            texture2d<int,  access::read_write> ti [[texture(1)]],
                            uint2 gid [[thread_position_in_grid]]) {
    uint u = tu.read(gid).r;
    int  s = ti.read(gid).r;
    tu.write(uint4(u * 2u + gid.x + 1u, 0u, 0u, 0u), gid);
    ti.write(int4(s - int(gid.y) * 5 - 10, 0, 0, 0), gid);
}
kernel void cs_dump_r32iu_w46(texture2d<uint, access::read> tu [[texture(0)]],
                              texture2d<int,  access::read> ti [[texture(1)]],
                              device uint *out [[buffer(0)]],
                              uint2 gid [[thread_position_in_grid]]) {
    uint idx = gid.y * 4u + gid.x;
    out[idx * 2u + 0u] = tu.read(gid).r;
    out[idx * 2u + 1u] = uint(ti.read(gid).r + 1000);
}

// 1747: setBufferOffset mid-encoder across 4 dispatches
kernel void cs_buf_off_w46(device uint *out [[buffer(0)]], constant uint &tag [[buffer(1)]],
                           uint tid [[thread_position_in_grid]]) {
    out[tid] = tag * 100u + tid + 1u;
}

// 1748: E2E compute 2x2 box-filter mipmap downsample chain
kernel void cs_mip_down_w46(texture2d<float, access::read> src [[texture(0)]],
                            texture2d<float, access::write> dst [[texture(1)]],
                            uint2 gid [[thread_position_in_grid]]) {
    uint2 p = gid * 2u;
    float4 s = src.read(p) + src.read(p + uint2(1, 0)) + src.read(p + uint2(0, 1)) + src.read(p + uint2(1, 1));
    dst.write(s * 0.25f, gid);
}

// ==================== WAVE 47 (1749..1788, 1800 TOTAL) ====================
typedef VOut FSIn;

// 1749: Local uchar4[4] & char4[4] array memcpy + dynamic index/modify
struct UCharArrW47 { uchar4 ua[4]; char4 sa[4]; };
fragment float4 fs_local_uc4_arr_w47(FSIn in [[stage_in]], constant UCharArrW47 &u [[buffer(0)]]) {
    uchar4 lu[4]; char4 ls[4];
    for (int i = 0; i < 4; ++i) { lu[i] = u.ua[i]; ls[i] = u.sa[i]; }
    int ix = clamp(int(in.uv.x * 4.0f), 0, 3);
    int iy = clamp(int(in.uv.y * 4.0f), 0, 3);
    lu[ix] = uchar4(lu[ix].x ^ uchar(iy * 37), lu[ix].y + uchar(ix * 20), lu[ix].z, lu[ix].w);
    ls[iy] = char4(ls[iy].x + char(ix * 7), ls[iy].y - char(iy * 5), ls[iy].z, ls[iy].w);
    uchar4 a = lu[iy];
    char4  b = ls[ix];
    return float4(float(a.x) / 255.0f, float(int(b.x) + 128) / 255.0f,
                  float(a.y) / 255.0f, float(int(b.y) + 128) / 255.0f);
}

// 1750: Local scalar short[8] & half[8] array dynamic read/write
struct ShortHalfArrW47 { short sa[8]; half ha[8]; };
fragment float4 fs_local_sh_scalar_w47(FSIn in [[stage_in]], constant ShortHalfArrW47 &u [[buffer(0)]]) {
    short ls[8]; half lh[8];
    for (int i = 0; i < 8; ++i) { ls[i] = u.sa[i]; lh[i] = u.ha[i]; }
    int ix = clamp(int(in.uv.x * 8.0f), 0, 7);
    int iy = clamp(int(in.uv.y * 8.0f), 0, 7);
    ls[ix] = short(ls[ix] + short(iy * 120));
    lh[iy] = half(lh[iy] + half(0.125h * half(ix)));
    float r = clamp(float(ls[iy]) / 2000.0f + 0.5f, 0.0f, 1.0f);
    float g = clamp(float(lh[ix]) * 0.5f, 0.0f, 1.0f);
    float b = clamp(float(ls[ix ^ 1]) / 2000.0f + 0.5f, 0.0f, 1.0f);
    return float4(r, g, b, 1.0f);
}

// 1751: Scalar abs/clz/ctz/popcount/reverse_bits on short/ushort/char/uchar
kernel void cs_subword_bitops_w47(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    short  s  = short(-3000 + int(tid) * 317);
    ushort us = ushort(0x1357u + tid * 0x0913u);
    char   c  = char(-110 + int(tid) * 13);
    uchar  uc = uchar(0x2Du + tid * 0x17u);
    uint base = tid * 8u;
    out[base + 0u] = uint(ushort(abs(s)));
    out[base + 1u] = uint(clz(us)) | (uint(ctz(us)) << 8u) | (uint(popcount(us)) << 16u);
    out[base + 2u] = uint(reverse_bits(us));
    out[base + 3u] = uint(uchar(abs(c)));
    out[base + 4u] = uint(clz(uc)) | (uint(ctz(uc)) << 8u) | (uint(popcount(uc)) << 16u);
    out[base + 5u] = uint(reverse_bits(uc));
    out[base + 6u] = uint(clz(s)) | (uint(ctz(s)) << 8u) | (uint(popcount(s)) << 16u);
    out[base + 7u] = uint(clz(c)) | (uint(ctz(c)) << 8u) | (uint(popcount(c)) << 16u);
}

// 1752: Scalar rotate/addsat/subsat/hadd/rhadd on short/ushort/char/uchar
kernel void cs_subword_satops_w47(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    short  sa = short(25000 - int(tid) * 3500),  sb = short(15000 - int(tid) * 1900);
    ushort ua = ushort(50000u - tid * 2500u),    ub = ushort(25000u + tid * 1300u);
    char   ca = char(90 - int(tid) * 14),        cb = char(60 - int(tid) * 9);
    uchar  va = uchar(200u - tid * 11u),         vb = uchar(100u + tid * 7u);
    uint base = tid * 8u;
    out[base + 0u] = uint(ushort(addsat(sa, sb))) | (uint(ushort(subsat(sa, sb))) << 16u);
    out[base + 1u] = uint(addsat(ua, ub))         | (uint(subsat(ua, ub)) << 16u);
    out[base + 2u] = uint(ushort(hadd(sa, sb)))   | (uint(ushort(rhadd(sa, sb))) << 16u);
    out[base + 3u] = uint(hadd(ua, ub))           | (uint(rhadd(ua, ub)) << 16u);
    out[base + 4u] = uint(ushort(rotate(ua, ushort((tid & 7u) + 1u)))) | (uint(ushort(rotate(sa, short((tid & 7u) + 1u)))) << 16u);
    out[base + 5u] = uint(uchar(addsat(ca, cb)))  | (uint(uchar(subsat(ca, cb))) << 8u) |
                     (uint(addsat(va, vb)) << 16u)| (uint(subsat(va, vb)) << 24u);
    out[base + 6u] = uint(uchar(hadd(ca, cb)))    | (uint(uchar(rhadd(ca, cb))) << 8u) |
                     (uint(hadd(va, vb)) << 16u)  | (uint(rhadd(va, vb)) << 24u);
    out[base + 7u] = uint(rotate(va, uchar((tid & 3u) + 1u))) | (uint(uchar(rotate(ca, char((tid & 3u) + 1u)))) << 8u);
}

// 1753: Scalar extract_bits/insert_bits on short/ushort/char/uchar
kernel void cs_subword_bitfield_w47(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    short  s  = short(0x5A3Cu ^ (tid * 0x1234u));
    ushort us = ushort(0xA5C3u ^ (tid * 0x0765u));
    char   c  = char(0x6Du ^ (tid * 0x19u));
    uchar  uc = uchar(0xB4u ^ (tid * 0x23u));
    uint off16 = (tid & 3u) + 2u, cnt16 = (tid & 3u) + 3u;
    uint off8  = (tid & 3u) + 1u, cnt8  = (tid & 1u) + 2u;
    uint base = tid * 4u;
    out[base + 0u] = uint(ushort(extract_bits(s, off16, cnt16))) | (uint(extract_bits(us, off16, cnt16)) << 16u);
    out[base + 1u] = uint(ushort(insert_bits(s, short(0x1F), off16, cnt16))) | (uint(insert_bits(us, ushort(0x2A), off16, cnt16)) << 16u);
    out[base + 2u] = uint(uchar(extract_bits(c, off8, cnt8))) | (uint(extract_bits(uc, off8, cnt8)) << 8u);
    out[base + 3u] = uint(uchar(insert_bits(c, char(0x5), off8, cnt8))) | (uint(insert_bits(uc, uchar(0x3), off8, cnt8)) << 8u);
}

// 1754: exp/exp2/exp10/log/log2/log10/pow/powr on half & half2
fragment float4 fs_half_explog_w47(FSIn in [[stage_in]]) {
    half  x = half(clamp(in.uv.x * 1.5f + 0.25f, 0.25f, 1.75f));
    half  y = half(clamp(in.uv.y * 1.5f + 0.25f, 0.25f, 1.75f));
    half2 v = half2(x, y);
    half  a = (exp(x * 0.5h) + exp2(y * 0.5h) + exp10(x * 0.2h)) * 0.15h;
    half2 b = log(v + 1.0h) * 0.3h + log2(v + 1.0h) * 0.2h + log10(v + 1.0h) * 0.4h;
    half  c = pow(x, y * 0.5h) * 0.3h + powr(y, x * 0.5h) * 0.3h;
    return float4(saturate(float(a)), saturate(float(b.x)), saturate(float(b.y)), saturate(float(c)));
}

// 1755: exp10/log10/sinpi/cospi/tanpi/asinpi/acospi/atanpi on float & float2
fragment float4 fs_pi_trig_w47(FSIn in [[stage_in]]) {
    float  x = in.uv.x * 0.8f - 0.4f;
    float  y = in.uv.y * 0.8f - 0.4f;
    float  r = 0.5f + 0.25f * sinpi(x) + 0.25f * cospi(y);
    float2 t = float2(tanpi(x * 0.5f), asin(x) + acos(y) - 1.5f);
    float  g = saturate(0.5f + 0.3f * t.x + 0.3f * atan2(y, x + 0.6f));
    float  b = saturate(0.25f * exp10(in.uv.x * 0.5f) + 0.4f * log10(in.uv.y * 8.0f + 1.0f));
    float  a = saturate(0.5f + 0.4f * t.y);
    return float4(saturate(r), g, b, a);
}

// 1756: transpose & determinant on 2x2, 3x3, 4x4
fragment float4 fs_mat_det_trans_w47(FSIn in [[stage_in]]) {
    float u = in.uv.x + 0.2f, v = in.uv.y + 0.2f;
    float2x2 m2 = float2x2(float2(u, 0.3f), float2(-0.2f, v));
    float3x3 m3 = float3x3(float3(u, 0.2f, 0.1f), float3(-0.1f, v, 0.3f), float3(0.2f, -0.2f, u + v));
    float4x4 m4 = float4x4(float4(u, 0.1f, 0.0f, 0.2f), float4(0.0f, v, 0.2f, 0.0f),
                           float4(0.1f, 0.0f, 1.0f, 0.1f), float4(0.0f, 0.1f, 0.0f, 1.2f));
    float d2 = determinant(transpose(m2));
    float d3 = determinant(transpose(m3));
    float d4 = determinant(transpose(m4));
    float2x2 t2 = transpose(m2);
    return float4(saturate(d2 * 0.5f + 0.2f), saturate(d3 * 0.3f + 0.2f),
                  saturate(d4 * 0.4f + 0.2f), saturate((t2[0][1] + t2[1][0]) + 0.5f));
}

// 1757: switch with negative int cases & char selector
fragment float4 fs_switch_neg_char_w47(FSIn in [[stage_in]]) {
    int  si = int(floor(in.uv.x * 8.0f)) - 4; // -4..3
    char sc = char(int(floor(in.uv.y * 6.0f)) - 3); // -3..2
    float r = 0.0f, g = 0.0f;
    switch (si) {
        case -4: r = 0.10f; break;
        case -3: r = 0.25f; break;
        case -2: r = 0.40f; break;
        case -1: r = 0.55f; break;
        case  0: r = 0.70f; break;
        case  1: r = 0.85f; break;
        default: r = 0.95f; break;
    }
    switch (sc) {
        case -3: g = 0.15f; break;
        case -2: g = 0.35f; break;
        case -1: g = 0.55f; break;
        case  0: g = 0.75f; break;
        default: g = 0.90f; break;
    }
    return float4(r, g, 0.4f, 1.0f);
}

// 1758: 8-branch if/else if with conditional discard_fragment() and early return
fragment float4 fs_8branch_discard_ret_w47(FSIn in [[stage_in]]) {
    int bx = int(floor(in.uv.x * 8.0f));
    int by = int(floor(in.uv.y * 4.0f));
    if (bx == 0) { return float4(0.9f, 0.1f, 0.1f, 1.0f); }
    else if (bx == 1) { if (by == 1) discard_fragment(); return float4(0.1f, 0.9f, 0.1f, 1.0f); }
    else if (bx == 2) { return float4(0.1f, 0.1f, 0.9f, 1.0f); }
    else if (bx == 3) { if (by == 2) discard_fragment(); return float4(0.9f, 0.9f, 0.1f, 1.0f); }
    else if (bx == 4) { return float4(0.9f, 0.1f, 0.9f, 1.0f); }
    else if (bx == 5) { if ((by & 1) == 0) discard_fragment(); return float4(0.1f, 0.9f, 0.9f, 1.0f); }
    else if (bx == 6) { return float4(0.6f, 0.4f, 0.2f, 1.0f); }
    else { return float4(0.8f, 0.8f, 0.8f, 1.0f); }
}

// 1759: [[flat]] vs [[center_no_perspective]] vs [[center_perspective]] on foreshortened quad (w=1..4)
struct InterpVInW47 { float4 pos; float2 uv; float tag; float pad; };
struct InterpVOutW47 {
    float4 pos [[position]];
    float  flat_v [[flat]];
    float2 nop_uv [[center_no_perspective]];
    float2 per_uv [[center_perspective]];
};
vertex InterpVOutW47 vs_interp_quals_w47(const device InterpVInW47 *v [[buffer(0)]], uint vid [[vertex_id]]) {
    InterpVOutW47 o;
    o.pos    = v[vid].pos;
    o.flat_v = v[vid].tag;
    o.nop_uv = v[vid].uv;
    o.per_uv = v[vid].uv;
    return o;
}
fragment float4 fs_interp_quals_w47(InterpVOutW47 in [[stage_in]]) {
    return float4(saturate(in.per_uv.x), saturate(in.nop_uv.x), saturate(in.flat_v), 1.0f);
}

// 1760: 4-MRT with Add/Subtract/ReverseSubtract/Min/Max per attachment
struct MRT4OutW47 {
    float4 c0 [[color(0)]];
    float4 c1 [[color(1)]];
    float4 c2 [[color(2)]];
    float4 c3 [[color(3)]];
};
fragment MRT4OutW47 fs_mrt4_blendops_w47(FSIn in [[stage_in]]) {
    MRT4OutW47 o;
    o.c0 = float4(in.uv.x * 0.6f, in.uv.y * 0.5f, 0.3f, 1.0f);
    o.c1 = float4(0.2f + in.uv.x * 0.4f, 0.6f - in.uv.y * 0.3f, 0.2f, 1.0f);
    o.c2 = float4(0.3f + in.uv.y * 0.5f, 0.2f + in.uv.x * 0.5f, 0.5f, 1.0f);
    o.c3 = float4(0.7f - in.uv.x * 0.4f, 0.7f - in.uv.y * 0.4f, 0.4f, 1.0f);
    return o;
}
fragment float4 fs_mrt4_blendops_comp_w47(FSIn in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
    texture2d<float> t2 [[texture(2)]], texture2d<float> t3 [[texture(3)]],
    sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f && in.uv.y < 0.5f) return t0.sample(s, in.uv * 2.0f);
    if (in.uv.x >= 0.5f && in.uv.y < 0.5f) return t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y * 2.0f));
    if (in.uv.x < 0.5f && in.uv.y >= 0.5f) return t2.sample(s, float2(in.uv.x * 2.0f, (in.uv.y - 0.5f) * 2.0f));
    return t3.sample(s, (in.uv - 0.5f) * 2.0f);
}

// 1761: R16Float/RG16Float/RGBA16Float render target (negative + HDR) & linear sample
fragment float4 fs_hdr_f16_rt_w47(FSIn in [[stage_in]]) {
    return float4(in.uv.x * 4.0f - 1.5f, in.uv.y * 3.0f - 1.0f, (in.uv.x + in.uv.y) * 1.5f - 0.5f, 1.0f);
}
fragment float4 fs_hdr_f16_comp_w47(FSIn in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]],
    texture2d<float> t2 [[texture(2)]], sampler s [[sampler(0)]]) {
    float  a = t0.sample(s, in.uv).r;
    float2 b = t1.sample(s, in.uv).rg;
    float4 c = t2.sample(s, in.uv);
    return float4(saturate((a + 1.5f) * 0.25f), saturate((b.y + 1.0f) * 0.33f),
                  saturate((c.z + 0.5f) * 0.33f), 1.0f);
}

// 1762: R8Unorm/RG8Unorm render target & sample
fragment float4 fs_r8_rg8_rt_w47(FSIn in [[stage_in]]) {
    return float4(in.uv.x * 0.9f + 0.05f, in.uv.y * 0.9f + 0.05f, 0.5f, 1.0f);
}
fragment float4 fs_r8_rg8_comp_w47(FSIn in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    float4 a = t0.sample(s, in.uv);
    float4 b = t1.sample(s, in.uv);
    return float4(a.r, b.g, b.r * 0.5f + a.g * 0.5f, 1.0f);
}

// 1763: BGR10A2Unorm upload + render target + sample
fragment float4 fs_bgr10a2_rt_w47(FSIn in [[stage_in]]) {
    return float4(in.uv.x * 0.85f + 0.1f, in.uv.y * 0.85f + 0.1f, 0.9f - in.uv.x * 0.7f, 0.66f);
}
fragment float4 fs_bgr10a2_comp_w47(FSIn in [[stage_in]],
    texture2d<float> tu [[texture(0)]], texture2d<float> tr [[texture(1)]], sampler s [[sampler(0)]]) {
    float4 a = tu.sample(s, in.uv);
    float4 b = tr.sample(s, in.uv);
    return (in.uv.x < 0.5f) ? float4(a.rgb, 1.0f) : float4(b.rgb * b.a, 1.0f);
}

// 1764: A8Unorm upload & sample
fragment float4 fs_a8unorm_w47(FSIn in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float4 v = t.sample(s, in.uv);
    return float4(v.a, v.r, v.g, 1.0f);
}

// 1765: texture2d_array gradient2d + level on 4-slice mipmapped array
fragment float4 fs_tex2darr_grad_w47(FSIn in [[stage_in]], texture2d_array<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    uint slice = uint(clamp(int(floor(in.uv.x * 4.0f)), 0, 3));
    float2 suv = float2(fract(in.uv.x * 4.0f), in.uv.y);
    float4 c = (in.uv.y < 0.5f)
        ? t.sample(s, suv, slice, gradient2d(float2(0.06f, 0.0f), float2(0.0f, 0.06f)))
        : t.sample(s, suv, slice, level(float(slice) * 0.5f));
    return float4(c.rgb, 1.0f);
}

// 1766: texturecube gradientcube on 4-mip cube
fragment float4 fs_texcube_grad_w47(FSIn in [[stage_in]], texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 p = in.uv * 2.0f - 1.0f;
    float3 d = normalize(float3(p.x * 0.65f, p.y * 0.65f, 0.9f));
    float sc = (in.uv.y < 0.5f) ? 0.02f : 0.25f;
    float4 c = t.sample(s, d, gradientcube(float3(sc, 0.0f, 0.0f), float3(0.0f, sc, 0.0f)));
    return float4(c.rgb, 1.0f);
}

// 1767: depth2d::gather_compare with offset
fragment float4 fs_depth_gather_cmp_off_w47(FSIn in [[stage_in]], depth2d<float> dt [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 q = (floor(in.uv * 6.0f) + 0.25f) / 6.0f;
    float4 g = dt.gather_compare(s, q, 0.5f, int2(1, 0));
    return float4(g.r, g.g, g.b, 1.0f);
}

// 1768: compute texture2d_array<int/uint, access::read_write> across 3 slices + fragment read
kernel void cs_tex2darr_rw_iu_w47(texture2d_array<uint, access::read_write> tu [[texture(0)]],
                                  texture2d_array<int,  access::read_write> ti [[texture(1)]],
                                  uint3 gid [[thread_position_in_grid]]) {
    uint u = tu.read(gid.xy, gid.z).r;
    int  s = ti.read(gid.xy, gid.z).r;
    tu.write(uint4(u + gid.z * 30u + gid.x * 5u, 0u, 0u, 0u), gid.xy, gid.z);
    ti.write(int4(s - int(gid.z) * 20 - int(gid.y) * 4, 0, 0, 0), gid.xy, gid.z);
}
fragment float4 fs_tex2darr_iu_read_w47(FSIn in [[stage_in]],
    texture2d_array<uint> tu [[texture(0)]], texture2d_array<int> ti [[texture(1)]]) {
    uint sl = uint(clamp(int(floor(in.uv.x * 3.0f)), 0, 2));
    uint2 p = uint2(uint(clamp(int(fract(in.uv.x * 3.0f) * 8.0f), 0, 7)),
                    uint(clamp(int(in.uv.y * 8.0f), 0, 7)));
    uint u = tu.read(p, sl).r;
    int  s = ti.read(p, sl).r;
    return float4(saturate(float(u) / 255.0f), saturate(float(s + 128) / 255.0f), float(sl) * 0.4f + 0.1f, 1.0f);
}

// 1769: texture1d::read & texture1d_array<uint>::read + get_width/get_array_size
fragment float4 fs_tex1d_and_arr_read_w47(FSIn in [[stage_in]],
    texture1d<float> t1 [[texture(0)]], texture1d_array<uint> t1a [[texture(1)]]) {
    uint w1 = t1.get_width();
    uint w2 = t1a.get_width();
    uint as = t1a.get_array_size();
    uint ix = min(uint(in.uv.x * float(w1)), w1 - 1u);
    uint sl = min(uint(in.uv.y * float(as)), as - 1u);
    float4 c1 = t1.read(ix);
    uint   c2 = t1a.read(min(ix, w2 - 1u), sl).r;
    return float4(c1.r, float(c2) / 255.0f, float(as) * 0.2f, 1.0f);
}

// 1770: MTLSamplerAddressModeMirrorClampToEdge
fragment float4 fs_mirror_clamp_w47(FSIn in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    float2 uv = in.uv * 4.0f - 1.5f; // [-1.5, 2.5]
    return float4(t.sample(s, uv).rgb, 1.0f);
}

// 1771: float clip [[clip_distance]] [4] octagon clip
struct Clip4OutW47 {
    float4 pos [[position]];
    float2 uv;
    float  clip [[clip_distance]] [4];
};
struct Clip4InW47 {
    float4 pos [[position]];
    float2 uv;
};
vertex Clip4OutW47 vs_clip4_oct_w47(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-1.0f, -1.0f), float2(3.0f, -1.0f), float2(-1.0f, 3.0f) };
    Clip4OutW47 o;
    o.pos = float4(p[vid], 0.0f, 1.0f);
    o.uv  = p[vid] * 0.5f + 0.5f;
    float2 q = p[vid];
    o.clip[0] = 0.753f - (q.x + q.y);
    o.clip[1] = 0.753f - (q.x - q.y);
    o.clip[2] = 0.753f - (-q.x + q.y);
    o.clip[3] = 0.753f - (-q.x - q.y);
    return o;
}
fragment float4 fs_clip4_oct_w47(Clip4InW47 in [[stage_in]]) {
    return float4(in.uv.x, in.uv.y, 0.6f, 1.0f);
}

// 1772: UChar3/Char3/Short3/UShort3 integer vertex attributes
struct Int3VInW47 {
    float2  pos [[attribute(0)]];
    uchar3  u8  [[attribute(1)]];
    char3   s8  [[attribute(2)]];
    short3  s16 [[attribute(3)]];
    ushort3 u16 [[attribute(4)]];
};
struct Int3VOutW47 { float4 pos [[position]]; float4 col; };
vertex Int3VOutW47 vs_int3_vattr_w47(Int3VInW47 in [[stage_in]]) {
    Int3VOutW47 o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.col = float4(float(in.u8.x + in.u8.z) / 510.0f,
                   float(int(in.s8.y) + 128) / 255.0f,
                   float(int(in.s16.x) + 1000) / 2000.0f,
                   float(in.u16.z) / 60000.0f);
    return o;
}
fragment float4 fs_int3_vattr_w47(Int3VOutW47 in [[stage_in]]) { return float4(saturate(in.col.rgb), 1.0f); }

// 1773: UChar3Normalized/Char3Normalized/UShort3Normalized/Short3Normalized vertex attributes
struct Norm3VInW47 {
    float2 pos [[attribute(0)]];
    float3 u8n  [[attribute(1)]];
    float3 s8n  [[attribute(2)]];
    float3 u16n [[attribute(3)]];
    float3 s16n [[attribute(4)]];
};
vertex Int3VOutW47 vs_norm3_vattr_w47(Norm3VInW47 in [[stage_in]]) {
    Int3VOutW47 o;
    o.pos = float4(in.pos, 0.0f, 1.0f);
    o.col = float4(saturate(in.u8n.x * 0.5f + in.u16n.z * 0.5f),
                   saturate(in.s8n.y * 0.5f + 0.5f),
                   saturate(in.s16n.x * 0.5f + 0.5f), 1.0f);
    return o;
}

// 1774: drawIndexedPrimitives indirect with offset=16, baseVertex=2, baseInstance=1, instanceCount=3
struct IndVInW47 { float2 pos; float2 col; };
vertex Int3VOutW47 vs_ind_off_w47(const device IndVInW47 *v [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]]) {
    Int3VOutW47 o;
    float2 p = v[vid].pos + float2(float(iid - 1u) * 0.55f - 0.55f, 0.0f);
    o.pos = float4(p, 0.0f, 1.0f);
    o.col = float4(v[vid].col.x, v[vid].col.y, float(iid) * 0.25f, 1.0f);
    return o;
}

// 1775: setTriangleFillMode:MTLTriangleFillModeLines scissored wireframe
vertex float4 vs_wire_tri_w47(uint vid [[vertex_id]]) {
    float2 p[3] = { float2(-0.9f, -0.9f), float2(0.9f, -0.9f), float2(0.0f, 0.9f) };
    return float4(p[vid], 0.0f, 1.0f);
}
fragment float4 fs_wire_tri_w47() { return float4(0.95f, 0.75f, 0.2f, 1.0f); }

// 1776 & 1777: Constant depth/color quad for 8-strip depth/stencil compare tests
struct StripU47 { float x0, x1, z; float r, g, b, pad; };
vertex float4 vs_strip_w47(constant StripU47 &u [[buffer(0)]], uint vid [[vertex_id]]) {
    float2 q[6] = { {0,0},{1,0},{0,1},{1,0},{1,1},{0,1} };
    float x = mix(u.x0, u.x1, q[vid].x);
    float y = mix(-1.0f, 1.0f, q[vid].y);
    return float4(x, y, u.z, 1.0f);
}
fragment float4 fs_strip_w47(constant StripU47 &u [[buffer(0)]]) { return float4(u.r, u.g, u.b, 1.0f); }

// 1778: Sample mip/face of cube texture
fragment float4 fs_cube_mips_w47(FSIn in [[stage_in]], texturecube<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    int f = clamp(int(floor(in.uv.x * 6.0f)), 0, 5);
    float2 p = float2(fract(in.uv.x * 6.0f), in.uv.y) * 2.0f - 1.0f;
    float3 d;
    if      (f == 0) d = float3( 1.0f, -p.y, -p.x);
    else if (f == 1) d = float3(-1.0f, -p.y,  p.x);
    else if (f == 2) d = float3( p.x,  1.0f,  p.y);
    else if (f == 3) d = float3( p.x, -1.0f, -p.y);
    else if (f == 4) d = float3( p.x, -p.y,  1.0f);
    else             d = float3(-p.x, -p.y, -1.0f);
    float mip = (in.uv.y < 0.5f) ? 0.0f : 1.0f;
    return float4(t.sample(s, d, level(mip)).rgb, 1.0f);
}

// 1780: threadgroup uchar[32] & char[32] arrays with threadgroup_barrier
kernel void cs_tg_u8_s8_w47(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    threadgroup uchar tu[32];
    threadgroup char  ts[32];
    tu[lid] = uchar(lid * 7u + 13u);
    ts[lid] = char(int(lid) * 5 - 80);
    threadgroup_barrier(mem_flags::mem_threadgroup);
    uchar u = tu[31u - lid];
    char  s = ts[(lid + 11u) & 31u];
    out[lid] = uint(u) | (uint(uchar(s)) << 8u) | (uint(tu[(lid + 3u) & 31u]) << 16u);
}

// 1781: multi-barrier atomic_store/atomic_load/atomic_exchange on atomic_uint & atomic_int
kernel void cs_atomic_lsx_w47(device atomic_uint *au [[buffer(0)]], device atomic_int *ai [[buffer(1)]],
                              device uint *out [[buffer(2)]], uint lid [[thread_position_in_threadgroup]]) {
    atomic_store_explicit(&au[lid], lid * 10u + 7u, memory_order_relaxed);
    atomic_store_explicit(&ai[lid], int(lid) * 3 - 50, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device);
    uint prev_u = atomic_exchange_explicit(&au[(lid + 1u) & 15u], lid + 100u, memory_order_relaxed);
    int  prev_i = atomic_exchange_explicit(&ai[(lid + 1u) & 15u], -int(lid) - 1, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_device);
    uint cur_u = atomic_load_explicit(&au[lid], memory_order_relaxed);
    int  cur_i = atomic_load_explicit(&ai[lid], memory_order_relaxed);
    out[lid * 4u + 0u] = prev_u;
    out[lid * 4u + 1u] = uint(prev_i + 1000);
    out[lid * 4u + 2u] = cur_u;
    out[lid * 4u + 3u] = uint(cur_i + 1000);
}

// 1782: simd_min/simd_max/simd_and/simd_or/simd_xor on int & uint (period-4 values for subgroup-width independence)
kernel void cs_simd_bit_minmax_w47(device uint *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    uint lane4 = lid & 3u;
    int  sv = int(lane4) * 7 - 10;       // -10, -3, 4, 11
    uint uv = (lane4 + 1u) * 0x15u;      // 0x15, 0x2A, 0x3F, 0x54
    uint base = lid * 6u;
    out[base + 0u] = uint(simd_min(sv) + 1000);
    out[base + 1u] = uint(simd_max(sv) + 1000);
    out[base + 2u] = simd_min(uv);
    out[base + 3u] = simd_max(uv);
    out[base + 4u] = simd_and(uv | 0xF0u) | (simd_or(uv) << 8u);
    uint xv = (lane4 == 0u) ? 0x5Au : ((lane4 == 1u) ? 0x3Cu : ((lane4 == 2u) ? 0x66u : 0u));
    out[base + 5u] = simd_xor(xv);
}

// 1783: quad_prefix_inclusive/exclusive_sum & quad_prefix_inclusive/exclusive_product
kernel void cs_quad_prefix_w47(device float *out [[buffer(0)]], uint lid [[thread_position_in_threadgroup]]) {
    float v = float((lid & 3u) + 1u) * 0.5f + 1.0f; // 1.5, 2.0, 2.5, 3.0
    uint base = lid * 4u;
    out[base + 0u] = quad_prefix_inclusive_sum(v);
    out[base + 1u] = quad_prefix_exclusive_sum(v) + 1.0f;
    out[base + 2u] = quad_prefix_inclusive_product(v);
    out[base + 3u] = quad_prefix_exclusive_product(v);
}

// 1784: 2D threadgroup float tileA[8][8], tileB[8][8] tiled 8x8 matmul
kernel void cs_tiled_matmul_w47(const device float *A [[buffer(0)]], const device float *B [[buffer(1)]],
                                device float *C [[buffer(2)]], uint2 lid [[thread_position_in_threadgroup]]) {
    threadgroup float tileA[8][8];
    threadgroup float tileB[8][8];
    tileA[lid.y][lid.x] = A[lid.y * 8u + lid.x];
    tileB[lid.y][lid.x] = B[lid.y * 8u + lid.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    float acc = 0.0f;
    for (uint k = 0; k < 8u; ++k) acc += tileA[lid.y][k] * tileB[k][lid.x];
    C[lid.y * 8u + lid.x] = acc;
}

// 1785: compute write() into RG11B10Float & RGB10A2Unorm + fragment sample
kernel void cs_write_packed_fmt_w47(texture2d<float, access::write> t0 [[texture(0)]],
                                    texture2d<float, access::write> t1 [[texture(1)]],
                                    uint2 gid [[thread_position_in_grid]]) {
    float2 uv = (float2(gid) + 0.5f) / 16.0f;
    t0.write(float4(uv.x * 2.0f, uv.y * 1.5f, (1.0f - uv.x) * 1.2f, 1.0f), gid);
    t1.write(float4(uv.y, 1.0f - uv.x, 0.5f, 0.66f), gid);
}
fragment float4 fs_read_packed_fmt_w47(FSIn in [[stage_in]],
    texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]], sampler s [[sampler(0)]]) {
    if (in.uv.x < 0.5f) {
        float4 a = t0.sample(s, float2(in.uv.x * 2.0f, in.uv.y));
        return float4(saturate(a.rgb * 0.5f), 1.0f);
    }
    float4 b = t1.sample(s, float2((in.uv.x - 0.5f) * 2.0f, in.uv.y));
    return float4(b.rgb * b.a, 1.0f);
}

// 1786: compute read_write RGBA16Float in-place + fragment sample
kernel void cs_rw_rgba16f_w47(texture2d<float, access::read_write> t [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {
    float4 v = t.read(gid);
    t.write(float4(v.r * 1.5f + 0.1f, v.g * 0.5f + 0.25f, v.b + float(gid.x) * 0.02f, 1.0f), gid);
}
fragment float4 fs_sample_rgba16f_w47(FSIn in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {
    return float4(saturate(t.sample(s, in.uv).rgb), 1.0f);
}

// 1787: MTLEvent 2-CB sync (CB1 fills buffer, CB2 doubles and adds)
kernel void cs_ev_step1_w47(device uint *buf [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    buf[tid] = tid * 13u + 5u;
}
kernel void cs_ev_step2_w47(device uint *buf [[buffer(0)]], uint tid [[thread_position_in_grid]]) {
    buf[tid] = buf[tid] * 3u + 1u;
}

// 1788: E2E Depth16Unorm shadow map -> lit scene with sample_compare shadows + specular
struct ShVertW47 { float3 pos; float3 nrm; };
struct ShOutW47  { float4 pos [[position]]; float3 nrm; float3 wpos; float4 lpos; };
struct ShUniW47  { float4x4 mvp; float4x4 lvp; float4 ldir; };
vertex float4 vs_shadow_depth_w47(const device ShVertW47 *v [[buffer(0)]], constant ShUniW47 &u [[buffer(1)]], uint vid [[vertex_id]]) {
    return u.lvp * float4(v[vid].pos, 1.0f);
}
vertex ShOutW47 vs_shadow_lit_w47(const device ShVertW47 *v [[buffer(0)]], constant ShUniW47 &u [[buffer(1)]], uint vid [[vertex_id]]) {
    ShOutW47 o;
    o.pos  = u.mvp * float4(v[vid].pos, 1.0f);
    o.nrm  = v[vid].nrm;
    o.wpos = v[vid].pos;
    o.lpos = u.lvp * float4(v[vid].pos, 1.0f);
    return o;
}
fragment float4 fs_shadow_lit_w47(ShOutW47 in [[stage_in]], constant ShUniW47 &u [[buffer(1)]],
                                  depth2d<float> smap [[texture(0)]], sampler scmp [[sampler(0)]]) {
    float3 N = normalize(in.nrm);
    float3 L = normalize(u.ldir.xyz);
    float3 V = normalize(float3(0.0f, 1.5f, 2.5f) - in.wpos);
    float3 H = normalize(L + V);
    float3 lp = in.lpos.xyz / in.lpos.w;
    float2 suv = float2(lp.x * 0.5f + 0.5f, 0.5f - lp.y * 0.5f);
    float vis = smap.sample_compare(scmp, suv, lp.z - 0.01f);
    float ndl = max(dot(N, L), 0.0f);
    float sp  = pow(max(dot(N, H), 0.0f), 16.0f) * 0.5f;
    float3 col = float3(0.15f, 0.18f, 0.22f) + vis * (float3(0.75f, 0.65f, 0.55f) * ndl + float3(sp));
    return float4(saturate(col), 1.0f);
}
