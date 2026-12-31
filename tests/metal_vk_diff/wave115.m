// Wave 115: P2 #2 — Linear Buffer-Backed Textures, MTLHeap, Fence/Event Sync & Dynamic Buffer Offsets (+6 tests)

static void run_wave115_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.78f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.7f, 2.2f, 3.4f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);
    id<MTLDepthStencilState> dss_less = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

    // ---- 01: Linear Buffer-Backed Texture (non-zero offset + padded bytesPerRow) CPU Write -> 3D Cube ----
    {
        NSUInteger bpr = [dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm];
        if (bpr < 256) bpr = 256;
        NSUInteger off = bpr;
        id<MTLBuffer> buf = [dev newBufferWithLength:off + bpr * 32 options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, off + bpr * 32);
        uint8_t *base = (uint8_t *)buf.contents + off;
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int ck = ((x / 4) ^ (y / 4)) & 1;
                uint8_t *p = base + (size_t)y * bpr + (size_t)x * 4;
                p[0] = ck ? 245 : 40;
                p[1] = ck ? 190 : 120;
                p[2] = ck ? 55  : 235;
                p[3] = 255;
            }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> linTex = [buf newTextureWithDescriptor:td offset:off bytesPerRow:bpr];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_tex2d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.35f, 1.35f, 1.35f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:linTex atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w115_01_linear_buf_tex_cpu_write_sample_3d", rt, W, H);
    }

    // ---- 02: Render 3D Sphere INTO Linear Buffer-Backed Texture -> Read Directly from MTLBuffer.contents ----
    {
        NSUInteger bpr = [dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm];
        if (bpr < (NSUInteger)W * 4) bpr = ((NSUInteger)W * 4 + 255) & ~255ul;
        NSUInteger off = bpr;
        id<MTLBuffer> buf = [dev newBufferWithLength:off + bpr * (NSUInteger)H options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, off + bpr * (NSUInteger)H);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> linRt = [buf newTextureWithDescriptor:td offset:off bytesPerRow:bpr];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = linRt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 0.30f, 0.85f, 0.65f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];

        // Read directly from backing MTLBuffer.contents (without getBytes: on texture)!
        uint8_t packed[W * H * 4];
        const uint8_t *src = (const uint8_t *)buf.contents + off;
        for (int y = 0; y < H; ++y) memcpy(packed + (size_t)y * W * 4, src + (size_t)y * bpr, W * 4);
        write_bin(out_dir, "w115_02_linear_buf_tex_render_target_readback_3d", "u8x4", packed, sizeof(packed));
    }

    // ---- 03: MTLHeap Sub-Allocation (Heap Buffer + Heap Texture + Heap RT) ----
    {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 1024 * 1024;
        hd.storageMode = MTLStorageModeShared;
        hd.cpuCacheMode = MTLCPUCacheModeDefaultCache;
        hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];

        id<MTLBuffer> hVb = [heap newBufferWithLength:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
        memcpy(hVb.contents, sphV, (size_t)sphNv * sizeof(W96VertHost));
        MTLTextureDescriptor *tdSrc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        tdSrc.usage = MTLTextureUsageShaderRead; tdSrc.storageMode = MTLStorageModeShared;
        id<MTLTexture> hTex = [heap newTextureWithDescriptor:tdSrc];
        uint8_t px[32 * 32 * 4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int ck = ((x / 4) ^ (y / 4)) & 1;
                int i = (y * 32 + x) * 4;
                px[i+0] = ck ? 235 : 55; px[i+1] = ck ? 75 : 220; px[i+2] = ck ? 165 : 230; px[i+3] = 255;
            }
        [hTex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:32 * 4];

        MTLTextureDescriptor *tdRt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        tdRt.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; tdRt.storageMode = MTLStorageModeShared;
        id<MTLTexture> hRt = [heap newTextureWithDescriptor:tdRt];
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_tex2d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = hRt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:hVb offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:hTex atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w115_03_mtlheap_buffer_and_texture_3d", hRt, W, H);
    }

    // ---- 04: MTLFence Compute -> Render Synchronization (4 Instanced 3D Cubes) ----
    {
        id<MTLFence> fence = [dev newFence];
        id<MTLBuffer> instBuf = [dev newBufferWithLength:8 * 16 options:MTLResourceStorageModeShared];
        memset(instBuf.contents, 0, 8 * 16);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w115_gen_instances"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w115_inst_buf", @"fs_w114_vcol_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:instBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce updateFence:fence];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e waitForFence:fence beforeStages:MTLRenderStageVertex];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setVertexBuffer:instBuf offset:0 atIndex:2];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:4];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w115_04_mtlfence_compute_to_render_3d", rt, W, H);
    }

    // ---- 05: MTLEvent + MTLSharedEvent Cross-CommandBuffer Chained Compute (exact u32) ----
    {
        id<MTLEvent> ev = [dev newEvent];
        id<MTLSharedEvent> sev = [dev newSharedEvent];
        uint32_t src[16];
        for (uint32_t i = 0; i < 16; ++i) src[i] = i * 7u + 3u;
        id<MTLBuffer> bA = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:68 options:MTLResourceStorageModeShared];
        memset(bB.contents, 0, 64); memset(bC.contents, 0, 68);

        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w112_icb_stage1"] error:nil];
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w112_icb_stage2"] error:nil];

        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce1 = [cb1 computeCommandEncoder];
        [ce1 setComputePipelineState:cps1]; [ce1 setBuffer:bA offset:0 atIndex:0]; [ce1 setBuffer:bB offset:0 atIndex:1];
        [ce1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce1 endEncoding];
        [cb1 encodeSignalEvent:ev value:1];

        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        [cb2 encodeWaitForEvent:ev value:1];
        id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
        [ce2 setComputePipelineState:cps2]; [ce2 setBuffer:bB offset:0 atIndex:0]; [ce2 setBuffer:bC offset:0 atIndex:1];
        [ce2 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce2 endEncoding];
        [cb2 encodeSignalEvent:sev value:42];

        [cb1 commit]; [cb2 commit];
        [cb2 waitUntilCompleted];
        ((uint32_t *)bC.contents)[16] = (uint32_t)sev.signaledValue;
        dump_buf_u32(out_dir, "w115_05_mtlevent_and_shared_event_cross_cb_cs", bC, 17);
    }

    // ---- 06: Dynamic Buffer Offsets (setBufferOffset / setVertexBufferOffset / setFragmentBufferOffset) ----
    {
        const NSUInteger stride = 256;
        id<MTLBuffer> vRing = [dev newBufferWithLength:stride * 3 options:MTLResourceStorageModeShared];
        id<MTLBuffer> fRing = [dev newBufferWithLength:stride * 3 options:MTLResourceStorageModeShared];
        memset(vRing.contents, 0, stride * 3); memset(fRing.contents, 0, stride * 3);
        for (int i = 0; i < 3; ++i) {
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans((float)(i - 1) * 1.15f, 0.0f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f)), 1,1,1,1);
            memcpy((uint8_t *)vRing.contents + (size_t)i * stride, &u, sizeof(u));
        }

        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w115_ring_tint"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w115_ring_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:fRing offset:0 atIndex:0];
        for (uint32_t i = 0; i < 3; ++i) {
            if (i > 0) [ce setBufferOffset:(NSUInteger)i * stride atIndex:0];
            [ce setBytes:&i length:sizeof(i) atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setVertexBuffer:vRing offset:0 atIndex:1];
        [e setFragmentBuffer:fRing offset:0 atIndex:0];
        for (int i = 0; i < 3; ++i) {
            if (i > 0) {
                [e setVertexBufferOffset:(NSUInteger)i * stride atIndex:1];
                [e setFragmentBufferOffset:(NSUInteger)i * stride atIndex:0];
            }
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w115_06_dynamic_buffer_offsets_vs_fs_cs_3d", rt, W, H);
    }
    } // @autoreleasepool
}
