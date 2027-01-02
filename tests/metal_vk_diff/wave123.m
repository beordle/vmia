// Wave 123: P5 #1 — MTLVisibleFunctionTable ([[visible]] Dynamic Shader Dispatch, Render & Compute) (+6 tests)

static void run_wave123_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.78f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.7f, 2.2f, 3.4f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);
    id<MTLDepthStencilState> dss_less = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);

    id<MTLFunction> fStripe  = [lib newFunctionWithName:@"w123_mat_stripe"];
    id<MTLFunction> fChecker = [lib newFunctionWithName:@"w123_mat_checker"];
    id<MTLFunction> fRings   = [lib newFunctionWithName:@"w123_mat_rings"];

    // ---- 01: Fragment VFT 2 Materials (stripe + checker) on 2 Spheres ----
    {
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.functions = @[fStripe, fChecker];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w123_vft_mat"];
        pd.fragmentLinkedFunctions = lf;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vtd.functionCount = 2;
        id<MTLVisibleFunctionTable> vft = [pso newVisibleFunctionTableWithDescriptor:vtd stage:MTLRenderStageFragment];
        [vft setFunction:[pso functionHandleWithFunction:fStripe  stage:MTLRenderStageFragment] atIndex:0];
        [vft setFunction:[pso functionHandleWithFunction:fChecker stage:MTLRenderStageFragment] atIndex:1];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentVisibleFunctionTable:vft atBufferIndex:1];
        for (uint32_t i = 0; i < 2; ++i) {
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(i == 0 ? -0.82f : 0.82f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 1,1,1,1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e setFragmentBytes:&i length:sizeof(i) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w123_01_vft_fragment_2materials_3d", rt, W, H);
    }

    // ---- 02: Fragment VFT 3 Materials in Shuffled Slot Order (rings, stripe, checker) ----
    {
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.functions = @[fStripe, fChecker, fRings];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w123_vft_mat"];
        pd.fragmentLinkedFunctions = lf;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vtd.functionCount = 3;
        id<MTLVisibleFunctionTable> vft = [pso newVisibleFunctionTableWithDescriptor:vtd stage:MTLRenderStageFragment];
        [vft setFunction:[pso functionHandleWithFunction:fRings   stage:MTLRenderStageFragment] atIndex:0];
        [vft setFunction:[pso functionHandleWithFunction:fStripe  stage:MTLRenderStageFragment] atIndex:1];
        [vft setFunction:[pso functionHandleWithFunction:fChecker stage:MTLRenderStageFragment] atIndex:2];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentVisibleFunctionTable:vft atBufferIndex:1];
        for (uint32_t i = 0; i < 3; ++i) {
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(((float)i - 1.0f) * 1.15f, 0.0f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f)), 1,1,1,1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e setFragmentBytes:&i length:sizeof(i) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w123_02_vft_fragment_3materials_remapped_3d", rt, W, H);
    }

    // ---- 03: Fragment VFT Per-Pixel Dynamic Branching in Single Draw ----
    {
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.functions = @[fStripe, fChecker];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w123_vft_per_pixel"];
        pd.fragmentLinkedFunctions = lf;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vtd.functionCount = 2;
        id<MTLVisibleFunctionTable> vft = [pso newVisibleFunctionTableWithDescriptor:vtd stage:MTLRenderStageFragment];
        [vft setFunction:[pso functionHandleWithFunction:fStripe  stage:MTLRenderStageFragment] atIndex:0];
        [vft setFunction:[pso functionHandleWithFunction:fChecker stage:MTLRenderStageFragment] atIndex:1];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentVisibleFunctionTable:vft atBufferIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w123_03_vft_fragment_per_pixel_dynamic_3d", rt, W, H);
    }

    // ---- 04: Compute VFT 3 ALU Kernels Dynamic Per-Lane Dispatch (exact u32) ----
    {
        id<MTLFunction> f0 = [lib newFunctionWithName:@"w123_op_add_mul"];
        id<MTLFunction> f1 = [lib newFunctionWithName:@"w123_op_xor_shift"];
        id<MTLFunction> f2 = [lib newFunctionWithName:@"w123_op_mix_hash"];
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.functions = @[f0, f1, f2];
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = [lib newFunctionWithName:@"cs_w123_vft_alu"];
        cd.linkedFunctions = lf;
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:nil];

        MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vtd.functionCount = 3;
        id<MTLVisibleFunctionTable> vft = [cps newVisibleFunctionTableWithDescriptor:vtd];
        [vft setFunction:[cps functionHandleWithFunction:f0] atIndex:0];
        [vft setFunction:[cps functionHandleWithFunction:f1] atIndex:1];
        [vft setFunction:[cps functionHandleWithFunction:f2] atIndex:2];

        uint32_t a[16], b[16];
        for (uint32_t i = 0; i < 16; ++i) { a[i] = i * 5u + 3u; b[i] = i * 9u + 1u; }
        id<MTLBuffer> bA = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 64);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bA offset:0 atIndex:0]; [ce setBuffer:bB offset:0 atIndex:1]; [ce setBuffer:bC offset:0 atIndex:2];
        [ce setVisibleFunctionTable:vft atBufferIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w123_04_vft_compute_ops_exact_cs", bC, 16);
    }

    // ---- 05: Compute VFT Hot-Swap (2 Different VFTs on Same PSO, exact u32) ----
    {
        id<MTLFunction> f0 = [lib newFunctionWithName:@"w123_op_add_mul"];
        id<MTLFunction> f1 = [lib newFunctionWithName:@"w123_op_xor_shift"];
        id<MTLFunction> f2 = [lib newFunctionWithName:@"w123_op_mix_hash"];
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.functions = @[f0, f1, f2];
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = [lib newFunctionWithName:@"cs_w123_vft_alu"];
        cd.linkedFunctions = lf;
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:nil];

        MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vtd.functionCount = 3;
        id<MTLVisibleFunctionTable> vftA = [cps newVisibleFunctionTableWithDescriptor:vtd];
        [vftA setFunction:[cps functionHandleWithFunction:f2] atIndex:0];
        [vftA setFunction:[cps functionHandleWithFunction:f0] atIndex:1];
        [vftA setFunction:[cps functionHandleWithFunction:f1] atIndex:2];

        id<MTLVisibleFunctionTable> vftB = [cps newVisibleFunctionTableWithDescriptor:vtd];
        [vftB setFunction:[cps functionHandleWithFunction:f1] atIndex:0];
        [vftB setFunction:[cps functionHandleWithFunction:f2] atIndex:1];
        [vftB setFunction:[cps functionHandleWithFunction:f0] atIndex:2];

        uint32_t a[8], b[8];
        for (uint32_t i = 0; i < 8; ++i) { a[i] = i * 4u + 2u; b[i] = i * 7u + 5u; }
        id<MTLBuffer> bA = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bA offset:0 atIndex:0]; [ce setBuffer:bB offset:0 atIndex:1];
        [ce setBuffer:bOut offset:0 atIndex:2]; [ce setVisibleFunctionTable:vftA atBufferIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce setBuffer:bOut offset:32 atIndex:2]; [ce setVisibleFunctionTable:vftB atBufferIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w123_05_vft_compute_remapped_slots_cs", bOut, 16);
    }

    // ---- 06: Compute VFT Void-Return Side-Effect Functions (exact u32) ----
    {
        id<MTLFunction> fa = [lib newFunctionWithName:@"w123_void_fill_a"];
        id<MTLFunction> fb = [lib newFunctionWithName:@"w123_void_fill_b"];
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.functions = @[fa, fb];
        MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
        cd.computeFunction = [lib newFunctionWithName:@"cs_w123_vft_void"];
        cd.linkedFunctions = lf;
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:nil];

        MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vtd.functionCount = 2;
        id<MTLVisibleFunctionTable> vft = [cps newVisibleFunctionTableWithDescriptor:vtd];
        [vft setFunction:[cps functionHandleWithFunction:fa] atIndex:0];
        [vft setFunction:[cps functionHandleWithFunction:fb] atIndex:1];

        id<MTLBuffer> bOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bOut offset:0 atIndex:0];
        [ce setVisibleFunctionTable:vft atBufferIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w123_06_vft_compute_side_effect_void_cs", bOut, 16);
    }
    } // @autoreleasepool
}
