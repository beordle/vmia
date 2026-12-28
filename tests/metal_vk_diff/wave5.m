// Wave 5 differential tests (Tests 69..108, +40 subtests -> 120 total).
// Included by tests/metal_vk_diff/runner.m.

static void run_wave5_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                            const char *out_dir, const char *filter) {
    NSError *err = nil;
    #define WANT(name) (!filter || strncmp((name), filter, strlen(filter)) == 0)

    // ---- 69: Render directly to mip levels 1 and 2 ----
    if (WANT("69_rt_mip_level")) {
        id<MTLTexture> mip_tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64,
                                            MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 3, 1);
        id<MTLTexture> rt_out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso_w = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_const_col",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso_s = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_mip12",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_w && pso_s) {
            float c1[4] = {0.9f, 0.2f, 0.3f, 1.0f};
            float c2[4] = {0.2f, 0.8f, 0.9f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = make_rpd_clear(mip_tex, 0, 0, 0, 1);
            rp1.colorAttachments[0].level = 1;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso_w]; [e1 setFragmentBytes:c1 length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(mip_tex, 0, 0, 0, 1);
            rp2.colorAttachments[0].level = 2;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pso_w]; [e2 setFragmentBytes:c2 length:16 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];

            id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_out, 0, 0, 0, 1)];
            [e3 setRenderPipelineState:pso_s];
            [e3 setFragmentTexture:mip_tex atIndex:0]; [e3 setFragmentSamplerState:smp atIndex:0];
            [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e3 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "69_rt_mip_level", rt_out, W, H);
        }
    }

    // ---- 70: Render directly to all 6 cubemap faces ----
    if (WANT("70_rt_cube_faces")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt_out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso_w = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_const_col",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso_s = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_cube6",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (cube && pso_w && pso_s) {
            float cols[6][4] = {
                {1,0,0,1}, {0,1,0,1}, {0,0,1,1}, {1,1,0,1}, {1,0,1,1}, {0,1,1,1}
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int f = 0; f < 6; ++f) {
                MTLRenderPassDescriptor *rp = make_rpd_clear(cube, 0, 0, 0, 1);
                rp.colorAttachments[0].slice = (NSUInteger)f;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:pso_w]; [e setFragmentBytes:cols[f] length:16 atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            }
            id<MTLRenderCommandEncoder> es = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_out, 0, 0, 0, 1)];
            [es setRenderPipelineState:pso_s]; [es setFragmentTexture:cube atIndex:0]; [es setFragmentSamplerState:smp atIndex:0];
            [es drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [es endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "70_rt_cube_faces", rt_out, W, H);
        }
    }

    // ---- 71: Render directly to 2D array slices 0..3 ----
    if (WANT("71_rt_2d_array_slices")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt_out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso_w = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_const_col",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso_s = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_arr4",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (ta && pso_w && pso_s) {
            float cols[4][4] = {{0.9f,0.2f,0.1f,1}, {0.1f,0.9f,0.2f,1}, {0.1f,0.2f,0.9f,1}, {0.9f,0.8f,0.1f,1}};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int s = 0; s < 4; ++s) {
                MTLRenderPassDescriptor *rp = make_rpd_clear(ta, 0, 0, 0, 1);
                rp.colorAttachments[0].slice = (NSUInteger)s;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e setRenderPipelineState:pso_w]; [e setFragmentBytes:cols[s] length:16 atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            }
            id<MTLRenderCommandEncoder> es = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_out, 0, 0, 0, 1)];
            [es setRenderPipelineState:pso_s]; [es setFragmentTexture:ta atIndex:0]; [es setFragmentSamplerState:smp atIndex:0];
            [es drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [es endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "71_rt_2d_array_slices", rt_out, W, H);
        }
    }

    // ---- 72: sRGB RT alpha blending ----
    if (WANT("72_srgb_rt_alpha_blend")) {
        id<MTLTexture> rt_srgb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        d.fragmentFunction = [lib newFunctionWithName:@"fs_const_col"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm_sRGB;
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
        if (pso) {
            float fg[4] = {0.8f, 0.2f, 0.4f, 0.5f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_srgb, 0.1, 0.5, 0.8, 1.0)];
            [e setRenderPipelineState:pso]; [e setFragmentBytes:fg length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "72_srgb_rt_alpha_blend", rt_srgb, W, H);
        }
    }

    // ---- 73: Depth clamp vs depth clip ----
    if (WANT("73_depth_clamp_vs_clip")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        if (pso && dss) {
            typedef struct { float p[4]; float c[4]; } V;
            // Left tri z=-0.5 (clamped to 0 when Clamp, clipped away when Clip); Right tri z=1.5
            V t1[3] = {{{-0.9f,-0.8f,-0.5f,1},{1,0,0,1}}, {{-0.1f,-0.8f,-0.5f,1},{1,0,0,1}}, {{-0.5f,0.8f,-0.5f,1},{1,0,0,1}}};
            V t2[3] = {{{ 0.1f,-0.8f,-0.5f,1},{0,1,0,1}}, {{ 0.9f,-0.8f,-0.5f,1},{0,1,0,1}}, {{ 0.5f,0.8f,-0.5f,1},{0,1,0,1}}};
            id<MTLBuffer> b1 = [dev newBufferWithBytes:t1 length:sizeof(t1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:t2 length:sizeof(t2) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.2, 1.0);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            [e setDepthClipMode:MTLDepthClipModeClamp]; [e setVertexBuffer:b1 offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e setDepthClipMode:MTLDepthClipModeClip]; [e setVertexBuffer:b2 offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "73_depth_clamp_vs_clip", rt, W, H);
        }
    }

    // ---- 74: Wireframe triangle fill mode (Lines) ----
    if (WANT("74_wireframe_fill_lines")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (pso) {
            typedef struct { float p[4]; float c[4]; } V;
            // Axis-aligned quad made of 2 triangles -> horizontal/vertical edges avoid diagonal tie-breaks
            V q[6] = {
                {{-0.75f,-0.75f,0,1},{1,1,0,1}}, {{ 0.75f,-0.75f,0,1},{1,1,0,1}}, {{ 0.75f, 0.75f,0,1},{1,1,0,1}},
                {{-0.75f,-0.75f,0,1},{0,1,1,1}}, {{ 0.75f, 0.75f,0,1},{0,1,1,1}}, {{-0.75f, 0.75f,0,1},{0,1,1,1}},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0)];
            [e setRenderPipelineState:pso]; [e setTriangleFillMode:MTLTriangleFillModeLines];
            [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "74_wireframe_fill_lines", rt, W, H);
        }
    }

    // ---- 75: Occlusion query (Boolean + Counting) ----
    if (WANT("75_occlusion_query")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        if (pso && dss) {
            typedef struct { float p[4]; float c[4]; } V;
            // Occluder at z=0.3 covering whole screen; query 0 (z=0.2 visible), query 1 (z=0.8 occluded), query 2 (z=0.1 counting 16x16 quad)
            V occ[6] = {
                {{-1,-1,0.3f,1},{0.2f,0.2f,0.2f,1}}, {{1,-1,0.3f,1},{0.2f,0.2f,0.2f,1}}, {{1,1,0.3f,1},{0.2f,0.2f,0.2f,1}},
                {{-1,-1,0.3f,1},{0.2f,0.2f,0.2f,1}}, {{1, 1,0.3f,1},{0.2f,0.2f,0.2f,1}}, {{-1,1,0.3f,1},{0.2f,0.2f,0.2f,1}},
            };
            V vis[6] = {
                {{-0.25f,-0.25f,0.2f,1},{0,1,0,1}}, {{0.25f,-0.25f,0.2f,1},{0,1,0,1}}, {{0.25f,0.25f,0.2f,1},{0,1,0,1}},
                {{-0.25f,-0.25f,0.2f,1},{0,1,0,1}}, {{0.25f, 0.25f,0.2f,1},{0,1,0,1}}, {{-0.25f,0.25f,0.2f,1},{0,1,0,1}},
            };
            V hid[6] = {
                {{-0.25f,-0.25f,0.8f,1},{1,0,0,1}}, {{0.25f,-0.25f,0.8f,1},{1,0,0,1}}, {{0.25f,0.25f,0.8f,1},{1,0,0,1}},
                {{-0.25f,-0.25f,0.8f,1},{1,0,0,1}}, {{0.25f, 0.25f,0.8f,1},{1,0,0,1}}, {{-0.25f,0.25f,0.8f,1},{1,0,0,1}},
            };
            id<MTLBuffer> bo = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bv = [dev newBufferWithBytes:vis length:sizeof(vis) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bh = [dev newBufferWithBytes:hid length:sizeof(hid) options:MTLResourceStorageModeShared];
            id<MTLBuffer> qb = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
            memset(qb.contents, 0xFF, 32);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.visibilityResultBuffer = qb;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            [e setVertexBuffer:bo offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:0];
            [e setVertexBuffer:bv offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
            [e setVertexBuffer:bh offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
            [e setVertexBuffer:bv offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint64_t *res = (uint64_t *)qb.contents;
            uint32_t out_q[4] = { (uint32_t)(res[0] != 0), (uint32_t)(res[1] != 0), (uint32_t)(res[2] == 256), (uint32_t)(res[2]) };
            write_raw(out_dir, "75_occlusion_query", out_q, sizeof(out_q), "u32");
        }
    }

    // ---- 76: 32-bit indexed draw with 0xFFFFFFFF restart + negative baseVertex + baseInstance ----
    if (WANT("76_idx32_restart_neg_base")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_idx32_base", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (pso) {
            float verts[6 * 4] = {
                -0.8f, -0.6f, 0.2f, 0.9f,
                -0.4f, -0.6f, 0.5f, 0.8f,
                -0.6f,  0.6f, 0.8f, 0.3f,
                -0.3f, -0.6f, 0.9f, 0.2f,
                 0.1f, -0.6f, 0.4f, 0.7f,
                -0.1f,  0.6f, 0.3f, 0.9f,
            };
            // Indices shifted by +2 so baseVertex = -2 maps them back to 0..5
            uint32_t idx[7] = { 2, 3, 4, 0xFFFFFFFFu, 5, 6, 7 };
            id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.05, 1.0)];
            [e setRenderPipelineState:pso]; [e setVertexBuffer:vb offset:0 atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:7 indexType:MTLIndexTypeUInt32
                         indexBuffer:ib indexBufferOffset:0 instanceCount:2 baseVertex:-2 baseInstance:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "76_idx32_restart_neg_base", rt, W, H);
        }
    }

    // ---- 77: Dynamic viewport + scissor across 4 quadrants mid-pass ----
    if (WANT("77_multi_viewport_scissor")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_const_col",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (pso) {
            float cols[4][4] = {{1,0.2f,0.2f,1}, {0.2f,1,0.2f,1}, {0.2f,0.2f,1,1}, {1,1,0.2f,1}};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso];
            for (int q = 0; q < 4; ++q) {
                NSUInteger ox = (q & 1) ? 32 : 0, oy = (q & 2) ? 32 : 0;
                MTLViewport vp = {(double)ox, (double)oy, 32.0, 32.0, 0.0, 1.0};
                MTLScissorRect sc = {ox + 4, oy + 4, 24, 24};
                [e setViewport:vp]; [e setScissorRect:sc];
                [e setFragmentBytes:cols[q] length:16 atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "77_multi_viewport_scissor", rt, W, H);
        }
    }

    // ---- 78: Multi-encoder chain in ONE CB: Render1 -> Compute -> Blit -> Render2 ----
    if (WANT("78_multi_encoder_chain")) {
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt_out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso_r1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_math_builtins",
                                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLFunction> cfn = [lib newFunctionWithName:@"cs_rw_invert"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:cfn error:&err];
        id<MTLRenderPipelineState> pso_r2 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain",
                                                        MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_r1 && cpso && pso_r2) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:pso_r1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setTexture:t1 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:t1 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                      toTexture:t2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [bl endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt_out, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_r2]; [e2 setFragmentTexture:t2 atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "78_multi_encoder_chain", rt_out, W, H);
        }
    }

    // ---- 79: Sampler border colors (OpaqueBlack, OpaqueWhite, TransparentBlack) ----
    if (WANT("79_sampler_border_colors")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16 * 16 * 4];
        fill_pattern_rgba8(px, 16, 16, 7);
        [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd.borderColor = MTLSamplerBorderColorOpaqueBlack;      id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd];
        sd.borderColor = MTLSamplerBorderColorOpaqueWhite;      id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd];
        sd.borderColor = MTLSamplerBorderColorTransparentBlack; id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_border3",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tex atIndex:0];
            [e setFragmentSamplerState:s0 atIndex:0]; [e setFragmentSamplerState:s1 atIndex:1]; [e setFragmentSamplerState:s2 atIndex:2];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "79_sampler_border_colors", rt, W, H);
        }
    }

    // ---- 80: Sampler lodMinClamp / lodMaxClamp ----
    if (WANT("80_sampler_lod_clamps")) {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t mcols[4][4] = {{255,0,0,255}, {0,255,0,255}, {0,0,255,255}, {255,255,0,255}};
        for (int lv = 0; lv < 4; ++lv) {
            uint32_t dim = 32u >> lv;
            uint8_t *buf = (uint8_t *)malloc(dim * dim * 4);
            for (uint32_t i = 0; i < dim * dim; ++i) memcpy(buf + i * 4, mcols[lv], 4);
            [tex replaceRegion:MTLRegionMake2D(0, 0, dim, dim) mipmapLevel:(NSUInteger)lv withBytes:buf bytesPerRow:dim * 4];
            free(buf);
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.lodMinClamp = 1.0f; sd.lodMaxClamp = 2.0f;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_lod",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "80_sampler_lod_clamps", rt, W, H);
        }
    }

    // ---- 81: Texture3D compute write + fragment sample ----
    if (WANT("81_tex3d_compute_write")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8;
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> vol = [dev newTextureWithDescriptor:td];
        id<MTLFunction> cfn = [lib newFunctionWithName:@"cs_write_tex3d"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:cfn error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> rpso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_3d",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (vol && cpso && rpso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setTexture:vol atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(2, 2, 2) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)]; [ce endEncoding];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:rpso]; [e setFragmentTexture:vol atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "81_tex3d_compute_write", rt, W, H);
        }
    }

    // ---- 82: Texture2D array compute read_write + fragment sample ----
    if (WANT("82_tex2d_array_compute_rw")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (int s = 0; s < 4; ++s) {
            fill_pattern_rgba8(px, 16, 16, (uint32_t)(s + 1));
            [ta replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:(NSUInteger)s withBytes:px bytesPerRow:64 bytesPerImage:16*64];
        }
        id<MTLFunction> cfn = [lib newFunctionWithName:@"cs_rw_tex2d_array"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:cfn error:&err];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> rpso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_arr4",
                                                      MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (ta && cpso && rpso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setTexture:ta atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(2, 2, 4) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:rpso]; [e setFragmentTexture:ta atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "82_tex2d_array_compute_rw", rt, W, H);
        }
    }

    // ---- 83: Signed integer texture read & RGBA8Sint RT ----
    if (WANT("83_tex_int_sint_read_rt")) {
        id<MTLTexture> ts = make_tex2d(dev, MTLPixelFormatRGBA8Sint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t spx[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                spx[i+0] = (int8_t)(x * 12 - 90); spx[i+1] = (int8_t)(y * 12 - 90);
                spx[i+2] = (int8_t)((x - y) * 6); spx[i+3] = 50;
            }
        [ts replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:spx bytesPerRow:64];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Sint, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sint_rt",
                                                     MTLPixelFormatRGBA8Sint, MTLPixelFormatInvalid, 1, nil);
        if (pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 0)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:ts atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "83_tex_int_sint_read_rt", rt, W, H);
        }
    }

    // ---- 84: R32Uint + RG32Uint render targets ----
    if (WANT("84_tex_r32u_rg32u_rt")) {
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR32Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG32Uint, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> p0 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_r32u_write",
                                                    MTLPixelFormatR32Uint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> p1 = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_r32u_write",
                                                    MTLPixelFormatRG32Uint, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pv = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_u32_vis",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (p0 && p1 && pv) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t0, 0, 0, 0, 0)];
            [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t1, 0, 0, 0, 0)];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> ev = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [ev setRenderPipelineState:pv]; [ev setFragmentTexture:t0 atIndex:0]; [ev setFragmentTexture:t1 atIndex:1];
            [ev drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [ev endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "84_tex_r32u_rg32u_rt", rt, W, H);
        }
    }

    // ---- 85: Blit copyFromTexture sub-mip & sub-slice ----
    if (WANT("85_blit_sub_mip_slice")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 2; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px16[16 * 16 * 4];
        fill_pattern_rgba8(px16, 16, 16, 19);
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:1 slice:1 withBytes:px16 bytesPerRow:64 bytesPerImage:16*64];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_plain",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (src && dst && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:src sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                      toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [bl endEncoding];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:dst atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "85_blit_sub_mip_slice", rt, W, H);
        }
    }

    // ---- 86: Blit 3D texture sub-volume copy ----
    if (WANT("86_blit_3d_tex_copy")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8;
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> s3 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> d3 = [dev newTextureWithDescriptor:td];
        uint8_t vsrc[8*8*8*4], vdst[8*8*8*4];
        memset(vdst, 0x20, sizeof(vdst));
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int i = ((z * 8 + y) * 8 + x) * 4;
                    vsrc[i+0] = (uint8_t)(x * 32); vsrc[i+1] = (uint8_t)(y * 32); vsrc[i+2] = (uint8_t)(z * 32); vsrc[i+3] = 255;
                    vdst[i+3] = 255;
                }
        [s3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:vsrc bytesPerRow:32 bytesPerImage:256];
        [d3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:vdst bytesPerRow:32 bytesPerImage:256];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_3d",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (s3 && d3 && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:s3 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2, 2, 2) sourceSize:MTLSizeMake(4, 4, 4)
                      toTexture:d3 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(1, 1, 1)];
            [bl endEncoding];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e setFragmentTexture:d3 atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "86_blit_3d_tex_copy", rt, W, H);
        }
    }

    // ---- 87: Compute dynamic threadgroup memory (setThreadgroupMemoryLength) ----
    if (WANT("87_comp_dyn_tg_mem")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_dyn_tg_reduce"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            uint32_t inv[128];
            for (uint32_t i = 0; i < 128; ++i) inv[i] = i + 1u;
            id<MTLBuffer> bi = [dev newBufferWithBytes:inv length:sizeof(inv) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bo = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso];
            [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce setThreadgroupMemoryLength:32 * sizeof(uint32_t) atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "87_comp_dyn_tg_mem", bo.contents, 16, "u32");
        }
    }

    // ---- 88: Compute setBytes + setBufferOffset ----
    if (WANT("88_comp_set_bytes_offset")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_bytes_offset"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            uint32_t inv[64];
            for (uint32_t i = 0; i < 64; ++i) inv[i] = i * 11u + 5u;
            uint32_t params[4] = { 7u, 13u, 0xFFFFu, 0u };
            id<MTLBuffer> bi = [dev newBufferWithBytes:inv length:sizeof(inv) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bo = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso];
            [ce setBytes:params length:sizeof(params) atIndex:0];
            [ce setBuffer:bi offset:0 atIndex:1];
            [ce setBufferOffset:64 atIndex:1]; // start at inv[16]
            [ce setBuffer:bo offset:0 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "88_comp_set_bytes_offset", bo.contents, 32 * 4, "u32");
        }
    }

    // ---- 89: 3D compute grid & builtins ----
    if (WANT("89_comp_3d_grid_builtins")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_3d_builtins"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            uint32_t total = (3 * 2) * (2 * 2) * (4 * 2); // 192 threads
            id<MTLBuffer> bo = [dev newBufferWithLength:total * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:bo offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(3, 2, 4) threadsPerThreadgroup:MTLSizeMake(2, 2, 2)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "89_comp_3d_grid_builtins", bo.contents, total * 4, "u32");
        }
    }

    // ---- 90: int4 / uint4 vector arithmetic in compute ----
    if (WANT("90_comp_int4_vec_math")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_int4_vec_math"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            int32_t a[32 * 4], b[32 * 4];
            for (int i = 0; i < 32 * 4; ++i) { a[i] = (i - 64) * 19; b[i] = (i - 40) * -13 + 7; }
            id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(a) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso];
            [ce setBuffer:ba offset:0 atIndex:0]; [ce setBuffer:bb offset:0 atIndex:1]; [ce setBuffer:bo offset:0 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "90_comp_int4_vec_math", bo.contents, sizeof(a), "u32");
        }
    }

    // ---- 91: half4 load, math, and store ----
    if (WANT("91_comp_half4_math_store")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_half4_rw"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            uint16_t inh[32 * 4];
            uint16_t vals[4] = { 0x3400, 0x3800, 0x3A00, 0x3C00 }; // 0.25, 0.5, 0.75, 1.0
            for (int i = 0; i < 32 * 4; ++i) inh[i] = vals[(i + (i >> 2)) & 3];
            id<MTLBuffer> bi = [dev newBufferWithBytes:inh length:sizeof(inh) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(inh) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso];
            [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "91_comp_half4_math_store", bo.contents, sizeof(inh), "u8");
        }
    }

    // ---- 92: All pack/unpack builtins ----
    if (WANT("92_comp_pack_unpack_all")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_pack_unpack"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            float inf[32 * 4];
            for (int i = 0; i < 32 * 4; ++i) inf[i] = (float)((i * 17) % 101) / 100.0f;
            id<MTLBuffer> bi = [dev newBufferWithBytes:inf length:sizeof(inf) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bo = [dev newBufferWithLength:32 * 16 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso];
            [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "92_comp_pack_unpack_all", bo.contents, 32 * 16, "u8");
        }
    }

    // ---- 93: Sub-word stores (uchar4 + short2) ----
    if (WANT("93_comp_byte_short_store")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_subword_store"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            uint32_t inu[32];
            for (uint32_t i = 0; i < 32; ++i) inu[i] = i * 0x010307u + 0x112233u;
            id<MTLBuffer> bi = [dev newBufferWithBytes:inu length:sizeof(inu) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b8 = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
            id<MTLBuffer> b16 = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso];
            [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:b8 offset:0 atIndex:1]; [ce setBuffer:b16 offset:0 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint32_t comb[64];
            memcpy(comb, b8.contents, 128); memcpy(comb + 32, b16.contents, 128);
            write_raw(out_dir, "93_comp_byte_short_store", comb, sizeof(comb), "u32");
        }
    }

    // ---- 94: Signed atomic_int min/max/sub ----
    if (WANT("94_comp_atomic_signed_minmax")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_atomic_signed"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            int32_t ins[64];
            for (int i = 0; i < 64; ++i) ins[i] = (i - 32) * 17;
            int32_t init[4] = { 100000, -100000, 50000, 0 };
            id<MTLBuffer> bi = [dev newBufferWithBytes:ins length:sizeof(ins) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bo = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso];
            [ce setBuffer:bi offset:0 atIndex:0]; [ce setBuffer:bo offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "94_comp_atomic_signed_minmax", bo.contents, 16, "u32");
        }
    }

    // ---- 95: Mixed struct array read-modify-write ----
    if (WANT("95_comp_struct_array_stride")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_particle_rmw"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            typedef struct { float pos[3]; float pad0; float mass; uint32_t flags; uint16_t vel[2]; uint32_t pad1; } PCPU;
            PCPU ps[16];
            memset(ps, 0, sizeof(ps));
            for (int i = 0; i < 16; ++i) {
                ps[i].pos[0] = (float)i * 0.5f; ps[i].pos[1] = (float)i * -0.25f; ps[i].pos[2] = 1.0f;
                ps[i].mass = 2.0f; ps[i].flags = 0x100u + (uint32_t)i;
                ps[i].vel[0] = 0x3800; ps[i].vel[1] = 0xBC00; // 0.5h, -1.0h
            }
            id<MTLBuffer> bp = [dev newBufferWithBytes:ps length:sizeof(ps) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpso]; [ce setBuffer:bp offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "95_comp_struct_array_stride", bp.contents, sizeof(ps), "u8");
        }
    }

    // ---- 96: Compute1 -> Blit copyFromBuffer -> Compute2 in ONE CB ----
    if (WANT("96_comp_chained_blit_buf")) {
        id<MTLFunction> fn = [lib newFunctionWithName:@"cs_add_const"];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (cpso) {
            uint32_t init[32];
            for (uint32_t i = 0; i < 32; ++i) init[i] = i + 1u;
            id<MTLBuffer> b0 = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b1 = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b3 = [dev newBufferWithLength:sizeof(init) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
            [c1 setComputePipelineState:cpso]; [c1 setBuffer:b0 offset:0 atIndex:0]; [c1 setBuffer:b1 offset:0 atIndex:1];
            [c1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [c1 endEncoding];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromBuffer:b1 sourceOffset:0 toBuffer:b2 destinationOffset:0 size:sizeof(init)]; [bl endEncoding];
            id<MTLComputeCommandEncoder> c2 = [cb computeCommandEncoder];
            [c2 setComputePipelineState:cpso]; [c2 setBuffer:b2 offset:0 atIndex:0]; [c2 setBuffer:b3 offset:0 atIndex:1];
            [c2 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [c2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            write_raw(out_dir, "96_comp_chained_blit_buf", b3.contents, sizeof(init), "u32");
        }
    }

    // ---- 97..105: Fullscreen fragment shader language tests ----
    struct { const char *name; NSString *fs; } fs_tests[] = {
        { "97_noninline_helper_fn",       @"fs_noinline_call" },
        { "98_vec_bool_any_all_select",    @"fs_bool_classify" },
        { "99_step_smoothstep_mix_clamp",  @"fs_interp_builtins" },
        { "100_geom_reflect_refract_cross",@"fs_geom_builtins" },
        { "101_atan2_sinpi_cospi",         @"fs_trig_pi" },
        { "102_vec_swizzle_dynamic_idx",   @"fs_vec_dyn_idx" },
        { "103_local_array_dyn_idx",       @"fs_local_arr_dyn" },
        { "104_const_lut_vec4",            @"fs_const_lut" },
        { "105_deep_loop_continue_phi",    @"fs_deep_loop_phi" },
    };
    for (size_t ti = 0; ti < sizeof(fs_tests) / sizeof(fs_tests[0]); ++ti) {
        if (!WANT(fs_tests[ti].name)) continue;
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", fs_tests[ti].fs,
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        if (pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, fs_tests[ti].name, rt, W, H);
        }
    }

    // ---- 106: Multi-type function constants + is_function_constant_defined ----
    if (WANT("106_func_const_vec_struct")) {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_val = true; int32_t i_val = 4; float f_val = 0.65f;
        [fcv setConstantValue:&b_val type:MTLDataTypeBool atIndex:10];
        [fcv setConstantValue:&i_val type:MTLDataTypeInt atIndex:11];
        [fcv setConstantValue:&f_val type:MTLDataTypeFloat atIndex:12];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_multi" constantValues:fcv error:&err];
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        d.fragmentFunction = fs;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = fs ? [dev newRenderPipelineStateWithDescriptor:d error:&err] : nil;
        if (pso) {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e setRenderPipelineState:pso]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "106_func_const_vec_struct", rt, W, H);
        }
    }

    // ---- 107: Depth bias slopeScale + clamp ----
    if (WANT("107_depth_bias_slope_clamp")) {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_tri_list", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        if (pso && dss) {
            typedef struct { float p[4]; float c[4]; } V;
            // Coplanar sloped quads: quad 1 red, quad 2 green with negative depth bias -> green wins!
            V q1[6] = {
                {{-0.8f,-0.8f,0.2f,1},{0.9f,0.1f,0.1f,1}}, {{ 0.8f,-0.8f,0.8f,1},{0.9f,0.1f,0.1f,1}}, {{ 0.8f, 0.8f,0.8f,1},{0.9f,0.1f,0.1f,1}},
                {{-0.8f,-0.8f,0.2f,1},{0.9f,0.1f,0.1f,1}}, {{ 0.8f, 0.8f,0.8f,1},{0.9f,0.1f,0.1f,1}}, {{-0.8f, 0.8f,0.2f,1},{0.9f,0.1f,0.1f,1}},
            };
            V q2[6] = {
                {{-0.6f,-0.6f,0.275f,1},{0.1f,0.9f,0.2f,1}}, {{ 0.6f,-0.6f,0.725f,1},{0.1f,0.9f,0.2f,1}}, {{ 0.6f, 0.6f,0.725f,1},{0.1f,0.9f,0.2f,1}},
                {{-0.6f,-0.6f,0.275f,1},{0.1f,0.9f,0.2f,1}}, {{ 0.6f, 0.6f,0.725f,1},{0.1f,0.9f,0.2f,1}}, {{-0.6f, 0.6f,0.275f,1},{0.1f,0.9f,0.2f,1}},
            };
            id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso]; [e setDepthStencilState:dss];
            [e setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
            [e setVertexBuffer:b1 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e setDepthBias:-2.0f slopeScale:-2.0f clamp:0.0f];
            [e setVertexBuffer:b2 offset:0 atIndex:0]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "107_depth_bias_slope_clamp", rt, W, H);
        }
    }

    // ---- 108: 2-target MRT with BlendColor + Min/Max ops + R|B|A writeMask ----
    if (WANT("108_color_mask_mrt_blend_const")) {
        id<MTLTexture> r0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> r1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> out_t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        d.fragmentFunction = [lib newFunctionWithName:@"fs_mrt"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.colorAttachments[1].blendingEnabled = YES;
        d.colorAttachments[1].rgbBlendOperation = MTLBlendOperationMax;
        d.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        d.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[1].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue | MTLColorWriteMaskAlpha;
        id<MTLRenderPipelineState> pm = [dev newRenderPipelineStateWithDescriptor:d error:&err];
        id<MTLRenderPipelineState> pc = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_combine_2tex",
                                                    MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pm && pc) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = r0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.6, 0.5, 0.7, 1.0);
            rp.colorAttachments[1].texture = r1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore; rp.colorAttachments[1].clearColor = MTLClearColorMake(0.2, 0.8, 0.3, 1.0);
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp];
            [e1 setRenderPipelineState:pm]; [e1 setBlendColorRed:0.7f green:0.4f blue:0.5f alpha:1.0f];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(out_t, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pc]; [e2 setFragmentTexture:r0 atIndex:0]; [e2 setFragmentTexture:r1 atIndex:1];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "108_color_mask_mrt_blend_const", out_t, W, H);
        }
    }

    #undef WANT
}
