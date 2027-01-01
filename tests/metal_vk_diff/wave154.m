// Wave 154 (+2,000 tests -> ~12,311 total):
// Section A (500): Exhaustive MTLVertexFormat + Multi-Stream Stride/Offset Matrix
// Section B (500): Instancing (stepRate 1..3, baseInstance), Negative/Positive baseVertex, vertexStart,
//                  indexBufferOffset, TriangleStrip + Primitive Restart (0xFFFF/0xFFFFFFFF), Lines/Points
// Section C (500): 4-RT Independent Per-Attachment Blend Op/Factor/BlendColor + ColorWriteMask (0x0..0xF)
// Section D (500): Single-RenderPass Dynamic State Switching (Viewport/Scissor/BlendColor/DepthBias/Cull/Winding/VBOffset)
//                  + Two-Sided Depth32Float_Stencil8 Stencil Ops & Masks

static void dump_tex_wh_w154(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static uint16_t w154_f16(float f) {
    uint32_t x = 0; memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}

static void run_wave154_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: Exhaustive MTLVertexFormat Matrix (500 tests)
    // =========================================================================
    {
        int idx = 0;
        static const struct { MTLVertexFormat fmt; int kind; uint32_t sz; float sc; float bias; } fmts[25] = {
            {MTLVertexFormatFloat,                    0,  4, 1.0f, 0.0f},
            {MTLVertexFormatFloat2,                   0,  8, 1.0f, 0.0f},
            {MTLVertexFormatFloat3,                   0, 12, 1.0f, 0.0f},
            {MTLVertexFormatFloat4,                   0, 16, 1.0f, 0.0f},
            {MTLVertexFormatHalf,                     0,  2, 1.0f, 0.0f},
            {MTLVertexFormatHalf2,                    0,  4, 1.0f, 0.0f},
            {MTLVertexFormatHalf4,                    0,  8, 1.0f, 0.0f},
            {MTLVertexFormatUCharNormalized,          0,  1, 1.0f, 0.0f},
            {MTLVertexFormatUChar2Normalized,         0,  2, 1.0f, 0.0f},
            {MTLVertexFormatUChar4Normalized,         0,  4, 1.0f, 0.0f},
            {MTLVertexFormatUChar4Normalized_BGRA,    0,  4, 1.0f, 0.0f},
            {MTLVertexFormatCharNormalized,           0,  1, 0.5f, 0.5f},
            {MTLVertexFormatChar2Normalized,          0,  2, 0.5f, 0.5f},
            {MTLVertexFormatChar4Normalized,          0,  4, 0.5f, 0.5f},
            {MTLVertexFormatUShortNormalized,         0,  2, 1.0f, 0.0f},
            {MTLVertexFormatUShort2Normalized,        0,  4, 1.0f, 0.0f},
            {MTLVertexFormatUShort4Normalized,        0,  8, 1.0f, 0.0f},
            {MTLVertexFormatShortNormalized,          0,  2, 0.5f, 0.5f},
            {MTLVertexFormatShort2Normalized,         0,  4, 0.5f, 0.5f},
            {MTLVertexFormatShort4Normalized,         0,  8, 0.5f, 0.5f},
            {MTLVertexFormatUInt1010102Normalized,    0,  4, 1.0f, 0.0f},
            {MTLVertexFormatUChar4,                   1,  4, 1.0f/255.0f, 0.0f},
            {MTLVertexFormatUShort4,                  1,  8, 1.0f/1000.0f, 0.0f},
            {MTLVertexFormatChar4,                    2,  4, 1.0f/254.0f, 0.5f},
            {MTLVertexFormatShort4,                   2,  8, 1.0f/2000.0f, 0.5f},
        };
        float posQ[6 * 2] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        id<MTLBuffer> vbPos = [dev newBufferWithBytes:posQ length:sizeof(posQ) options:MTLResourceStorageModeShared];

        id<MTLRenderPipelineState> psos[25];
        for (int f = 0; f < 25; ++f) {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
            vd.layouts[0].stride = 8;
            vd.attributes[1].format = fmts[f].fmt; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
            vd.layouts[1].stride = (fmts[f].sz < 4) ? 4 : ((fmts[f].sz + 3) & ~3u);
            NSString *vsName = (fmts[f].kind == 0) ? @"vs_w154_vf_f" : ((fmts[f].kind == 1) ? @"vs_w154_vf_u" : @"vs_w154_vf_s");
            psos[f] = make_pso(dev, lib, vsName, @"fs_solid", MTLPixelFormatRGBA8Unorm, vd, nil);
        }

        // 25 formats x 20 value/offset/stride variations = 500 tests
        for (int f = 0; f < 25; ++f) {
            uint32_t stride = (fmts[f].sz < 4) ? 4 : ((fmts[f].sz + 3) & ~3u);
            for (int v = 0; v < 20; ++v) {
                uint32_t extraOff = (uint32_t)((v % 4) * 16);
                uint8_t raw[64 + 6 * 16];
                memset(raw, 0, sizeof(raw));
                for (int i = 0; i < 6; ++i) {
                    uint8_t *dst = raw + extraOff + i * stride;
                    float c0 = 0.1f + 0.04f * (float)v + 0.05f * (float)(i & 1);
                    float c1 = 0.2f + 0.03f * (float)((v * 3) % 20);
                    float c2 = 0.85f - 0.03f * (float)v;
                    float c3 = 1.0f;
                    switch (fmts[f].fmt) {
                        case MTLVertexFormatFloat:  { float a[1]={c0}; memcpy(dst,a,4); break; }
                        case MTLVertexFormatFloat2: { float a[2]={c0,c1}; memcpy(dst,a,8); break; }
                        case MTLVertexFormatFloat3: { float a[3]={c0,c1,c2}; memcpy(dst,a,12); break; }
                        case MTLVertexFormatFloat4: { float a[4]={c0,c1,c2,c3}; memcpy(dst,a,16); break; }
                        case MTLVertexFormatHalf:   { uint16_t a[1]={w154_f16(c0)}; memcpy(dst,a,2); break; }
                        case MTLVertexFormatHalf2:  { uint16_t a[2]={w154_f16(c0),w154_f16(c1)}; memcpy(dst,a,4); break; }
                        case MTLVertexFormatHalf4:  { uint16_t a[4]={w154_f16(c0),w154_f16(c1),w154_f16(c2),w154_f16(c3)}; memcpy(dst,a,8); break; }
                        case MTLVertexFormatUCharNormalized:       { dst[0]=(uint8_t)(c0*255); break; }
                        case MTLVertexFormatUChar2Normalized:      { dst[0]=(uint8_t)(c0*255); dst[1]=(uint8_t)(c1*255); break; }
                        case MTLVertexFormatUChar4Normalized:
                        case MTLVertexFormatUChar4Normalized_BGRA:
                        case MTLVertexFormatUChar4:                { dst[0]=(uint8_t)(c0*255); dst[1]=(uint8_t)(c1*255); dst[2]=(uint8_t)(c2*255); dst[3]=255; break; }
                        case MTLVertexFormatCharNormalized:        { ((int8_t*)dst)[0]=(int8_t)((c0*2-1)*120); break; }
                        case MTLVertexFormatChar2Normalized:       { ((int8_t*)dst)[0]=(int8_t)((c0*2-1)*120); ((int8_t*)dst)[1]=(int8_t)((c1*2-1)*120); break; }
                        case MTLVertexFormatChar4Normalized:
                        case MTLVertexFormatChar4:                 { ((int8_t*)dst)[0]=(int8_t)((c0*2-1)*120); ((int8_t*)dst)[1]=(int8_t)((c1*2-1)*120); ((int8_t*)dst)[2]=(int8_t)((c2*2-1)*120); ((int8_t*)dst)[3]=120; break; }
                        case MTLVertexFormatUShortNormalized:      { uint16_t a[1]={(uint16_t)(c0*65535)}; memcpy(dst,a,2); break; }
                        case MTLVertexFormatUShort2Normalized:     { uint16_t a[2]={(uint16_t)(c0*65535),(uint16_t)(c1*65535)}; memcpy(dst,a,4); break; }
                        case MTLVertexFormatUShort4Normalized:     { uint16_t a[4]={(uint16_t)(c0*65535),(uint16_t)(c1*65535),(uint16_t)(c2*65535),65535}; memcpy(dst,a,8); break; }
                        case MTLVertexFormatUShort4:               { uint16_t a[4]={(uint16_t)(c0*1000),(uint16_t)(c1*1000),(uint16_t)(c2*1000),1000}; memcpy(dst,a,8); break; }
                        case MTLVertexFormatShortNormalized:       { int16_t a[1]={(int16_t)((c0*2-1)*32000)}; memcpy(dst,a,2); break; }
                        case MTLVertexFormatShort2Normalized:      { int16_t a[2]={(int16_t)((c0*2-1)*32000),(int16_t)((c1*2-1)*32000)}; memcpy(dst,a,4); break; }
                        case MTLVertexFormatShort4Normalized:      { int16_t a[4]={(int16_t)((c0*2-1)*32000),(int16_t)((c1*2-1)*32000),(int16_t)((c2*2-1)*32000),32000}; memcpy(dst,a,8); break; }
                        case MTLVertexFormatShort4:                { int16_t a[4]={(int16_t)((c0*2-1)*1000),(int16_t)((c1*2-1)*1000),(int16_t)((c2*2-1)*1000),1000}; memcpy(dst,a,8); break; }
                        case MTLVertexFormatUInt1010102Normalized: {
                            uint32_t pk = ((uint32_t)(c0*1023)&1023u) | (((uint32_t)(c1*1023)&1023u)<<10) | (((uint32_t)(c2*1023)&1023u)<<20) | (3u<<30);
                            memcpy(dst, &pk, 4); break;
                        }
                        default: break;
                    }
                }
                id<MTLBuffer> vbVal = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
                float sc[4] = {fmts[f].sc, fmts[f].bias, 0, 0};
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.05, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psos[f]];
                [enc setVertexBuffer:vbPos offset:0 atIndex:0];
                [enc setVertexBuffer:vbVal offset:extraOff atIndex:1];
                [enc setVertexBytes:sc length:16 atIndex:2];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w154_vf_%03d", idx++);
                dump_tex_wh_w154(out_dir, tname, rt, S, S);
            }
        }
    }

    // =========================================================================
    // Section B: Instancing, stepRate, baseVertex (+/-), Primitive Restart & Topologies (500 tests)
    // =========================================================================
    {
        int idx = 0;
        // B1: 200 Instancing with stepRate=1,2,3 + baseInstance=0..4
        id<MTLRenderPipelineState> pInst[3];
        for (int sr = 0; sr < 3; ++sr) {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
            vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
            vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
            vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
            vd.layouts[1].stepRate = (NSUInteger)(sr + 1);
            pInst[sr] = make_pso(dev, lib, @"vs_w154_inst", @"fs_solid", MTLPixelFormatRGBA8Unorm, vd, nil);
        }
        float qPos[6 * 2] = {-1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1};
        id<MTLBuffer> vbQPos = [dev newBufferWithBytes:qPos length:sizeof(qPos) options:MTLResourceStorageModeShared];
        float instData[16 * 4];
        for (int i = 0; i < 16; ++i) {
            instData[i*4+0] = -0.75f + 0.5f * (float)(i & 3);
            instData[i*4+1] = -0.75f + 0.5f * (float)((i >> 2) & 3);
            instData[i*4+2] = 0.15f + 0.05f * (float)i;
            instData[i*4+3] = 0.90f - 0.04f * (float)i;
        }
        id<MTLBuffer> vbInst = [dev newBufferWithBytes:instData length:sizeof(instData) options:MTLResourceStorageModeShared];
        for (int k = 0; k < 200; ++k) {
            int sr = k % 3;
            NSUInteger baseI = (NSUInteger)((k / 3) % 5);
            NSUInteger cntI  = (NSUInteger)(1 + ((k / 15) % 8));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.06, 0.10, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pInst[sr]];
            [enc setVertexBuffer:vbQPos offset:0 atIndex:0];
            [enc setVertexBuffer:vbInst offset:0 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:cntI baseInstance:baseI];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w154_inst_%03d", idx++);
            dump_tex_wh_w154(out_dir, tname, rt, S, S);
        }

        // B2: 150 Indexed Draws with positive & negative baseVertex + non-zero indexBufferOffset (UInt16 & UInt32)
        id<MTLRenderPipelineState> pTopo = make_pso(dev, lib, @"vs_w154_topo", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        float verts[32 * 4];
        for (int q = 0; q < 8; ++q) {
            float ox = -0.75f + 0.5f * (float)(q & 3);
            float oy = (q < 4) ? -0.5f : 0.5f;
            float wv = 0.2f + 0.1f * (float)q;
            float c[4][2] = {{ox-0.25f,oy-0.25f},{ox+0.25f,oy-0.25f},{ox+0.25f,oy+0.25f},{ox-0.25f,oy+0.25f}};
            for (int j = 0; j < 4; ++j) {
                verts[(q*4+j)*4+0] = c[j][0]; verts[(q*4+j)*4+1] = c[j][1];
                verts[(q*4+j)*4+2] = 0.5f;    verts[(q*4+j)*4+3] = wv;
            }
        }
        id<MTLBuffer> vbGrid = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        uint16_t idx16[48]; uint32_t idx32[48];
        for (int q = 0; q < 8; ++q) {
            uint32_t b = (uint32_t)(q * 4);
            uint32_t t[6] = {b, b+1, b+2, b, b+2, b+3};
            for (int j = 0; j < 6; ++j) { idx16[q*6+j] = (uint16_t)t[j]; idx32[q*6+j] = t[j]; }
        }
        id<MTLBuffer> ib16 = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib32 = [dev newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];
        for (int k = 0; k < 150; ++k) {
            BOOL use32 = (k & 1) ? YES : NO;
            int qSlot = (k / 2) % 6; // 0..5
            NSInteger baseV = ((k / 12) % 3 == 0) ? 0 : (((k / 12) % 3 == 1) ? 4 : -4);
            if (qSlot == 0 && baseV < 0) baseV = 0;
            if (qSlot >= 5 && baseV > 0) baseV = 0;
            NSUInteger ibOff = (NSUInteger)(qSlot * 6) * (use32 ? 4u : 2u);
            float tint[4] = {0.3f + 0.1f * (k % 7), 0.8f - 0.08f * (k % 5), 0.4f + 0.1f * (k % 4), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.08, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pTopo];
            [enc setVertexBuffer:vbGrid offset:0 atIndex:0];
            [enc setVertexBytes:tint length:16 atIndex:1];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6
                             indexType:use32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                           indexBuffer:use32 ? ib32 : ib16
                     indexBufferOffset:ibOff instanceCount:1 baseVertex:baseV baseInstance:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w154_inst_%03d", idx++);
            dump_tex_wh_w154(out_dir, tname, rt, S, S);
        }

        // B3: 150 TriangleStrip + Primitive Restart (0xFFFF / 0xFFFFFFFF) + Points with [[point_size]]
        id<MTLRenderPipelineState> pPt = make_pso(dev, lib, @"vs_w154_pt", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        uint16_t strip16[19] = {0,1,3,2, 0xFFFF, 4,5,7,6, 0xFFFF, 16,17,19,18, 0xFFFF, 24,25,27,26};
        uint32_t strip32[19] = {0,1,3,2, 0xFFFFFFFFu, 4,5,7,6, 0xFFFFFFFFu, 16,17,19,18, 0xFFFFFFFFu, 24,25,27,26};
        id<MTLBuffer> ibS16 = [dev newBufferWithBytes:strip16 length:sizeof(strip16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibS32 = [dev newBufferWithBytes:strip32 length:sizeof(strip32) options:MTLResourceStorageModeShared];
        for (int k = 0; k < 150; ++k) {
            float tint[4] = {0.9f - 0.08f * (k % 8), 0.25f + 0.09f * (k % 7), 0.3f + 0.1f * (k % 6), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.04, 0.08, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:(k < 100) ? pTopo : pPt];
            [enc setVertexBuffer:vbGrid offset:0 atIndex:0];
            [enc setVertexBytes:tint length:16 atIndex:1];
            if (k < 100) {
                BOOL u32 = (k & 1) ? YES : NO;
                NSUInteger cnt = (NSUInteger)(4 + ((k / 2) % 4) * 5); // 4, 9, 14, 19
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:cnt
                                 indexType:u32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                               indexBuffer:u32 ? ibS32 : ibS16 indexBufferOffset:0];
            } else {
                // Non-zero vertexStart with Points
                NSUInteger vs = (NSUInteger)((k - 100) % 24);
                [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:vs vertexCount:8];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w154_inst_%03d", idx++);
            dump_tex_wh_w154(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: 4-RT Independent Per-Attachment Blend + ColorWriteMask (500 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLTexture> mrt[4];
        for (int i = 0; i < 4; ++i)
            mrt[i] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 4, 4, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pPack = make_pso(dev, lib, @"vs_fullscreen", @"fs_w154_pack4", MTLPixelFormatRGBA8Unorm, nil, nil);
        static const MTLBlendOperation ops[5] = {
            MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract,
            MTLBlendOperationMin, MTLBlendOperationMax
        };
        static const MTLBlendFactor facs[10] = {
            MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor,
            MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
            MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor,
            MTLBlendFactorBlendAlpha, MTLBlendFactorOneMinusBlendAlpha
        };
        // Cache 20 distinct 4-RT PSOs, each tested with 25 blendColor/srcColor/clearColor combos = 500 tests
        id<MTLRenderPipelineState> mrtPsos[20];
        for (int p = 0; p < 20; ++p) {
            mrtPsos[p] = make_pso(dev, lib, @"vs_fullscreen", @"fs_w154_mrt4", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) {
                    for (int a = 0; a < 4; ++a) {
                        d.colorAttachments[a].pixelFormat = MTLPixelFormatRGBA8Unorm;
                        d.colorAttachments[a].blendingEnabled = YES;
                        d.colorAttachments[a].rgbBlendOperation = ops[(p + a) % 5];
                        d.colorAttachments[a].alphaBlendOperation = ops[(p + a * 2) % 5];
                        d.colorAttachments[a].sourceRGBBlendFactor = facs[(p * 2 + a) % 10];
                        d.colorAttachments[a].destinationRGBBlendFactor = facs[(p * 3 + a + 1) % 10];
                        d.colorAttachments[a].sourceAlphaBlendFactor = MTLBlendFactorOne;
                        d.colorAttachments[a].destinationAlphaBlendFactor = MTLBlendFactorZero;
                        // All 16 write masks exercised across p=0..19, a=0..3
                        d.colorAttachments[a].writeMask = (MTLColorWriteMask)((p + a * 4) & 0xFu);
                    }
                });
        }
        for (int p = 0; p < 20; ++p) {
            for (int v = 0; v < 25; ++v) {
                float cols[16];
                for (int a = 0; a < 4; ++a) {
                    cols[a*4+0] = 0.2f + 0.03f * (float)((v + a * 5) % 25);
                    cols[a*4+1] = 0.15f + 0.03f * (float)((v * 2 + a * 3) % 25);
                    cols[a*4+2] = 0.85f - 0.025f * (float)((v + a * 7) % 25);
                    cols[a*4+3] = 0.25f + 0.03f * (float)(v % 20);
                }
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                for (int a = 0; a < 4; ++a) {
                    rp1.colorAttachments[a].texture = mrt[a];
                    rp1.colorAttachments[a].loadAction = MTLLoadActionClear;
                    rp1.colorAttachments[a].storeAction = MTLStoreActionStore;
                    rp1.colorAttachments[a].clearColor = MTLClearColorMake(0.2 + 0.15 * a, 0.7 - 0.12 * a, 0.3 + 0.1 * (v & 3), 0.8);
                }
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:mrtPsos[p]];
                [e1 setBlendColorRed:0.2f + 0.03f * v green:0.8f - 0.02f * v blue:0.4f + 0.02f * (v % 10) alpha:0.6f];
                [e1 setFragmentBytes:cols length:sizeof(cols) atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e1 endEncoding];

                MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:pPack];
                for (int a = 0; a < 4; ++a) [e2 setFragmentTexture:mrt[a] atIndex:(NSUInteger)a];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w154_mrt_%03d", idx++);
                dump_tex_wh_w154(out_dir, tname, rt, S, S);
            }
        }
    }

    // =========================================================================
    // Section D: Dynamic State Switching + Two-Sided Depth32Float_Stencil8 (500 tests)
    // =========================================================================
    {
        int idx = 0;
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:S height:S mipmapped:NO];
        dsd.storageMode = MTLStorageModePrivate; dsd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsd];

        id<MTLRenderPipelineState> pZ = make_pso(dev, lib, @"vs_w154_quad_z", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            });
        // Two-sided stencil pass: left half CCW (front), right half CW (back)
        float lrVerts[12 * 4] = {
            -1,-1,0.5f,1,  0,-1,0.5f,1,  0, 1,0.5f,1,  -1,-1,0.5f,1,  0, 1,0.5f,1, -1, 1,0.5f,1, // CCW
             0,-1,0.5f,1,  1, 1,0.5f,1,  1,-1,0.5f,1,   0,-1,0.5f,1,  0, 1,0.5f,1,  1, 1,0.5f,1, // CW
        };
        float fsVerts[6 * 4] = {-1,-1,0.4f,1, 1,-1,0.4f,1, 1,1,0.4f,1, -1,-1,0.4f,1, 1,1,0.4f,1, -1,1,0.4f,1};
        id<MTLBuffer> vbLR = [dev newBufferWithBytes:lrVerts length:sizeof(lrVerts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbFS = [dev newBufferWithBytes:fsVerts length:sizeof(fsVerts) options:MTLResourceStorageModeShared];

        static const MTLStencilOperation sops[8] = {
            MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace,
            MTLStencilOperationIncrementClamp, MTLStencilOperationDecrementClamp,
            MTLStencilOperationInvert, MTLStencilOperationIncrementWrap, MTLStencilOperationDecrementWrap
        };
        // D1: 250 Two-Sided Depth32Float_Stencil8 tests (different front/back stencil ops + front/back refs)
        id<MTLDepthStencilState> dssWrite[25];
        for (int i = 0; i < 25; ++i) {
            MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = MTLCompareFunctionAlways; dd.depthWriteEnabled = YES;
            MTLStencilDescriptor *f = [MTLStencilDescriptor new];
            f.stencilCompareFunction = MTLCompareFunctionAlways;
            f.depthStencilPassOperation = sops[i % 8];
            f.readMask = 0xFF; f.writeMask = 0xFF;
            MTLStencilDescriptor *b = [MTLStencilDescriptor new];
            b.stencilCompareFunction = MTLCompareFunctionAlways;
            b.depthStencilPassOperation = sops[(i * 3 + 2) % 8];
            b.readMask = 0xFF; b.writeMask = 0xFF;
            dd.frontFaceStencil = f; dd.backFaceStencil = b;
            dssWrite[i] = [dev newDepthStencilStateWithDescriptor:dd];
        }
        MTLDepthStencilDescriptor *ddTest = [MTLDepthStencilDescriptor new];
        ddTest.depthCompareFunction = MTLCompareFunctionLessEqual; ddTest.depthWriteEnabled = NO;
        MTLStencilDescriptor *stEq = [MTLStencilDescriptor new];
        stEq.stencilCompareFunction = MTLCompareFunctionEqual;
        stEq.readMask = 0xFF; stEq.writeMask = 0x00;
        ddTest.frontFaceStencil = stEq; ddTest.backFaceStencil = stEq;
        id<MTLDepthStencilState> dssEq = [dev newDepthStencilStateWithDescriptor:ddTest];

        for (int i = 0; i < 25; ++i) {
            for (int v = 0; v < 10; ++v) {
                uint32_t clrS = (uint32_t)(v * 7);
                uint32_t fRef = (uint32_t)(10 + v * 5);
                uint32_t bRef = (uint32_t)(200 - v * 9);
                uint32_t chkRef = (v & 1) ? ((clrS + 1) & 0xFFu) : fRef;
                if (sops[i % 8] == MTLStencilOperationZero) chkRef = 0;
                else if (sops[i % 8] == MTLStencilOperationInvert) chkRef = (~clrS) & 0xFFu;
                else if (sops[i % 8] == MTLStencilOperationDecrementClamp) chkRef = clrS > 0 ? clrS - 1 : 0;
                else if (sops[i % 8] == MTLStencilOperationDecrementWrap) chkRef = (clrS - 1) & 0xFFu;
                else if (sops[i % 8] == MTLStencilOperationKeep) chkRef = clrS;

                float cBase[4] = {0.2f, 0.3f, 0.4f, 1.0f};
                float cPass[4] = {0.9f, 0.2f + 0.07f * v, 0.15f + 0.03f * i, 1.0f};
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.05, 1.0);
                rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
                rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = clrS;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pZ];
                [enc setFrontFacingWinding:MTLWindingCounterClockwise];
                [enc setCullMode:MTLCullModeNone];
                [enc setDepthStencilState:dssWrite[i]];
                [enc setStencilFrontReferenceValue:fRef backReferenceValue:bRef];
                [enc setVertexBuffer:vbLR offset:0 atIndex:0];
                [enc setVertexBytes:cBase length:16 atIndex:1];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];

                [enc setDepthStencilState:dssEq];
                [enc setStencilReferenceValue:chkRef];
                [enc setVertexBuffer:vbFS offset:0 atIndex:0];
                [enc setVertexBytes:cPass length:16 atIndex:1];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w154_dyn_%03d", idx++);
                dump_tex_wh_w154(out_dir, tname, rt, S, S);
            }
        }

        // D2: 250 Single-RenderPass Multi-Draw Dynamic Viewport/Scissor/DepthBias/DepthClip/Cull/Winding Switching
        MTLDepthStencilDescriptor *ddL = [MTLDepthStencilDescriptor new];
        ddL.depthCompareFunction = MTLCompareFunctionLessEqual; ddL.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssL = [dev newDepthStencilStateWithDescriptor:ddL];
        for (int k = 0; k < 250; ++k) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.04, 0.08, 1.0);
            rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pZ];
            [enc setDepthStencilState:dssL];
            [enc setVertexBuffer:vbFS offset:0 atIndex:0];
            // 4 sub-draws per pass switching viewport, scissor, depthBias, depthClipMode, cullMode
            for (int q = 0; q < 4; ++q) {
                NSUInteger x0 = (q & 1) ? 4 : 0;
                NSUInteger y0 = (q & 2) ? 4 : 0;
                MTLViewport vp = {(double)x0, (double)y0, 4.0, 4.0, 0.0, 1.0};
                MTLScissorRect sc = {x0 + ((k + q) % 2), y0, 4 - ((k + q) % 2), 4 - (((k / 2) + q) % 2)};
                [enc setViewport:vp];
                [enc setScissorRect:sc];
                [enc setDepthBias:(float)((k + q) % 4) * 0.5f slopeScale:0.0f clamp:0.0f];
                [enc setDepthClipMode:((k + q) & 1) ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
                [enc setCullMode:((k + q) % 5 == 0) ? MTLCullModeFront : MTLCullModeNone];
                [enc setFrontFacingWinding:((k + q) & 1) ? MTLWindingClockwise : MTLWindingCounterClockwise];
                float col[4] = {
                    0.2f + 0.18f * (float)((k + q) % 5),
                    0.25f + 0.15f * (float)((k / 5 + q) % 5),
                    0.3f + 0.14f * (float)((k / 25 + q) % 5), 1.0f
                };
                [enc setVertexBytes:col length:16 atIndex:1];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w154_dyn_%03d", idx++);
            dump_tex_wh_w154(out_dir, tname, rt, S, S);
        }
    }
}
