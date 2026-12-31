// Wave 137 (P5 #15): Complete simdgroup_matrix + Views + Dynamic Offsets + Atomic CAS + Discard/DepthAny (+8 tests)
// 1. simdgroup_float8x8(diag_s) init_diag + make_filled bias + MMA -> bit-exact u32
// 2. simdgroup_half8x8(diag_s) init_diag + make_filled bias + MMA -> bit-exact u32
// 3. sRGB texture view over linear RGBA8Unorm texture (MUTABLE_FORMAT_BIT) -> u8x4
// 4. 2D slice texture view of CubeMap face + render-to-face-view -> u8x4
// 5. Dynamic setVertexBufferOffset: + setFragmentBufferOffset: mid-pass -> u8x4
// 6. Dynamic compute setBufferOffset: across 2 dispatches in one encoder -> bit-exact u32
// 7. atomic_compare_exchange_weak_explicit retry loop on device & threadgroup atomic_uint -> bit-exact u32
// 8. Fragment discard_fragment() + [[depth(any)]] interacting with 3D depth test -> u8x4

static int w137_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

typedef struct {
    float offset_scale[4];
    float tint[4];
} W137DynUBHost;

static void run_wave137_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: simdgroup_float8x8(diag_s) init_diag + bias ----
    if (w137_match(filter, "w137_01_sgm_init_diag_f32_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w137_sgm_init_diag_f32"] error:&err];
        float A[64];
        for (int i = 0; i < 64; ++i) A[i] = (float)((i % 7) + 1);
        float diagS = 2.5f;
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bS = [dev newBufferWithBytes:&diagS length:sizeof(diagS) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 64 * sizeof(float));
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bC offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bS offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w137_01_sgm_init_diag_f32_exact", bOut, 64);
    }

    // ---- Test 2: simdgroup_half8x8(diag_s) init_diag + bias ----
    if (w137_match(filter, "w137_02_sgm_init_diag_f16_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w137_sgm_init_diag_f16"] error:&err];
        uint16_t A[64];
        for (int i = 0; i < 64; ++i) A[i] = w129_f32_to_f16((float)((i % 5) + 1) * 0.5f);
        uint16_t diagS = w129_f32_to_f16(1.5f);
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bS = [dev newBufferWithBytes:&diagS length:sizeof(diagS) options:MTLResourceStorageModeShared];
        memset(bC.contents, 0, 64 * sizeof(uint16_t));
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bC offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bS offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w137_02_sgm_init_diag_f16_exact", bOut, 64);
    }

    // ---- Test 3: sRGB texture view over linear RGBA8Unorm texture ----
    if (w137_match(filter, "w137_03_tex_view_srgb_linear_toggle_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w137_srgb_linear_cmp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> linTex = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int o = (y * 16 + x) * 4;
                px[o + 0] = (uint8_t)(x * 16 + 8);
                px[o + 1] = (uint8_t)(y * 16 + 8);
                px[o + 2] = 128;
                px[o + 3] = 255;
            }
        [linTex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> srgbView = [linTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert quad[4] = {
            {{-1, -1, 0}, {0, 1, 0}}, {{1, -1, 0}, {1, 1, 0}},
            {{-1,  1, 0}, {0, 0, 0}}, {{1,  1, 0}, {1, 0, 0}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:linTex atIndex:0];
        [enc setFragmentTexture:srgbView atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w137_03_tex_view_srgb_linear_toggle_3d", 4);
    }

    // ---- Test 4: 2D slice view of CubeMap face + render-to-face-view ----
    if (w137_match(filter, "w137_04_tex_view_cube_face_2d_rt")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w136_sample_cube"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> cubeTex = [dev newTextureWithDescriptor:cd];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert fq[4] = {
            {{-1, -1, 0}, {0, 1, 0}}, {{1, -1, 0}, {1, 1, 0}},
            {{-1,  1, 0}, {0, 0, 0}}, {{1,  1, 0}, {1, 0, 0}},
        };
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Render distinct solid colors into all 6 cube faces via 2D slice views
        float fcols[6][3] = {
            {0.95f, 0.20f, 0.20f}, {0.20f, 0.90f, 0.25f}, {0.20f, 0.35f, 0.95f},
            {0.95f, 0.85f, 0.15f}, {0.85f, 0.25f, 0.90f}, {0.15f, 0.85f, 0.90f},
        };
        for (NSUInteger face = 0; face < 6; ++face) {
            id<MTLTexture> fview = [cubeTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                              textureType:MTLTextureType2D
                                                                   levels:NSMakeRange(0, 1)
                                                                   slices:NSMakeRange(face, 1)];
            W128Vert tri[3] = {
                {{ 0.0f,  0.75f, 0.0f}, {fcols[face][0], fcols[face][1], fcols[face][2]}},
                {{-0.75f, -0.75f, 0.0f}, {fcols[face][0], fcols[face][1], fcols[face][2]}},
                {{ 0.75f, -0.75f, 0.0f}, {fcols[face][0], fcols[face][1], fcols[face][2]}},
            };
            id<MTLBuffer> vbT = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = fview;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso1];
            [enc setVertexBuffer:vbT offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [enc2 setRenderPipelineState:pso2];
        [enc2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [enc2 setFragmentTexture:cubeTex atIndex:0];
        [enc2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w137_04_tex_view_cube_face_2d_rt", 4);
    }

    // ---- Test 5: Dynamic setVertexBufferOffset: + setFragmentBufferOffset: mid-pass ----
    if (w137_match(filter, "w137_05_dynamic_buf_offsets_render_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w137_dyn_off"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w137_dyn_off"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert unitQ[4] = {
            {{-0.375f, -0.375f, 0}, {1.0f, 0.9f, 0.8f}}, {{0.375f, -0.375f, 0}, {0.9f, 1.0f, 0.8f}},
            {{-0.375f,  0.375f, 0}, {0.8f, 0.9f, 1.0f}}, {{0.375f,  0.375f, 0}, {1.0f, 1.0f, 1.0f}},
        };
        uint8_t ring[256 * 3];
        memset(ring, 0, sizeof(ring));
        W137DynUBHost u0 = {{-0.50f, -0.50f, 1.0f, 1.0f}, {0.95f, 0.25f, 0.25f, 1.0f}};
        W137DynUBHost u1 = {{ 0.50f, -0.50f, 1.0f, 1.0f}, {0.25f, 0.95f, 0.35f, 1.0f}};
        W137DynUBHost u2 = {{ 0.00f,  0.50f, 1.0f, 1.0f}, {0.25f, 0.45f, 0.95f, 1.0f}};
        memcpy(ring + 0, &u0, sizeof(u0));
        memcpy(ring + 256, &u1, sizeof(u1));
        memcpy(ring + 512, &u2, sizeof(u2));
        id<MTLBuffer> vb = [dev newBufferWithBytes:unitQ length:sizeof(unitQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ub = [dev newBufferWithBytes:ring length:sizeof(ring) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexBuffer:ub offset:0 atIndex:1];
        [enc setFragmentBuffer:ub offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setVertexBufferOffset:256 atIndex:1];
        [enc setFragmentBufferOffset:256 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setVertexBufferOffset:512 atIndex:1];
        [enc setFragmentBufferOffset:512 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w137_05_dynamic_buf_offsets_render_3d", 4);
    }

    // ---- Test 6: Dynamic compute setBufferOffset: across 2 dispatches ----
    if (w137_match(filter, "w137_06_dynamic_buf_offsets_compute_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w137_dyn_off"] error:&err];
        uint32_t inArr[128];
        for (int i = 0; i < 128; ++i) inArr[i] = (uint32_t)(i + 10);
        id<MTLBuffer> bIn = [dev newBufferWithBytes:inArr length:sizeof(inArr) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:128 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 128 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bIn offset:0 atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:1];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc setBufferOffset:256 atIndex:0]; // element 64
        [enc setBufferOffset:64 atIndex:1];  // element 16
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w137_06_dynamic_buf_offsets_compute_exact", bOut, 32);
    }

    // ---- Test 7: atomic_compare_exchange_weak_explicit retry loop on device & threadgroup ----
    if (w137_match(filter, "w137_07_atomic_cas_loop_tg_and_dev_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w137_atomic_cas_loop"] error:&err];
        uint32_t initAcc = 100u;
        id<MTLBuffer> bAcc = [dev newBufferWithBytes:&initAcc length:sizeof(initAcc) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:2 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 2 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bAcc offset:0 atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w137_07_atomic_cas_loop_tg_and_dev_exact", bOut, 2);
    }

    // ---- Test 8: Fragment discard_fragment() + [[depth(any)]] interacting with 3D depth ----
    if (w137_match(filter, "w137_08_discard_and_depth_any_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w137_discard_depth_any"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoDome = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoPlane = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert domeQ[4] = {
            {{-0.85f, -0.85f, 0.5f}, {0, 0, 0}}, {{0.85f, -0.85f, 0.5f}, {1, 0, 0}},
            {{-0.85f,  0.85f, 0.5f}, {0, 1, 0}}, {{0.85f,  0.85f, 0.5f}, {1, 1, 0}},
        };
        W128Vert cutPlane[4] = {
            {{-0.90f, -0.90f, 0.45f}, {0.15f, 0.55f, 0.90f}}, {{0.90f, -0.90f, 0.45f}, {0.15f, 0.55f, 0.90f}},
            {{-0.90f,  0.90f, 0.45f}, {0.15f, 0.55f, 0.90f}}, {{0.90f,  0.90f, 0.45f}, {0.15f, 0.55f, 0.90f}},
        };
        id<MTLBuffer> vbDome = [dev newBufferWithBytes:domeQ length:sizeof(domeQ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbPlane = [dev newBufferWithBytes:cutPlane length:sizeof(cutPlane) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setDepthStencilState:dss];
        [enc setRenderPipelineState:psoDome];
        [enc setVertexBuffer:vbDome offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setRenderPipelineState:psoPlane];
        [enc setVertexBuffer:vbPlane offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w137_08_discard_and_depth_any_3d", 4);
    }
}
