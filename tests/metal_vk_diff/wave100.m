// Wave 100 Milestone: AAA 3D Engine Grand Showcase (+12 tests)
// Covers: GPU 3D Particle Physics -> Point Sprites, 2-Pass Compute 3D Cloth Simulation + Normals,
// Function-Constant Specialized 3D Material Uber-Shader, MTLHeap Suballocated 3D Scene,
// Multi-Command-Buffer MTLSharedEvent + MTLFence Sync, 3D Motion Vectors + Temporal Resolve (TAA),
// Shadow-Aware 3D Volumetric God-Rays, 2-Pass Stencil Selection Outline,
// World-Space Triplanar Mapping, PBR Clearcoat + Thin-Film Iridescence,
// Compute-Packed 16-Light Forward+ 3D Scene, and Wave 100 Grand 3D Showcase.

static void run_wave100_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.72f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.8f, 2.3f, 3.6f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_lin.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_rep = [MTLSamplerDescriptor new];
    sd_rep.minFilter = MTLSamplerMinMagFilterLinear; sd_rep.magFilter = MTLSamplerMinMagFilterLinear;
    sd_rep.sAddressMode = MTLSamplerAddressModeRepeat; sd_rep.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_rep = [dev newSamplerStateWithDescriptor:sd_rep];

    MTLSamplerDescriptor *sd_cmp = [MTLSamplerDescriptor new];
    sd_cmp.minFilter = MTLSamplerMinMagFilterLinear; sd_cmp.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cmp.compareFunction = MTLCompareFunctionLessEqual;
    sd_cmp.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cmp.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cmp = [dev newSamplerStateWithDescriptor:sd_cmp];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: GPU 3D Particle Physics Simulation -> Additive Point Sprites ----
    {
        struct { float ps[4]; float vl[4]; } parts[48];
        for (int i = 0; i < 48; ++i) {
            float a = (float)i * (6.2831853f / 48.0f) * 3.0f;
            float r = 0.25f + 0.025f * (float)i;
            parts[i].ps[0] = cosf(a) * r; parts[i].ps[1] = 0.4f + 0.02f * (float)(i % 12); parts[i].ps[2] = sinf(a) * r;
            parts[i].ps[3] = 5.0f + (float)(i % 4);
            parts[i].vl[0] = cosf(a) * 1.1f; parts[i].vl[1] = 0.8f + 0.1f * (float)(i % 6); parts[i].vl[2] = sinf(a) * 1.1f;
            parts[i].vl[3] = (float)i / 47.0f;
        }
        id<MTLBuffer> bParts = [dev newBufferWithBytes:parts length:sizeof(parts) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w100_particle_step"] error:nil];

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w100_particles"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w100_particles"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso_pt = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        float dtParam[4] = {0.14f, 0, 0, 0};
        for (int step = 0; step < 4; ++step) {
            [ce setBuffer:bParts offset:0 atIndex:0];
            [ce setBytes:dtParam length:sizeof(dtParam) atIndex:1];
            [ce dispatchThreads:MTLSizeMake(48, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        }
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.11, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.78f, 0), w96_mat_scale(4.5f, 0.12f, 4.5f));
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.20f, 0.22f, 0.28f, 1);
        [e setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        [e setRenderPipelineState:pso_pt]; [e setDepthStencilState:dss_less_ro];
        [e setVertexBuffer:bParts offset:0 atIndex:0];
        [e setVertexBytes:&vp length:sizeof(vp) atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:48];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_01_gpu_particle_physics_3d", rt, W, H);
    }

    // ---- 02: 2-Pass Compute 3D Cloth Wave Simulation + Normal Recomputation ----
    {
        id<MTLComputePipelineState> cpPos = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w100_cloth_pos"] error:nil];
        id<MTLComputePipelineState> cpNrm = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w100_cloth_nrm"] error:nil];
        id<MTLBuffer> vbCl = [dev newBufferWithLength:49 * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibCl = [dev newBufferWithLength:216 * sizeof(uint32_t) options:MTLResourceStorageModeShared];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpPos];
        [ce setBuffer:vbCl offset:0 atIndex:0]; [ce setBuffer:ibCl offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(7, 7, 1) threadsPerThreadgroup:MTLSizeMake(7, 7, 1)];
        [ce setComputePipelineState:cpNrm];
        [ce setBuffer:vbCl offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(7, 7, 1) threadsPerThreadgroup:MTLSizeMake(7, 7, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.11, 0.18, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setCullMode:MTLCullModeNone];
        [e setVertexBuffer:vbCl offset:0 atIndex:0];
        W96MVPHost uCl = w98_mk_mvp(vp, w96_mat_ident(), 0.88f, 0.25f, 0.35f, 1);
        [e setVertexBytes:&uCl length:sizeof(uCl) atIndex:1]; [e setFragmentBytes:&uCl length:sizeof(uCl) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:216 indexType:MTLIndexTypeUInt32 indexBuffer:ibCl indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_02_cloth_spring_compute_3d", rt, W, H);
    }

    // ---- 03: Function-Constant Specialized 3D Material Uber-Shader (4 Variants) ----
    {
        id<MTLRenderPipelineState> psos[4];
        bool cfg[4][3] = {{false,false,false}, {true,false,false}, {false,true,false}, {true,true,true}};
        for (int i = 0; i < 4; ++i) {
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            [fcv setConstantValue:&cfg[i][0] type:MTLDataTypeBool atIndex:1000];
            [fcv setConstantValue:&cfg[i][1] type:MTLDataTypeBool atIndex:1001];
            [fcv setConstantValue:&cfg[i][2] type:MTLDataTypeBool atIndex:1002];
            id<MTLFunction> ff = [lib newFunctionWithName:@"fs_w100_ubershader" constantValues:fcv error:nil];
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
            d.fragmentFunction = ff;
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:d error:nil];
        }
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.07, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        float pos[4][3] = {{-0.95f,0.75f,0},{0.95f,0.75f,0},{-0.95f,-0.75f,0},{0.95f,-0.75f,0}};
        float col[4][3] = {{0.90f,0.35f,0.28f},{0.35f,0.85f,0.42f},{0.28f,0.52f,0.92f},{0.95f,0.75f,0.22f}};
        for (int i = 0; i < 4; ++i) {
            [e setRenderPipelineState:psos[i]];
            W96Mat4 m = w96_mat_trans(pos[i][0], pos[i][1], pos[i][2]);
            W96MVPHost u = w98_mk_mvp(vp, m, col[i][0], col[i][1], col[i][2], 1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_03_function_constants_ubershader_3d", rt, W, H);
    }

    // ---- 04: MTLHeap Suballocated 3D Scene ----
    {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 1024 * 1024;
        hd.storageMode = MTLStorageModeShared;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        id<MTLBuffer> hVb = [heap newBufferWithLength:sizeof(cubeV) options:MTLResourceStorageModeShared];
        id<MTLBuffer> hIb = [heap newBufferWithLength:sizeof(cubeI) options:MTLResourceStorageModeShared];
        memcpy(hVb.contents, cubeV, sizeof(cubeV));
        memcpy(hIb.contents, cubeI, sizeof(cubeI));
        MTLTextureDescriptor *rtD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        rtD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; rtD.storageMode = MTLStorageModeShared;
        id<MTLTexture> hRt = [heap newTextureWithDescriptor:rtD];
        MTLTextureDescriptor *dtD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dtD.usage = MTLTextureUsageRenderTarget; dtD.storageMode = MTLStorageModeShared;
        id<MTLTexture> hDt = [heap newTextureWithDescriptor:dtD];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = hRt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.14, 0.22, 1);
        rp.depthAttachment.texture = hDt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e useHeap:heap stages:MTLRenderStageVertex | MTLRenderStageFragment];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:hVb offset:0 atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.65f), w96_mat_scale(1.5f, 1.5f, 1.5f));
        W96MVPHost u = w98_mk_mvp(vp, m, 0.30f, 0.82f, 0.68f, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:hIb indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_04_mtlheap_3d_scene", hRt, W, H);
    }

    // ---- 05: Multi-Command-Buffer MTLSharedEvent + MTLFence Sync ----
    {
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        id<MTLFence> fence = [dev newFence];
        id<MTLTexture> midTex = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        od.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> outTex = [dev newTextureWithDescriptor:od];
        id<MTLComputePipelineState> cpGrade = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w100_post_grade"] error:nil];

        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = midTex; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.14, 0.18, 0.28, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb1 renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_lit]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 mS = w96_mat_scale(1.45f, 1.45f, 1.45f);
        W96MVPHost uS = w98_mk_mvp(vp, mS, 0.94f, 0.56f, 0.22f, 1);
        [e setVertexBytes:&uS length:sizeof(uS) atIndex:1]; [e setFragmentBytes:&uS length:sizeof(uS) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e updateFence:fence afterStages:MTLRenderStageFragment];
        [e endEncoding];
        [cb1 encodeSignalEvent:ev value:1];
        [cb1 commit];

        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        [cb2 encodeWaitForEvent:ev value:1];
        id<MTLComputeCommandEncoder> ce = [cb2 computeCommandEncoder];
        [ce waitForFence:fence];
        [ce setComputePipelineState:cpGrade];
        [ce setTexture:midTex atIndex:0]; [ce setTexture:outTex atIndex:1];
        [ce dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb2 commit]; [cb2 waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_05_multi_cb_event_fence_3d", outTex, W, H);
    }

    // ---- 06: 3D Motion Vectors + Temporal History Resolve (TAA-style) ----
    {
        id<MTLTexture> histTex = w98_mk_rt(dev, W, H);
        id<MTLTexture> curTex  = w98_mk_rt(dev, W, H);
        id<MTLTexture> velTex  = w96_make_tex(dev, MTLPixelFormatRG16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt      = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *vd = [MTLRenderPipelineDescriptor new];
        vd.vertexFunction = [lib newFunctionWithName:@"vs_w100_velocity"];
        vd.fragmentFunction = [lib newFunctionWithName:@"fs_w100_velocity"];
        vd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        vd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        vd.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Float;
        id<MTLRenderPipelineState> pso_vel = [dev newRenderPipelineStateWithDescriptor:vd error:nil];
        id<MTLRenderPipelineState> pso_taa = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w100_taa_resolve");

        W96Mat4 mPrev = w96_mat_mul(w96_mat_trans(-0.35f, 0, 0), w96_mat_mul(w96_mat_roty(0.35f), w96_mat_scale(1.3f, 1.3f, 1.3f)));
        W96Mat4 mCur  = w96_mat_mul(w96_mat_trans( 0.25f, 0, 0), w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.3f, 1.3f, 1.3f)));
        struct { W96Mat4 cmvp; W96Mat4 pmvp; W96Mat4 mod; float col[4]; } vu0 = {
            w96_mat_mul(vp, mPrev), w96_mat_mul(vp, mPrev), mPrev, {0.30f, 0.72f, 0.95f, 1}
        };
        struct { W96Mat4 cmvp; W96Mat4 pmvp; W96Mat4 mod; float col[4]; } vu1 = {
            w96_mat_mul(vp, mCur), w96_mat_mul(vp, mPrev), mCur, {0.95f, 0.45f, 0.28f, 1}
        };

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Frame 0 (history)
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = histTex; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp0.colorAttachments[1].texture = velTex; rp0.colorAttachments[1].loadAction = MTLLoadActionClear; rp0.colorAttachments[1].storeAction = MTLStoreActionDontCare;
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_vel]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0]; [e0 setVertexBytes:&vu0 length:sizeof(vu0) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];
        // Frame 1 (current + velocity)
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = curTex; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp1.colorAttachments[1].texture = velTex; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_vel]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0]; [e1 setVertexBytes:&vu1 length:sizeof(vu1) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];
        // Resolve
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso_taa];
        [e2 setFragmentTexture:curTex atIndex:0]; [e2 setFragmentTexture:histTex atIndex:1]; [e2 setFragmentTexture:velTex atIndex:2];
        [e2 setFragmentSamplerState:smp_lin atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_06_taa_motion_vectors_3d", rt, W, H);
    }

    // ---- 07: Shadow-Aware 3D Volumetric God-Rays ----
    {
        id<MTLTexture> shMap = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> scCol = w98_mk_rt(dev, W, H);
        id<MTLTexture> scDep = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLRenderPipelineState> pso_sh = w96_make_pso(dev, lib, @"vs_w96_mesh3d", nil, MTLPixelFormatInvalid, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_vr = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w100_volumetric_rays");

        W96Mat4 lv = w96_mat_lookat(2.5f, 3.8f, -1.8f, 0, -0.2f, 0, 0, 1, 0);
        W96Mat4 lvp = w96_mat_mul(w96_mat_ortho(-3.2f, 3.2f, -3.2f, 3.2f, 0.5f, 14.0f), lv);
        // Compute inv_vp
        float aug[4][8];
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) { aug[r][c] = vp.m[c*4+r]; aug[r][c+4] = (r == c) ? 1.0f : 0.0f; }
        for (int col = 0; col < 4; ++col) {
            int piv = col;
            for (int r = col + 1; r < 4; ++r) if (fabsf(aug[r][col]) > fabsf(aug[piv][col])) piv = r;
            if (piv != col) for (int j = 0; j < 8; ++j) { float t = aug[col][j]; aug[col][j] = aug[piv][j]; aug[piv][j] = t; }
            float inv = 1.0f / aug[col][col];
            for (int j = 0; j < 8; ++j) aug[col][j] *= inv;
            for (int r = 0; r < 4; ++r) if (r != col) { float f = aug[r][col]; for (int j = 0; j < 8; ++j) aug[r][j] -= f * aug[col][j]; }
        }
        struct { W96Mat4 inv_vp; W96Mat4 light_vp; float cam[4]; float lp[4]; } vru;
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) vru.inv_vp.m[c*4+r] = aug[r][c+4];
        vru.light_vp = lvp;
        vru.cam[0] = 2.8f; vru.cam[1] = 2.3f; vru.cam[2] = 3.6f; vru.cam[3] = 1;
        vru.lp[0]  = 2.5f; vru.lp[1]  = 3.8f; vru.lp[2]  =-1.8f; vru.lp[3]  = 1;

        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.8f, 0), w96_mat_scale(4.5f, 0.12f, 4.5f));
        W96Mat4 mPl = w96_mat_mul(w96_mat_trans(0.2f, 0.35f, -0.2f), w96_mat_scale(0.65f, 1.5f, 0.65f));
        W96MVPHost uShPl = w98_mk_mvp(lvp, mPl, 1, 1, 1, 1);
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.28f, 0.30f, 0.36f, 1);
        W96MVPHost uPl = w98_mk_mvp(vp, mPl, 0.55f, 0.35f, 0.30f, 1);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.depthAttachment.texture = shMap; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_sh]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0]; [e0 setVertexBytes:&uShPl length:sizeof(uShPl) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = scCol; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp1.depthAttachment.texture = scDep; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_lit]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e1 setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&uPl length:sizeof(uPl) atIndex:1]; [e1 setFragmentBytes:&uPl length:sizeof(uPl) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso_vr];
        [e2 setFragmentBytes:&vru length:sizeof(vru) atIndex:0];
        [e2 setFragmentTexture:scCol atIndex:0]; [e2 setFragmentTexture:scDep atIndex:1]; [e2 setFragmentTexture:shMap atIndex:2];
        [e2 setFragmentSamplerState:smp_lin atIndex:0]; [e2 setFragmentSamplerState:smp_cmp atIndex:1];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_07_volumetric_fog_godrays_3d", rt, W, H);
    }

    // ---- 08: 2-Pass Stencil Selection Outline ----
    {
        id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);
        MTLRenderPipelineDescriptor *d0 = [MTLRenderPipelineDescriptor new];
        d0.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"]; d0.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        d0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d0.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; d0.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_hero = [dev newRenderPipelineStateWithDescriptor:d0 error:nil];

        MTLRenderPipelineDescriptor *d1 = [MTLRenderPipelineDescriptor new];
        d1.vertexFunction = [lib newFunctionWithName:@"vs_w100_outline_extrude"]; d1.fragmentFunction = [lib newFunctionWithName:@"fs_w96_solid_wire"];
        d1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; d1.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_out = [dev newRenderPipelineStateWithDescriptor:d1 error:nil];

        MTLDepthStencilDescriptor *sd0 = [MTLDepthStencilDescriptor new];
        sd0.depthCompareFunction = MTLCompareFunctionLessEqual; sd0.depthWriteEnabled = YES;
        sd0.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        sd0.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        sd0.backFaceStencil = sd0.frontFaceStencil;
        id<MTLDepthStencilState> dss_mark = [dev newDepthStencilStateWithDescriptor:sd0];

        MTLDepthStencilDescriptor *sd1 = [MTLDepthStencilDescriptor new];
        sd1.depthCompareFunction = MTLCompareFunctionAlways; sd1.depthWriteEnabled = NO;
        sd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        sd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        sd1.backFaceStencil = sd1.frontFaceStencil;
        id<MTLDepthStencilState> dss_out = [dev newDepthStencilStateWithDescriptor:sd1];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 mH = w96_mat_scale(1.35f, 1.35f, 1.35f);
        W96MVPHost uH = w98_mk_mvp(vp, mH, 0.25f, 0.62f, 0.92f, 1);
        W96MVPHost uO = w98_mk_mvp(vp, mH, 1.00f, 0.82f, 0.15f, 1);
        [e setRenderPipelineState:pso_hero]; [e setDepthStencilState:dss_mark]; [e setStencilReferenceValue:1];
        [e setVertexBytes:&uH length:sizeof(uH) atIndex:1]; [e setFragmentBytes:&uH length:sizeof(uH) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];

        [e setRenderPipelineState:pso_out]; [e setDepthStencilState:dss_out]; [e setStencilReferenceValue:1];
        [e setVertexBytes:&uO length:sizeof(uO) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_08_stencil_selection_outline_3d", rt, W, H);
    }

    // ---- 09: 3D World-Space Triplanar Texture Mapping ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> pat = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = (y * 16 + x) * 4;
            int g = (x < 2 || y < 2) ? 1 : 0;
            px[i+0] = g ? 240 : (uint8_t)(60 + x * 10);
            px[i+1] = g ? 210 : (uint8_t)(80 + y * 9);
            px[i+2] = g ? 90  : 140;
            px[i+3] = 255;
        }
        [pat replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso_tri = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w100_triplanar", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_tri]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.6f, 1.6f, 1.6f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1, 1, 1, 1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:pat atIndex:0]; [e setFragmentSamplerState:smp_rep atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_09_triplanar_procedural_3d", rt, W, H);
    }

    // ---- 10: PBR Clearcoat + Thin-Film Iridescence ----
    {
        id<MTLRenderPipelineState> pso_ir = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w100_clearcoat_iridescent", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ir]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.6f, 1.6f, 1.6f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1, 1, 1, 1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_10_pbr_clearcoat_iridescence_3d", rt, W, H);
    }

    // ---- 11: Compute-Packed 16-Light Forward+ 3D Scene ----
    {
        id<MTLComputePipelineState> cpL = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w100_pack_lights"] error:nil];
        id<MTLRenderPipelineState> pso_ml = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w100_multi_light_16", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLBuffer> bLights = [dev newBufferWithLength:16 * 32 options:MTLResourceStorageModeShared];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpL]; [ce setBuffer:bLights offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.03, 0.04, 0.07, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ml]; [e setDepthStencilState:dss_less];
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setFragmentBuffer:bLights offset:0 atIndex:0];
        [e setFragmentBytes:cam length:sizeof(cam) atIndex:1];

        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.78f, 0), w96_mat_scale(5.0f, 0.12f, 5.0f));
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.78f, 0.78f, 0.80f, 1);
        [e setVertexBytes:&uFl length:sizeof(uFl) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 mS = w96_mat_trans(0, 0.1f, 0);
        W96MVPHost uS = w98_mk_mvp(vp, mS, 0.90f, 0.90f, 0.92f, 1);
        [e setVertexBytes:&uS length:sizeof(uS) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_11_compute_clustered_lights_3d", rt, W, H);
    }

    // ---- 12: Wave 100 Grand 3D Showcase (Compute Terrain + Clearcoat + Iridescence + ACES HDR) ----
    {
        id<MTLComputePipelineState> cpTer = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w99_gen_terrain"] error:nil];
        id<MTLBuffer> vbTer = [dev newBufferWithLength:81 * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibTer = [dev newBufferWithLength:384 * sizeof(uint32_t) options:MTLResourceStorageModeShared];

        id<MTLRenderPipelineState> pso_ter = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_terrain_biome", MTLPixelFormatRGBA16Float, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_cc  = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w100_clearcoat_iridescent", MTLPixelFormatRGBA16Float, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_sss = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w99_sss_jade", MTLPixelFormatRGBA16Float, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> pso_tm  = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w100_grand_tonemap");

        id<MTLTexture> hdrRt = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt    = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt    = w98_mk_rt(dev, W, H);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpTer];
        [ce setBuffer:vbTer offset:0 atIndex:0]; [ce setBuffer:ibTer offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(9, 9, 1) threadsPerThreadgroup:MTLSizeMake(3, 3, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = hdrRt; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.18, 0.28, 0.48, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setDepthStencilState:dss_less];
        // Terrain
        [e0 setRenderPipelineState:pso_ter];
        [e0 setVertexBuffer:vbTer offset:0 atIndex:0];
        W96Mat4 mT = w96_mat_trans(0, -0.55f, 0);
        W96MVPHost uT = w98_mk_mvp(vp, mT, 1, 1, 1, 1);
        [e0 setVertexBytes:&uT length:sizeof(uT) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:384 indexType:MTLIndexTypeUInt32 indexBuffer:ibTer indexBufferOffset:0];
        // Two hero spheres (iridescent clearcoat + backlit jade SSS)
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        [e0 setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e0 setRenderPipelineState:pso_cc];
        W96Mat4 mL = w96_mat_trans(-0.85f, 0.55f, 0.25f);
        W96MVPHost uL = w98_mk_mvp(vp, mL, 1, 1, 1, 1);
        [e0 setVertexBytes:&uL length:sizeof(uL) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];

        [e0 setRenderPipelineState:pso_sss];
        W96Mat4 mR = w96_mat_trans(0.85f, 0.55f, -0.15f);
        W96MVPHost uR = w98_mk_mvp(vp, mR, 1, 1, 1, 1);
        [e0 setVertexBytes:&uR length:sizeof(uR) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_tm];
        [e1 setFragmentTexture:hdrRt atIndex:0]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w100_12_grand_3d_milestone_100", rt, W, H);
    }

    } // @autoreleasepool
}
