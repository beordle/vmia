// Wave 99: GPU Indirect Command Buffers (ICB), Parallel Render Encoder & Advanced 3D Materials (+12 tests)
// Covers: Render ICB (inheritPipelineState=NO, multi-PSO), Render ICB (inherit + blit reset + copy + indirect range),
// Compute ICB (multi-dispatch + barrier -> 3D render), MTLParallelRenderCommandEncoder (3 sub-encoders),
// Two-Sided [[front_facing]] Material, 3D Depth Bias Coplanar Overlay, Batch Binding Range APIs,
// Texture Swizzle View 3D Materials, Flat vs Perspective vs NoPerspective Interpolation,
// Compute-Driven 3D Heightfield Terrain Mesh Generation, Anisotropic GGX Brushed Metal BRDF,
// and Backlit Subsurface Scattering (SSS) Jade Shader.

static void run_wave99_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 12, 16, 0.92f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.8f, 2.3f, 3.6f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeRepeat; sd_lin.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_near = [MTLSamplerDescriptor new];
    sd_near.minFilter = MTLSamplerMinMagFilterNearest; sd_near.magFilter = MTLSamplerMinMagFilterNearest;
    sd_near.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_near.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_near = [dev newSamplerStateWithDescriptor:sd_near];

    MTLRenderPipelineDescriptor *icbPd0 = [MTLRenderPipelineDescriptor new];
    icbPd0.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
    icbPd0.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
    icbPd0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    icbPd0.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    icbPd0.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> pso_icb_lit = [dev newRenderPipelineStateWithDescriptor:icbPd0 error:nil];

    MTLRenderPipelineDescriptor *icbPd1 = [MTLRenderPipelineDescriptor new];
    icbPd1.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
    icbPd1.fragmentFunction = [lib newFunctionWithName:@"fs_w96_solid_wire"];
    icbPd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    icbPd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    icbPd1.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> pso_icb_solid = [dev newRenderPipelineStateWithDescriptor:icbPd1 error:nil];

    // ---- 01: Render ICB (inheritPipelineState=NO, inheritBuffers=NO, 4 indexed 3D draws) ----
    {
        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeDrawIndexed;
        idsc.inheritPipelineState = NO;
        idsc.inheritBuffers = NO;
        idsc.maxVertexBufferBindCount = 4;
        idsc.maxFragmentBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:4 options:MTLResourceStorageModeShared];

        id<MTLBuffer> uRing = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        W96Mat4 mods[4] = {
            w96_mat_mul(w96_mat_trans(-1.05f,  0.55f, 0.0f), w96_mat_scale(0.62f, 0.62f, 0.62f)),
            w96_mat_mul(w96_mat_trans( 1.05f,  0.55f, 0.0f), w96_mat_scale(0.62f, 0.62f, 0.62f)),
            w96_mat_mul(w96_mat_trans(-0.95f, -0.65f, 0.2f), w96_mat_scale(0.62f, 0.62f, 0.62f)),
            w96_mat_mul(w96_mat_trans( 0.95f, -0.65f, 0.2f), w96_mat_scale(0.62f, 0.62f, 0.62f)),
        };
        float cols[4][4] = {
            {0.92f, 0.30f, 0.25f, 1}, {0.25f, 0.85f, 0.40f, 1},
            {0.25f, 0.55f, 0.95f, 1}, {0.95f, 0.82f, 0.20f, 1},
        };
        for (int i = 0; i < 4; ++i) {
            W96MVPHost u = w98_mk_mvp(vp, mods[i], cols[i][0], cols[i][1], cols[i][2], 1);
            memcpy((uint8_t *)uRing.contents + i * 256, &u, sizeof(u));
            id<MTLIndirectRenderCommand> cmd = [icb indirectRenderCommandAtIndex:(NSUInteger)i];
            [cmd setRenderPipelineState:(i & 1) ? pso_icb_solid : pso_icb_lit];
            [cmd setVertexBuffer:vbCube offset:0 atIndex:0];
            [cmd setVertexBuffer:uRing offset:(NSUInteger)(i * 256) atIndex:1];
            [cmd setFragmentBuffer:uRing offset:(NSUInteger)(i * 256) atIndex:0];
            [cmd drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16
                           indexBuffer:ibCube indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setDepthStencilState:dss_less];
        [e useResource:vbCube usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:ibCube usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:uRing usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 4)];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_01_icb_render_indexed_batch", rt, W, H);
    }

    // ---- 02: Render ICB (inheritPipelineState=YES + blit reset + copy + indirect execution range) ----
    {
        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeDrawIndexed;
        idsc.inheritPipelineState = YES;
        idsc.inheritBuffers = NO;
        idsc.maxVertexBufferBindCount = 4;
        idsc.maxFragmentBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> icbSrc = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:4 options:MTLResourceStorageModeShared];
        id<MTLIndirectCommandBuffer> icbDst = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:4 options:MTLResourceStorageModeShared];

        id<MTLBuffer> uRing = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        W96Mat4 mods[4] = {
            w96_mat_mul(w96_mat_trans(-1.1f,  0.4f, 0.0f), w96_mat_scale(0.65f, 0.65f, 0.65f)),
            w96_mat_mul(w96_mat_trans( 0.0f,  0.4f, 0.0f), w96_mat_scale(0.65f, 0.65f, 0.65f)), // will be reset!
            w96_mat_mul(w96_mat_trans( 1.1f,  0.4f, 0.0f), w96_mat_scale(0.65f, 0.65f, 0.65f)),
            w96_mat_mul(w96_mat_trans( 0.0f, -0.7f, 0.3f), w96_mat_scale(0.75f, 0.75f, 0.75f)),
        };
        float cols[4][4] = {
            {0.95f, 0.35f, 0.30f, 1}, {0.99f, 0.99f, 0.99f, 1},
            {0.30f, 0.85f, 0.45f, 1}, {0.35f, 0.55f, 0.95f, 1},
        };
        for (int i = 0; i < 4; ++i) {
            W96MVPHost u = w98_mk_mvp(vp, mods[i], cols[i][0], cols[i][1], cols[i][2], 1);
            memcpy((uint8_t *)uRing.contents + i * 256, &u, sizeof(u));
            id<MTLIndirectRenderCommand> cmd = [icbSrc indirectRenderCommandAtIndex:(NSUInteger)i];
            [cmd setVertexBuffer:vbCube offset:0 atIndex:0];
            [cmd setVertexBuffer:uRing offset:(NSUInteger)(i * 256) atIndex:1];
            [cmd setFragmentBuffer:uRing offset:(NSUInteger)(i * 256) atIndex:0];
            [cmd drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16
                           indexBuffer:ibCube indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        }
        uint32_t execRange[2] = {0u, 4u}; // location=0, length=4
        id<MTLBuffer> rangeBuf = [dev newBufferWithBytes:execRange length:sizeof(execRange) options:MTLResourceStorageModeShared];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl resetCommandsInBuffer:icbSrc withRange:NSMakeRange(1, 1)];
        [bl copyIndirectCommandBuffer:icbSrc sourceRange:NSMakeRange(0, 4) destination:icbDst destinationIndex:0];
        [bl endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_icb_lit]; [e setDepthStencilState:dss_less];
        [e useResource:vbCube usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:ibCube usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:uRing usage:MTLResourceUsageRead stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [e executeCommandsInBuffer:icbDst indirectBuffer:rangeBuf indirectBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_02_icb_render_inherit_reset_copy", rt, W, H);
    }

    // ---- 03: Compute ICB -> 3D Instanced Render ----
    {
        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w99_icb_fill_inst"];
        cpd.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:nil];

        MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
        idsc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        idsc.inheritPipelineState = NO;
        idsc.inheritBuffers = NO;
        idsc.maxKernelBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> cicb = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:3 options:MTLResourceStorageModeShared];

        struct { float ps[4]; float col[4]; } srcInsts[3] = {
            {{-1.15f,  0.3f,  0.0f, 0.55f}, {0.95f, 0.30f, 0.25f, 1}},
            {{ 0.00f, -0.3f,  0.4f, 0.55f}, {0.25f, 0.85f, 0.40f, 1}},
            {{ 1.15f,  0.3f, -0.2f, 0.55f}, {0.28f, 0.55f, 0.96f, 1}},
        };
        id<MTLBuffer> bOut = [dev newBufferWithLength:sizeof(srcInsts) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, sizeof(srcInsts));
        id<MTLBuffer> bSrcRing = [dev newBufferWithLength:256 * 3 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bSlotRing = [dev newBufferWithLength:256 * 3 options:MTLResourceStorageModeShared];
        for (uint32_t i = 0; i < 3; ++i) {
            memcpy((uint8_t *)bSrcRing.contents + i * 256, &srcInsts[i], sizeof(srcInsts[i]));
            memcpy((uint8_t *)bSlotRing.contents + i * 256, &i, sizeof(i));
            id<MTLIndirectComputeCommand> cc = [cicb indirectComputeCommandAtIndex:i];
            [cc setComputePipelineState:cps];
            [cc setKernelBuffer:bOut offset:0 atIndex:0];
            [cc setKernelBuffer:bSrcRing offset:i * 256 atIndex:1];
            [cc setKernelBuffer:bSlotRing offset:i * 256 atIndex:2];
            [cc setBarrier];
            [cc concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        }

        W96VertHost triCube[36];
        for (int i = 0; i < 36; ++i) triCube[i] = cubeV[cubeI[i]];
        id<MTLBuffer> vbTri = [dev newBufferWithBytes:triCube length:sizeof(triCube) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso_ind = w96_make_pso(dev, lib, @"vs_w98_ind_cubes", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce useResource:bOut usage:MTLResourceUsageWrite];
        [ce useResource:bSrcRing usage:MTLResourceUsageRead];
        [ce useResource:bSlotRing usage:MTLResourceUsageRead];
        [ce executeCommandsInBuffer:cicb withRange:NSMakeRange(0, 3)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ind]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbTri offset:0 atIndex:0]; [e setVertexBuffer:bOut offset:0 atIndex:1];
        [e setVertexBytes:&vp length:sizeof(vp) atIndex:2];
        W96MVPHost uLit = w98_mk_mvp(vp, w96_mat_ident(), 1, 1, 1, 1);
        [e setFragmentBytes:&uLit length:sizeof(uLit) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:36 instanceCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_03_icb_compute_to_3d_render", rt, W, H);
    }

    // ---- 04: MTLParallelRenderCommandEncoder (3 sub-encoders sharing depth buffer) ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.09, 0.11, 0.18, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLParallelRenderCommandEncoder> pe = [cb parallelRenderCommandEncoderWithDescriptor:rp];
        id<MTLRenderCommandEncoder> e0 = [pe renderCommandEncoder];
        id<MTLRenderCommandEncoder> e1 = [pe renderCommandEncoder];
        id<MTLRenderCommandEncoder> e2 = [pe renderCommandEncoder];

        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.8f, 0), w96_mat_scale(4.2f, 0.12f, 4.2f));
        W96Mat4 mCb = w96_mat_mul(w96_mat_trans(-0.85f, 0.05f, 0.25f), w96_mat_scale(0.85f, 0.85f, 0.85f));
        W96Mat4 mSp = w96_mat_trans(0.85f, 0.15f, -0.15f);
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.65f, 0.68f, 0.72f, 1);
        W96MVPHost uCb = w98_mk_mvp(vp, mCb, 0.92f, 0.32f, 0.28f, 1);
        W96MVPHost uSp = w98_mk_mvp(vp, mSp, 0.28f, 0.64f, 0.95f, 1);

        [e0 setRenderPipelineState:pso_icb_lit]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0]; [e0 setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e0 setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        [e1 setRenderPipelineState:pso_icb_lit]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0]; [e1 setVertexBytes:&uCb length:sizeof(uCb) atIndex:1]; [e1 setFragmentBytes:&uCb length:sizeof(uCb) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];

        [e2 setRenderPipelineState:pso_icb_lit]; [e2 setDepthStencilState:dss_less];
        [e2 setVertexBuffer:vbSph offset:0 atIndex:0]; [e2 setVertexBytes:&uSp length:sizeof(uSp) atIndex:1]; [e2 setFragmentBytes:&uSp length:sizeof(uSp) atIndex:0];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e2 endEncoding];

        [pe endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_04_parallel_render_encoder_3d", rt, W, H);
    }

    // ---- 05: Two-Sided [[front_facing]] 3D Material ----
    {
        // 2 tilted open quads: one facing camera, one facing away
        W96VertHost qv[8]; memset(qv, 0, sizeof(qv));
        // Quad 0 (left, front-facing)
        float q0p[4][3] = {{-1.4f,-0.8f,0.2f},{-0.1f,-0.8f,-0.2f},{-0.1f,0.9f,-0.2f},{-1.4f,0.9f,0.2f}};
        // Quad 1 (right, reversed winding -> back-facing!)
        float q1p[4][3] = {{ 0.1f,-0.8f,-0.2f},{ 1.4f,-0.8f,0.2f},{ 1.4f,0.9f,0.2f},{ 0.1f,0.9f,-0.2f}};
        for (int i = 0; i < 4; ++i) {
            memcpy(qv[i].pos, q0p[i], 12); qv[i].nrm[2] = 1.0f;
            memcpy(qv[4 + i].pos, q1p[i], 12); qv[4 + i].nrm[2] = -1.0f;
        }
        uint16_t qi[12] = {0,1,2, 0,2,3,  4,6,5, 4,7,6};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibQ = [dev newBufferWithBytes:qi length:sizeof(qi) options:MTLResourceStorageModeShared];

        id<MTLRenderPipelineState> pso_2s = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_two_sided", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_2s]; [e setDepthStencilState:dss_less];
        [e setCullMode:MTLCullModeNone];
        [e setVertexBuffer:vbQ offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1, 1, 1, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:12 indexType:MTLIndexTypeUInt16 indexBuffer:ibQ indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_05_two_sided_front_facing_material", rt, W, H);
    }

    // ---- 06: 3D Depth Bias Coplanar Overlay (Zero Z-Fighting) ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_icb_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mBase = w96_mat_mul(w96_mat_roty(0.45f), w96_mat_scale(1.6f, 1.6f, 1.6f));
        W96MVPHost uBase = w98_mk_mvp(vp, mBase, 0.30f, 0.42f, 0.65f, 1);
        [e setVertexBytes:&uBase length:sizeof(uBase) atIndex:1]; [e setFragmentBytes:&uBase length:sizeof(uBase) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        // Exact same geometry with negative depth bias wins cleanly!
        [e setDepthBias:-4.0f slopeScale:-2.0f clamp:0.0f];
        W96Mat4 mOver = w96_mat_mul(w96_mat_roty(0.45f), w96_mat_scale(0.95f, 1.6f, 1.6f));
        W96MVPHost uOver = w98_mk_mvp(vp, mOver, 0.96f, 0.55f, 0.18f, 1);
        [e setVertexBytes:&uOver length:sizeof(uOver) atIndex:1]; [e setFragmentBytes:&uOver length:sizeof(uOver) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_06_depth_bias_coplanar_overlay", rt, W, H);
    }

    // ---- 07: Batch Binding Range APIs (setVertexBuffers + setFragmentTextures + setFragmentSamplerStates) ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tAlb = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tMR  = [dev newTextureWithDescriptor:td];
        id<MTLTexture> tEmi = [dev newTextureWithDescriptor:td];
        uint8_t pA[16*16*4], pM[16*16*4], pE[16*16*4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            int chk = ((x / 4 + y / 4) & 1);
            pA[i+0] = chk ? 220 : 60; pA[i+1] = chk ? 110 : 160; pA[i+2] = chk ? 50 : 210; pA[i+3] = 255;
            pM[i+0] = (uint8_t)(x * 16); pM[i+1] = (uint8_t)(y * 16); pM[i+2] = 0; pM[i+3] = 255;
            int ring = (abs(x - 8) == 4 || abs(y - 8) == 4);
            pE[i+0] = ring ? 255 : 0; pE[i+1] = ring ? 180 : 0; pE[i+2] = ring ? 40 : 0; pE[i+3] = 255;
        }
        [tAlb replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pA bytesPerRow:64];
        [tMR  replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pM bytesPerRow:64];
        [tEmi replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pE bytesPerRow:64];

        W96Mat4 mC = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.6f, 1.6f, 1.6f));
        W96MVPHost uC = w98_mk_mvp(vp, mC, 1, 1, 1, 1);
        id<MTLBuffer> bU = [dev newBufferWithBytes:&uC length:sizeof(uC) options:MTLResourceStorageModeShared];

        id<MTLRenderPipelineState> pso_bp = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_batch_pbr", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_bp]; [e setDepthStencilState:dss_less];
        id<MTLBuffer> vbs[2] = {vbCube, bU};
        NSUInteger voffs[2] = {0, 0};
        id<MTLTexture> texs[3] = {tAlb, tMR, tEmi};
        id<MTLSamplerState> smps[2] = {smp_lin, smp_near};
        [e setVertexBuffers:vbs offsets:voffs withRange:NSMakeRange(0, 2)];
        [e setFragmentTextures:texs withRange:NSMakeRange(0, 3)];
        [e setFragmentSamplerStates:smps withRange:NSMakeRange(0, 2)];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_07_batch_bind_ranges_3d", rt, W, H);
    }

    // ---- 08: Texture Swizzle Views on 3D Cubes ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> baseTex = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            px[i+0] = (uint8_t)(x * 16); px[i+1] = (uint8_t)(y * 16); px[i+2] = 220; px[i+3] = 255;
        }
        [baseTex replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];

        id<MTLTexture> v0 = [baseTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                           swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        id<MTLTexture> v1 = [baseTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                           swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleOne)];
        id<MTLTexture> v2 = [baseTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                           swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleOne, MTLTextureSwizzleZero, MTLTextureSwizzleGreen, MTLTextureSwizzleOne)];

        id<MTLRenderPipelineState> pso_ts = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_tex_simple", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ts]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        id<MTLTexture> views[3] = {v0, v1, v2};
        float xs[3] = {-1.15f, 0.0f, 1.15f};
        for (int i = 0; i < 3; ++i) {
            W96Mat4 m = w96_mat_mul(w96_mat_trans(xs[i], 0.0f, 0.0f), w96_mat_scale(0.65f, 0.65f, 0.65f));
            W96MVPHost u = w98_mk_mvp(vp, m, 1, 1, 1, 1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e setFragmentTexture:views[i] atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_08_texture_swizzle_view_3d", rt, W, H);
    }

    // ---- 09: [[flat]] + [[center_perspective]] vs [[center_no_perspective]] ----
    {
        id<MTLRenderPipelineState> pso_ip = w96_make_pso(dev, lib, @"vs_w99_interp", @"fs_w99_interp", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ip]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mL = w96_mat_mul(w96_mat_trans(-0.95f, 0, 0), w96_mat_mul(w96_mat_roty(0.6f), w96_mat_scale(0.9f, 0.9f, 0.9f)));
        W96Mat4 mR = w96_mat_mul(w96_mat_trans( 0.95f, 0, 0), w96_mat_mul(w96_mat_roty(0.6f), w96_mat_scale(0.9f, 0.9f, 0.9f)));
        W96MVPHost uL = w98_mk_mvp(vp, mL, 0.95f, 0.55f, 0.25f, 1);
        W96MVPHost uR = w98_mk_mvp(vp, mR, 0.25f, 0.78f, 0.95f, 1);
        float m0[4] = {0,0,0,0}, m1[4] = {1,0,0,0};
        [e setVertexBytes:&uL length:sizeof(uL) atIndex:1]; [e setFragmentBytes:m0 length:sizeof(m0) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setVertexBytes:&uR length:sizeof(uR) atIndex:1]; [e setFragmentBytes:m1 length:sizeof(m1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_09_flat_and_noperspective_interp", rt, W, H);
    }

    // ---- 10: Compute-Driven 3D Heightfield Terrain Mesh Generation ----
    {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w99_gen_terrain"] error:nil];
        id<MTLRenderPipelineState> pso_t = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_terrain_biome", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLBuffer> vbTer = [dev newBufferWithLength:81 * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibTer = [dev newBufferWithLength:384 * sizeof(uint32_t) options:MTLResourceStorageModeShared];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:vbTer offset:0 atIndex:0]; [ce setBuffer:ibTer offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(9, 9, 1) threadsPerThreadgroup:MTLSizeMake(3, 3, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.42, 0.62, 0.85, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_t]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbTer offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1, 1, 1, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:384 indexType:MTLIndexTypeUInt32 indexBuffer:ibTer indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_10_compute_subdivision_terrain_3d", rt, W, H);
    }

    // ---- 11: Anisotropic GGX Brushed-Metal BRDF ----
    {
        id<MTLRenderPipelineState> pso_an = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_aniso_brdf", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_an]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 mS = w96_mat_scale(1.45f, 1.45f, 1.45f);
        W96MVPHost uS = w98_mk_mvp(vp, mS, 1, 1, 1, 1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setVertexBytes:&uS length:sizeof(uS) atIndex:1];
        [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_11_anisotropic_brdf_3d_sphere", rt, W, H);
    }

    // ---- 12: Backlit Subsurface Scattering (SSS) Jade Shader ----
    {
        id<MTLRenderPipelineState> pso_ss = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_sss_jade", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.10, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ss]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 mS = w96_mat_scale(1.45f, 1.45f, 1.45f);
        W96MVPHost uS = w98_mk_mvp(vp, mS, 1, 1, 1, 1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setVertexBytes:&uS length:sizeof(uS) atIndex:1];
        [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w99_12_subsurface_scattering_3d", rt, W, H);
    }

    } // @autoreleasepool
}
