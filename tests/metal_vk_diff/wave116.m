// Wave 116: P2 #3 — Vertex Amplification, Multi-Viewport, Function Constants, VFT & Layered RT (+6 tests)

static void run_wave116_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    // ---- 01: Vertex Amplification Stereo Split-Screen (amplification_id 0/1) ----
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w116_vertex_amp"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w114_vcol_lit"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.maxVertexAmplificationCount = 2;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        struct { W96Mat4 mvp[2]; float tint[2][4]; } su;
        W96Mat4 projHalf = w96_mat_persp(0.92f, 0.5f, 0.2f, 30.0f, 0);
        W96Mat4 vL = w96_mat_lookat(-1.2f, 1.6f, 3.2f, 0, 0, 0, 0, 1, 0);
        W96Mat4 vR = w96_mat_lookat( 1.2f, 1.6f, 3.2f, 0, 0, 0, 0, 1, 0);
        su.mvp[0] = w96_mat_mul(projHalf, vL);
        su.mvp[1] = w96_mat_mul(projHalf, vR);
        su.tint[0][0]=0.94f; su.tint[0][1]=0.35f; su.tint[0][2]=0.26f; su.tint[0][3]=1.0f;
        su.tint[1][0]=0.26f; su.tint[1][1]=0.74f; su.tint[1][2]=0.96f; su.tint[1][3]=1.0f;

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        MTLViewport vps[2] = {
            {0, 0, W / 2.0, H, 0, 1},
            {W / 2.0, 0, W / 2.0, H, 0, 1},
        };
        MTLVertexAmplificationViewMapping maps[2] = {{0, 0}, {1, 0}};
        [e setViewports:vps count:2];
        [e setVertexAmplificationCount:2 viewMappings:maps];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setVertexBytes:&su length:sizeof(su) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w116_01_vertex_amp_stereo_split_3d", rt, W, H);
    }

    // ---- 02: Multi-Viewport + Multi-Scissor 4-Quadrant Single Draw ([[viewport_array_index]]) ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w116_multi_vp", @"fs_w116_multi_vp", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        struct { W96Mat4 mvp[4]; float col[4][4]; } qu;
        W96Mat4 cams[4] = {
            w96_mat_lookat( 2.2f,  1.5f,  2.5f, 0,0,0, 0,1,0),
            w96_mat_lookat(-2.2f,  1.5f,  2.5f, 0,0,0, 0,1,0),
            w96_mat_lookat( 2.2f, -1.5f,  2.5f, 0,0,0, 0,1,0),
            w96_mat_lookat( 0.0f,  2.8f,  2.0f, 0,0,0, 0,1,0),
        };
        const float cols[4][3] = {{0.95f,0.28f,0.22f},{0.24f,0.86f,0.38f},{0.26f,0.54f,0.96f},{0.96f,0.80f,0.20f}};
        for (int i = 0; i < 4; ++i) {
            qu.mvp[i] = w96_mat_mul(proj, cams[i]);
            qu.col[i][0]=cols[i][0]; qu.col[i][1]=cols[i][1]; qu.col[i][2]=cols[i][2]; qu.col[i][3]=1.0f;
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        MTLViewport vps[4] = {
            {0,     0,     W/2.0, H/2.0, 0, 1},
            {W/2.0, 0,     W/2.0, H/2.0, 0, 1},
            {0,     H/2.0, W/2.0, H/2.0, 0, 1},
            {W/2.0, H/2.0, W/2.0, H/2.0, 0, 1},
        };
        MTLScissorRect scs[4] = {
            {2,       2,       W/2 - 4, H/2 - 4},
            {W/2 + 2, 2,       W/2 - 4, H/2 - 4},
            {2,       H/2 + 2, W/2 - 4, H/2 - 4},
            {W/2 + 2, H/2 + 2, W/2 - 4, H/2 - 4},
        };
        [e setViewports:vps count:4];
        [e setScissorRects:scs count:4];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setVertexBytes:&qu length:sizeof(qu) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:4];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w116_02_multi_viewport_4quad_3d", rt, W, H);
    }

    // ---- 03: Function Constants 3D PBR Uber-Shader (2 Specialized PSOs, defined & undefined opt) ----
    {
        MTLFunctionConstantValues *fc1 = [MTLFunctionConstantValues new];
        bool rim1 = true; float sp1 = 16.0f; uint32_t m1 = 0; float g1 = 0.85f;
        [fc1 setConstantValue:&rim1 type:MTLDataTypeBool  atIndex:1160];
        [fc1 setConstantValue:&sp1  type:MTLDataTypeFloat atIndex:1161];
        [fc1 setConstantValue:&m1   type:MTLDataTypeUInt  atIndex:1162];
        [fc1 setConstantValue:&g1   type:MTLDataTypeFloat atIndex:1163];
        id<MTLFunction> fs1 = [lib newFunctionWithName:@"fs_w116_fc_uber" constantValues:fc1 error:nil];

        MTLFunctionConstantValues *fc2 = [MTLFunctionConstantValues new];
        bool rim2 = false; float sp2 = 48.0f; uint32_t m2 = 1; // index 1163 intentionally undefined!
        [fc2 setConstantValue:&rim2 type:MTLDataTypeBool  atIndex:1160];
        [fc2 setConstantValue:&sp2  type:MTLDataTypeFloat atIndex:1161];
        [fc2 setConstantValue:&m2   type:MTLDataTypeUInt  atIndex:1162];
        id<MTLFunction> fs2 = [lib newFunctionWithName:@"fs_w116_fc_uber" constantValues:fc2 error:nil];

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"]; pd1.fragmentFunction = fs1;
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"]; pd2.fragmentFunction = fs2;
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.85f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 1,1,1,1);
        [e setRenderPipelineState:pso1]; [e setVertexBytes:&u1 length:sizeof(u1) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.85f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 1,1,1,1);
        [e setRenderPipelineState:pso2]; [e setVertexBytes:&u2 length:sizeof(u2) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w116_03_func_const_pbr_uber_3d", rt, W, H);
    }

    // ---- 04: Function Constants Compute Specialization (2 Variants, exact u32) ----
    {
        MTLFunctionConstantValues *fc1 = [MTLFunctionConstantValues new];
        uint32_t mul1 = 3; int32_t bias1 = 10; bool xor1 = true; uint32_t opt1 = 77;
        [fc1 setConstantValue:&mul1  type:MTLDataTypeUInt atIndex:1164];
        [fc1 setConstantValue:&bias1 type:MTLDataTypeInt  atIndex:1165];
        [fc1 setConstantValue:&xor1  type:MTLDataTypeBool atIndex:1166];
        [fc1 setConstantValue:&opt1  type:MTLDataTypeUInt atIndex:1167];
        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w116_fc_spec" constantValues:fc1 error:nil] error:nil];

        MTLFunctionConstantValues *fc2 = [MTLFunctionConstantValues new];
        uint32_t mul2 = 5; int32_t bias2 = -2; bool xor2 = false; // opt undefined
        [fc2 setConstantValue:&mul2  type:MTLDataTypeUInt atIndex:1164];
        [fc2 setConstantValue:&bias2 type:MTLDataTypeInt  atIndex:1165];
        [fc2 setConstantValue:&xor2  type:MTLDataTypeBool atIndex:1166];
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w116_fc_spec" constantValues:fc2 error:nil] error:nil];

        uint32_t src[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps1]; [ce setBuffer:bSrc offset:0 atIndex:0]; [ce setBuffer:bOut offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce setComputePipelineState:cps2]; [ce setBuffer:bSrc offset:0 atIndex:0]; [ce setBuffer:bOut offset:32 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w116_04_func_const_compute_spec_cs", bOut, 16);
    }

    // ---- 05: Single-Pass 6-Face CubeMap Rendering ([[render_target_array_index]]) + Sphere Reflection ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> cubeRt = [dev newTextureWithDescriptor:td];

        MTLTextureDescriptor *tdd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:32 mipmapped:NO];
        tdd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> cubeDt = [dev newTextureWithDescriptor:tdd];

        MTLRenderPipelineDescriptor *pdc6 = [MTLRenderPipelineDescriptor new];
        pdc6.vertexFunction = [lib newFunctionWithName:@"vs_w116_cube6"];
        pdc6.fragmentFunction = [lib newFunctionWithName:@"fs_w116_layered"];
        pdc6.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdc6.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pdc6.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        id<MTLRenderPipelineState> psoCube = [dev newRenderPipelineStateWithDescriptor:pdc6 error:nil];
        id<MTLRenderPipelineState> psoRefl = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w116_reflect_cube", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        struct { W96Mat4 mvp[6]; float col[6][4]; } cu;
        W96Mat4 cproj = w96_mat_persp(1.2f, 1.0f, 0.2f, 30.0f, 0);
        const float cols[6][3] = {
            {0.95f,0.28f,0.22f}, {0.24f,0.88f,0.40f}, {0.26f,0.56f,0.96f},
            {0.96f,0.82f,0.20f}, {0.86f,0.28f,0.92f}, {0.22f,0.86f,0.88f},
        };
        for (int i = 0; i < 6; ++i) {
            W96Mat4 cv = w96_mat_lookat(2.0f * cosf((float)i), 1.0f, 2.0f * sinf((float)i) + 1.5f, 0,0,0, 0,1,0);
            cu.mvp[i] = w96_mat_mul(cproj, cv);
            cu.col[i][0]=cols[i][0]; cu.col[i][1]=cols[i][1]; cu.col[i][2]=cols[i][2]; cu.col[i][3]=1.0f;
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.renderTargetArrayLength = 6;
        rp1.colorAttachments[0].texture = cubeRt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.14, 0.22, 1);
        rp1.depthAttachment.texture = cubeDt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoCube]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setVertexBytes:&cu length:sizeof(cu) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:6];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore; rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionClear;
        rp2.depthAttachment.storeAction = MTLStoreActionDontCare; rp2.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoRefl]; [e2 setDepthStencilState:dss_less];
        [e2 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 1,1,1,1);
        [e2 setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e2 setFragmentTexture:cubeRt atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w116_05_cubemap_6face_single_pass_3d", rt, W, H);
    }

    // ---- 06: Single-Pass Layered Rendering ([[render_target_array_index]]) into 3-Slice 2D-Array ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arrRt = [dev newTextureWithDescriptor:td];

        MTLTextureDescriptor *tdd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
        tdd.textureType = MTLTextureType2DArray; tdd.arrayLength = 3;
        tdd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> arrDt = [dev newTextureWithDescriptor:tdd];

        id<MTLRenderPipelineState> psoLay = w96_make_pso(dev, lib, @"vs_w116_layered", @"fs_w116_layered", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        MTLRenderPipelineDescriptor *pdc = [MTLRenderPipelineDescriptor new];
        pdc.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdc.fragmentFunction = [lib newFunctionWithName:@"fs_w116_composite_layers"];
        pdc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoComp = [dev newRenderPipelineStateWithDescriptor:pdc error:nil];

        struct { W96Mat4 mvp[4]; float col[4][4]; } lu;
        W96Mat4 cams[3] = {
            w96_mat_lookat( 2.1f,  1.2f, 2.3f, 0,0,0, 0,1,0),
            w96_mat_lookat(-2.1f,  1.2f, 2.3f, 0,0,0, 0,1,0),
            w96_mat_lookat( 0.0f,  2.6f, 1.9f, 0,0,0, 0,1,0),
        };
        const float cols[3][3] = {{0.95f,0.28f,0.22f},{0.24f,0.88f,0.40f},{0.26f,0.56f,0.96f}};
        for (int i = 0; i < 3; ++i) {
            lu.mvp[i] = w96_mat_mul(proj, cams[i]);
            lu.col[i][0]=cols[i][0]; lu.col[i][1]=cols[i][1]; lu.col[i][2]=cols[i][2]; lu.col[i][3]=1.0f;
        }

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.renderTargetArrayLength = 3;
        rp1.colorAttachments[0].texture = arrRt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1);
        rp1.depthAttachment.texture = arrDt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoLay]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setVertexBytes:&lu length:sizeof(lu) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:3];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore; rp2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoComp];
        [e2 setFragmentTexture:arrRt atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w116_06_render_target_array_layered_3d", rt, W, H);
    }
    } // @autoreleasepool
}
