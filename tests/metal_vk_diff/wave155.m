// Wave 155 (+2,000 tests -> ~14,311 total):
// Section A (500): 64/16/8-bit Integer ALU, mulhi, bitfield, saturating add/sub, half2 fma, bitcast
// Section B (500): FP32 & FP16 Transcendental Math, frexp/ldexp/modf/fmod, vector ops & snorm/unorm pack/unpack
// Section C (500): Threadgroup Shared-Memory Parallel Algorithms (Blelloch Scan, Bitonic Sort, Reduction, 2D Conv+Transpose)
// Section D (500): Signed/Unsigned Boundary Atomics (250) + Single-CB Render->Compute->Blit->Render->Compute Barrier Chains (250)

static void dump_tex_wh_w155(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave155_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    char tname[96];

    // =========================================================================
    // Section A: 64/16/8-bit ALU & Bitfield Matrix (500 tests)
    // =========================================================================
    {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_alu"] error:nil];
        id<MTLBuffer> outB = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            uint32_t cfg[4] = {(uint32_t)(k % 13), (uint32_t)(3 + (k % 11)), (uint32_t)(k * 7 + 1), (uint32_t)(k * 13 + 5)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:outB offset:0 atIndex:0];
            [ce setBytes:cfg length:16 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_alu_%03d", k);
            write_raw(out_dir, tname, outB.contents, 32 * 4, "u32");
        }
    }

    // =========================================================================
    // Section B: FP32/FP16 Math, frexp/ldexp/modf & Pack/Unpack Matrix (500 tests)
    // =========================================================================
    {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_math"] error:nil];
        id<MTLBuffer> outB = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            uint32_t mode = (uint32_t)(k % 13);
            float p[4] = {
                -1.2f + 0.08f * (float)(k % 30),
                0.07f + 0.01f * (float)((k / 13) % 5),
                -0.8f + 0.09f * (float)((k / 5) % 20),
                0.05f + 0.01f * (float)(k % 4)
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:outB offset:0 atIndex:0];
            [ce setBytes:p length:16 atIndex:1];
            [ce setBytes:&mode length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_math_%03d", k);
            write_raw(out_dir, tname, outB.contents, 32 * 4, "u32");
        }
    }

    // =========================================================================
    // Section C: Threadgroup Shared-Memory Parallel Algorithms (500 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsScan = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_tg_scan"] error:nil];
        id<MTLComputePipelineState> cpsSort = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_tg_sort"] error:nil];
        id<MTLComputePipelineState> cpsRed  = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_tg_reduce"] error:nil];
        id<MTLComputePipelineState> cpsConv = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_tg_conv"] error:nil];
        id<MTLBuffer> inB  = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];

        // C1: 125 Parallel Prefix Sum (Scan)
        for (int k = 0; k < 125; ++k) {
            uint32_t *ip = (uint32_t *)inB.contents;
            for (uint32_t i = 0; i < 32; ++i) ip[i] = (uint32_t)((i * 7 + k * 13 + 5) & 0xFFu);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsScan];
            [ce setBuffer:inB offset:0 atIndex:0]; [ce setBuffer:outB offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_tg_%03d", idx++);
            write_raw(out_dir, tname, outB.contents, 32 * 4, "u32");
        }
        // C2: 125 Parallel Bitonic Sort
        for (int k = 0; k < 125; ++k) {
            uint32_t *ip = (uint32_t *)inB.contents;
            for (uint32_t i = 0; i < 32; ++i) ip[i] = (uint32_t)(((i * 37 + k * 19) ^ (i * 11)) & 0xFFFFu);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsSort];
            [ce setBuffer:inB offset:0 atIndex:0]; [ce setBuffer:outB offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_tg_%03d", idx++);
            write_raw(out_dir, tname, outB.contents, 32 * 4, "u32");
        }
        // C3: 125 Parallel Tree Reduction (Sum/Min/Max/XOR)
        for (int k = 0; k < 125; ++k) {
            uint32_t *ip = (uint32_t *)inB.contents;
            for (uint32_t i = 0; i < 32; ++i) ip[i] = (uint32_t)((i * 53 + k * 29 + 7) & 0xFFFFu);
            uint32_t op = (uint32_t)(k & 3);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsRed];
            [ce setBuffer:inB offset:0 atIndex:0]; [ce setBuffer:outB offset:0 atIndex:1]; [ce setBytes:&op length:4 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_tg_%03d", idx++);
            write_raw(out_dir, tname, outB.contents, 4, "u32");
        }
        // C4: 125 2D Shared-Memory Tile Transpose + 3x3 Convolution
        for (int k = 0; k < 125; ++k) {
            uint32_t *ip = (uint32_t *)inB.contents;
            for (uint32_t i = 0; i < 64; ++i) ip[i] = (uint32_t)((i * 11 + k * 17 + 3) & 0xFFu);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsConv];
            [ce setBuffer:inB offset:0 atIndex:0]; [ce setBuffer:outB offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_tg_%03d", idx++);
            write_raw(out_dir, tname, outB.contents, 64 * 4, "u32");
        }
    }

    // =========================================================================
    // Section D: Signed/Unsigned Boundary Atomics (250) + Multi-Stage Barrier Chains (250)
    // =========================================================================
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsAU = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_atom_u"] error:nil];
        id<MTLComputePipelineState> cpsAS = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_atom_s"] error:nil];
        id<MTLBuffer> aBuf = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

        // D1a: 150 Unsigned boundary atomics (incl. 0x7FFFFFFF / 0x80000000 / 0xFFFFFFFF)
        static const uint32_t uSeeds[5] = {0u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0x12345678u};
        for (int k = 0; k < 150; ++k) {
            uint32_t op = (uint32_t)(k % 7);
            ((uint32_t *)aBuf.contents)[0] = uSeeds[k % 5];
            uint32_t cfg[4] = {op, (uint32_t)(0x10101u + k * 97u), (uint32_t)(0x7FFFFF00u + k * 13u), (uint32_t)(k * 0x01010101u)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsAU];
            [ce setBuffer:aBuf offset:0 atIndex:0]; [ce setBytes:cfg length:16 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_atom_%03d", idx++);
            write_raw(out_dir, tname, aBuf.contents, 4, "u32");
        }
        // D1b: 100 Signed boundary atomics (negative values, min/max across 0)
        for (int k = 0; k < 100; ++k) {
            int32_t op = (int32_t)(k % 3);
            ((int32_t *)aBuf.contents)[0] = (k & 1) ? -500 : 500;
            int32_t cfg[4] = {op, (k & 2) ? -37 : 41, -600 + k * 11, 0};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsAS];
            [ce setBuffer:aBuf offset:0 atIndex:0]; [ce setBytes:cfg length:16 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_atom_%03d", idx++);
            write_raw(out_dir, tname, aBuf.contents, 4, "u32");
        }

        // D2: 250 Single-CB Render -> Compute -> Blit -> Render -> Compute Barrier Chains (8x8 RGBA8)
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLRenderPipelineState> pGrad = make_pso(dev, lib, @"vs_w125_fs_quad", @"fs_w125_grad", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pSamp = make_pso(dev, lib, @"vs_fullscreen", @"fs_w153_sample_view", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLComputePipelineState> cpsTex = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w155_tex_mod"] error:nil];
        for (int k = 0; k < 250; ++k) {
            float b1[4] = {0.7f + 0.05f * (k % 5), 0.05f * (k % 4), 0.04f * ((k / 4) % 5), 0.03f * ((k / 20) % 5)};
            float tint[4] = {0.6f + 0.08f * (k % 5), 0.7f + 0.05f * ((k / 5) % 5), 0.8f, (float)(k % 3)};
            float b2[4] = {0.8f, 0.02f * (k % 7), 0.03f * (k % 5), 0.04f * (k % 3)};

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            // 1. Render -> t0
            MTLRenderPassDescriptor *rp1 = make_rpd_clear(t0, 0.05, 0.05, 0.05, 1.0);
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pGrad];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e1 endEncoding];
            // 2. Compute: t0 -> t1
            id<MTLComputeCommandEncoder> c1 = [cb computeCommandEncoder];
            [c1 setComputePipelineState:cpsTex];
            [c1 setTexture:t0 atIndex:0]; [c1 setTexture:t1 atIndex:1];
            [c1 setBytes:b1 length:16 atIndex:0];
            [c1 dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [c1 endEncoding];
            // 3. Blit: t1 -> t2
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl copyFromTexture:t1 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(8, 8, 1)
                      toTexture:t2 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [bl endEncoding];
            // 4. Render: sample t2 -> t0
            MTLRenderPassDescriptor *rp2 = make_rpd_clear(t0, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pSamp];
            [e2 setFragmentTexture:t2 atIndex:0]; [e2 setFragmentBytes:tint length:16 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            // 5. Compute: t0 -> t3
            id<MTLComputeCommandEncoder> c2 = [cb computeCommandEncoder];
            [c2 setComputePipelineState:cpsTex];
            [c2 setTexture:t0 atIndex:0]; [c2 setTexture:t3 atIndex:1];
            [c2 setBytes:b2 length:16 atIndex:0];
            [c2 dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [c2 endEncoding];

            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w155_atom_%03d", idx++);
            dump_tex_wh_w155(out_dir, tname, t3, 8, 8);
        }
    }
}
