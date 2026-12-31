// Wave 139 (P5 #17): Inline constexpr sampler border_color, VS/CS inline samplers, coord::pixel,
// separate front/back stencil ref, constant blend color, multi-viewport/scissor (+8 tests)
// 1. Fragment constexpr sampler border_color (opaque_white / opaque_black / transparent_black) + slot dedup -> u8x4
// 2. Shadow map constexpr sampler(clamp_to_border, border_color::opaque_white, compare_func::less) -> u8x4
// 3. Vertex shader constexpr sampler(clamp_to_border, border_color::opaque_white) heightmap fetch -> u8x4
// 4. Compute shader constexpr sampler(border_color::opaque_white + opaque_black + depth compare) -> bit-exact u32
// 5. Fragment constexpr sampler(coord::pixel, clamp_to_edge, filter::nearest) -> u8x4
// 6. Separate front/back stencil reference values (setStencilFrontReferenceValue:backReferenceValue:) -> u8x4
// 7. Constant blend color (setBlendColorRed:green:blue:alpha: + BlendColor/OneMinusBlendColor/BlendAlpha) -> u8x4
// 8. Multi-viewport + multi-scissor (setViewports:count:4 + setScissorRects:count:4 + [[viewport_array_index]]) -> u8x4

static int w139_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static id<MTLTexture> w139_make_checker(id<MTLDevice> dev) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:16 height:16 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    uint8_t px[16 * 16 * 4];
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            uint8_t *p = &px[(y * 16 + x) * 4];
            p[0] = (uint8_t)(40 + x * 12);
            p[1] = (uint8_t)(40 + y * 12);
            p[2] = ((x ^ y) & 4) ? 200 : 60;
            p[3] = 180;
        }
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
    return tex;
}

