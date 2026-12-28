#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64u
#define H 64u

static void write_raw(const char *dir, const char *name, const void *data, size_t bytes, const char *fmt) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.bin", dir, name);
    FILE *f = fopen(path, "wb");
    if (!f) { fprintf(stderr, "open failed: %s\n", path); exit(2); }
    fwrite(data, 1, bytes, f);
    fclose(f);
    snprintf(path, sizeof(path), "%s/manifest.txt", dir);
    FILE *mf = fopen(path, "a");
    fprintf(mf, "%s %s %zu\n", name, fmt, bytes);
    fclose(mf);
}

static id<MTLTexture> make_tex2d(id<MTLDevice> dev, MTLPixelFormat fmt, uint32_t w, uint32_t h,
                                 MTLTextureUsage usage, uint32_t mips, uint32_t samples) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                 width:w height:h mipmapped:(mips > 1)];
    d.mipmapLevelCount = mips;
    d.usage = usage;
    d.storageMode = (samples > 1) ? MTLStorageModePrivate : MTLStorageModeShared;
    if (samples > 1) {
        d.textureType = MTLTextureType2DMultisample;
        d.sampleCount = samples;
    }
    return [dev newTextureWithDescriptor:d];
}

static void dump_tex_rgba8(id<MTLTexture> tex, const char *dir, const char *name, uint32_t bpp) {
    size_t sz = (size_t)W * H * bpp;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:W * bpp fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
    write_raw(dir, name, buf, sz, bpp == 4 ? "u8x4" : (bpp == 8 ? "f16x4" : "u8"));
    free(buf);
}

static id<MTLRenderPipelineState> make_pso(id<MTLDevice> dev, id<MTLLibrary> lib,
                                           NSString *vsName, NSString *fsName,
                                           MTLPixelFormat fmt, MTLVertexDescriptor *vd,
                                           void (^cfg)(MTLRenderPipelineDescriptor *)) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:vsName];
    d.fragmentFunction = fsName ? [lib newFunctionWithName:fsName] : nil;
    d.colorAttachments[0].pixelFormat = fmt;
    if (vd) d.vertexDescriptor = vd;
    if (cfg) cfg(d);
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!pso) {
        fprintf(stderr, "PSO failed (%s/%s): %s\n", vsName.UTF8String, fsName ? fsName.UTF8String : "nil",
                err ? err.localizedDescription.UTF8String : "unknown");
    }
    return pso;
}

static id<MTLRenderPipelineState> make_pso_w4(id<MTLDevice> dev, id<MTLLibrary> lib,
                                              NSString *vsName, NSString *fsName,
                                              MTLPixelFormat fmt, MTLPixelFormat depthFmt,
                                              uint32_t samples, MTLVertexDescriptor *vd) {
    return make_pso(dev, lib, vsName, fsName, fmt, vd, ^(MTLRenderPipelineDescriptor *d) {
        if (depthFmt != MTLPixelFormatInvalid) {
            d.depthAttachmentPixelFormat = depthFmt;
            if (depthFmt == MTLPixelFormatDepth32Float_Stencil8) {
                d.stencilAttachmentPixelFormat = depthFmt;
            }
        }
        if (samples > 1) d.rasterSampleCount = samples;
    });
}

static MTLRenderPassDescriptor *make_rpd_clear(id<MTLTexture> rt, double r, double g, double b, double a) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, a);
    return rpd;
}

static void dump_tex2d_rgba8(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    (void)w; (void)h;
    dump_tex_rgba8(tex, dir, name, 4);
}

static void fill_pattern_rgba8(uint8_t *p, uint32_t w, uint32_t h, uint32_t seed) {
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t *q = p + (y * w + x) * 4u;
            q[0] = (uint8_t)((x * 255u) / (w > 1 ? w - 1 : 1));
            q[1] = (uint8_t)((y * 255u) / (h > 1 ? h - 1 : 1));
            q[2] = (uint8_t)(((x ^ y) * 17u + seed * 53u) & 255u);
            q[3] = 255u;
        }
    }
}

