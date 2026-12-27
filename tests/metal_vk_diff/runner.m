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

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s <shaders.metallib> <out_dir>\n", argv[0]);
            return 2;
        }
        const char *lib_path = argv[1];
        const char *out_dir = argv[2];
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

        fprintf(stderr, "[metal_vk_diff] all tests finished -> %s\n", out_dir);
    }
    return 0;
}