static void run_wave139_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: Fragment constexpr sampler border_color (opaque_white / opaque_black / transparent_black) ----
    if (w139_match(filter, "w139_01_constexpr_border_opaque_white_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w139_border_colors"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert fq[4] = {
            {{-1, -1, 0}, {0, 1, 0}}, {{1, -1, 0}, {1, 1, 0}},
            {{-1,  1, 0}, {0, 0, 0}}, {{1,  1, 0}, {1, 0, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> tex = w139_make_checker(dev);
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:tex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w139_01_constexpr_border_opaque_white_3d", 4);
    }

    // ---- Test 2: Shadow map constexpr sampler(clamp_to_border, border_color::opaque_white, compare_func::less) ----
    if (w139_match(filter, "w139_02_shadow_border_opaque_white_pcf_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w139_shadow_border_white"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert fullOcc[4] = {
            {{-1, -1, 0.25f}, {0,0,0}}, {{1, -1, 0.25f}, {0,0,0}},
            {{-1,  1, 0.25f}, {0,0,0}}, {{1,  1, 0.25f}, {0,0,0}},
        };
        W128Vert fq[4] = {
            {{-1, -1, 0}, {0, 1, 0}}, {{1, -1, 0}, {1, 1, 0}},
            {{-1,  1, 0}, {0, 0, 0}}, {{1,  1, 0}, {1, 0, 0}},
        };
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:fullOcc length:sizeof(fullOcc) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dt;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:pso1];
        [enc1 setDepthStencilState:dss];
        [enc1 setVertexBuffer:vbOcc offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [enc2 setFragmentTexture:dt atIndex:0];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w139_02_shadow_border_opaque_white_pcf_3d", 4);
    }

    // ---- Test 3: Vertex shader constexpr sampler(border_color::opaque_white) heightmap fetch ----
    if (w139_match(filter, "w139_03_vertex_constexpr_sampler_heightmap_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w139_vtx_inline_smp"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        // Two quads: left samples inside [0.25, 0.75], right samples outside (1.5, 1.5) -> border white (1,1,1)
        W128Vert tris[12] = {
            {{-0.875f, -0.75f, 0}, {0.25f, 0.25f, 0}}, {{-0.125f, -0.75f, 0}, {0.75f, 0.25f, 0}}, {{-0.125f, 0.75f, 0}, {0.75f, 0.75f, 0}},
            {{-0.875f, -0.75f, 0}, {0.25f, 0.25f, 0}}, {{-0.125f,  0.75f, 0}, {0.75f, 0.75f, 0}}, {{-0.875f, 0.75f, 0}, {0.25f, 0.75f, 0}},
            {{ 0.125f, -0.75f, 0}, {1.50f, 1.50f, 0}}, {{ 0.875f, -0.75f, 0}, {1.50f, 1.50f, 0}}, {{ 0.875f, 0.75f, 0}, {1.50f, 1.50f, 0}},
            {{ 0.125f, -0.75f, 0}, {1.50f, 1.50f, 0}}, {{ 0.875f,  0.75f, 0}, {1.50f, 1.50f, 0}}, {{ 0.125f, 0.75f, 0}, {1.50f, 1.50f, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLTexture> tex = w139_make_checker(dev);
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.2, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexTexture:tex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w139_03_vertex_constexpr_sampler_heightmap_3d", 4);
    }

    // ---- Test 4: Compute shader constexpr sampler (border_color::opaque_white + opaque_black + depth compare) ----
    if (w139_match(filter, "w139_04_compute_constexpr_sampler_border_3d")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w139_comp_inline_smp"] error:&err];
        id<MTLTexture> tex = w139_make_checker(dev);

        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoD = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        W128Vert occ[4] = {{{-1,-1,0.3f},{0,0,0}}, {{1,-1,0.3f},{0,0,0}}, {{-1,1,0.3f},{0,0,0}}, {{1,1,0.3f},{0,0,0}}};
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dt;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [enc1 setRenderPipelineState:psoD];
        [enc1 setDepthStencilState:dss];
        [enc1 setVertexBuffer:vbOcc offset:0 atIndex:0];
        [enc1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc1 endEncoding];

        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:pso];
        [cenc setTexture:tex atIndex:0];
        [cenc setTexture:dt atIndex:1];
        [cenc setBuffer:bOut offset:0 atIndex:0];
        [cenc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [cenc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w139_04_compute_constexpr_sampler_border_3d", bOut, 16);
    }

    // ---- Test 5: Fragment constexpr sampler(coord::pixel, clamp_to_edge, filter::nearest) ----
    if (w139_match(filter, "w139_05_constexpr_coord_pixel_nearest_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w139_coord_pixel"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert fq[4] = {
            {{-1, -1, 0}, {0, 1, 0}}, {{1, -1, 0}, {1, 1, 0}},
            {{-1,  1, 0}, {0, 0, 0}}, {{1,  1, 0}, {1, 0, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> tex = w139_make_checker(dev);
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:tex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w139_05_constexpr_coord_pixel_nearest_3d", 4);
    }

    // ---- Test 6: Separate front/back stencil reference values ----
    if (w139_match(filter, "w139_06_separate_stencil_front_back_ref_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLStencilDescriptor *sf1 = [MTLStencilDescriptor new];
        sf1.stencilCompareFunction = MTLCompareFunctionAlways;
        sf1.depthStencilPassOperation = MTLStencilOperationReplace;
        MTLStencilDescriptor *sb1 = [MTLStencilDescriptor new];
        sb1.stencilCompareFunction = MTLCompareFunctionAlways;
        sb1.depthStencilPassOperation = MTLStencilOperationReplace;
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil = sf1;
        dsd1.backFaceStencil = sb1;
        id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dsd1];

        MTLStencilDescriptor *sf2 = [MTLStencilDescriptor new];
        sf2.stencilCompareFunction = MTLCompareFunctionEqual;
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil = sf2;
        dsd2.backFaceStencil = sf2;
        id<MTLDepthStencilState> dssTest = [dev newDepthStencilStateWithDescriptor:dsd2];

        MTLTextureDescriptor *dsDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:NO];
        dsDesc.usage = MTLTextureUsageRenderTarget;
        dsDesc.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsDesc];
        id<MTLTexture> rt = w128_make_rt(dev);

        // Left tri: CCW (front) writes front ref=3; Right tri: CW (back) writes back ref=7
        W128Vert tris[6] = {
            {{-0.875f, -0.75f, 0}, {0.3f, 0.3f, 0.3f}}, {{-0.125f, -0.75f, 0}, {0.3f, 0.3f, 0.3f}}, {{-0.50f, 0.75f, 0}, {0.3f, 0.3f, 0.3f}},
            {{ 0.125f, -0.75f, 0}, {0.3f, 0.3f, 0.3f}}, {{ 0.50f,   0.75f, 0}, {0.3f, 0.3f, 0.3f}}, {{ 0.875f, -0.75f, 0}, {0.3f, 0.3f, 0.3f}},
        };
        W128Vert fqGreen[4] = {{{-1,-1,0},{0.1f,0.9f,0.2f}}, {{1,-1,0},{0.1f,0.9f,0.2f}}, {{-1,1,0},{0.1f,0.9f,0.2f}}, {{1,1,0},{0.1f,0.9f,0.2f}}};
        W128Vert fqBlue[4]  = {{{-1,-1,0},{0.2f,0.4f,1.0f}}, {{1,-1,0},{0.2f,0.4f,1.0f}}, {{-1,1,0},{0.2f,0.4f,1.0f}}, {{1,1,0},{0.2f,0.4f,1.0f}}};
        id<MTLBuffer> vbT = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbG = [dev newBufferWithBytes:fqGreen length:sizeof(fqGreen) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbB = [dev newBufferWithBytes:fqBlue length:sizeof(fqBlue) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dsTex;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.stencilAttachment.texture = dsTex;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 0;
        rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc setDepthStencilState:dssWrite];
        [enc setStencilFrontReferenceValue:3 backReferenceValue:7];
        [enc setVertexBuffer:vbT offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];

        [enc setDepthStencilState:dssTest];
        [enc setStencilReferenceValue:3];
        [enc setVertexBuffer:vbG offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];

        [enc setStencilReferenceValue:7];
        [enc setVertexBuffer:vbB offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w139_06_separate_stencil_front_back_ref_3d", 4);
    }

    // ---- Test 7: Constant blend color (setBlendColorRed:green:blue:alpha:) ----
    if (w139_match(filter, "w139_07_blend_color_constant_factor_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha;
        rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert qL[4] = {{{-0.875f,-0.875f,0},{1.0f,0.2f,0.8f}}, {{-0.125f,-0.875f,0},{1.0f,0.2f,0.8f}}, {{-0.875f,0.875f,0},{1.0f,0.2f,0.8f}}, {{-0.125f,0.875f,0},{1.0f,0.2f,0.8f}}};
        W128Vert qR[4] = {{{ 0.125f,-0.875f,0},{0.2f,1.0f,0.4f}}, {{ 0.875f,-0.875f,0},{0.2f,1.0f,0.4f}}, {{ 0.125f,0.875f,0},{0.2f,1.0f,0.4f}}, {{ 0.875f,0.875f,0},{0.2f,1.0f,0.4f}}};
        id<MTLBuffer> vbL = [dev newBufferWithBytes:qL length:sizeof(qL) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbR = [dev newBufferWithBytes:qR length:sizeof(qR) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.4, 0.5, 0.6, 0.5);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setBlendColorRed:0.75f green:0.25f blue:0.50f alpha:0.60f];
        [enc setVertexBuffer:vbL offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setBlendColorRed:0.25f green:0.80f blue:0.10f alpha:0.90f];
        [enc setVertexBuffer:vbR offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w139_07_blend_color_constant_factor_3d", 4);
    }

    // ---- Test 8: Multi-viewport + multi-scissor + [[viewport_array_index]] ----
    if (w139_match(filter, "w139_08_multi_viewport_scissor_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w139_multi_vp"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert fq[4] = {
            {{-1, -1, 0}, {1, 1, 1}}, {{1, -1, 0}, {1, 1, 1}},
            {{-1,  1, 0}, {1, 1, 1}}, {{1,  1, 0}, {1, 1, 1}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        MTLViewport vps[4] = {
            {0,  0,  32, 32, 0.0, 1.0},
            {32, 0,  32, 32, 0.0, 1.0},
            {0,  32, 32, 32, 0.0, 1.0},
            {32, 32, 32, 32, 0.0, 1.0},
        };
        MTLScissorRect scs[4] = {
            {4,  4,  24, 24},
            {36, 4,  20, 24},
            {4,  36, 24, 20},
            {38, 38, 18, 18},
        };

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.08, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setViewports:vps count:4];
        [enc setScissorRects:scs count:4];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w139_08_multi_viewport_scissor_3d", 4);
    }
}