#include "wave5.m"
#include "wave6.m"
#include "wave7.m"
#include "wave8.m"
#include "wave9.m"
#include "wave10.m"
#include "wave11.m"
#include "wave12.m"
#include "wave13.m"
#include "wave14.m"
#include "wave15.m"
#include "wave16.m"
#include "wave17.m"
#include "wave18.m"
#include "wave19.m"
#include "wave20.m"
#include "wave21.m"
#include "wave22.m"
#include "wave23.m"
#include "wave24.m"
#include "wave25.m"
#include "wave26.m"
#include "wave27.m"
#include "wave28.m"
#include "wave29.m"
#include "wave30.m"
#include "wave31.m"
#include "wave32.m"
#include "wave33.m"
#include "wave34.m"
#include "wave35.m"
#include "wave36.m"
#include "wave37.m"
#include "wave38.m"
#include "wave39.m"
#include "wave40.m"
#include "wave41.m"
#include "wave42.m"

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s <shaders.metallib> <out_dir>\n", argv[0]);
            return 2;
        }
        const char *lib_path = argv[1];
        const char *out_dir = argv[2];
        const char *w_filter = (argc >= 4) ? argv[3] : NULL;
        int only_wave5 = (w_filter && strcmp(w_filter, "--wave5") == 0);
        int only_wave6 = (w_filter && strcmp(w_filter, "--wave6") == 0);
        int only_wave7 = (w_filter && strcmp(w_filter, "--wave7") == 0);
        int only_wave8 = (w_filter && strcmp(w_filter, "--wave8") == 0);
        int only_wave9 = (w_filter && strcmp(w_filter, "--wave9") == 0);
        int only_wave10 = (w_filter && strcmp(w_filter, "--wave10") == 0);
        int only_wave11 = (w_filter && strcmp(w_filter, "--wave11") == 0);
        int only_wave12 = (w_filter && strcmp(w_filter, "--wave12") == 0);
        int only_wave13 = (w_filter && strcmp(w_filter, "--wave13") == 0);
        int only_wave14 = (w_filter && strcmp(w_filter, "--wave14") == 0);
        int only_wave15 = (w_filter && strcmp(w_filter, "--wave15") == 0);
        int only_wave16 = (w_filter && strcmp(w_filter, "--wave16") == 0);
        int only_wave17 = (w_filter && strcmp(w_filter, "--wave17") == 0);
        int only_wave18 = (w_filter && strcmp(w_filter, "--wave18") == 0);
        int only_wave19 = (w_filter && strcmp(w_filter, "--wave19") == 0);
        int only_wave20 = (w_filter && strcmp(w_filter, "--wave20") == 0);
        int only_wave21 = (w_filter && strcmp(w_filter, "--wave21") == 0);
        int only_wave22 = (w_filter && strcmp(w_filter, "--wave22") == 0);
        int only_wave23 = (w_filter && strcmp(w_filter, "--wave23") == 0);
        int only_wave24 = (w_filter && strcmp(w_filter, "--wave24") == 0);
        int only_wave25 = (w_filter && strcmp(w_filter, "--wave25") == 0);
        int only_wave26 = (w_filter && strcmp(w_filter, "--wave26") == 0);
        int only_wave27 = (w_filter && strcmp(w_filter, "--wave27") == 0);
        int only_wave28 = (w_filter && strcmp(w_filter, "--wave28") == 0);
        int only_wave29 = (w_filter && strcmp(w_filter, "--wave29") == 0);
        int only_wave30 = (w_filter && strcmp(w_filter, "--wave30") == 0);
        int only_wave31 = (w_filter && strcmp(w_filter, "--wave31") == 0);
        int only_wave32 = (w_filter && strcmp(w_filter, "--wave32") == 0);
        int only_wave33 = (w_filter && strcmp(w_filter, "--wave33") == 0);
        int only_wave34 = (w_filter && strcmp(w_filter, "--wave34") == 0);
        int only_wave35 = (w_filter && strcmp(w_filter, "--wave35") == 0);
        int only_wave36 = (w_filter && strcmp(w_filter, "--wave36") == 0);
        int only_wave37 = (w_filter && strcmp(w_filter, "--wave37") == 0);
        int only_wave38 = (w_filter && strcmp(w_filter, "--wave38") == 0);
        int only_wave39 = (w_filter && strcmp(w_filter, "--wave39") == 0);
        int only_wave40 = (w_filter && strcmp(w_filter, "--wave40") == 0);
        int only_wave41 = (w_filter && strcmp(w_filter, "--wave41") == 0);
        int only_wave42 = (w_filter && strcmp(w_filter, "--wave42") == 0);
        int only_filtered = (w_filter != NULL);
        if (only_wave5 || only_wave6 || only_wave7 || only_wave8 || only_wave9 || only_wave10 || only_wave11 || only_wave12 || only_wave13 || only_wave14 || only_wave15 || only_wave16 || only_wave17 || only_wave18 || only_wave19 || only_wave20 || only_wave21 || only_wave22 || only_wave23 || only_wave24 || only_wave25 || only_wave26 || only_wave27 || only_wave28 || only_wave29 || only_wave30 || only_wave31 || only_wave32 || only_wave33 || only_wave34 || only_wave35 || only_wave36 || only_wave37 || only_wave38 || only_wave39 || only_wave40 || only_wave41 || only_wave42) w_filter = NULL;
        [[NSFileManager defaultManager] createDirectoryAtPath:[NSString stringWithUTF8String:out_dir]
                                  withIntermediateDirectories:YES attributes:nil error:nil];
        char mpath[512];
        snprintf(mpath, sizeof(mpath), "%s/manifest.txt", out_dir);
        remove(mpath);

        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No Metal device\n"); return 1; }
        fprintf(stderr, "[metal_vk_diff] device=%s (%s)\n", dev.name.UTF8String, NSStringFromClass([dev class]).UTF8String);

        NSError *err = nil;
        NSData *libData = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:lib_path]];
        if (!libData) { fprintf(stderr, "Failed to read %s\n", lib_path); return 1; }
        dispatch_data_t dd = dispatch_data_create(libData.bytes, libData.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        id<MTLLibrary> lib = [dev newLibraryWithData:dd error:&err];
        if (!lib) { fprintf(stderr, "newLibraryWithData failed: %s\n", err.localizedDescription.UTF8String); return 1; }
        id<MTLCommandQueue> queue = [dev newCommandQueue];

        if (!only_filtered) {

        // ---- 01: Clear color (BGRA8Unorm & RGBA8Unorm swizzle check) ----
        {
            id<MTLTexture> t_bgra = make_tex2d(dev, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> t_rgba = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t_bgra;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.8, 0.4, 0.2, 1.0);
            [[cb renderCommandEncoderWithDescriptor:rp1] endEncoding];

            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = t_rgba;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.8, 0.4, 0.2, 1.0);
            [[cb renderCommandEncoderWithDescriptor:rp2] endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(t_bgra, out_dir, "01a_clear_bgra8", 4);
            dump_tex_rgba8(t_rgba, out_dir, "01b_clear_rgba8", 4);
        }

        // ---- 02: Vertex stage_in (mixed types + non-zero sub-256B buffer offset!) ----
        {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
            vd.attributes[2].format = MTLVertexFormatUChar4; vd.attributes[2].offset = 24; vd.attributes[2].bufferIndex = 0;
            vd.attributes[3].format = MTLVertexFormatHalf2;  vd.attributes[3].offset = 28; vd.attributes[3].bufferIndex = 0;
            vd.layouts[0].stride = 32;
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_stage_in", @"fs_color_uv", MTLPixelFormatRGBA8Unorm, vd, nil);
            if (pso) {
                // Place vertex data at offset 48 (non-256B aligned!) to test sub_words PushConst + stage-in VB offset
                uint8_t raw[48 + 3 * 32];
                memset(raw, 0xCC, sizeof(raw));
                struct __attribute__((packed)) V { float x, y, r, g, b, a; uint8_t u0, u1, u2, u3; uint16_t h0, h1; };
                struct V vs[3] = {
                    {-0.9f, -0.9f, 1.0f, 0.1f, 0.0f, 1.0f, 0, 0, 40,  255, 0x3800, 0x0000}, // half 0.5, 0.0
                    { 0.9f, -0.9f, 0.1f, 1.0f, 0.0f, 1.0f, 0, 0, 200, 255, 0x3C00, 0x0000}, // half 1.0, 0.0
                    { 0.0f,  0.9f, 0.2f, 0.2f, 0.0f, 1.0f, 0, 0, 255, 255, 0x3400, 0x3C00}, // half 0.25, 1.0
                };
                memcpy(raw + 48, vs, sizeof(vs));
                id<MTLBuffer> vb = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:vb offset:48 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "02_vertex_stage_in", 4);
            }
        }

        // ---- 03: Indexed + instanced draw (uint16 & uint32, non-zero indexBufferOffset) ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_indexed_inst", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                float verts[4 * 4] = {
                    -0.3f, -0.3f, 0, 0,
                     0.3f, -0.3f, 0, 0,
                     0.3f,  0.3f, 0, 0,
                    -0.3f,  0.3f, 0, 0,
                };
                struct { float ox, oy, sx, sy, r, g, b, a; } insts[4] = {
                    {-0.45f, -0.45f, 1.0f, 1.0f, 0.9f, 0.2f, 0.2f, 1.0f},
                    { 0.45f, -0.45f, 0.8f, 1.2f, 0.2f, 0.9f, 0.2f, 1.0f},
                    {-0.45f,  0.45f, 1.2f, 0.8f, 0.2f, 0.3f, 0.9f, 1.0f},
                    { 0.45f,  0.45f, 1.0f, 1.0f, 0.9f, 0.8f, 0.1f, 1.0f},
                };
                uint16_t idx16[10] = {9, 9, 9, 9, 0, 1, 2, 0, 2, 3}; // offset 8 bytes -> 6 indices
                id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
                id<MTLBuffer> ib_inst = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
                id<MTLBuffer> idxbuf = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc setVertexBuffer:ib_inst offset:0 atIndex:1];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                               indexBuffer:idxbuf indexBufferOffset:8 instanceCount:4];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "03_indexed_instanced", 4);
            }
        }

        // ---- 04: Viewport + Scissor + Winding + Backface Culling ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                // Two triangles: tri0 is CCW in NDC (red), tri1 is CW in NDC (green)
                float vdata[6 * 4 * 2] = {
                    // tri0 CCW
                    -0.9f, -0.9f, 0, 1,  1.0f, 0.1f, 0.1f, 1.0f,
                     0.9f, -0.9f, 0, 1,  1.0f, 0.1f, 0.1f, 1.0f,
                    -0.9f,  0.9f, 0, 1,  1.0f, 0.1f, 0.1f, 1.0f,
                    // tri1 CW
                     0.9f,  0.9f, 0, 1,  0.1f, 1.0f, 0.2f, 1.0f,
                     0.9f, -0.9f, 0, 1,  0.1f, 1.0f, 0.2f, 1.0f,
                    -0.9f,  0.9f, 0, 1,  0.1f, 1.0f, 0.2f, 1.0f,
                };
                id<MTLBuffer> vb = [dev newBufferWithBytes:vdata length:sizeof(vdata) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.2, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:vb offset:0 atIndex:0];
                // Sub-viewport (8, 8, 48, 48) + scissor (12, 12, 40, 40) + front=CCW + cull=Back -> only red visible!
                [enc setViewport:(MTLViewport){8.0, 8.0, 48.0, 48.0, 0.0, 1.0}];
                [enc setScissorRect:(MTLScissorRect){12, 12, 40, 40}];
                [enc setFrontFacingWinding:MTLWindingCounterClockwise];
                [enc setCullMode:MTLCullModeBack];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "04_vp_scissor_cull", 4);
            }
        }

        // ---- 05: Blend modes (straight alpha + additive + blendColor + writeMask) ----
        {
            id<MTLRenderPipelineState> pso_alpha = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) {
                    d.colorAttachments[0].blendingEnabled = YES;
                    d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                    d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                    d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                    d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                });
            id<MTLRenderPipelineState> pso_mask = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) {
                    d.colorAttachments[0].blendingEnabled = YES;
                    d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
                    d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
                    d.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
                });
            if (pso_alpha && pso_mask) {
                float q1[6 * 8] = {
                    -0.8f,-0.8f,0,1, 1,0,0,0.5f,  0.4f,-0.8f,0,1, 1,0,0,0.5f,  0.4f,0.4f,0,1, 1,0,0,0.5f,
                    -0.8f,-0.8f,0,1, 1,0,0,0.5f,  0.4f, 0.4f,0,1, 1,0,0,0.5f, -0.8f,0.4f,0,1, 1,0,0,0.5f,
                };
                float q2[6 * 8] = {
                    -0.4f,-0.4f,0,1, 0,1,1,1.0f,  0.8f,-0.4f,0,1, 0,1,1,1.0f,  0.8f,0.8f,0,1, 0,1,1,1.0f,
                    -0.4f,-0.4f,0,1, 0,1,1,1.0f,  0.8f, 0.8f,0,1, 0,1,1,1.0f, -0.4f,0.8f,0,1, 0,1,1,1.0f,
                };
                id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.4, 0.2, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso_alpha];
                [enc setVertexBuffer:b1 offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setRenderPipelineState:pso_mask];
                [enc setBlendColorRed:0.5f green:0.5f blue:0.5f alpha:1.0f];
                [enc setVertexBuffer:b2 offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "05_blend_mask", 4);
            }
        }

        // ---- 06: Depth32Float_Stencil8 (depth test + stencil mask) ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) {
                    d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                    d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                });
            MTLDepthStencilDescriptor *ds1 = [MTLDepthStencilDescriptor new];
            ds1.depthCompareFunction = MTLCompareFunctionLess; ds1.depthWriteEnabled = YES;
            ds1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            ds1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
            ds1.backFaceStencil = ds1.frontFaceStencil;
            id<MTLDepthStencilState> dss_write = [dev newDepthStencilStateWithDescriptor:ds1];

            MTLDepthStencilDescriptor *ds2 = [MTLDepthStencilDescriptor new];
            ds2.depthCompareFunction = MTLCompareFunctionLess; ds2.depthWriteEnabled = YES;
            ds2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
            ds2.backFaceStencil = ds2.frontFaceStencil;
            id<MTLDepthStencilState> dss_test = [dev newDepthStencilStateWithDescriptor:ds2];

            if (pso && dss_write && dss_test) {
                // Near-ish red quad at z=0.5 writes stencil=1; then green quad with z sloping 0.2..0.8 tests stencil==1 & z<0.5
                float q1[6 * 8] = {
                    -0.7f,-0.7f,0.5f,1, 0.9f,0.1f,0.1f,1,  0.7f,-0.7f,0.5f,1, 0.9f,0.1f,0.1f,1,  0.7f,0.7f,0.5f,1, 0.9f,0.1f,0.1f,1,
                    -0.7f,-0.7f,0.5f,1, 0.9f,0.1f,0.1f,1,  0.7f, 0.7f,0.5f,1, 0.9f,0.1f,0.1f,1, -0.7f,0.7f,0.5f,1, 0.9f,0.1f,0.1f,1,
                };
                float q2[6 * 8] = {
                    -0.9f,-0.9f,0.2f,1, 0.1f,0.9f,0.2f,1,  0.9f,-0.9f,0.8f,1, 0.1f,0.9f,0.2f,1,  0.9f,0.9f,0.8f,1, 0.1f,0.9f,0.2f,1,
                    -0.9f,-0.9f,0.2f,1, 0.1f,0.9f,0.2f,1,  0.9f, 0.9f,0.8f,1, 0.1f,0.9f,0.2f,1, -0.9f,0.9f,0.2f,1, 0.1f,0.9f,0.2f,1,
                };
                id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                               width:W height:H mipmapped:NO];
                dsd.usage = MTLTextureUsageRenderTarget; dsd.storageMode = MTLStorageModePrivate;
                id<MTLTexture> dstex = [dev newTextureWithDescriptor:dsd];

                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.25, 1.0);
                rp.depthAttachment.texture = dstex; rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
                rp.stencilAttachment.texture = dstex; rp.stencilAttachment.loadAction = MTLLoadActionClear;
                rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setDepthStencilState:dss_write]; [enc setStencilReferenceValue:1];
                [enc setVertexBuffer:b1 offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setDepthStencilState:dss_test]; [enc setStencilReferenceValue:1];
                [enc setVertexBuffer:b2 offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "06_depth_stencil", 4);
            }
        }

        // ---- 07: MRT (2 color attachments) + LoadActionLoad across 2 passes ----
        {
            id<MTLRenderPipelineState> pso_mrt = make_pso(dev, lib, @"vs_fullscreen", @"fs_mrt", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) { d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm; });
            id<MTLRenderPipelineState> pso_ov = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso_mrt && pso_ov) {
                id<MTLTexture> rt0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                float tri[3 * 8] = { -0.4f,-0.4f,0,1, 1,1,0,1,  0.4f,-0.4f,0,1, 1,1,0,1,  0.0f,0.4f,0,1, 1,1,0,1 };
                id<MTLBuffer> tb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = rt0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp1.colorAttachments[1].texture = rt1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:pso_mrt]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e1 endEncoding];
                // Pass 2: LoadActionLoad on rt0 and overlay yellow triangle
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = rt0; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pso_ov]; [e2 setVertexBuffer:tb offset:0 atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt0, out_dir, "07a_mrt0_load", 4);
                dump_tex_rgba8(rt1, out_dir, "07b_mrt1", 4);
            }
        }

        // ---- 08: MSAA 4x + Resolve ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
            if (pso) {
                id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
                id<MTLTexture> res = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                float tri[3 * 8] = { -0.85f,-0.6f,0,1, 1,0.5f,0.1f,1,  0.8f,-0.2f,0,1, 1,0.5f,0.1f,1,  -0.1f,0.85f,0,1, 1,0.5f,0.1f,1 };
                id<MTLBuffer> tb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = ms;
                rp.colorAttachments[0].resolveTexture = res;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.15, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setVertexBuffer:tb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(res, out_dir, "08_msaa4_resolve", 4);
            }
        }

        // ---- 09: Texture 2D sampling (clamp/repeat/unnorm/constexpr) ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2d", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                uint8_t srcpx[16 * 16 * 4];
                fill_pattern_rgba8(srcpx, 16, 16, 1);
                id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
                [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:srcpx bytesPerRow:16 * 4];

                MTLSamplerDescriptor *sd_norm = [MTLSamplerDescriptor new];
                sd_norm.sAddressMode = MTLSamplerAddressModeMirrorRepeat;
                sd_norm.tAddressMode = MTLSamplerAddressModeClampToEdge;
                sd_norm.minFilter = MTLSamplerMinMagFilterLinear; sd_norm.magFilter = MTLSamplerMinMagFilterLinear;
                id<MTLSamplerState> smp_norm = [dev newSamplerStateWithDescriptor:sd_norm];

                MTLSamplerDescriptor *sd_unnorm = [MTLSamplerDescriptor new];
                sd_unnorm.normalizedCoordinates = NO;
                sd_unnorm.sAddressMode = MTLSamplerAddressModeClampToEdge;
                sd_unnorm.tAddressMode = MTLSamplerAddressModeClampToEdge;
                sd_unnorm.minFilter = MTLSamplerMinMagFilterLinear; sd_unnorm.magFilter = MTLSamplerMinMagFilterLinear;
                id<MTLSamplerState> smp_unnorm = [dev newSamplerStateWithDescriptor:sd_unnorm];

                struct { float sx, sy, bx, by; uint32_t mode; } cases[4] = {
                    { 2.5f, 1.5f, -0.5f, -0.25f, 0u }, // mirrored repeat + clamp
                    { 16.0f, 16.0f, 0.0f, 0.0f,  1u }, // unnormalized pixel coords!
                    { 3.0f, 3.0f,  0.1f,  0.2f,  2u }, // constexpr repeat + linear
                    { 1.5f, 1.5f, -0.25f,-0.25f, 3u }, // constexpr clamp_to_zero + nearest
                };
                const char *names[4] = {"09a_smp_mirror_clamp", "09b_smp_unnorm", "09c_smp_constexpr_rep", "09d_smp_constexpr_cz"};
                for (int i = 0; i < 4; ++i) {
                    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:pso];
                    [enc setFragmentTexture:src atIndex:0];
                    [enc setFragmentSamplerState:(i == 1 ? smp_unnorm : smp_norm) atIndex:0];
                    [enc setFragmentBytes:&cases[i] length:sizeof(cases[i]) atIndex:0];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                    dump_tex_rgba8(rt, out_dir, names[i], 4);
                }
            }
        }

        // ---- 10: Texture formats (BGRA8Unorm_sRGB, R8Unorm, RG8Unorm, RGBA16Float) ----
        {
            id<MTLRenderPipelineState> pso_srgb = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
            id<MTLRenderPipelineState> pso_rrg = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_r_rg", MTLPixelFormatRGBA8Unorm, nil, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso_srgb) {
                uint8_t px[16 * 16 * 4]; fill_pattern_rgba8(px, 16, 16, 7);
                id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, 16, 16, MTLTextureUsageShaderRead, 1, 1);
                [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso_srgb]; [enc setFragmentTexture:src atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "10a_bgra8_srgb", 4);
            }
            if (pso_rrg) {
                uint8_t rpx[16 * 16], rgpx[16 * 16 * 2];
                for (uint32_t i = 0; i < 256; ++i) { rpx[i] = (uint8_t)i; rgpx[i*2] = (uint8_t)(255-i); rgpx[i*2+1] = (uint8_t)((i*3)&255); }
                id<MTLTexture> tr = make_tex2d(dev, MTLPixelFormatR8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
                id<MTLTexture> trg = make_tex2d(dev, MTLPixelFormatRG8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
                [tr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:rpx bytesPerRow:16];
                [trg replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:rgpx bytesPerRow:32];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso_rrg];
                [enc setFragmentTexture:tr atIndex:0]; [enc setFragmentTexture:trg atIndex:1];
                [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "10b_r8_rg8", 4);
            }
        }

        // ---- 11: Mipmap explicit LOD + generateMipmaps ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_lod", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
                uint8_t m0[16 * 16 * 4]; fill_pattern_rgba8(m0, 16, 16, 3);
                [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:m0 bytesPerRow:16 * 4];
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
                sd.mipFilter = MTLSamplerMipFilterLinear;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl generateMipmapsForTexture:tex];
                [bl endEncoding];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "11_mipmap_lod", 4);
            }
        }

        // ---- 12: Texture2DArray + TextureCube ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_array_cube", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
                ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4; ad.usage = MTLTextureUsageShaderRead; ad.storageMode = MTLStorageModeShared;
                id<MTLTexture> tarr = [dev newTextureWithDescriptor:ad];
                uint8_t slice_px[8 * 8 * 4];
                for (uint32_t s = 0; s < 4; ++s) {
                    fill_pattern_rgba8(slice_px, 8, 8, s * 11 + 2);
                    [tarr replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:s withBytes:slice_px bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
                }
                MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
                cd.usage = MTLTextureUsageShaderRead; cd.storageMode = MTLStorageModeShared;
                id<MTLTexture> tcube = [dev newTextureWithDescriptor:cd];
                const uint8_t face_cols[6][4] = {
                    {240, 40, 40, 255}, {40, 240, 40, 255}, {40, 40, 240, 255},
                    {240, 240, 40, 255}, {240, 40, 240, 255}, {40, 240, 240, 255}
                };
                for (uint32_t f = 0; f < 6; ++f) {
                    for (uint32_t i = 0; i < 64; ++i) memcpy(slice_px + i * 4, face_cols[f], 4);
                    [tcube replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:f withBytes:slice_px bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
                }
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setFragmentTexture:tarr atIndex:0]; [enc setFragmentTexture:tcube atIndex:1];
                [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "12_array_cube", 4);
            }
        }

        // ---- 13: tex.read() + get_width()/get_height() ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex_read", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                uint8_t px[16 * 16 * 4]; fill_pattern_rgba8(px, 16, 16, 19);
                id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
                [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFragmentTexture:src atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "13_tex_read_dims", 4);
            }
        }

        // ---- 14: Math builtins + dfdx/dfdy ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_math_builtins", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "14_math_builtins", 4);
            }
        }

        // ---- 15: half / packed_float3 / setFragmentBytes ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_half_packed", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                struct __attribute__((packed)) { float bx, by, bz; uint16_t gain; uint8_t t[4]; } hp = {
                    0.1f, -0.05f, 0.15f, 0x3A00 /* half 0.75 */, {220, 140, 60, 255}
                };
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setFragmentBytes:&hp length:sizeof(hp) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "15_half_packed", 4);
            }
        }

        // ---- 16: Structured CFG + discard_fragment ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_control_flow", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.9, 0.9, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "16_control_flow_discard", 4);
            }
        }

        // ---- 17: Function constants ----
        {
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            bool inv = true; int mode = 1; float sc = 0.85f;
            [fcv setConstantValue:&inv type:MTLDataTypeBool atIndex:0];
            [fcv setConstantValue:&mode type:MTLDataTypeInt atIndex:1];
            [fcv setConstantValue:&sc type:MTLDataTypeFloat atIndex:2];
            id<MTLFunction> fs = [lib newFunctionWithName:@"fs_func_const" constantValues:fcv error:&err];
            if (fs) {
                MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
                d.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
                d.fragmentFunction = fs;
                d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
                if (pso) {
                    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                    dump_tex_rgba8(rt, out_dir, "17_func_constants", 4);
                }
            }
        }

        // ---- 18: Compute buffers + threadgroup shared + barrier + atomic ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_reduce_atomic"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                uint32_t in_data[256];
                for (uint32_t i = 0; i < 256; ++i) in_data[i] = (i * 13u + 5u) & 255u;
                id<MTLBuffer> bi = [dev newBufferWithBytes:in_data length:sizeof(in_data) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(in_data) options:MTLResourceStorageModeShared];
                uint32_t zero = 0;
                id<MTLBuffer> bs = [dev newBufferWithBytes:&zero length:4 options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:bi offset:0 atIndex:0];
                [ce setBuffer:bo offset:0 atIndex:1];
                [ce setBuffer:bs offset:0 atIndex:2];
                [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                uint32_t res[257];
                memcpy(res, bo.contents, 256 * 4);
                memcpy(&res[256], bs.contents, 4);
                write_raw(out_dir, "18_compute_atomic", res, sizeof(res), "u32");
            }
        }

        // ---- 19: Compute 2D image read + write (3x3 blur) ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_image_blur"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                uint8_t px[W * H * 4]; fill_pattern_rgba8(px, W, H, 42);
                id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
                id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
                [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 4];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setTexture:src atIndex:0]; [ce setTexture:dst atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(W / 8, H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(dst, out_dir, "19_compute_img_blur", 4);
            }
        }

        // ---- 20: Blit operations (buf->buf, fillBuffer, tex->tex subrect, tex->buf) ----
        {
            uint8_t src_px[W * H * 4]; fill_pattern_rgba8(src_px, W, H, 99);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 1, 1);
            [t1 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:src_px bytesPerRow:W * 4];
            uint8_t zeros[W * H * 4]; memset(zeros, 0x20, sizeof(zeros));
            [t2 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:zeros bytesPerRow:W * 4];

            id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
            id<MTLBuffer> tb = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl fillBuffer:b1 range:NSMakeRange(0, 256) value:0x5A];
            [bl fillBuffer:b1 range:NSMakeRange(32, 64) value:0xC3];
            [bl copyFromBuffer:b1 sourceOffset:16 toBuffer:b2 destinationOffset:8 size:128];
            [bl copyFromTexture:t1 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(8, 12, 0)
                     sourceSize:MTLSizeMake(32, 28, 1)
                      toTexture:t2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(20, 16, 0)];
            [bl copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                     sourceSize:MTLSizeMake(W, H, 1)
                       toBuffer:tb destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
            [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "20a_blit_buf", b2.contents, 256, "u8");
            write_raw(out_dir, "20b_blit_tex", tb.contents, W * H * 4, "u8x4");
        }

        // ====================================================================
        // Wave 2: Advanced Metal -> Vulkan Differential Tests (21..32)
        // ====================================================================
        typedef struct { float pos[4]; float col[4]; } TriVert;

        // ---- 21: Texture3D trilinear sampling ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_3d", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor new];
                td.textureType = MTLTextureType3D;
                td.pixelFormat = MTLPixelFormatRGBA8Unorm;
                td.width = 8; td.height = 8; td.depth = 4;
                td.usage = MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModeShared;
                id<MTLTexture> t3d = [dev newTextureWithDescriptor:td];
                uint8_t vol[8 * 8 * 4 * 4];
                for (uint32_t z = 0; z < 4; ++z) {
                    for (uint32_t y = 0; y < 8; ++y) {
                        for (uint32_t x = 0; x < 8; ++x) {
                            size_t idx = ((z * 8 + y) * 8 + x) * 4;
                            vol[idx + 0] = (uint8_t)((x * 36 + z * 20) & 255);
                            vol[idx + 1] = (uint8_t)((y * 36) & 255);
                            vol[idx + 2] = (uint8_t)(z * 80 + 15);
                            vol[idx + 3] = 255;
                        }
                    }
                }
                [t3d replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 4) mipmapLevel:0 slice:0
                         withBytes:vol bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
                sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
                sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
                sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t3d atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "21_tex3d", 4);
            }
        }

        // ---- 22: Shadow map depth2d::sample_compare ----
        {
            MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
            dpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
            dpd.fragmentFunction = nil;
            dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> pso_d = [dev newRenderPipelineStateWithDescriptor:dpd error:&err];
            id<MTLRenderPipelineState> pso_c = make_pso(dev, lib, @"vs_fullscreen", @"fs_shadow_compare", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso_d && pso_c) {
                id<MTLTexture> dtex = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H,
                                                 MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
                MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
                dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
                id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
                // Sloped triangle across the full target: depth varies from 0.15 to 0.85
                TriVert verts[6] = {
                    { {-1,-1, 0.2f, 1}, {1,1,1,1} }, { { 1,-1, 0.8f, 1}, {1,1,1,1} }, { { 1, 1, 0.8f, 1}, {1,1,1,1} },
                    { {-1,-1, 0.2f, 1}, {1,1,1,1} }, { { 1, 1, 0.8f, 1}, {1,1,1,1} }, { {-1, 1, 0.2f, 1}, {1,1,1,1} },
                };
                id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
                MTLSamplerDescriptor *csd = [MTLSamplerDescriptor new];
                csd.minFilter = MTLSamplerMinMagFilterNearest; csd.magFilter = MTLSamplerMinMagFilterNearest;
                csd.compareFunction = MTLCompareFunctionLess;
                id<MTLSamplerState> cmp_smp = [dev newSamplerStateWithDescriptor:csd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);

                id<MTLCommandBuffer> cb = [queue commandBuffer];
                // Pass 1: render depth
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.depthAttachment.texture = dtex; rp1.depthAttachment.loadAction = MTLLoadActionClear;
                rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:pso_d]; [e1 setDepthStencilState:dss];
                [e1 setVertexBuffer:vb offset:0 atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e1 endEncoding];
                // Pass 2: sample_compare
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pso_c]; [e2 setFragmentTexture:dtex atIndex:0]; [e2 setFragmentSamplerState:cmp_smp atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "22_shadow_compare", 4);
            }
        }

        // ---- 23: texture2d::gather ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex_gather", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                uint8_t px[16 * 16 * 4]; fill_pattern_rgba8(px, 16, 16, 13);
                id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
                [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFragmentTexture:src atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "23_tex_gather", 4);
            }
        }

        // ---- 24 & 25: RGBA16Float & RGBA32Float render targets + HDR sampling ----
        {
            MTLPixelFormat fmts[2] = { MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA32Float };
            const char *names[2] = { "24_float16_rt", "25_float32_rt" };
            id<MTLRenderPipelineState> pso_tm = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_tonemap", MTLPixelFormatRGBA8Unorm, nil, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            for (int k = 0; k < 2; ++k) {
                id<MTLRenderPipelineState> pso_w = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_write", fmts[k], nil, nil);
                if (!pso_w || !pso_tm) continue;
                id<MTLTexture> hdr = make_tex2d(dev, fmts[k], W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
                id<MTLTexture> ldr = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = hdr; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:pso_w];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e1 endEncoding];
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = ldr; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pso_tm]; [e2 setFragmentTexture:hdr atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(ldr, out_dir, names[k], 4);
            }
        }

        // ---- 26: Indirect draw (non-indexed + indexed) + Indirect compute dispatch ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                TriVert verts[6] = {
                    { {-0.9f,-0.8f, 0, 1}, {1,0.2f,0.1f,1} },
                    { {-0.1f,-0.8f, 0, 1}, {0.2f,1,0.1f,1} },
                    { {-0.5f, 0.7f, 0, 1}, {0.1f,0.2f,1,1} },
                    { { 0.1f,-0.8f, 0, 1}, {1,0.9f,0.1f,1} },
                    { { 0.9f,-0.8f, 0, 1}, {0.1f,0.9f,1,1} },
                    { { 0.5f, 0.7f, 0, 1}, {1,0.1f,0.9f,1} },
                };
                uint16_t indices[3] = { 3, 4, 5 };
                MTLDrawPrimitivesIndirectArguments draw_args = { .vertexCount = 3, .instanceCount = 1, .vertexStart = 0, .baseInstance = 0 };
                MTLDrawIndexedPrimitivesIndirectArguments idraw_args = { .indexCount = 3, .instanceCount = 1, .indexStart = 0, .baseVertex = 0, .baseInstance = 0 };
                id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
                id<MTLBuffer> ib = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
                id<MTLBuffer> db = [dev newBufferWithBytes:&draw_args length:sizeof(draw_args) options:MTLResourceStorageModeShared];
                id<MTLBuffer> idb = [dev newBufferWithBytes:&idraw_args length:sizeof(idraw_args) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:db indirectBufferOffset:0];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 indirectBuffer:idb indirectBufferOffset:0];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "26a_indirect_draw", 4);
            }
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_indirect_fill"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                MTLDispatchThreadgroupsIndirectArguments dargs = { .threadgroupsPerGrid = { 4, 1, 1 } };
                id<MTLBuffer> ab = [dev newBufferWithBytes:&dargs length:sizeof(dargs) options:MTLResourceStorageModeShared];
                id<MTLBuffer> ob = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
                [ce dispatchThreadgroupsWithIndirectBuffer:ab indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "26b_indirect_dispatch", ob.contents, 256 * 4, "u32");
            }
        }

        // ---- 27: Depth bias + Depth clip mode clamp ----
        {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (pso) {
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
                MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
                dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
                id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
                // Base quad at z=0.5 (blue), coplanar decal at z=0.5 with negative depth bias (yellow),
                // and a triangle at z=-0.5 that only survives when depthClipMode == Clamp (green).
                TriVert base_v[6] = {
                    { {-0.8f,-0.8f, 0.5f, 1}, {0.1f,0.2f,0.9f,1} }, { { 0.8f,-0.8f, 0.5f, 1}, {0.1f,0.2f,0.9f,1} }, { { 0.8f, 0.8f, 0.5f, 1}, {0.1f,0.2f,0.9f,1} },
                    { {-0.8f,-0.8f, 0.5f, 1}, {0.1f,0.2f,0.9f,1} }, { { 0.8f, 0.8f, 0.5f, 1}, {0.1f,0.2f,0.9f,1} }, { {-0.8f, 0.8f, 0.5f, 1}, {0.1f,0.2f,0.9f,1} },
                };
                TriVert decal_v[3] = {
                    { {-0.5f,-0.5f, 0.5f, 1}, {1,0.9f,0.1f,1} }, { { 0.5f,-0.5f, 0.5f, 1}, {1,0.9f,0.1f,1} }, { { 0.0f, 0.5f, 0.5f, 1}, {1,0.9f,0.1f,1} },
                };
                TriVert clamp_v[3] = {
                    { {-0.9f, 0.2f,-0.5f, 1}, {0.1f,0.9f,0.2f,1} }, { {-0.2f, 0.2f,-0.5f, 1}, {0.1f,0.9f,0.2f,1} }, { {-0.55f,0.9f,-0.5f, 1}, {0.1f,0.9f,0.2f,1} },
                };
                id<MTLBuffer> b1 = [dev newBufferWithBytes:base_v length:sizeof(base_v) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b2 = [dev newBufferWithBytes:decal_v length:sizeof(decal_v) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b3 = [dev newBufferWithBytes:clamp_v length:sizeof(clamp_v) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
                [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setDepthBias:-4.0f slopeScale:0.0f clamp:0.0f];
                [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
                [enc setDepthClipMode:MTLDepthClipModeClamp];
                [enc setVertexBuffer:b3 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "27_depth_bias_clip", 4);
            }
        }

        // ---- 28: Complex stencil operations (incrementWrap, invert, read/write masks) ----
        {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (pso) {
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
                // Pass A: incrementWrap stencil in left half twice (0 -> 2)
                MTLDepthStencilDescriptor *ds_inc = [MTLDepthStencilDescriptor new];
                ds_inc.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
                ds_inc.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
                ds_inc.frontFaceStencil.writeMask = 0xFF;
                ds_inc.backFaceStencil = ds_inc.frontFaceStencil;
                id<MTLDepthStencilState> st_inc = [dev newDepthStencilStateWithDescriptor:ds_inc];
                // Pass B: invert low 4 bits in center band (0->0x0F, 2->0x0D)
                MTLDepthStencilDescriptor *ds_inv = [MTLDepthStencilDescriptor new];
                ds_inv.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
                ds_inv.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationInvert;
                ds_inv.frontFaceStencil.writeMask = 0x0F;
                ds_inv.backFaceStencil = ds_inv.frontFaceStencil;
                id<MTLDepthStencilState> st_inv = [dev newDepthStencilStateWithDescriptor:ds_inv];
                // Pass C: draw green only where (stencil & 0x0F) == 0x0D
                MTLDepthStencilDescriptor *ds_eq = [MTLDepthStencilDescriptor new];
                ds_eq.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
                ds_eq.frontFaceStencil.readMask = 0x0F;
                ds_eq.backFaceStencil = ds_eq.frontFaceStencil;
                id<MTLDepthStencilState> st_eq = [dev newDepthStencilStateWithDescriptor:ds_eq];

                TriVert left_q[6] = {
                    { {-1,-1,0,1},{0.2f,0.2f,0.2f,1} }, { {0,-1,0,1},{0.2f,0.2f,0.2f,1} }, { {0,1,0,1},{0.2f,0.2f,0.2f,1} },
                    { {-1,-1,0,1},{0.2f,0.2f,0.2f,1} }, { {0,1,0,1},{0.2f,0.2f,0.2f,1} }, { {-1,1,0,1},{0.2f,0.2f,0.2f,1} },
                };
                TriVert band_q[6] = {
                    { {-1,-0.5f,0,1},{0.3f,0.1f,0.4f,1} }, { {1,-0.5f,0,1},{0.3f,0.1f,0.4f,1} }, { {1,0.5f,0,1},{0.3f,0.1f,0.4f,1} },
                    { {-1,-0.5f,0,1},{0.3f,0.1f,0.4f,1} }, { {1,0.5f,0,1},{0.3f,0.1f,0.4f,1} }, { {-1,0.5f,0,1},{0.3f,0.1f,0.4f,1} },
                };
                TriVert full_q[6] = {
                    { {-1,-1,0,1},{0.1f,0.95f,0.3f,1} }, { {1,-1,0,1},{0.1f,0.95f,0.3f,1} }, { {1,1,0,1},{0.1f,0.95f,0.3f,1} },
                    { {-1,-1,0,1},{0.1f,0.95f,0.3f,1} }, { {1,1,0,1},{0.1f,0.95f,0.3f,1} }, { {-1,1,0,1},{0.1f,0.95f,0.3f,1} },
                };
                id<MTLBuffer> bl = [dev newBufferWithBytes:left_q length:sizeof(left_q) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bb = [dev newBufferWithBytes:band_q length:sizeof(band_q) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bf = [dev newBufferWithBytes:full_q length:sizeof(full_q) options:MTLResourceStorageModeShared];

                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
                rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0; rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setDepthStencilState:st_inc]; [enc setVertexBuffer:bl offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setDepthStencilState:st_inv]; [enc setVertexBuffer:bb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setDepthStencilState:st_eq]; [enc setStencilReferenceValue:0x0D]; [enc setVertexBuffer:bf offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "28_stencil_ops", 4);
            }
        }

        // ---- 29: Programmable blending ([[color(0)]] framebuffer fetch) ----
        {
            id<MTLRenderPipelineState> pso_base = make_pso(dev, lib, @"vs_fullscreen", @"fs_math_builtins", MTLPixelFormatRGBA8Unorm, nil, nil);
            id<MTLRenderPipelineState> pso_pb = make_pso(dev, lib, @"vs_fullscreen", @"fs_prog_blend", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso_base && pso_pb) {
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso_base];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc setRenderPipelineState:pso_pb];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "29_prog_blend_color_in", 4);
            }
        }

        // ---- 30: SIMD / Subgroup operations ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_simd_ops"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso]; [ce setBuffer:ob offset:0 atIndex:0];
                [ce dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "30_simd_group", ob.contents, 64 * 4, "u32");
            }
        }

        // ---- 31: texture2d_ms explicit per-sample read ----
        {
            MTLRenderPipelineDescriptor *mpd = [MTLRenderPipelineDescriptor new];
            mpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
            mpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
            mpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            mpd.rasterSampleCount = 4;
            id<MTLRenderPipelineState> pso_ms = [dev newRenderPipelineStateWithDescriptor:mpd error:&err];
            id<MTLRenderPipelineState> pso_rd = make_pso(dev, lib, @"vs_fullscreen", @"fs_msaa_read", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso_ms && pso_rd) {
                id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H,
                                               MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 4);
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                // Axis-aligned quad covering interior pixels (all 4 samples identical inside, zero outside!)
                TriVert q[6] = {
                    { {-0.5f,-0.5f,0,1},{0.9f,0.3f,0.1f,1} }, { {0.5f,-0.5f,0,1},{0.1f,0.9f,0.3f,1} }, { {0.5f,0.5f,0,1},{0.2f,0.3f,0.9f,1} },
                    { {-0.5f,-0.5f,0,1},{0.9f,0.3f,0.1f,1} }, { {0.5f,0.5f,0,1},{0.2f,0.3f,0.9f,1} }, { {-0.5f,0.5f,0,1},{0.9f,0.8f,0.1f,1} },
                };
                id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = ms; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.2, 1); rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:pso_ms]; [e1 setVertexBuffer:vb offset:0 atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e1 endEncoding];
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pso_rd]; [e2 setFragmentTexture:ms atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "31_tex2d_ms_read", 4);
            }
        }

        // ---- 32: Unsigned integer texture2d<uint> read + RGBA8Uint RT ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_uint_rt", MTLPixelFormatRGBA8Uint, nil, nil);
            if (pso) {
                uint8_t srcpx[16 * 16 * 4]; fill_pattern_rgba8(srcpx, 16, 16, 55);
                id<MTLTexture> utex = make_tex2d(dev, MTLPixelFormatRGBA8Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
                [utex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:srcpx bytesPerRow:16 * 4];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Uint, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFragmentTexture:utex atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "32_uint_tex_rt", 4);
            }
        }

        // ====================================================================
        // Wave 3: Deep Metal -> Vulkan Differential Tests (33..42)
        // ====================================================================

        // ---- 33: Cascaded Shadow Map depth2d_array::sample_compare ----
        {
            MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
            dpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
            dpd.fragmentFunction = nil;
            dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            id<MTLRenderPipelineState> pso_d = [dev newRenderPipelineStateWithDescriptor:dpd error:&err];
            id<MTLRenderPipelineState> pso_c = make_pso(dev, lib, @"vs_fullscreen", @"fs_csm_compare", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso_d && pso_c) {
                MTLTextureDescriptor *td = [MTLTextureDescriptor new];
                td.textureType = MTLTextureType2DArray;
                td.pixelFormat = MTLPixelFormatDepth32Float;
                td.width = W; td.height = H; td.arrayLength = 2;
                td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                td.storageMode = MTLStorageModePrivate;
                id<MTLTexture> csm = [dev newTextureWithDescriptor:td];
                MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
                dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
                id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
                TriVert s0_v[6] = {
                    { {-1,-1,0.3f,1},{1,1,1,1} }, { {1,-1,0.3f,1},{1,1,1,1} }, { {1,1,0.3f,1},{1,1,1,1} },
                    { {-1,-1,0.3f,1},{1,1,1,1} }, { {1,1,0.3f,1},{1,1,1,1} }, { {-1,1,0.3f,1},{1,1,1,1} },
                };
                TriVert s1_v[6] = {
                    { {-1,-1,0.7f,1},{1,1,1,1} }, { {1,-1,0.7f,1},{1,1,1,1} }, { {1,1,0.7f,1},{1,1,1,1} },
                    { {-1,-1,0.7f,1},{1,1,1,1} }, { {1,1,0.7f,1},{1,1,1,1} }, { {-1,1,0.7f,1},{1,1,1,1} },
                };
                id<MTLBuffer> b0 = [dev newBufferWithBytes:s0_v length:sizeof(s0_v) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b1 = [dev newBufferWithBytes:s1_v length:sizeof(s1_v) options:MTLResourceStorageModeShared];
                MTLSamplerDescriptor *csd = [MTLSamplerDescriptor new];
                csd.minFilter = MTLSamplerMinMagFilterNearest; csd.magFilter = MTLSamplerMinMagFilterNearest;
                csd.compareFunction = MTLCompareFunctionLess;
                id<MTLSamplerState> cmp_smp = [dev newSamplerStateWithDescriptor:csd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                for (uint32_t sl = 0; sl < 2; ++sl) {
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.depthAttachment.texture = csm; rp.depthAttachment.slice = sl;
                    rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
                    rp.depthAttachment.clearDepth = 1.0;
                    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                    [e setRenderPipelineState:pso_d]; [e setDepthStencilState:dss];
                    [e setVertexBuffer:(sl == 0 ? b0 : b1) offset:0 atIndex:0];
                    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                    [e endEncoding];
                }
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pso_c]; [e2 setFragmentTexture:csm atIndex:0]; [e2 setFragmentSamplerState:cmp_smp atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "33_csm_depth_array", 4);
            }
        }

        // ---- 34: Explicit gradient2d() + bias() mip sampling ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_grad_bias", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 5, 1);
                // Distinct solid colors per mip level so mip selection is unmistakably visible!
                const uint8_t mcols[5][4] = {
                    {220, 40, 40, 255}, {40, 220, 40, 255}, {40, 80, 230, 255}, {230, 220, 40, 255}, {220, 40, 220, 255}
                };
                for (uint32_t lv = 0; lv < 5; ++lv) {
                    uint32_t s = 16u >> lv;
                    uint8_t buf[16 * 16 * 4];
                    for (uint32_t i = 0; i < s * s; ++i) memcpy(&buf[i * 4], mcols[lv], 4);
                    [tex replaceRegion:MTLRegionMake2D(0, 0, s, s) mipmapLevel:lv withBytes:buf bytesPerRow:s * 4];
                }
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
                sd.mipFilter = MTLSamplerMipFilterNearest;
                id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "34_grad_bias_sample", 4);
            }
        }

        // ---- 35: Indexed UInt32 + baseVertex + indexBufferOffset + TriangleStrip primitiveRestart ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                TriVert verts[10] = {
                    // 2 dummy verts skipped by baseVertex = 2
                    { {0,0,0,1},{0,0,0,1} }, { {0,0,0,1},{0,0,0,1} },
                    // Strip 1 (indices 0..3 -> verts 2..5)
                    { {-0.9f,-0.8f,0,1},{1,0.1f,0.1f,1} }, { {-0.1f,-0.8f,0,1},{0.1f,1,0.1f,1} },
                    { {-0.9f, 0.0f,0,1},{0.1f,0.1f,1,1} }, { {-0.1f, 0.0f,0,1},{1,1,0.1f,1} },
                    // Strip 2 after 0xFFFFFFFF restart (indices 4..7 -> verts 6..9)
                    { { 0.1f, 0.1f,0,1},{1,0.2f,0.8f,1} }, { { 0.9f, 0.1f,0,1},{0.2f,1,0.8f,1} },
                    { { 0.1f, 0.9f,0,1},{0.8f,0.2f,1,1} }, { { 0.9f, 0.9f,0,1},{1,1,1,1} },
                };
                uint32_t indices[11] = { 99u, 99u, 0u, 1u, 2u, 3u, 0xFFFFFFFFu, 4u, 5u, 6u, 7u };
                id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
                id<MTLBuffer> ib = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt32
                               indexBuffer:ib indexBufferOffset:8 instanceCount:1 baseVertex:2 baseInstance:0];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "35_indexed_base_restart", 4);
            }
        }

        // ---- 36: Dynamic ring-buffer offset (setVertexBufferOffset + setFragmentBufferOffset) ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_ring_off", @"fs_ring_off", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                TriVert q[6] = {
                    { {-0.5f,-0.5f,0,1},{1,1,1,1} }, { {0.5f,-0.5f,0,1},{1,1,1,1} }, { {0.5f,0.5f,0,1},{1,1,1,1} },
                    { {-0.5f,-0.5f,0,1},{1,1,1,1} }, { {0.5f,0.5f,0,1},{1,1,1,1} }, { {-0.5f,0.5f,0,1},{1,1,1,1} },
                };
                // Pack 3 draws at non-256B aligned offsets (0, 32, 64) in one vertex ring + one frag ring
                struct { float ox, oy, sc, pad; } rvs[4] = {
                    { -0.45f, -0.45f, 0.7f, 0 }, { 0.45f, -0.45f, 0.7f, 0 }, { 0.0f, 0.45f, 0.7f, 0 }, {0,0,1,0}
                };
                struct { float r, g, b, a; } rfs[4] = {
                    { 0.9f, 0.2f, 0.1f, 1 }, { 0.1f, 0.9f, 0.2f, 1 }, { 0.2f, 0.3f, 0.95f, 1 }, {1,1,1,1}
                };
                uint8_t vring[256] = {0}, fring[256] = {0};
                memcpy(vring + 0,  &rvs[0], 16); memcpy(vring + 32, &rvs[1], 16); memcpy(vring + 80, &rvs[2], 16);
                memcpy(fring + 0,  &rfs[0], 16); memcpy(fring + 48, &rfs[1], 16); memcpy(fring + 96, &rfs[2], 16);
                id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
                id<MTLBuffer> vrb = [dev newBufferWithBytes:vring length:sizeof(vring) options:MTLResourceStorageModeShared];
                id<MTLBuffer> frb = [dev newBufferWithBytes:fring length:sizeof(fring) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc setVertexBuffer:vrb offset:0 atIndex:1];
                [enc setFragmentBuffer:frb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setVertexBufferOffset:32 atIndex:1]; [enc setFragmentBufferOffset:48 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setVertexBufferOffset:80 atIndex:1]; [enc setFragmentBufferOffset:96 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "36_ring_buffer_offset", 4);
            }
        }

        // ---- 37: [[flat]] + [[front_facing]] + [[position]] (gl_FragCoord) ----
        {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_flat_ff", @"fs_flat_ff", MTLPixelFormatRGBA8Unorm, nil, nil);
            if (pso) {
                // Two triangles with opposite winding (CW front vs CCW back) and distinct per-vertex colors
                TriVert verts[6] = {
                    // Triangle 1 (CW in Metal Y-up NDC -> front facing; provoking vertex 0 = red)
                    { {-0.9f,-0.8f,0,1},{0.95f,0.2f,0.1f,1} }, { {-0.5f, 0.8f,0,1},{0.1f,0.95f,0.2f,1} }, { {-0.05f,-0.8f,0,1},{0.1f,0.2f,0.95f,1} },
                    // Triangle 2 (CCW -> back facing; provoking vertex 0 = green)
                    { { 0.05f,-0.8f,0,1},{0.2f,0.9f,0.1f,1} }, { { 0.9f,-0.8f,0,1},{0.9f,0.1f,0.2f,1} }, { { 0.5f, 0.8f,0,1},{0.1f,0.2f,0.9f,1} },
                };
                id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso]; [enc setFrontFacingWinding:MTLWindingClockwise];
                [enc setCullMode:MTLCullModeNone]; [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "37_flat_front_fragcoord", 4);
            }
        }

        // ---- 38: In-place texture2d<float, access::read_write> ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_rw_invert"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                uint8_t px[W * H * 4]; fill_pattern_rgba8(px, W, H, 77);
                id<MTLTexture> img = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H,
                                                MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
                [img replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 4];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso]; [ce setTexture:img atIndex:0];
                [ce dispatchThreadgroups:MTLSizeMake(W / 8, H / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(img, out_dir, "38_rw_storage_tex", 4);
            }
        }

        // ---- 39: BlendColor constant + ReverseSubtract + Min/Max ----
        {
            id<MTLRenderPipelineState> pso_base = make_pso(dev, lib, @"vs_fullscreen", @"fs_math_builtins", MTLPixelFormatRGBA8Unorm, nil, nil);
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationReverseSubtract;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
            pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
            id<MTLRenderPipelineState> pso_bc = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
            if (pso_base && pso_bc) {
                TriVert q[6] = {
                    { {-0.7f,-0.7f,0,1},{0.8f,0.6f,0.4f,1} }, { {0.7f,-0.7f,0,1},{0.8f,0.6f,0.4f,1} }, { {0.7f,0.7f,0,1},{0.8f,0.6f,0.4f,1} },
                    { {-0.7f,-0.7f,0,1},{0.8f,0.6f,0.4f,1} }, { {0.7f,0.7f,0,1},{0.8f,0.6f,0.4f,1} }, { {-0.7f,0.7f,0,1},{0.8f,0.6f,0.4f,1} },
                };
                id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
                id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso_base]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc setRenderPipelineState:pso_bc];
                [enc setBlendColorRed:0.5f green:0.25f blue:0.75f alpha:1.0f];
                [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(rt, out_dir, "39_blend_color_ops", 4);
            }
        }

        // ---- 40: Packed 10-bit RGB10A2Unorm & RG11B10Float render targets ----
        {
            MTLPixelFormat fmts[2] = { MTLPixelFormatRGB10A2Unorm, MTLPixelFormatRG11B10Float };
            const char *names[2] = { "40a_rgb10a2_rt", "40b_rg11b10f_rt" };
            id<MTLRenderPipelineState> pso_tm = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_plain", MTLPixelFormatRGBA8Unorm, nil, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            for (int k = 0; k < 2; ++k) {
                id<MTLRenderPipelineState> pso_w = make_pso(dev, lib, @"vs_fullscreen", @"fs_math_builtins", fmts[k], nil, nil);
                if (!pso_w || !pso_tm) continue;
                id<MTLTexture> pt = make_tex2d(dev, fmts[k], W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
                id<MTLTexture> ldr = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = pt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:pso_w]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e1 endEncoding];
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = ldr; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pso_tm]; [e2 setFragmentTexture:pt atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex_rgba8(ldr, out_dir, names[k], 4);
            }
        }

        // ---- 41: Compute atomics (min, max, or, and, xor, CAS, exchange) ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_atomics_all"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                uint32_t vals[64];
                for (uint32_t i = 0; i < 64; ++i) vals[i] = ((i * 37u + 11u) ^ 0x5Au) + 100u;
                uint32_t init_stats[8] = { 0xFFFFFFFFu, 0u, 0u, 0xFFFFFFFFu, 0u, 0u, 0x12345678u, 0u };
                id<MTLBuffer> bi = [dev newBufferWithBytes:vals length:sizeof(vals) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bo = [dev newBufferWithBytes:init_stats length:sizeof(init_stats) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "41_atomics_cas_minmax", bo.contents, sizeof(init_stats), "u32");
            }
        }

        // ---- 42: Bit manipulation + bitcast + unaligned fillBuffer ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_bitops"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                uint32_t in_u[64];
                for (uint32_t i = 0; i < 64; ++i) in_u[i] = (i == 0) ? 0u : (i * 0x01020305u ^ 0xA55A1234u);
                id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(in_u) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding];
                // Also test unaligned fillBuffer (offset=3, length=19) into a separate buffer
                id<MTLBuffer> bf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl fillBuffer:bf range:NSMakeRange(0, 64) value:0x11];
                [bl fillBuffer:bf range:NSMakeRange(3, 19) value:0xEE];
                [bl endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "42a_bitops_bitcast", bo.contents, sizeof(in_u), "u32");
                write_raw(out_dir, "42b_blit_fill_unaligned", bf.contents, 64, "u8");
            }
        }

        // =========================================================================
        // WAVE 4 (Tests 43..68, +28 subtests -> 80 total)
        // =========================================================================

        // ---- 43: Point sprite ([[point_size]] + [[point_coord]]) & Line primitives ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso_pt = make_pso_w4(dev, lib, @"vs_point_sprite", @"fs_point_sprite",
                                                         MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            id<MTLRenderPipelineState> pso_ln = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                         MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso_pt && pso_ln) {
                typedef struct { float p[4]; float c[4]; } LV;
                LV lvs[4] = {
                    {{-0.9f,  0.0f, 0, 1}, {1,1,1,1}},
                    {{ 0.9f,  0.0f, 0, 1}, {1,1,1,1}},
                    {{ 0.0f, -0.9f, 0, 1}, {0,1,1,1}},
                    {{ 0.0f,  0.9f, 0, 1}, {0,1,1,1}},
                };
                id<MTLBuffer> lb = [dev newBufferWithBytes:lvs length:sizeof(lvs) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.05, 0.05, 0.05, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso_pt];
                [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
                [enc setRenderPipelineState:pso_ln];
                [enc setVertexBuffer:lb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "43_prim_lines_points", rt, W, H);
            }
        }

        // ---- 44: Triangle strip alternating winding + front_facing ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_strip", @"fs_strip_ff",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.0, 0.0, 0.0, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                [enc setFrontFacingWinding:MTLWindingCounterClockwise];
                [enc setCullMode:MTLCullModeNone];
                [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "44_tri_strip_winding", rt, W, H);
            }
        }

        // ---- 45: Multi-buffer vertex step rate (PerVertex + PerInstance rate=2 + Constant) ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
            vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
            vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
            vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
            vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[2].stepRate = 0;
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_step_rate", @"fs_solid",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
            if (pso) {
                float tri[6] = { -0.5f, -0.5f,  0.5f, -0.5f,  0.0f, 0.5f };
                float inst[16] = {
                    -0.5f, -0.4f, 0.9f, 0.2f,
                    -0.5f, -0.4f, 0.9f, 0.2f,
                    -0.5f,  0.4f, 0.2f, 0.9f,
                    -0.5f,  0.4f, 0.2f, 0.9f,
                };
                float cbuf[4] = { 0.8f, 0.9f, 0.7f, 1.0f };
                id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b1 = [dev newBufferWithBytes:inst length:sizeof(inst) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b2 = [dev newBufferWithBytes:cbuf length:sizeof(cbuf) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.0, 0.0, 0.0, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:b0 offset:0 atIndex:0];
                [enc setVertexBuffer:b1 offset:0 atIndex:1];
                [enc setVertexBuffer:b2 offset:0 atIndex:2];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "45_vtx_step_rate_multi_buf", rt, W, H);
            }
        }

        // ---- 46: Packed vertex formats (Half2, UChar4Norm, Short2Norm, UInt1010102Norm) ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatHalf2;               vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = MTLVertexFormatUChar4Normalized;    vd.attributes[1].offset = 4;  vd.attributes[1].bufferIndex = 0;
            vd.attributes[2].format = MTLVertexFormatShort2Normalized;    vd.attributes[2].offset = 8;  vd.attributes[2].bufferIndex = 0;
            vd.attributes[3].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[3].offset = 12; vd.attributes[3].bufferIndex = 0;
            vd.layouts[0].stride = 16; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_packed_vfmt", @"fs_solid",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
            if (pso) {
                // half: -0.8 -> 0xBA66, +0.8 -> 0x3A66, 0.0 -> 0x0000
                typedef struct { uint16_t h[2]; uint8_t u8[4]; int16_t s16[2]; uint32_t u10; } PV;
                PV pvs[3] = {
                    {{0xBA66, 0xBA66}, {255, 64, 0, 255},   {-32767, -32767}, (3u << 30) | (1023u << 0) | (256u << 10) | (0u << 20)},
                    {{0x3A66, 0xBA66}, {0, 255, 64, 255},   { 32767, -32767}, (3u << 30) | (0u << 0)    | (1023u << 10) | (256u << 20)},
                    {{0x0000, 0x3A66}, {64, 0, 255, 255},   {     0,  32767}, (3u << 30) | (256u << 0)  | (0u << 10)    | (1023u << 20)},
                };
                id<MTLBuffer> vb = [dev newBufferWithBytes:pvs length:sizeof(pvs) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.0, 0.0, 0.0, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "46_vtx_formats_packed", rt, W, H);
            }
        }

        // ---- 47: User [[clip_distance]] ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_clip_dist", @"fs_clip_dist",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.1, 0.1, 0.1, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "47_clip_distance", rt, W, H);
            }
        }

        // ---- 48: Fragment [[depth(any)]] override ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso_wd = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_write_depth",
                                                         MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
            id<MTLRenderPipelineState> pso_ov = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                         MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess;
            dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            if (pso_wd && pso_ov && dss) {
                // Fullscreen quad at constant z = 0.5 -> should pass where sloped depth > 0.5 (right half)
                typedef struct { float p[4]; float c[4]; } QV;
                QV qv[6] = {
                    {{-1,-1,0.5f,1},{0.9f,0.9f,0.1f,1}}, {{ 1,-1,0.5f,1},{0.9f,0.9f,0.1f,1}}, {{ 1, 1,0.5f,1},{0.9f,0.9f,0.1f,1}},
                    {{-1,-1,0.5f,1},{0.9f,0.9f,0.1f,1}}, {{ 1, 1,0.5f,1},{0.9f,0.9f,0.1f,1}}, {{-1, 1,0.5f,1},{0.9f,0.9f,0.1f,1}},
                };
                id<MTLBuffer> qb = [dev newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.0, 0.0, 0.0, 1.0);
                rpd.depthAttachment.texture = dt;
                rpd.depthAttachment.loadAction = MTLLoadActionClear;
                rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
                rpd.depthAttachment.clearDepth = 1.0;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setDepthStencilState:dss];
                [enc setRenderPipelineState:pso_wd];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc setRenderPipelineState:pso_ov];
                [enc setVertexBuffer:qb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "48_frag_depth_override", rt, W, H);
            }
        }

        // ---- 49a: Snorm texture upload & sample (RGBA8Snorm) ----
        {
            id<MTLTexture> t_sn = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, W, H, MTLTextureUsageShaderRead, 1, 1);
            int8_t spx[W * H * 4];
            for (int y = 0; y < (int)H; ++y)
                for (int x = 0; x < (int)W; ++x) {
                    int i = (y * (int)W + x) * 4;
                    spx[i+0] = (int8_t)((x * 254 / (int)(W - 1)) - 127);
                    spx[i+1] = (int8_t)((y * 254 / (int)(H - 1)) - 127);
                    spx[i+2] = (int8_t)(sinf((float)x / (float)W * 6.28318f) * 127.0f);
                    spx[i+3] = 127;
                }
            [t_sn replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:spx bytesPerRow:W * 4];
            id<MTLTexture> rt_out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso_v = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_snorm_vis",
                                                           MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso_v) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_out, 0, 0, 0, 1)];
                [e2 setRenderPipelineState:pso_v];
                [e2 setFragmentTexture:t_sn atIndex:0];
                [e2 setFragmentSamplerState:smp atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "49a_snorm_tex_rt", rt_out, W, H);
            }
        }

        // ---- 49b: R16Float + RG16Float RT write & sample ----
        {
            id<MTLTexture> rt_r16 = make_tex2d(dev, MTLPixelFormatR16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt_rg16 = make_tex2d(dev, MTLPixelFormatRG16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt_out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso_r = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hdr_write",
                                                        MTLPixelFormatR16Float, MTLPixelFormatInvalid, 1, nil);
            id<MTLRenderPipelineState> pso_rg = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hdr_write",
                                                         MTLPixelFormatRG16Float, MTLPixelFormatInvalid, 1, nil);
            id<MTLRenderPipelineState> pso_v = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_rg_float_vis",
                                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso_r && pso_rg && pso_v) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_r16, 0, 0, 0, 1)];
                [e1 setRenderPipelineState:pso_r]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_rg16, 0, 0, 0, 1)];
                [e2 setRenderPipelineState:pso_rg]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
                id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_out, 0, 0, 0, 1)];
                [e3 setRenderPipelineState:pso_v];
                [e3 setFragmentTexture:rt_r16 atIndex:0]; [e3 setFragmentTexture:rt_rg16 atIndex:1];
                [e3 setFragmentSamplerState:smp atIndex:0];
                [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e3 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "49b_r16_rg16_float_rt", rt_out, W, H);
            }
        }

        // ---- 50: Texture swizzle view (BGR1) ----
        {
            id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int i = (y * 16 + x) * 4;
                    px[i+0] = (uint8_t)(x * 16); px[i+1] = (uint8_t)(y * 16); px[i+2] = 200; px[i+3] = 64;
                }
            [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
            MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
            id<MTLTexture> view = [src newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso && view) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso];
                [enc setFragmentTexture:view atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "50_tex_swizzle_view", rt, W, H);
            }
        }

        // ---- 51: 1D texture and 1D texture array ----
        {
            MTLTextureDescriptor *td1 = [MTLTextureDescriptor new];
            td1.textureType = MTLTextureType1D; td1.pixelFormat = MTLPixelFormatRGBA8Unorm;
            td1.width = 16; td1.usage = MTLTextureUsageShaderRead; td1.storageMode = MTLStorageModeShared;
            id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
            uint8_t row0[16 * 4], row1[16 * 4];
            for (int x = 0; x < 16; ++x) {
                row0[x*4+0] = (uint8_t)(x * 17); row0[x*4+1] = (uint8_t)(255 - x * 17); row0[x*4+2] = 64; row0[x*4+3] = 255;
                row1[x*4+0] = 32; row1[x*4+1] = (uint8_t)(x * 17); row1[x*4+2] = (uint8_t)(255 - x * 17); row1[x*4+3] = 255;
            }
            [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:row0 bytesPerRow:0];

            MTLTextureDescriptor *td1a = [MTLTextureDescriptor new];
            td1a.textureType = MTLTextureType1DArray; td1a.pixelFormat = MTLPixelFormatRGBA8Unorm;
            td1a.width = 16; td1a.arrayLength = 2; td1a.usage = MTLTextureUsageShaderRead; td1a.storageMode = MTLStorageModeShared;
            id<MTLTexture> t1a = [dev newTextureWithDescriptor:td1a];
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:0 withBytes:row0 bytesPerRow:0 bytesPerImage:0];
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:1 withBytes:row1 bytesPerRow:0 bytesPerImage:0];

            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex_1d",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso && t1 && t1a) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso];
                [enc setFragmentTexture:t1 atIndex:0]; [enc setFragmentTexture:t1a atIndex:1];
                [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "51_tex_1d_and_array", rt, W, H);
            }
        }

        // ---- 52: generateMipmapsForTexture + mip sampling ----
        {
            id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
            uint8_t px[32 * 32 * 4];
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x) {
                    int i = (y * 32 + x) * 4;
                    int chk = ((x >> 2) ^ (y >> 2)) & 1;
                    px[i+0] = chk ? 240 : 20; px[i+1] = (uint8_t)(x * 8); px[i+2] = (uint8_t)(y * 8); px[i+3] = 255;
                }
            [src replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:128];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_lod",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            sd.mipFilter = MTLSamplerMipFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
                [bl generateMipmapsForTexture:src];
                [bl endEncoding];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso];
                [enc setFragmentTexture:src atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "52_gen_mipmaps_blit", rt, W, H);
            }
        }

        // ---- 53: Blit copyFromTexture:toBuffer: & copyFromBuffer:toTexture: with padded bytesPerRow ----
        {
            id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, 1, 1);
            uint8_t px[W * H * 4], bg[W * H * 4];
            for (int y = 0; y < H; ++y)
                for (int x = 0; x < W; ++x) {
                    int i = (y * W + x) * 4;
                    px[i+0] = (uint8_t)(x * 4); px[i+1] = (uint8_t)(y * 4); px[i+2] = (uint8_t)((x ^ y) * 4); px[i+3] = 255;
                    bg[i+0] = 30; bg[i+1] = 30; bg[i+2] = 60; bg[i+3] = 255;
                }
            [src replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 4];
            [dst replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:bg bytesPerRow:W * 4];
            id<MTLBuffer> tmp = [dev newBufferWithLength:512 * 32 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(8, 12, 0) sourceSize:MTLSizeMake(32, 24, 1)
                       toBuffer:tmp destinationOffset:64 destinationBytesPerRow:256 destinationBytesPerImage:256 * 24];
            [bl copyFromBuffer:tmp sourceOffset:64 sourceBytesPerRow:256 sourceBytesPerImage:256 * 24 sourceSize:MTLSizeMake(32, 24, 1)
                     toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(20, 28, 0)];
            [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "53_blit_tex_buf_padded", dst, W, H);
        }

        // ---- 54: sRGB render target + linear texture view reinterpretation ----
        {
            id<MTLTexture> rt_srgb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
            id<MTLTexture> view_lin = [rt_srgb newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
            id<MTLTexture> rt_out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso_w = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_math_builtins",
                                                        MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatInvalid, 1, nil);
            id<MTLRenderPipelineState> pso_c = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_combine_2tex",
                                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso_w && pso_c && view_lin) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_srgb, 0.1, 0.2, 0.3, 1.0)];
                [e1 setRenderPipelineState:pso_w]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_out, 0, 0, 0, 1)];
                [e2 setRenderPipelineState:pso_c];
                [e2 setFragmentTexture:rt_srgb atIndex:0]; [e2 setFragmentTexture:view_lin atIndex:1];
                [e2 setFragmentSamplerState:smp atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "54_srgb_view_reinterpret", rt_out, W, H);
            }
        }

        // ---- 55a & 55b: 4-target MRT with independent blend states & writeMasks ----
        {
            id<MTLTexture> rts[4];
            for (int k = 0; k < 4; ++k)
                rts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            MTLRenderPipelineDescriptor *rpd_p = [MTLRenderPipelineDescriptor new];
            rpd_p.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            rpd_p.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_blend"];
            for (int k = 0; k < 4; ++k) rpd_p.colorAttachments[k].pixelFormat = MTLPixelFormatRGBA8Unorm;
            // att0: standard alpha blend
            rpd_p.colorAttachments[0].blendingEnabled = YES;
            rpd_p.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            rpd_p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            // att1: additive
            rpd_p.colorAttachments[1].blendingEnabled = YES;
            rpd_p.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorOne;
            rpd_p.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOne;
            // att2: no blend, RG write mask only
            rpd_p.colorAttachments[2].blendingEnabled = NO;
            rpd_p.colorAttachments[2].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen;
            // att3: reverse subtract (dst - src)
            rpd_p.colorAttachments[3].blendingEnabled = YES;
            rpd_p.colorAttachments[3].rgbBlendOperation = MTLBlendOperationReverseSubtract;
            rpd_p.colorAttachments[3].sourceRGBBlendFactor = MTLBlendFactorOne;
            rpd_p.colorAttachments[3].destinationRGBBlendFactor = MTLBlendFactorOne;
            id<MTLRenderPipelineState> pso_m4 = [dev newRenderPipelineStateWithDescriptor:rpd_p error:&err];
            id<MTLRenderPipelineState> pso_c = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_combine_2tex",
                                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            id<MTLTexture> out01 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> out23 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (pso_m4 && pso_c) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                for (int k = 0; k < 4; ++k) {
                    rp.colorAttachments[k].texture = rts[k];
                    rp.colorAttachments[k].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[k].storeAction = MTLStoreActionStore;
                    rp.colorAttachments[k].clearColor = MTLClearColorMake(0.4, 0.5, 0.6, 1.0);
                }
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp];
                [e1 setRenderPipelineState:pso_m4]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(out01, 0, 0, 0, 1)];
                [e2 setRenderPipelineState:pso_c]; [e2 setFragmentTexture:rts[0] atIndex:0]; [e2 setFragmentTexture:rts[1] atIndex:1];
                [e2 setFragmentSamplerState:smp atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
                id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(out23, 0, 0, 0, 1)];
                [e3 setRenderPipelineState:pso_c]; [e3 setFragmentTexture:rts[2] atIndex:0]; [e3 setFragmentTexture:rts[3] atIndex:1];
                [e3 setFragmentSamplerState:smp atIndex:0]; [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "55a_mrt4_blend_01", out01, W, H);
                dump_tex2d_rgba8(out_dir, "55b_mrt4_blend_23", out23, W, H);
            }
        }

        // ---- 56: BlendAlpha + SourceAlphaSaturated blend factors ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLRenderPipelineDescriptor *rpd_p = [MTLRenderPipelineDescriptor new];
            rpd_p.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            rpd_p.fragmentFunction = [lib newFunctionWithName:@"fs_math_builtins"];
            rpd_p.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd_p.colorAttachments[0].blendingEnabled = YES;
            rpd_p.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendAlpha;
            rpd_p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
            rpd_p.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorSourceAlphaSaturated;
            rpd_p.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd_p error:&err];
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.8, 0.4, 0.2, 0.6)];
                [enc setRenderPipelineState:pso];
                [enc setBlendColorRed:0.2f green:0.5f blue:0.8f alpha:0.35f];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "56_dual_source_blend", rt, W, H);
            }
        }

        // ---- 57: Two-sided stencil (separate frontFaceStencil vs backFaceStencil) ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, nil);
            MTLDepthStencilDescriptor *dsd_w = [MTLDepthStencilDescriptor new];
            dsd_w.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            dsd_w.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace; // writes ref=3
            dsd_w.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            dsd_w.backFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp; // 0 -> 1
            id<MTLDepthStencilState> dss_w = [dev newDepthStencilStateWithDescriptor:dsd_w];

            MTLDepthStencilDescriptor *dsd_t = [MTLDepthStencilDescriptor new];
            dsd_t.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
            dsd_t.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
            id<MTLDepthStencilState> dss_t = [dev newDepthStencilStateWithDescriptor:dsd_t];
            if (pso && dss_w && dss_t) {
                typedef struct { float p[4]; float c[4]; } SV;
                // Left tri: CCW (front -> stencil=3), Right tri: CW (back -> stencil=1)
                SV tris[6] = {
                    {{-0.8f,-0.6f,0,1},{0.2f,0.2f,0.2f,1}}, {{-0.1f,-0.6f,0,1},{0.2f,0.2f,0.2f,1}}, {{-0.45f, 0.6f,0,1},{0.2f,0.2f,0.2f,1}},
                    {{ 0.1f,-0.6f,0,1},{0.2f,0.2f,0.2f,1}}, {{ 0.45f, 0.6f,0,1},{0.2f,0.2f,0.2f,1}}, {{ 0.8f,-0.6f,0,1},{0.2f,0.2f,0.2f,1}},
                };
                SV q_green[6] = {
                    {{-1,-1,0,1},{0,1,0,1}}, {{1,-1,0,1},{0,1,0,1}}, {{1,1,0,1},{0,1,0,1}},
                    {{-1,-1,0,1},{0,1,0,1}}, {{1,1,0,1},{0,1,0,1}}, {{-1,1,0,1},{0,1,0,1}},
                };
                SV q_blue[6] = {
                    {{-1,-1,0,1},{0,0,1,1}}, {{1,-1,0,1},{0,0,1,1}}, {{1,1,0,1},{0,0,1,1}},
                    {{-1,-1,0,1},{0,0,1,1}}, {{1,1,0,1},{0,0,1,1}}, {{-1,1,0,1},{0,0,1,1}},
                };
                id<MTLBuffer> bt = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bg = [dev newBufferWithBytes:q_green length:sizeof(q_green) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bb = [dev newBufferWithBytes:q_blue length:sizeof(q_blue) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rpd = make_rpd_clear(rt, 0.0, 0.0, 0.0, 1.0);
                rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0;
                rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.clearStencil = 0;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                [enc setRenderPipelineState:pso];
                [enc setFrontFacingWinding:MTLWindingCounterClockwise];
                [enc setCullMode:MTLCullModeNone];
                [enc setDepthStencilState:dss_w]; [enc setStencilReferenceValue:3];
                [enc setVertexBuffer:bt offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setDepthStencilState:dss_t]; [enc setStencilReferenceValue:3];
                [enc setVertexBuffer:bg offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setStencilReferenceValue:1];
                [enc setVertexBuffer:bb offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "57_depth_stencil_twoside", rt, W, H);
            }
        }

        // ---- 58: Screen-space derivatives (dfdx / dfdy / fwidth) ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_derivatives",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "58_derivatives_dfdx_dfdy", rt, W, H);
            }
        }

        // ---- 59: Matrix ops (float2x2, float3x3, float4x4, transpose, determinant, 3x2) ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_matrix_ops",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "59_matrix_ops", rt, W, H);
            }
        }

        // ---- 60: Hyperbolic & extended math builtins ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hyperbolic_math",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "60_trig_hyperbolic_exp", rt, W, H);
            }
        }

        // ---- 61: Signed vs unsigned integer div/mod/shift/abs/clamp/mulhi/mad24 ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_int_arith"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                int32_t in_s[64];
                for (int i = 0; i < 64; ++i) in_s[i] = (i - 32) * 137 + (i & 7);
                id<MTLBuffer> bi = [dev newBufferWithBytes:in_s length:sizeof(in_s) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(in_s) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "61_int_signed_unsigned_div", bo.contents, sizeof(in_s), "u32");
            }
        }

        // ---- 62: Nested loops + continue/break + switch fallthrough + early return ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_nested_cfg",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "62_nested_loops_switch_break", rt, W, H);
            }
        }

        // ---- 63: Packed struct UBO alignment ----
        {
            typedef struct { float rgb[3]; uint8_t mask[4]; int16_t bias[2]; float scale; } PackedItemCPU;
            typedef struct { PackedItemCPU items[4]; float global_tint[4]; } PackedUBOCPU;
            PackedUBOCPU u = {
                .items = {
                    {{0.9f, 0.2f, 0.1f}, {200,  50, 100, 255}, { 100, -50}, 0.8f},
                    {{0.1f, 0.8f, 0.3f}, { 50, 220,  80, 255}, { -80, 120}, 0.9f},
                    {{0.2f, 0.3f, 0.9f}, { 90,  90, 240, 255}, { 150, 150}, 0.7f},
                    {{0.7f, 0.7f, 0.2f}, {255, 200,  40, 255}, {-120, -60}, 1.0f},
                },
                .global_tint = {0.95f, 0.90f, 1.0f, 1.0f},
            };
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_packed_ubo",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            if (pso) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
                [enc setRenderPipelineState:pso];
                [enc setFragmentBytes:&u length:sizeof(u) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "63_packed_struct_ubo_align", rt, W, H);
            }
        }

        // ---- 64: 16x16 Threadgroup tiled matrix multiply ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_tg_matmul"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                float A[256], B[256];
                for (int i = 0; i < 256; ++i) {
                    A[i] = (float)((i % 7) - 3) * 0.25f;
                    B[i] = (float)(((i * 3) % 5) - 2) * 0.5f;
                }
                id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bC = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:bA offset:0 atIndex:0]; [ce setBuffer:bB offset:0 atIndex:1]; [ce setBuffer:bC offset:0 atIndex:2];
                [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "64_tg_shared_matmul", bC.contents, 256 * 4, "u32");
            }
        }

        // ---- 65: Threadgroup atomics histogram ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_tg_histogram"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                uint32_t vals[128];
                for (uint32_t i = 0; i < 128; ++i) vals[i] = (i * 13u + (i >> 2)) ^ 5u;
                uint32_t z[16] = {0};
                id<MTLBuffer> bi = [dev newBufferWithBytes:vals length:sizeof(vals) options:MTLResourceStorageModeShared];
                id<MTLBuffer> bo = [dev newBufferWithBytes:z length:sizeof(z) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "65_tg_atomics_histogram", bo.contents, sizeof(z), "u32");
            }
        }

        // ---- 66: Non-uniform dispatchThreads (53x37 with 8x8 TG) ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_nonuniform_grid"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            if (cpso) {
                id<MTLBuffer> bo = [dev newBufferWithLength:53 * 37 * 4 options:MTLResourceStorageModeShared];
                memset(bo.contents, 0, 53 * 37 * 4);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:bo offset:0 atIndex:0];
                [ce dispatchThreads:MTLSizeMake(53, 37, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                write_raw(out_dir, "66_compute_nonuniform_dispatch", bo.contents, 53 * 37 * 4, "u32");
            }
        }

        // ---- 67: Compute -> Render same-CB sync (vertex buffer + storage texture) ----
        {
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_gen_scene"];
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
            id<MTLTexture> ctex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> rpso = make_pso_w4(dev, lib, @"vs_from_compute", @"fs_sample_plain",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            if (cpso && rpso) {
                id<MTLBuffer> vb = [dev newBufferWithLength:3 * 16 options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpso];
                [ce setBuffer:vb offset:0 atIndex:0]; [ce setTexture:ctex atIndex:0];
                [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
                [ce endEncoding];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.1, 0.15, 1.0)];
                [enc setRenderPipelineState:rpso];
                [enc setVertexBuffer:vb offset:0 atIndex:0];
                [enc setFragmentTexture:ctex atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "67_compute_to_render_sync", rt, W, H);
            }
        }

        // ---- 68: Multi-pass depth+stencil persistence (LoadActionLoad across 2 render passes) ----
        {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float_Stencil8, 1, nil);
            MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
            dsd1.depthCompareFunction = MTLCompareFunctionLess; dsd1.depthWriteEnabled = YES;
            dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
            dsd1.backFaceStencil = dsd1.frontFaceStencil;
            id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];

            MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
            dsd2.depthCompareFunction = MTLCompareFunctionLess; dsd2.depthWriteEnabled = NO;
            dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
            dsd2.backFaceStencil = dsd2.frontFaceStencil;
            id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];
            if (pso && dss1 && dss2) {
                typedef struct { float p[4]; float c[4]; } MV;
                MV q1[6] = {
                    {{-0.7f,-0.7f,0.6f,1},{0.8f,0.2f,0.2f,1}}, {{ 0.7f,-0.7f,0.6f,1},{0.8f,0.2f,0.2f,1}}, {{ 0.7f, 0.7f,0.6f,1},{0.8f,0.2f,0.2f,1}},
                    {{-0.7f,-0.7f,0.6f,1},{0.8f,0.2f,0.2f,1}}, {{ 0.7f, 0.7f,0.6f,1},{0.8f,0.2f,0.2f,1}}, {{-0.7f, 0.7f,0.6f,1},{0.8f,0.2f,0.2f,1}},
                };
                MV q2[6] = {
                    {{-0.9f,-0.9f,0.3f,1},{0.1f,0.9f,0.4f,1}}, {{ 0.9f,-0.9f,0.9f,1},{0.1f,0.9f,0.4f,1}}, {{ 0.9f, 0.9f,0.9f,1},{0.1f,0.9f,0.4f,1}},
                    {{-0.9f,-0.9f,0.3f,1},{0.1f,0.9f,0.4f,1}}, {{ 0.9f, 0.9f,0.9f,1},{0.1f,0.9f,0.4f,1}}, {{-0.9f, 0.9f,0.3f,1},{0.1f,0.9f,0.4f,1}},
                };
                id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
                id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                // Pass 1: Clear + draw q1 at z=0.6 with stencil=5
                MTLRenderPassDescriptor *rp1 = make_rpd_clear(rt, 0.05, 0.05, 0.15, 1.0);
                rp1.depthAttachment.texture = ds; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
                rp1.stencilAttachment.texture = ds; rp1.stencilAttachment.loadAction = MTLLoadActionClear; rp1.stencilAttachment.storeAction = MTLStoreActionStore; rp1.stencilAttachment.clearStencil = 0;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss1]; [e1 setStencilReferenceValue:5];
                [e1 setVertexBuffer:b1 offset:0 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e1 endEncoding];
                // Pass 2: Load color + depth + stencil, draw sloped q2 where stencil==5 && z < 0.6
                MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp2.depthAttachment.texture = ds; rp2.depthAttachment.loadAction = MTLLoadActionLoad; rp2.depthAttachment.storeAction = MTLStoreActionDontCare;
                rp2.stencilAttachment.texture = ds; rp2.stencilAttachment.loadAction = MTLLoadActionLoad; rp2.stencilAttachment.storeAction = MTLStoreActionDontCare;
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:dss2]; [e2 setStencilReferenceValue:5];
                [e2 setVertexBuffer:b2 offset:0 atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                dump_tex2d_rgba8(out_dir, "68_stencil_render_clear_load", rt, W, H);
            }
        }
        } // end if (!only_filtered)

        if (!only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave5_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave6_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave7_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave8_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave9_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave10_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave11_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave12_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave13_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave14_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave15_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave16_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave17_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave18_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave19_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave20_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave21_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave22_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave23_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave24_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave25_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave26_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave27_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave28_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave29_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave30_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave31_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave32_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave33_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave34_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave35_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave36_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave37_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave39 && !only_wave40 && !only_wave41 && !only_wave42) run_wave38_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave40 && !only_wave41 && !only_wave42) run_wave39_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave41 && !only_wave42) run_wave40_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave42) run_wave41_tests(dev, queue, lib, out_dir, w_filter);
        if (!only_wave5 && !only_wave6 && !only_wave7 && !only_wave8 && !only_wave9 && !only_wave10 && !only_wave11 && !only_wave12 && !only_wave13 && !only_wave14 && !only_wave15 && !only_wave16 && !only_wave17 && !only_wave18 && !only_wave19 && !only_wave20 && !only_wave21 && !only_wave22 && !only_wave23 && !only_wave24 && !only_wave25 && !only_wave26 && !only_wave27 && !only_wave28 && !only_wave29 && !only_wave30 && !only_wave31 && !only_wave32 && !only_wave33 && !only_wave34 && !only_wave35 && !only_wave36 && !only_wave37 && !only_wave38 && !only_wave39 && !only_wave40 && !only_wave41) run_wave42_tests(dev, queue, lib, out_dir, w_filter);

        fprintf(stderr, "[metal_vk_diff] all tests finished -> %s\n", out_dir);
    }
    return 0;
}
