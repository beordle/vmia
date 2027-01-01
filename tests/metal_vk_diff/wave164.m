// Wave 164 (+200 tests -> 30,511 total):
// Regression & completeness tests for air_spirv.c fixes:
// 1. Dynamic vector quad_broadcast (float4/float2 -> SPIR-V 1.3 bvec4/bvec2 OpSelect)
// 2. Dynamic quad_shuffle(val, quad_lane) staying within 4-lane quad on any subgroup size
// 3. Dynamic quad_shuffle_rotate_up & quad_shuffle_rotate_down staying within 4-lane quad

static void run_wave164_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    char tname[96];
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w164_quad_vec"] error:nil];
    id<MTLBuffer> outB = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
    for (int k = 0; k < 200; ++k) {
        uint32_t cfg[4] = {(uint32_t)(k % 5), (uint32_t)(3 + (k % 11)), (uint32_t)(k * 7 + 5), (uint32_t)(k / 5)};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:outB offset:0 atIndex:0];
        [ce setBytes:cfg length:16 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        snprintf(tname, sizeof(tname), "w164_quad_%03d", k);
        write_raw(out_dir, tname, outB.contents, 32 * 4, "u32");
    }
}
