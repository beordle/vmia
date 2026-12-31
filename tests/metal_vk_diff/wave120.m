// Wave 120: P4 #1 — GPU-Driven Indirect Draw/Dispatch, BaseVertex/BaseInstance & Primitive Restart (+6 tests)

static void run_wave120_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    typedef struct { float posScale[4]; float color[4]; } W120ObjHost;

    // ---- 01: GPU-Driven Compute Frustum Culling -> drawIndexedPrimitives:indirectBuffer: ----
    {
        W120ObjHost allObjs[8] = {
            {{-2.5f,  0.0f, 0.0f, 0.55f}, {1.0f, 0.0f, 0.0f, 1.0f}}, // culled
            {{-1.0f,  0.3f, 0.0f, 0.65f}, {0.95f, 0.30f, 0.22f, 1.0f}},
            {{ 0.0f, -0.3f, 0.2f, 0.70f}, {0.24f, 0.88f, 0.40f, 1.0f}},
            {{ 1.0f,  0.3f, 0.0f, 0.65f}, {0.26f, 0.56f, 0.96f, 1.0f}},
            {{ 2.8f,  0.0f, 0.0f, 0.55f}, {1.0f, 1.0f, 0.0f, 1.0f}}, // culled
            {{-0.5f,  0.7f,-0.2f, 0.55f}, {0.96f, 0.80f, 0.20f, 1.0f}},
            {{ 0.5f, -0.7f, 0.1f, 0.55f}, {0.86f, 0.28f, 0.92f, 1.0f}},
            {{-3.1f,  0.0f, 0.0f, 0.55f}, {0.0f, 1.0f, 1.0f, 1.0f}}, // culled
        };
        id<MTLBuffer> bAll = [dev newBufferWithBytes:allObjs length:sizeof(allObjs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bVis = [dev newBufferWithLength:sizeof(allObjs) options:MTLResourceStorageModeShared];
        memset(bVis.contents, 0, sizeof(allObjs));
        MTLDrawIndexedPrimitivesIndirectArguments ia = {(uint32_t)sphNi, 0u, 0u, 0, 0u};
        id<MTLBuffer> bInd = [dev newBufferWithBytes:&ia length:sizeof(ia) options:MTLResourceStorageModeShared];

        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w120_frustum_cull"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w120_indirect_inst", @"fs_w114_vcol_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bAll offset:0 atIndex:0]; [ce setBuffer:bVis offset:0 atIndex:1]; [ce setBuffer:bInd offset:0 atIndex:2];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setVertexBuffer:bVis offset:0 atIndex:2];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0
                  indirectBuffer:bInd indirectBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w120_01_gpu_driven_cull_draw_indexed_indirect_3d", rt, W, H);
    }

    // ---- 02: Compute Fill -> drawPrimitives:indirectBuffer: (non-zero vertexStart & baseInstance) ----
    {
        W96VertHost nonIdx[6 + 36];
        memset(nonIdx, 0, sizeof(nonIdx));
        for (int i = 0; i < 36; ++i) nonIdx[6 + i] = cubeV[cubeI[i]];
        id<MTLBuffer> vb = [dev newBufferWithBytes:nonIdx length:sizeof(nonIdx) options:MTLResourceStorageModeShared];
        W120ObjHost objs[3] = {
            {{ 0.0f, 0.0f, 0.0f, 0.1f}, {0.1f, 0.1f, 0.1f, 1.0f}}, // skipped (baseInstance=1)
            {{-0.95f, 0.0f, 0.0f, 0.78f}, {0.95f, 0.55f, 0.20f, 1.0f}},
            {{ 0.95f, 0.0f, 0.0f, 0.78f}, {0.22f, 0.85f, 0.78f, 1.0f}},
        };
        id<MTLBuffer> bObjs = [dev newBufferWithBytes:objs length:sizeof(objs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bInd  = [dev newBufferWithLength:sizeof(MTLDrawPrimitivesIndirectArguments) options:MTLResourceStorageModeShared];
        memset(bInd.contents, 0, sizeof(MTLDrawPrimitivesIndirectArguments));

        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w120_fill_draw_ind"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w120_indirect_inst", @"fs_w114_vcol_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bInd offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vb offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setVertexBuffer:bObjs offset:0 atIndex:2];
        [e drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:bInd indirectBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w120_02_gpu_driven_draw_primitives_indirect_3d", rt, W, H);
    }

    // ---- 03: Compute dispatchThreadgroupsWithIndirectBuffer: Chain (exact u32) ----
    {
        id<MTLBuffer> bArgs = [dev newBufferWithLength:sizeof(MTLDispatchThreadgroupsIndirectArguments) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut  = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        memset(bArgs.contents, 0, sizeof(MTLDispatchThreadgroupsIndirectArguments));
        memset(bOut.contents, 0, 32 * 4);
        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w120_gen_dispatch"] error:nil];
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w120_indirect_work"] error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps1]; [ce setBuffer:bArgs offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce setComputePipelineState:cps2]; [ce setBuffer:bOut offset:0 atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:bArgs indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w120_03_compute_dispatch_indirect_chain_cs", bOut, 32);
    }

    // ---- 04: Mega-Buffer BaseVertex + BaseInstance Builtins (2 Cubes + 2 Spheres) ----
    {
        W96VertHost megaV[24 + 256];
        memcpy(megaV, cubeV, sizeof(cubeV));
        memcpy(megaV + 24, sphV, (size_t)sphNv * sizeof(W96VertHost));
        id<MTLBuffer> vbMega = [dev newBufferWithBytes:megaV length:(size_t)(24 + sphNv) * sizeof(W96VertHost) options:MTLResourceStorageModeShared];

        W120ObjHost objs[4] = {
            {{-1.05f,  0.45f, 0.0f, 0.65f}, {0.95f, 0.28f, 0.22f, 1.0f}},
            {{ 1.05f,  0.45f, 0.0f, 0.65f}, {0.95f, 0.78f, 0.22f, 1.0f}},
            {{-0.90f, -0.55f, 0.0f, 0.75f}, {0.24f, 0.88f, 0.42f, 1.0f}},
            {{ 0.90f, -0.55f, 0.0f, 0.75f}, {0.26f, 0.56f, 0.96f, 1.0f}},
        };
        id<MTLBuffer> bObjs = [dev newBufferWithBytes:objs length:sizeof(objs) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w120_base_v_i", @"fs_w114_vcol_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbMega offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setVertexBuffer:bObjs offset:0 atIndex:2];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0
                   instanceCount:2 baseVertex:0 baseInstance:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0
                   instanceCount:2 baseVertex:24 baseInstance:2];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w120_04_base_vertex_and_base_instance_3d", rt, W, H);
    }

    // ---- 05: Primitive Restart (0xFFFF U16 + 0xFFFFFFFF U32) 3D Disconnected Triangle Strips ----
    {
        W96VertHost stripV[12];
        memset(stripV, 0, sizeof(stripV));
        for (int s = 0; s < 3; ++s) {
            float y0 = (float)(s - 1) * 0.72f - 0.18f;
            float y1 = y0 + 0.36f;
            float x0 = -1.25f, x1 = 1.25f;
            float z0 = (s == 1) ? 0.3f : -0.1f;
            float pts[4][3] = {{x0, y0, z0}, {x0, y1, z0}, {x1, y0, z0}, {x1, y1, z0}};
            for (int k = 0; k < 4; ++k) {
                int idx = s * 4 + k;
                stripV[idx].pos[0]=pts[k][0]; stripV[idx].pos[1]=pts[k][1]; stripV[idx].pos[2]=pts[k][2];
                stripV[idx].nrm[0]=0; stripV[idx].nrm[1]=0.3f; stripV[idx].nrm[2]=0.95f;
                stripV[idx].uv[0]=(k>=2)?1.0f:0.0f; stripV[idx].uv[1]=(k&1)?1.0f:0.0f;
            }
        }
        uint16_t idx16[14] = {0,1,2,3, 0xFFFF, 4,5,6,7, 0xFFFF, 8,9,10,11};
        uint32_t idx32[14] = {0,1,2,3, 0xFFFFFFFFu, 4,5,6,7, 0xFFFFFFFFu, 8,9,10,11};
        id<MTLBuffer> vb = [dev newBufferWithBytes:stripV length:sizeof(stripV) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib16 = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib32 = [dev newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vb offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_trans(0.0f, 0.0f, -0.35f), 0.95f, 0.45f, 0.22f, 1);
        [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:14 indexType:MTLIndexTypeUInt16 indexBuffer:ib16 indexBufferOffset:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.0f, 0.0f, 0.35f), w96_mat_roty(0.6f)), 0.24f, 0.72f, 0.96f, 1);
        [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:14 indexType:MTLIndexTypeUInt32 indexBuffer:ib32 indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w120_05_prim_restart_u16_u32_tristrip_3d", rt, W, H);
    }

    // ---- 06: Packed Multi-Draw Indirect Buffer (4 Offsets 0, 20, 40, 60) ----
    {
        W96VertHost megaV[24 + 256];
        memcpy(megaV, cubeV, sizeof(cubeV));
        memcpy(megaV + 24, sphV, (size_t)sphNv * sizeof(W96VertHost));
        uint16_t megaI[36 + 1024];
        memcpy(megaI, cubeI, sizeof(cubeI));
        memcpy(megaI + 36, sphI, (size_t)sphNi * sizeof(uint16_t));
        id<MTLBuffer> vbMega = [dev newBufferWithBytes:megaV length:(size_t)(24 + sphNv) * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibMega = [dev newBufferWithBytes:megaI length:(size_t)(36 + sphNi) * sizeof(uint16_t) options:MTLResourceStorageModeShared];

        W120ObjHost objs[4] = {
            {{-1.05f,  0.50f, 0.0f, 0.62f}, {0.95f, 0.30f, 0.22f, 1.0f}},
            {{ 1.05f,  0.50f, 0.0f, 0.68f}, {0.24f, 0.88f, 0.42f, 1.0f}},
            {{-0.95f, -0.55f, 0.0f, 0.68f}, {0.26f, 0.56f, 0.96f, 1.0f}},
            {{ 0.95f, -0.55f, 0.0f, 0.62f}, {0.96f, 0.82f, 0.20f, 1.0f}},
        };
        id<MTLBuffer> bObjs = [dev newBufferWithBytes:objs length:sizeof(objs) options:MTLResourceStorageModeShared];
        MTLDrawIndexedPrimitivesIndirectArguments args[4] = {
            {36u,              1u, 0u,  0,  0u},
            {(uint32_t)sphNi,  1u, 36u, 24, 1u},
            {(uint32_t)sphNi,  1u, 36u, 24, 2u},
            {36u,              1u, 0u,  0,  3u},
        };
        id<MTLBuffer> bInd = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w120_indirect_inst", @"fs_w114_vcol_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbMega offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setVertexBuffer:bObjs offset:0 atIndex:2];
        for (NSUInteger i = 0; i < 4; ++i) {
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ibMega indexBufferOffset:0
                      indirectBuffer:bInd indirectBufferOffset:i * sizeof(MTLDrawIndexedPrimitivesIndirectArguments)];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w120_06_multi_indirect_offset_batch_3d", rt, W, H);
    }
    } // @autoreleasepool
}
