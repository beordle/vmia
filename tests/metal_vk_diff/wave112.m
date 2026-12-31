// Wave 112: P1 #2 — Indirect Command Buffers (Render & Compute ICB) + Dynamic [[threadgroup(N)]] (+6 tests)

static void run_wave112_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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
    sd_cl.supportArgumentBuffers = YES;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    // Helper: create ICB-compatible render PSO (supportIndirectCommandBuffers = YES)
    id<MTLRenderPipelineState> (^make_icb_pso)(NSString *, NSString *) = ^(NSString *vsName, NSString *fsName) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:vsName];
        pd.fragmentFunction = [lib newFunctionWithName:fsName];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.supportIndirectCommandBuffers = YES;
        return [dev newRenderPipelineStateWithDescriptor:pd error:nil];
    };

    // ---- 01: Render ICB Multi-Draw (3 objects, per-command PSO + buffers) ----
    {
        id<MTLRenderPipelineState> psoLit = make_icb_pso(@"vs_w96_mesh3d", @"fs_w96_lit3d");
        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeDrawIndexed;
        idsc.inheritBuffers = NO;
        idsc.inheritPipelineState = NO;
        idsc.maxVertexBufferBindCount = 4;
        idsc.maxFragmentBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:3 options:MTLResourceStorageModeShared];

        W96MVPHost u[3] = {
            w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-1.1f, 0.0f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f)), 0.92f, 0.28f, 0.22f, 1),
            w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.0f, 0.0f, 0.1f), w96_mat_scale(0.95f, 0.95f, 0.95f)), 0.24f, 0.85f, 0.36f, 1),
            w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 1.1f, 0.0f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f)), 0.26f, 0.52f, 0.96f, 1),
        };
        id<MTLBuffer> uBuf[3];
        for (int i = 0; i < 3; ++i) {
            uBuf[i] = [dev newBufferWithBytes:&u[i] length:sizeof(u[i]) options:MTLResourceStorageModeShared];
            id<MTLIndirectRenderCommand> rc = [icb indirectRenderCommandAtIndex:(NSUInteger)i];
            [rc setRenderPipelineState:psoLit];
            [rc setVertexBuffer:(i == 1 ? vbSph : vbCube) offset:0 atIndex:0];
            [rc setVertexBuffer:uBuf[i] offset:0 atIndex:1];
            [rc setFragmentBuffer:uBuf[i] offset:0 atIndex:0];
            [rc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                           indexCount:(NSUInteger)(i == 1 ? sphNi : 36)
                            indexType:MTLIndexTypeUInt16
                          indexBuffer:(i == 1 ? ibSph : ibCube)
                    indexBufferOffset:0
                        instanceCount:1 baseVertex:0 baseInstance:0];
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setDepthStencilState:dss_less];
        [e useResource:vbCube usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:ibCube usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:vbSph  usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:ibSph  usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        for (int i = 0; i < 3; ++i) [e useResource:uBuf[i] usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 3)];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w112_01_icb_render_multi_draw_3d", rt, W, H);
    }

    // ---- 02: Render ICB inheritPipelineState=YES + subrange execution (NSMakeRange(1, 2)) ----
    {
        id<MTLRenderPipelineState> psoLit = make_icb_pso(@"vs_w96_mesh3d", @"fs_w96_lit3d");
        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeDrawIndexed;
        idsc.inheritBuffers = NO;
        idsc.inheritPipelineState = YES;
        idsc.maxVertexBufferBindCount = 4;
        idsc.maxFragmentBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:4 options:MTLResourceStorageModeShared];

        id<MTLBuffer> uBuf[4];
        const float cols[4][3] = {{0.95f,0.2f,0.2f},{0.95f,0.75f,0.2f},{0.25f,0.85f,0.88f},{0.8f,0.2f,0.95f}};
        for (int i = 0; i < 4; ++i) {
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans((float)(i - 1.5f) * 0.9f, 0.0f, 0.0f), w96_mat_scale(0.8f, 0.8f, 0.8f)),
                                      cols[i][0], cols[i][1], cols[i][2], 1);
            uBuf[i] = [dev newBufferWithBytes:&u length:sizeof(u) options:MTLResourceStorageModeShared];
            id<MTLIndirectRenderCommand> rc = [icb indirectRenderCommandAtIndex:(NSUInteger)i];
            [rc setVertexBuffer:vbSph offset:0 atIndex:0];
            [rc setVertexBuffer:uBuf[i] offset:0 atIndex:1];
            [rc setFragmentBuffer:uBuf[i] offset:0 atIndex:0];
            [rc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16
                          indexBuffer:ibSph indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:psoLit]; [e setDepthStencilState:dss_less];
        [e useResource:vbSph usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:ibSph usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        for (int i = 0; i < 4; ++i) [e useResource:uBuf[i] usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(1, 2)]; // only middle 2 spheres!
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w112_02_icb_render_inherit_pso_subrange_3d", rt, W, H);
    }

    // ---- 03: Render ICB + Tier-1 Argument Buffer Material Table Combo ----
    {
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w110_argbuf_mat"];
        id<MTLArgumentEncoder> argEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        NSUInteger stride = argEnc.encodedLength;
        id<MTLBuffer> matTable = [dev newBufferWithLength:stride * 2 options:MTLResourceStorageModeShared];
        id<MTLTexture> tex0 = w110_make_checker_tex(dev, 235, 70, 50, 245, 200, 70);
        id<MTLTexture> tex1 = w110_make_checker_tex(dev, 45, 110, 235, 80, 230, 180);
        float sp[4] = {24.0f, 0.55f, 1.0f, 0.4f};
        id<MTLBuffer> spBuf = [dev newBufferWithBytes:sp length:sizeof(sp) options:MTLResourceStorageModeShared];
        for (int i = 0; i < 2; ++i) {
            [argEnc setArgumentBuffer:matTable startOffset:0 arrayElement:(NSUInteger)i];
            [argEnc setTexture:(i == 0 ? tex0 : tex1) atIndex:0];
            [argEnc setSamplerState:smp_cl atIndex:1];
            float *tp = (float *)[argEnc constantDataAtIndex:2];
            tp[0] = 0.95f; tp[1] = 0.92f; tp[2] = 0.90f; tp[3] = 1.0f;
            [argEnc setBuffer:spBuf offset:0 atIndex:3];
        }

        id<MTLRenderPipelineState> psoMat = make_icb_pso(@"vs_w96_mesh3d", @"fs_w110_argbuf_mat");
        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeDrawIndexed;
        idsc.inheritBuffers = NO;
        idsc.inheritPipelineState = YES;
        idsc.maxVertexBufferBindCount = 4;
        idsc.maxFragmentBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:2 options:MTLResourceStorageModeShared];

        id<MTLBuffer> uBuf[2];
        for (int i = 0; i < 2; ++i) {
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(i == 0 ? -0.75f : 0.75f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 1,1,1,1);
            uBuf[i] = [dev newBufferWithBytes:&u length:sizeof(u) options:MTLResourceStorageModeShared];
            id<MTLIndirectRenderCommand> rc = [icb indirectRenderCommandAtIndex:(NSUInteger)i];
            [rc setVertexBuffer:vbSph offset:0 atIndex:0];
            [rc setVertexBuffer:uBuf[i] offset:0 atIndex:1];
            [rc setFragmentBuffer:matTable offset:(NSUInteger)i * stride atIndex:0];
            [rc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16
                          indexBuffer:ibSph indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:psoMat]; [e setDepthStencilState:dss_less];
        [e useResource:vbSph usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:ibSph usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:uBuf[0] usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:uBuf[1] usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:matTable usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:tex0 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:tex1 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:spBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 2)];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w112_03_icb_render_with_argbuf_3d", rt, W, H);
    }

    // ---- 04: Compute ICB 2-stage Chained Dispatch with Barrier (exact u32) ----
    {
        MTLComputePipelineDescriptor *cd1 = [MTLComputePipelineDescriptor new];
        cd1.computeFunction = [lib newFunctionWithName:@"cs_w112_icb_stage1"];
        cd1.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithDescriptor:cd1 options:0 reflection:nil error:nil];

        MTLComputePipelineDescriptor *cd2 = [MTLComputePipelineDescriptor new];
        cd2.computeFunction = [lib newFunctionWithName:@"cs_w112_icb_stage2"];
        cd2.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithDescriptor:cd2 options:0 reflection:nil error:nil];

        uint32_t src[16];
        for (uint32_t i = 0; i < 16; ++i) src[i] = i * 5u + 2u;
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bMid = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDst = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bMid.contents, 0, 64); memset(bDst.contents, 0, 64);

        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        idsc.inheritBuffers = NO;
        idsc.inheritPipelineState = NO;
        idsc.maxKernelBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:2 options:MTLResourceStorageModeShared];

        id<MTLIndirectComputeCommand> c0 = [icb indirectComputeCommandAtIndex:0];
        [c0 setComputePipelineState:cps1];
        [c0 setKernelBuffer:bSrc offset:0 atIndex:0];
        [c0 setKernelBuffer:bMid offset:0 atIndex:1];
        [c0 concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];

        id<MTLIndirectComputeCommand> c1 = [icb indirectComputeCommandAtIndex:1];
        [c1 setBarrier];
        [c1 setComputePipelineState:cps2];
        [c1 setKernelBuffer:bMid offset:0 atIndex:0];
        [c1 setKernelBuffer:bDst offset:0 atIndex:1];
        [c1 concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        [ce useResource:bSrc usage:MTLResourceUsageRead];
        [ce useResource:bMid usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [ce useResource:bDst usage:MTLResourceUsageWrite];
        [ce executeCommandsInBuffer:icb withRange:NSMakeRange(0, 2)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w112_04_icb_compute_multi_dispatch_cs", bDst, 16);
    }

    // ---- 05: Dynamic [[threadgroup(0)]] Float Parallel Reduction (exact u32) ----
    {
        float vals[16];
        for (int i = 0; i < 16; ++i) vals[i] = (float)(i + 1) * 0.25f;
        id<MTLBuffer> bIn  = [dev newBufferWithBytes:vals length:sizeof(vals) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 16);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w112_dyn_tg_reduce"] error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bIn offset:0 atIndex:0];
        [ce setBuffer:bOut offset:0 atIndex:1];
        [ce setThreadgroupMemoryLength:256 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w112_05_dynamic_tgmem_float_reduce_cs", bOut, 4);
    }

    // ---- 06: Dynamic [[threadgroup(0)]] Struct Pointer AoS Bitonic Sort -> 3D Cubes ----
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
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w112_dyn_tg_struct_sort"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w107_sorted_cube", @"fs_w107_alpha_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, YES);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        [ce setComputePipelineState:cps]; [ce setBuffer:sBuf offset:0 atIndex:0];
        [ce setThreadgroupMemoryLength:sizeof(items) atIndex:0];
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
        dump_tex2d_rgba8(out_dir, "w112_06_dynamic_tgmem_struct_sort_3d", rt, W, H);
    }
    } // @autoreleasepool
}
