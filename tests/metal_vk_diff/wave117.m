// Wave 117: P3 #1 — Packed 3D Vertex Formats + Quad/SIMD Subgroup Operations (+6 tests)

static uint16_t w117_f32_to_f16(float f) {
    uint32_t x; memcpy(&x, &f, 4);
    uint32_t sign = (x >> 16) & 0x8000u;
    int32_t exp = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = (x >> 13) & 0x3FFu;
    if (exp <= 0) return (uint16_t)sign;
    if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    return (uint16_t)(sign | ((uint32_t)exp << 10) | mant);
}

static float w117_clamp11(float v) { return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v); }

static uint32_t w117_pack_s1010102(float x, float y, float z, float w) {
    int32_t ix = (int32_t)lroundf(w117_clamp11(x) * 511.0f) & 0x3FF;
    int32_t iy = (int32_t)lroundf(w117_clamp11(y) * 511.0f) & 0x3FF;
    int32_t iz = (int32_t)lroundf(w117_clamp11(z) * 511.0f) & 0x3FF;
    int32_t iw = (int32_t)lroundf(w117_clamp11(w) * 1.0f)   & 0x3;
    return (uint32_t)ix | ((uint32_t)iy << 10) | ((uint32_t)iz << 20) | ((uint32_t)iw << 30);
}

static uint32_t w117_pack_u1010102(float x, float y, float z, float w) {
    float cx = x < 0 ? 0 : (x > 1 ? 1 : x);
    float cy = y < 0 ? 0 : (y > 1 ? 1 : y);
    float cz = z < 0 ? 0 : (z > 1 ? 1 : z);
    float cw = w < 0 ? 0 : (w > 1 ? 1 : w);
    uint32_t ix = (uint32_t)lroundf(cx * 1023.0f) & 0x3FFu;
    uint32_t iy = (uint32_t)lroundf(cy * 1023.0f) & 0x3FFu;
    uint32_t iz = (uint32_t)lroundf(cz * 1023.0f) & 0x3FFu;
    uint32_t iw = (uint32_t)lroundf(cw * 3.0f)    & 0x3u;
    return ix | (iy << 10) | (iz << 20) | (iw << 30);
}

