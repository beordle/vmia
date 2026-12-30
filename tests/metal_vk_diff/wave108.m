// Wave 108: P0 #3/#4 — atomic_float (device & threadgroup) + threadgroup struct arrays & addrspace(3) memcpy (+8 tests)

static void run_wave108_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_cl = [MTLSamplerDescriptor new];
    sd_cl.minFilter = MTLSamplerMinMagFilterLinear; sd_cl.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    // ---- 01: device atomic_float add/sub/load/store/exchange -> 3D Cube ----
    {
        id<MTLBuffer> aBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_dev_atomic_float"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w108_float_lut_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:aBuf offset:0 atIndex:0]; [ce setBuffer:oBuf offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f)), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBuffer:oBuf offset:0 atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w108_01_device_atomic_float_add_sub", rt, W, H);
    }

    // ---- 02: device atomic_float CAS min/max -> 3D Sphere ----
    {
        id<MTLBuffer> mmBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf  = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_dev_atomic_float_cas"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w108_cas_minmax_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:mmBuf offset:0 atIndex:0]; [ce setBuffer:oBuf offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBuffer:oBuf offset:0 atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w108_02_device_atomic_float_cas_minmax", rt, W, H);
    }

    // ---- 03: device atomic_float multi-slot add/sub/load/store -> 3D Sphere ----
    {
        id<MTLBuffer> aBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset(oBuf.contents, 0, 32);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_tg_atomic_float"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w108_float_lut_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:aBuf offset:0 atIndex:0]; [ce setBuffer:oBuf offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBuffer:oBuf offset:0 atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w108_03_device_atomic_float_reduce", rt, W, H);
    }

    // ---- 04: device atomic_float exchange + CAS (exact u32 compute) ----
    {
        id<MTLBuffer> aBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_tg_atomic_float_cas"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:aBuf offset:0 atIndex:0]; [ce setBuffer:oBuf offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w108_04_device_atomic_float_xchg_cas", oBuf, 4);
    }

    // ---- 05: threadgroup struct array AoS Bitonic Sort (16 Translucent Cubes) ----
    {
        struct { float pos_dist[4]; float color[4]; } items[16];
        const float cols[4][3] = {{0.95f,0.28f,0.22f},{0.22f,0.85f,0.38f},{0.25f,0.55f,0.98f},{0.96f,0.82f,0.20f}};
        for (int i = 0; i < 16; ++i) {
            float a = (float)i * 0.7854f;
            float x = cosf(a) * 0.95f, y = ((i & 3) - 1.5f) * 0.48f, z = sinf(a) * 0.95f;
            float dx = x - 2.7f, dy = y - 2.2f, dz = z - 3.4f;
            items[i].pos_dist[0]=x; items[i].pos_dist[1]=y; items[i].pos_dist[2]=z;
            items[i].pos_dist[3]=dx*dx + dy*dy + dz*dz;
            items[i].color[0]=cols[i&3][0]; items[i].color[1]=cols[i&3][1]; items[i].color[2]=cols[i&3][2]; items[i].color[3]=0.55f;
        }
        id<MTLBuffer> sBuf = [dev newBufferWithBytes:items length:sizeof(items) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_tg_struct_bitonic"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w107_sorted_cube", @"fs_w107_alpha_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, YES);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:sBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less_ro];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setVertexBuffer:sBuf offset:0 atIndex:2];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:16];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w108_05_threadgroup_struct_bitonic_sort_3d", rt, W, H);
    }

    // ---- 06: threadgroup struct array Tile Lights -> 3D Sphere ----
    {
        struct { float pos[3]; float radius; float color[3]; float intensity; } lights[8];
        for (int i = 0; i < 8; ++i) {
            float a = (float)i * 0.7854f;
            lights[i].pos[0] = cosf(a) * 0.55f; lights[i].pos[1] = sinf(a) * 0.55f; lights[i].pos[2] = 0.0f;
            lights[i].radius = 0.72f;
            lights[i].color[0] = (i & 1) ? 0.95f : 0.25f;
            lights[i].color[1] = (i & 2) ? 0.85f : 0.30f;
            lights[i].color[2] = (i & 4) ? 0.98f : 0.35f;
            lights[i].intensity = 0.55f;
        }
        id<MTLBuffer> lBuf = [dev newBufferWithBytes:lights length:sizeof(lights) options:MTLResourceStorageModeShared];
        id<MTLTexture> lTex = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_tg_struct_lights"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w108_tex_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:lBuf offset:0 atIndex:0]; [ce setTexture:lTex atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:lTex atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w108_06_threadgroup_struct_tile_lights_3d", rt, W, H);
    }

    // ---- 07: device atomic_float 16-bin Splatting -> 3D Sphere ----
    {
        id<MTLBuffer> bBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_atomic_float_splat"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w108_splat_sphere", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBuffer:bBuf offset:0 atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w108_07_device_atomic_float_splat_grid_3d", rt, W, H);
    }

    // ---- 08: Pure compute exact u32: mixed threadgroup struct copy/swap + threadgroup atomic_float ----
    {
        struct { float f[4]; uint32_t u[4]; } src[16];
        for (int i = 0; i < 16; ++i) {
            src[i].f[0] = (float)(i + 1) * 0.25f;
            src[i].f[1] = (float)(16 - i) * 0.125f;
            src[i].f[2] = 0.5f; src[i].f[3] = 1.0f;
            src[i].u[0] = (uint32_t)(i * 7 + 3);
            src[i].u[1] = (uint32_t)(i * 11 + 5);
            src[i].u[2] = (uint32_t)(i * 13 + 9);
            src[i].u[3] = (uint32_t)i;
        }
        id<MTLBuffer> sBuf = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> tBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> oBuf = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w108_tg_struct_and_fatomic_cs"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:sBuf offset:0 atIndex:0]; [ce setBuffer:tBuf offset:0 atIndex:1]; [ce setBuffer:oBuf offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w108_08_threadgroup_nested_struct_copy_cs", oBuf, 32);
    }
    } // @autoreleasepool
}
