// Wave 126 (P5 #4): Vertex VFT, Tile VFT, Tile dynamic [[threadgroup(0)]], MTLFence chains, Tessellation + Tile Deferred
// 1. Vertex Shader MTLVisibleFunctionTable (dynamic vertex deformation)
// 2. Tile Shader MTLVisibleFunctionTable (dynamic per-tile grading on imageblock)
// 3. Tile Shader dynamic [[threadgroup(0)]] shared memory reduction (setThreadgroupMemoryLength:offset:atIndex:)
// 4. Multi-encoder MTLFence chain: Compute -> Render -> Blit in 1 CommandBuffer
// 5. Hardware Tessellation (drawPatches) -> 2-MRT G-buffer -> Tile Deferred Lighting in 1 RenderPass
// 6. Multi-stage MTLFence Compute chain (bit-exact u32)

static int w126_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave126_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;

    // ---- Test 1: Vertex Shader MTLVisibleFunctionTable (2 dynamic vertex deformers) ----
    if (w126_match(filter, "w126_01_vft_vertex_dynamic_deform_3d")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLFunction> vf = [lib newFunctionWithName:@"vs_w126_vft_deform"];
        id<MTLFunction> ff = [lib newFunctionWithName:@"fs_w126_vcol"];
        id<MTLFunction> fnA = [lib newFunctionWithName:@"w126_deform_wave"];
        id<MTLFunction> fnB = [lib newFunctionWithName:@"w126_deform_pinch"];

        MTLLinkedFunctions *vlf = [MTLLinkedFunctions linkedFunctions];
        vlf.functions = @[fnA, fnB];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vf;
        rpd.fragmentFunction = ff;
        rpd.vertexLinkedFunctions = vlf;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLVisibleFunctionTableDescriptor *vftd = [MTLVisibleFunctionTableDescriptor new];
        vftd.functionCount = 2;
        id<MTLVisibleFunctionTable> vft = [pso newVisibleFunctionTableWithDescriptor:vftd stage:MTLRenderStageVertex];
        [vft setFunction:[pso functionHandleWithFunction:fnA stage:MTLRenderStageVertex] atIndex:0];
        [vft setFunction:[pso functionHandleWithFunction:fnB stage:MTLRenderStageVertex] atIndex:1];

        // 2 grids (left uses slot 0 wave, right uses slot 1 pinch)
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexVisibleFunctionTable:vft atBufferIndex:0];
        uint32_t mode0[4] = {0, 0, 0, 0};
        [enc setVertexBytes:mode0 length:sizeof(mode0) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        uint32_t mode1[4] = {1, 0, 0, 0};
        [enc setVertexBytes:mode1 length:sizeof(mode1) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w126_01_vft_vertex_dynamic_deform_3d", 4);
    }

    // ---- Test 2: Tile Shader MTLVisibleFunctionTable (dynamic per-tile grading on imageblock) ----
    if (w126_match(filter, "w126_02_vft_tile_dynamic_tonemap")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w125_fs_quad"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w125_grad"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> gfx = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLFunction> tfn = [lib newFunctionWithName:@"tile_w126_vft_grade"];
        id<MTLFunction> gA = [lib newFunctionWithName:@"w126_grade_warm"];
        id<MTLFunction> gB = [lib newFunctionWithName:@"w126_grade_cool"];
        MTLLinkedFunctions *tlf = [MTLLinkedFunctions linkedFunctions];
        tlf.functions = @[gA, gB];
        MTLTileRenderPipelineDescriptor *tpd = [MTLTileRenderPipelineDescriptor new];
        tpd.tileFunction = tfn;
        tpd.linkedFunctions = tlf;
        tpd.threadgroupSizeMatchesTileSize = YES;
        tpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> tile = [dev newRenderPipelineStateWithTileDescriptor:tpd options:0 reflection:nil error:&err];

        MTLVisibleFunctionTableDescriptor *vftd = [MTLVisibleFunctionTableDescriptor new];
        vftd.functionCount = 2;
        id<MTLVisibleFunctionTable> vft = [tile newVisibleFunctionTableWithDescriptor:vftd stage:MTLRenderStageTile];
        [vft setFunction:[tile functionHandleWithFunction:gA stage:MTLRenderStageTile] atIndex:0];
        [vft setFunction:[tile functionHandleWithFunction:gB stage:MTLRenderStageTile] atIndex:1];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfx];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        [enc setRenderPipelineState:tile];
        [enc setTileVisibleFunctionTable:vft atBufferIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w126_02_vft_tile_dynamic_tonemap", 4);
    }

    // ---- Test 3: Tile Shader dynamic [[threadgroup(0)]] shared memory reduction ----
    if (w126_match(filter, "w126_03_tile_dynamic_tg_shared_mem")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w125_fs_quad"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w125_grad"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> gfx = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTileRenderPipelineDescriptor *tpd = [MTLTileRenderPipelineDescriptor new];
        tpd.tileFunction = [lib newFunctionWithName:@"tile_w126_dyn_tg_avg"];
        tpd.threadgroupSizeMatchesTileSize = YES;
        tpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> tile = [dev newRenderPipelineStateWithTileDescriptor:tpd options:0 reflection:nil error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;
        rp.threadgroupMemoryLength = 256;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfx];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        [enc setRenderPipelineState:tile];
        [enc setThreadgroupMemoryLength:256 offset:0 atIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w126_03_tile_dynamic_tg_shared_mem", 4);
    }

    // ---- Test 4: Multi-encoder MTLFence chain: Compute -> Render -> Blit ----
    if (w126_match(filter, "w126_04_fence_compute_to_render_to_blit")) {
        id<MTLTexture> rtSrc = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rtDst = [dev newTextureWithDescriptor:td];
        NSError *err = nil;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w126_gen_tri"] error:&err];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w126_buf_tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w126_vcol"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLBuffer> vbuf = [dev newBufferWithLength:6 * 32 options:MTLResourceStorageModeShared];
        memset(vbuf.contents, 0, 6 * 32);
        id<MTLFence> f1 = [dev newFence];
        id<MTLFence> f2 = [dev newFence];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:vbuf offset:0 atIndex:0];
        [cenc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(6, 1, 1)];
        [cenc updateFence:f1];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rtSrc;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1.0);
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc waitForFence:f1 beforeStages:MTLRenderStageVertex];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:vbuf offset:0 atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [renc updateFence:f2 afterStages:MTLRenderStageFragment];
        [renc endEncoding];

        id<MTLBlitCommandEncoder> benc = [cb blitCommandEncoder];
        [benc waitForFence:f2];
        [benc copyFromTexture:rtSrc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(W, H, 1)
                    toTexture:rtDst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [benc endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rtDst, out_dir, "w126_04_fence_compute_to_render_to_blit", 4);
    }

    // ---- Test 5: Hardware Tessellation (drawPatches) -> 2-MRT G-buffer -> Tile Deferred Lighting ----
    if (w126_match(filter, "w126_05_tess_plus_tile_deferred_3d")) {
        id<MTLTexture> rt0 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w124_quad_wave"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w126_tess_gbuf"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.maxTessellationFactor = 16;
        rpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        rpd.tessellationOutputWindingOrder = MTLWindingClockwise;
        rpd.tessellationPartitionMode = MTLTessellationPartitionModeInteger;
        NSError *err = nil;
        id<MTLRenderPipelineState> tessPso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTileRenderPipelineDescriptor *tpd = [MTLTileRenderPipelineDescriptor new];
        tpd.tileFunction = [lib newFunctionWithName:@"tile_w125_deferred_lit"];
        tpd.threadgroupSizeMatchesTileSize = YES;
        tpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        tpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> tilePso = [dev newRenderPipelineStateWithTileDescriptor:tpd options:0 reflection:nil error:&err];

        uint16_t f16 = w124_f32_to_f16(16.0f);
        MTLQuadTessellationFactorsHalf tf = {{f16, f16, f16, f16}, {f16, f16}};
        id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&tf length:sizeof(tf) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt0;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1.0);
        rp.colorAttachments[1].texture = rt1;
        rp.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
        rp.colorAttachments[1].clearColor = MTLClearColorMake(0.5, 0.5, 1.0, 1.0);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:tessPso];
        [enc setCullMode:MTLCullModeNone];
        [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
        [enc drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];

        float light[4] = {0.5f, 0.6f, 0.62f, 0.4f};
        [enc setRenderPipelineState:tilePso];
        [enc setTileBytes:light length:sizeof(light) atIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt0, out_dir, "w126_05_tess_plus_tile_deferred_3d", 4);
    }

    // ---- Test 6: Multi-stage MTLFence Compute chain (bit-exact u32) ----
    if (w126_match(filter, "w126_06_fence_multi_compute_chain_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> p1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w126_step1"] error:&err];
        id<MTLComputePipelineState> p2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w126_step2"] error:&err];
        id<MTLComputePipelineState> p3 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w126_step3"] error:&err];

        id<MTLBuffer> buf = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(buf.contents, 0, 32 * sizeof(uint32_t));
        id<MTLFence> f1 = [dev newFence];
        id<MTLFence> f2 = [dev newFence];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> e1 = [cb computeCommandEncoder];
        [e1 setComputePipelineState:p1];
        [e1 setBuffer:buf offset:0 atIndex:0];
        [e1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e1 updateFence:f1];
        [e1 endEncoding];

        id<MTLComputeCommandEncoder> e2 = [cb computeCommandEncoder];
        [e2 waitForFence:f1];
        [e2 setComputePipelineState:p2];
        [e2 setBuffer:buf offset:0 atIndex:0];
        [e2 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e2 updateFence:f2];
        [e2 endEncoding];

        id<MTLComputeCommandEncoder> e3 = [cb computeCommandEncoder];
        [e3 waitForFence:f2];
        [e3 setComputePipelineState:p3];
        [e3 setBuffer:buf offset:0 atIndex:0];
        [e3 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [e3 endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w126_06_fence_multi_compute_chain_exact", buf, 32);
    }
}
