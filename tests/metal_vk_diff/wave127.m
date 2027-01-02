// Wave 127 (P5 #5): Compute [[stage_in]] (MTLStageInputOutputDescriptor, setStageInRegion, indirect, indexed)
// 1. 1D interleaved struct stage_in (Float3 + Float2) -> bit-exact u32
// 2. setStageInRegion with non-zero origin.x=8 -> bit-exact u32
// 3. Indexed stage_in (MTLStepFunctionThreadPositionInGridXIndexed + UInt16 index buffer) -> bit-exact u32
// 4. 2D outer-product stage_in (GridX + GridY + Constant step functions) -> bit-exact u32
// 5. setStageInRegionWithIndirectBuffer (MTLStageInRegionIndirectArguments) -> bit-exact u32
// 6. Compute stage_in (UChar4Normalized + Float3) -> 3D Render Pass

static int w127_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

typedef struct {
    float pos[3];
    float _pad;
    float uv[2];
    float _pad2[2];
} W127Elem;

typedef struct {
    float pos[3];
    uint8_t col[4];
} W127PackedVtx;

static void run_wave127_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: 1D interleaved struct stage_in (Float3 + Float2) ----
    if (w127_match(filter, "w127_01_comp_stage_in_1d_struct_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatFloat3;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatFloat2;
        sid.attributes[1].offset = 16;
        sid.attributes[1].bufferIndex = 0;
        sid.layouts[0].stride = sizeof(W127Elem);
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w127_stage_in_1d"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        W127Elem inData[32];
        for (int i = 0; i < 32; ++i) {
            inData[i].pos[0] = (float)(i + 1);
            inData[i].pos[1] = (float)(i * 2 + 3);
            inData[i].pos[2] = (float)(i * 3 + 5);
            inData[i].uv[0] = (float)(i + 10);
            inData[i].uv[1] = (float)(i * 4 + 1);
        }
        id<MTLBuffer> inBuf = [dev newBufferWithBytes:inData length:sizeof(inData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, 32 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc setStageInRegion:MTLRegionMake1D(0, 32)];
        [enc dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w127_01_comp_stage_in_1d_struct_exact", outBuf, 32);
    }

    // ---- Test 2: setStageInRegion with non-zero origin.x = 8 ----
    if (w127_match(filter, "w127_02_comp_stage_in_region_offset_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatFloat3;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatFloat2;
        sid.attributes[1].offset = 16;
        sid.attributes[1].bufferIndex = 0;
        sid.layouts[0].stride = sizeof(W127Elem);
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w127_stage_in_1d"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        W127Elem inData[32];
        for (int i = 0; i < 32; ++i) {
            inData[i].pos[0] = (float)(i * 5 + 2);
            inData[i].pos[1] = (float)(i + 7);
            inData[i].pos[2] = (float)(i * 2 + 1);
            inData[i].uv[0] = (float)(i * 3);
            inData[i].uv[1] = (float)(32 - i);
        }
        id<MTLBuffer> inBuf = [dev newBufferWithBytes:inData length:sizeof(inData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:24 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, 24 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc setStageInRegion:MTLRegionMake1D(8, 24)];
        [enc dispatchThreads:MTLSizeMake(24, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w127_02_comp_stage_in_region_offset_exact", outBuf, 24);
    }

    // ---- Test 3: Indexed stage_in (UInt16 index buffer at slot 2) ----
    if (w127_match(filter, "w127_03_comp_stage_in_indexed_u16_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatFloat3;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatFloat2;
        sid.attributes[1].offset = 16;
        sid.attributes[1].bufferIndex = 0;
        sid.layouts[0].stride = sizeof(W127Elem);
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridXIndexed;
        sid.layouts[0].stepRate = 1;
        sid.indexType = MTLIndexTypeUInt16;
        sid.indexBufferIndex = 2;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w127_stage_in_1d"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        W127Elem inData[16];
        for (int i = 0; i < 16; ++i) {
            inData[i].pos[0] = (float)(i * 10 + 1);
            inData[i].pos[1] = (float)(i * 3 + 2);
            inData[i].pos[2] = (float)(i + 4);
            inData[i].uv[0] = (float)(i * 2 + 5);
            inData[i].uv[1] = (float)(16 - i);
        }
        uint16_t idxData[16];
        for (int i = 0; i < 16; ++i) idxData[i] = (uint16_t)((i * 7 + 3) & 15);

        id<MTLBuffer> inBuf = [dev newBufferWithBytes:inData length:sizeof(inData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> idxBuf = [dev newBufferWithBytes:idxData length:sizeof(idxData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc setBuffer:idxBuf offset:0 atIndex:2];
        [enc setStageInRegion:MTLRegionMake1D(0, 16)];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w127_03_comp_stage_in_indexed_u16_exact", outBuf, 16);
    }

    // ---- Test 4: 2D outer-product stage_in (GridX + GridY + Constant step functions) ----
    if (w127_match(filter, "w127_04_comp_stage_in_2d_xy_steps_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatFloat;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatFloat;
        sid.attributes[1].offset = 0;
        sid.attributes[1].bufferIndex = 2;
        sid.attributes[2].format = MTLAttributeFormatFloat;
        sid.attributes[2].offset = 0;
        sid.attributes[2].bufferIndex = 3;
        sid.layouts[0].stride = sizeof(float);
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;
        sid.layouts[2].stride = sizeof(float);
        sid.layouts[2].stepFunction = MTLStepFunctionThreadPositionInGridY;
        sid.layouts[2].stepRate = 1;
        sid.layouts[3].stride = sizeof(float);
        sid.layouts[3].stepFunction = MTLStepFunctionConstant;
        sid.layouts[3].stepRate = 0;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w127_outer_2d"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        float row[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        float col[4] = {10, 20, 30, 40};
        float bias = 5.0f;
        id<MTLBuffer> rowBuf = [dev newBufferWithBytes:row length:sizeof(row) options:MTLResourceStorageModeShared];
        id<MTLBuffer> colBuf = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLBuffer> biasBuf = [dev newBufferWithBytes:&bias length:sizeof(bias) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:32 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, 32 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:rowBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc setBuffer:colBuf offset:0 atIndex:2];
        [enc setBuffer:biasBuf offset:0 atIndex:3];
        [enc setStageInRegion:MTLRegionMake2D(0, 0, 8, 4)];
        [enc dispatchThreads:MTLSizeMake(8, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w127_04_comp_stage_in_2d_xy_steps_exact", outBuf, 32);
    }

    // ---- Test 5: setStageInRegionWithIndirectBuffer ----
    if (w127_match(filter, "w127_05_comp_stage_in_indirect_region_exact")) {
        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatFloat3;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatFloat2;
        sid.attributes[1].offset = 16;
        sid.attributes[1].bufferIndex = 0;
        sid.layouts[0].stride = sizeof(W127Elem);
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w127_stage_in_1d"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        W127Elem inData[24];
        for (int i = 0; i < 24; ++i) {
            inData[i].pos[0] = (float)(i + 3);
            inData[i].pos[1] = (float)(i * 2 + 1);
            inData[i].pos[2] = (float)(i * 4 + 2);
            inData[i].uv[0] = (float)(i + 1);
            inData[i].uv[1] = (float)(i * 3 + 5);
        }
        MTLStageInRegionIndirectArguments indReg = {{4, 0, 0}, {16, 1, 1}};
        id<MTLBuffer> inBuf = [dev newBufferWithBytes:inData length:sizeof(inData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> indBuf = [dev newBufferWithBytes:&indReg length:sizeof(indReg) options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(outBuf.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:inBuf offset:0 atIndex:0];
        [enc setBuffer:outBuf offset:0 atIndex:1];
        [enc setStageInRegionWithIndirectBuffer:indBuf indirectBufferOffset:0];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w127_05_comp_stage_in_indirect_region_exact", outBuf, 16);
    }

    // ---- Test 6: Compute stage_in (Float3 + UChar4Normalized) -> 3D Render Pass ----
    if (w127_match(filter, "w127_06_comp_stage_in_to_3d_render")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];

        MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
        sid.attributes[0].format = MTLAttributeFormatFloat3;
        sid.attributes[0].offset = 0;
        sid.attributes[0].bufferIndex = 0;
        sid.attributes[1].format = MTLAttributeFormatUChar4Normalized;
        sid.attributes[1].offset = 12;
        sid.attributes[1].bufferIndex = 0;
        sid.layouts[0].stride = sizeof(W127PackedVtx);
        sid.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
        sid.layouts[0].stepRate = 1;

        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w127_unpack_vtx"];
        cpd.stageInputDescriptor = sid;
        NSError *err = nil;
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:&err];

        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w126_buf_tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w126_vcol"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W127PackedVtx pv[6] = {
            {{-0.70f, -0.70f, 0.0f}, {240, 60, 50, 255}},
            {{ 0.70f, -0.70f, 0.0f}, {50, 235, 90, 255}},
            {{ 0.70f,  0.70f, 0.0f}, {60, 120, 245, 255}},
            {{-0.70f, -0.70f, 0.0f}, {240, 60, 50, 255}},
            {{ 0.70f,  0.70f, 0.0f}, {60, 120, 245, 255}},
            {{-0.70f,  0.70f, 0.0f}, {245, 215, 50, 255}},
        };
        id<MTLBuffer> inBuf = [dev newBufferWithBytes:pv length:sizeof(pv) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbuf = [dev newBufferWithLength:6 * 32 options:MTLResourceStorageModeShared];
        memset(vbuf.contents, 0, 6 * 32);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:inBuf offset:0 atIndex:0];
        [cenc setBuffer:vbuf offset:0 atIndex:1];
        [cenc setStageInRegion:MTLRegionMake1D(0, 6)];
        [cenc dispatchThreads:MTLSizeMake(6, 1, 1) threadsPerThreadgroup:MTLSizeMake(6, 1, 1)];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.11, 1.0);
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rp];
        [renc setRenderPipelineState:rpso];
        [renc setVertexBuffer:vbuf offset:0 atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [renc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w127_06_comp_stage_in_to_3d_render", 4);
    }
}
