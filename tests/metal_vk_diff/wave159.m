// Wave 159 (+2,000 tests -> 22,311 total):
// Section A (500): Matrices (2x2/3x3/3x4/4x3/4x4 mul/transpose/det) & Quaternion Rotation/SLERP
// Section B (500): Packed Unaligned Structs (packed_float3, packed_uchar4, packed_short2, ushort)
// Section C (500): Subgroup-Width-Invariant SIMD & Quad Operations (quad_sum/shuffle/broadcast, simd_shuffle/all/any/sum)
// Section D (500): GPU Algorithms (16-bin Atomic Histogram 175, Stream Compaction 175, 4x4 GEMM 150)

static void run_wave159_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    char tname[96];

    // Section A: 500 Matrix & Quaternion tests
    {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w159_mat"] error:nil];
        id<MTLBuffer> outB = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            uint32_t mode = (uint32_t)(k % 5);
            float p[4] = {-0.8f + 0.06f * (float)(k % 25), -0.5f + 0.05f * (float)((k / 5) % 20), 0.1f + 0.07f * (float)(k % 10), -0.4f + 0.08f * (float)((k / 10) % 10)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:outB offset:0 atIndex:0]; [ce setBytes:p length:16 atIndex:1]; [ce setBytes:&mode length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w159_mat_%03d", k);
            write_raw(out_dir, tname, outB.contents, 32 * 4, "u8x4");
        }
    }

    // Section B: 500 Packed Unaligned Struct tests
    {
        typedef struct {
            float pos[3];
            uint8_t col[4];
            int16_t uv[2];
            uint16_t flags;
            uint16_t _pad;
        } W159PackedHost;
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w159_packed"] error:nil];
        id<MTLBuffer> inB  = [dev newBufferWithLength:32 * sizeof(W159PackedHost) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outB = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            W159PackedHost *arr = (W159PackedHost *)inB.contents;
            for (int i = 0; i < 32; ++i) {
                arr[i].pos[0] = 0.25f * (float)((i + k) & 15);
                arr[i].pos[1] = -0.5f + 0.125f * (float)((i * 3 + k) & 15);
                arr[i].pos[2] = 0.125f * (float)(i & 7);
                arr[i].col[0] = (uint8_t)((i * 7 + k) & 255);
                arr[i].col[1] = (uint8_t)((i * 11 + k * 3) & 255);
                arr[i].col[2] = (uint8_t)((i * 13 + k * 5) & 255);
                arr[i].col[3] = 255;
                arr[i].uv[0]  = (int16_t)(i * 17 - 200 + (k & 31));
                arr[i].uv[1]  = (int16_t)(300 - i * 19 - (k & 15));
                arr[i].flags  = (uint16_t)((i * 257 + k * 13) & 0xFFFFu);
            }
            uint32_t off = (uint32_t)(k & 31);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:inB offset:0 atIndex:0]; [ce setBuffer:outB offset:0 atIndex:1]; [ce setBytes:&off length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w159_pack_%03d", k);
            write_raw(out_dir, tname, outB.contents, 32 * 4, "u32");
        }
    }

    // Section C: 500 Subgroup-Width-Invariant SIMD & Quad tests
    {
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w159_simd"] error:nil];
        id<MTLBuffer> outB = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            uint32_t cfg[4] = {(uint32_t)(k & 7), (uint32_t)(2 + (k % 9)), (uint32_t)(k * 5 + 1), (uint32_t)(k / 8)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:outB offset:0 atIndex:0]; [ce setBytes:cfg length:16 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w159_simd_%03d", k);
            write_raw(out_dir, tname, outB.contents, 32 * 4, "u32");
        }
    }

    // Section D: 500 GPU Parallel Algorithms (Histogram 175 + Stream Compaction 175 + 4x4 GEMM 150)
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsHist = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w159_hist"] error:nil];
        id<MTLComputePipelineState> cpsComp = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w159_compact"] error:nil];
        id<MTLComputePipelineState> cpsGemm = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w159_gemm4"] error:nil];
        id<MTLBuffer> bIn   = [dev newBufferWithLength:128 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut  = [dev newBufferWithLength:128 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bMatA = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bMatB = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];

        // D1: 175 16-bin Atomic Histograms
        for (int k = 0; k < 175; ++k) {
            uint32_t *ip = (uint32_t *)bIn.contents;
            for (uint32_t i = 0; i < 128; ++i) ip[i] = (i * 37u + (uint32_t)k * 19u) ^ (i << 3);
            memset(bOut.contents, 0, 16 * 4);
            uint32_t sh = (uint32_t)(k & 3);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsHist];
            [ce setBuffer:bIn offset:0 atIndex:0]; [ce setBuffer:bOut offset:0 atIndex:1]; [ce setBytes:&sh length:4 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(128, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w159_algo_%03d", idx++);
            write_raw(out_dir, tname, bOut.contents, 16 * 4, "u32");
        }
        // D2: 175 Parallel Stream Compactions
        for (int k = 0; k < 175; ++k) {
            uint32_t *ip = (uint32_t *)bIn.contents;
            for (uint32_t i = 0; i < 32; ++i) ip[i] = ((i * 23u + (uint32_t)k * 11u) & 63u) + 1u;
            uint32_t th = (uint32_t)(10 + (k % 45));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsComp];
            [ce setBuffer:bIn offset:0 atIndex:0]; [ce setBuffer:bOut offset:0 atIndex:1]; [ce setBytes:&th length:4 atIndex:2];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w159_algo_%03d", idx++);
            write_raw(out_dir, tname, bOut.contents, 32 * 4, "u32");
        }
        // D3: 150 4x4 Compute GEMMs
        for (int k = 0; k < 150; ++k) {
            float *ap = (float *)bMatA.contents, *bp = (float *)bMatB.contents;
            for (int i = 0; i < 16; ++i) {
                ap[i] = -1.0f + 0.125f * (float)((i + k) & 15);
                bp[i] =  1.0f - 0.125f * (float)((i * 3 + k) & 15);
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsGemm];
            [ce setBuffer:bMatA offset:0 atIndex:0]; [ce setBuffer:bMatB offset:0 atIndex:1]; [ce setBuffer:bOut offset:0 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w159_algo_%03d", idx++);
            write_raw(out_dir, tname, bOut.contents, 16 * 4, "u32");
        }
    }
}
