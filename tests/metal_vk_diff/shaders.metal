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
