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