static void run_wave117_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.78f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.7f, 2.2f, 3.4f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);
    id<MTLDepthStencilState> dss_less = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);

    // ---- 01: Packed 3D Cube (Half4 pos, Int1010102Norm nrm, UShort2Norm uv, UChar4Norm col) ----
    {
        typedef struct {
            uint16_t pos[4];
            uint32_t nrm;
            uint16_t uv[2];
            uint8_t  col[4];
        } PackedV1;
        PackedV1 pv[24];
        const uint8_t faceCols[6][3] = {
            {240, 75, 55}, {55, 225, 95}, {65, 130, 245},
            {245, 205, 55}, {215, 75, 235}, {55, 225, 225},
        };
        for (int i = 0; i < 24; ++i) {
            pv[i].pos[0] = w117_f32_to_f16(cubeV[i].pos[0]);
            pv[i].pos[1] = w117_f32_to_f16(cubeV[i].pos[1]);
            pv[i].pos[2] = w117_f32_to_f16(cubeV[i].pos[2]);
            pv[i].pos[3] = w117_f32_to_f16(1.0f);
            pv[i].nrm = w117_pack_s1010102(cubeV[i].nrm[0], cubeV[i].nrm[1], cubeV[i].nrm[2], 0.0f);
            pv[i].uv[0] = (uint16_t)lroundf(cubeV[i].uv[0] * 65535.0f);
            pv[i].uv[1] = (uint16_t)lroundf(cubeV[i].uv[1] * 65535.0f);
            int f = i / 4;
            pv[i].col[0] = faceCols[f][0]; pv[i].col[1] = faceCols[f][1]; pv[i].col[2] = faceCols[f][2]; pv[i].col[3] = 255;
        }
        id<MTLBuffer> vb = [dev newBufferWithBytes:pv length:sizeof(pv) options:MTLResourceStorageModeShared];

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatHalf4;                vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt1010102Normalized; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUShort2Normalized;    vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized;     vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(PackedV1); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w117_packed"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w117_packed_lit"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vb offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.35f, 1.35f, 1.35f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w117_01_packed_vtx_half4_int1010102_3d", rt, W, H);
    }

    // ---- 02: Packed 3D Sphere (Short4Norm pos, UInt1010102Norm nrm, UChar4Norm_BGRA col) ----
    {
        typedef struct {
            int16_t  pos[4];
            uint32_t nrm;
            uint8_t  bgra[4];
        } PackedV2;
        PackedV2 pv[256];
        for (int i = 0; i < sphNv; ++i) {
            pv[i].pos[0] = (int16_t)lroundf(sphV[i].pos[0] * 32767.0f);
            pv[i].pos[1] = (int16_t)lroundf(sphV[i].pos[1] * 32767.0f);
            pv[i].pos[2] = (int16_t)lroundf(sphV[i].pos[2] * 32767.0f);
            pv[i].pos[3] = 32767;
            pv[i].nrm = w117_pack_u1010102(sphV[i].nrm[0] * 0.5f + 0.5f,
                                           sphV[i].nrm[1] * 0.5f + 0.5f,
                                           sphV[i].nrm[2] * 0.5f + 0.5f, 1.0f);
            // BGRA order: B=235, G=165, R=45, A=255 -> shader sees R=45, G=165, B=235
            pv[i].bgra[0] = 235; pv[i].bgra[1] = 165; pv[i].bgra[2] = 45; pv[i].bgra[3] = 255;
        }
        id<MTLBuffer> vb = [dev newBufferWithBytes:pv length:(size_t)sphNv * sizeof(PackedV2) options:MTLResourceStorageModeShared];

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatShort4Normalized;       vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUChar4Normalized_BGRA;  vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(PackedV2); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w117_packed_bgra"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w114_vcol_lit"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vb offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w117_02_packed_vtx_short4n_uint1010102_3d", rt, W, H);
    }

    // ---- 03: Multi-Stream Packed Vertices + Per-Instance stepRate=2 (4 Cubes) ----
    {
        uint16_t s0[24][4];
        int16_t  s1[24][4];
        for (int i = 0; i < 24; ++i) {
            s0[i][0] = w117_f32_to_f16(cubeV[i].pos[0]); s0[i][1] = w117_f32_to_f16(cubeV[i].pos[1]);
            s0[i][2] = w117_f32_to_f16(cubeV[i].pos[2]); s0[i][3] = w117_f32_to_f16(1.0f);
            s1[i][0] = (int16_t)lroundf(cubeV[i].nrm[0] * 32767.0f); s1[i][1] = (int16_t)lroundf(cubeV[i].nrm[1] * 32767.0f);
            s1[i][2] = (int16_t)lroundf(cubeV[i].nrm[2] * 32767.0f); s1[i][3] = 0;
        }
        typedef struct { float off[4]; uint8_t col[4]; } InstRec;
        InstRec inst[2] = {
            {{-0.85f, 0.0f, 0.0f, 0.65f}, {240, 85, 55, 255}},
            {{ 0.85f, 0.0f, 0.0f, 0.65f}, {55, 195, 240, 255}},
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:s0 length:sizeof(s0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:s1 length:sizeof(s1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:inst length:sizeof(inst) options:MTLResourceStorageModeShared];

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatHalf4;           vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatShort4Normalized;vd.attributes[1].offset = 0;  vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4;          vd.attributes[2].offset = 0;  vd.attributes[2].bufferIndex = 2;
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized;vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 2;
        vd.layouts[0].stride = 8;               vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8;               vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[2].stride = sizeof(InstRec); vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w117_multi_stream"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w114_vcol_lit"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:b0 offset:0 atIndex:0];
        [e setVertexBuffer:b1 offset:0 atIndex:1];
        [e setVertexBuffer:b2 offset:0 atIndex:2];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:3];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:4];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w117_03_packed_vtx_multi_stream_step_rate_3d", rt, W, H);
    }

    // ---- 04: Quad Reductions & Prefix Scans (exact u32) ----
    {
        uint32_t src[16] = {3, 1, 4, 2,  7, 5, 2, 6,  1, 9, 3, 4,  8, 2, 5, 1};
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDst = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bDst.contents, 0, 64);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w117_quad_reduce_prefix"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bSrc offset:0 atIndex:0]; [ce setBuffer:bDst offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w117_04_quad_reduce_and_prefix_cs", bDst, 16);
    }

    // ---- 05: Fragment Quad Sum + Broadcast 2x2 Box-Filter Shading on 3D Sphere ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w117_quad_frag_3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w117_05_quad_ops_fragment_3d", rt, W, H);
    }

    // ---- 06: Uniform simd_all/simd_any + quad_and/or/xor/product (exact u32) ----
    {
        uint32_t src[16] = {0x35, 0x3A, 0x33, 0x3F,  0x51, 0x55, 0x53, 0x57,  0x12, 0x16, 0x1E, 0x1A,  0x24, 0x2C, 0x25, 0x2D};
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDst = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bDst.contents, 0, 64);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w117_simd_quad_bitwise"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bSrc offset:0 atIndex:0]; [ce setBuffer:bDst offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w117_06_simd_and_quad_bitwise_cs", bDst, 16);
    }
    } // @autoreleasepool
}
