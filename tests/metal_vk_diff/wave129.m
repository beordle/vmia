// Wave 129 (P5 #7): Zero-extension Metal 3 simdgroup_matrix_8x8
// 1. simdgroup_float8x8 multiply_accumulate + make_filled_simdgroup_matrix -> bit-exact u32
// 2. simdgroup_half8x8 load/multiply/store -> bit-exact u32
// 3. simdgroup_load(transpose=true) + simdgroup_store(transpose=true) -> bit-exact u32
// 4. 16x16x16 tiled GEMM with K-loop OpPhi + matrix_origin + elements_per_row=16 -> bit-exact u32
// 5. threadgroup float[64] shared memory simdgroup_load + simdgroup_store -> bit-exact u32
// 6. Compute simdgroup_float8x8 vertex/color transform -> 3D Render Pass

static int w129_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static uint16_t w129_f32_to_f16(float x) {
    uint32_t u;
    memcpy(&u, &x, 4);
    uint32_t s = (u >> 16) & 0x8000u;
    int e = (int)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = u & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}

static void run_wave129_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: simdgroup_float8x8 MMA + init_filled ----
    if (w129_match(filter, "w129_01_sgm_float8x8_mma_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w129_sgm_f32_mma"] error:&err];
        float A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = (float)((r + 1) + c * 2);
                B[r * 8 + c] = (float)((c + 1) * 3 + r);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));
        memset(bC.contents, 0, 64 * sizeof(float));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bC offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w129_01_sgm_float8x8_mma_exact", bOut, 64);
    }

    // ---- Test 2: simdgroup_half8x8 multiply ----
    if (w129_match(filter, "w129_02_sgm_half8x8_mul_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w129_sgm_f16_mul"] error:&err];
        uint16_t A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = w129_f32_to_f16((float)((r + c) % 5 + 1));
                B[r * 8 + c] = w129_f32_to_f16((float)((r * 2 + c) % 4 + 1));
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(uint16_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));
        memset(bC.contents, 0, 64 * sizeof(uint16_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bC offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w129_02_sgm_half8x8_mul_exact", bOut, 64);
    }

    // ---- Test 3: Transposed load & store ----
    if (w129_match(filter, "w129_03_sgm_transpose_load_store_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w129_sgm_transpose"] error:&err];
        float A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = (float)(r * 3 + c + 1);
                B[r * 8 + c] = (float)(c * 2 + r + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));
        memset(bC.contents, 0, 64 * sizeof(float));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bC offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w129_03_sgm_transpose_load_store_exact", bOut, 64);
    }

    // ---- Test 4: 16x16x16 tiled GEMM with K-loop OpPhi & matrix_origin ----
    if (w129_match(filter, "w129_04_sgm_tiled_gemm_kloop_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w129_sgm_gemm16"] error:&err];
        float A[256], B[256];
        for (int r = 0; r < 16; ++r)
            for (int c = 0; c < 16; ++c) {
                A[r * 16 + c] = (float)((r + c * 2) % 7 + 1);
                B[r * 16 + c] = (float)((r * 3 + c) % 5 + 1);
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:256 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:256 * sizeof(float) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 256 * sizeof(uint32_t));
        memset(bC.contents, 0, 256 * sizeof(float));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc setBuffer:bC offset:0 atIndex:3];
        [enc dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w129_04_sgm_tiled_gemm_kloop_exact", bOut, 256);
    }

    // ---- Test 5: threadgroup shared memory simdgroup_load + simdgroup_store ----
    if (w129_match(filter, "w129_05_sgm_threadgroup_shared_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w129_sgm_tg_shared"] error:&err];
        float A[64], B[64];
        for (int r = 0; r < 8; ++r)
            for (int c = 0; c < 8; ++c) {
                A[r * 8 + c] = (float)(r + c + 1);
                B[r * 8 + c] = (float)((r == c) ? 3 : ((r + c) % 3));
            }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 64 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:bA offset:0 atIndex:0];
        [enc setBuffer:bB offset:0 atIndex:1];
        [enc setBuffer:bOut offset:0 atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w129_05_sgm_threadgroup_shared_exact", bOut, 64);
    }

    // ---- Test 6: Compute simdgroup_float8x8 vertex/color transform -> 3D Render Pass ----
    if (w129_match(filter, "w129_06_sgm_neural_3d_shade")) {
        NSError *err = nil;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w129_sgm_to_vtx"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w126_buf_tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w126_passthru"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        // 6 vertices in rows 0..5: [x, y, z, r, g, b, 0, 0]
        float inM[64] = {0};
        float pts[6][6] = {
            {-0.75f, -0.65f, 0.0f, 0.95f, 0.25f, 0.20f},
            { 0.75f, -0.65f, 0.0f, 0.20f, 0.90f, 0.35f},
            { 0.75f,  0.65f, 0.0f, 0.20f, 0.45f, 0.95f},
            {-0.75f, -0.65f, 0.0f, 0.95f, 0.25f, 0.20f},
            { 0.75f,  0.65f, 0.0f, 0.20f, 0.45f, 0.95f},
            {-0.75f,  0.65f, 0.0f, 0.95f, 0.85f, 0.20f},
        };
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 6; ++j) inM[i * 8 + j] = pts[i][j];

        // 8x8 block matrix: 2D rotation on XY + color mix on RGB
        float wtM[64] = {0};
        wtM[0 * 8 + 0] =  0.92f; wtM[0 * 8 + 1] =  0.30f;
        wtM[1 * 8 + 0] = -0.30f; wtM[1 * 8 + 1] =  0.92f;
        wtM[2 * 8 + 2] =  1.00f;
        wtM[3 * 8 + 3] =  0.80f; wtM[3 * 8 + 4] =  0.20f;
        wtM[4 * 8 + 4] =  0.80f; wtM[4 * 8 + 5] =  0.20f;
        wtM[5 * 8 + 5] =  0.80f; wtM[5 * 8 + 3] =  0.20f;
        wtM[6 * 8 + 6] =  1.00f; wtM[7 * 8 + 7] =  1.00f;

        id<MTLBuffer> bIn = [dev newBufferWithBytes:inM length:sizeof(inM) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bW = [dev newBufferWithBytes:wtM length:sizeof(wtM) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bVtx = [dev newBufferWithLength:6 * 32 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget, 1, 1);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:bIn offset:0 atIndex:0];
        [cenc setBuffer:bW offset:0 atIndex:1];
        [cenc setBuffer:bVtx offset:0 atIndex:2];
        [cenc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.11, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:bVtx offset:0 atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w129_06_sgm_neural_3d_shade", 4);
    }
}
