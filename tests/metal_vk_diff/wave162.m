// Wave 162 (+2,000 tests -> 28,311 total):
// Section A (500): Compute -> Tessellation Adaptive LOD (Quad 250 + Triangle 250, incl. factor=0 patch culling)
// Section B (500): Dual Vertex + Fragment Tier-1 Argument Buffers simultaneously bound
// Section C (500): Render ICB with resetWithRange: reuse (250) + Compute ICB ConcurrentDispatch + Barrier (250)
// Section D (500): Single-Pass Draw -> Tile Shader -> Resume Draw (250) + Tile External Texture + Atomic Buffer (250)

static void dump_tex_wh_w162(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave162_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: Compute -> Tessellation Adaptive LOD (Quad 250 + Tri 250)
    // =========================================================================
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsQF = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w162_gen_qf"] error:nil];
        id<MTLComputePipelineState> cpsTF = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w162_gen_tf"] error:nil];
        MTLRenderPipelineDescriptor *qpd = [MTLRenderPipelineDescriptor new];
        qpd.vertexFunction = [lib newFunctionWithName:@"vs_w153_quad_tess"];
        qpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        qpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        qpd.maxTessellationFactor = 16;
        qpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        qpd.tessellationPartitionMode = MTLTessellationPartitionModeFractionalEven;
        id<MTLRenderPipelineState> pQuad = [dev newRenderPipelineStateWithDescriptor:qpd error:nil];

        MTLRenderPipelineDescriptor *tpd = [MTLRenderPipelineDescriptor new];
        tpd.vertexFunction = [lib newFunctionWithName:@"vs_w153_tri_tess"];
        tpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        tpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        tpd.maxTessellationFactor = 16;
        tpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
        tpd.tessellationPartitionMode = MTLTessellationPartitionModeFractionalOdd;
        id<MTLRenderPipelineState> pTri = [dev newRenderPipelineStateWithDescriptor:tpd error:nil];

        id<MTLBuffer> tfBuf = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            BOOL isTri = (k >= 250);
            int j = k % 250;
            BOOL cull = (j % 25 == 0);
            float f[4] = {
                cull ? 0.0f : (6.0f + (float)(j % 5) * 2.0f),
                cull ? 0.0f : (7.0f + (float)((j / 5) % 5) * 2.0f),
                cull ? 0.0f : (6.0f + (float)((j / 25) % 5) * 2.0f),
                cull ? 0.0f : (8.0f + (float)(j % 4) * 2.0f)
            };
            struct { float freq, amp, phase, bias; } tu = {2.0f + 0.2f * (j % 8), 0.02f, 0.2f * (j % 10), 0.05f * (j % 5)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:isTri ? cpsTF : cpsQF];
            [ce setBuffer:tfBuf offset:0 atIndex:0]; [ce setBytes:f length:16 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];

            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.08, 0.14, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:isTri ? pTri : pQuad];
            [enc setCullMode:MTLCullModeNone];
            [enc setVertexBytes:&tu length:sizeof(tu) atIndex:0];
            [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
            [enc drawPatches:isTri ? 3 : 4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w162_ctess_%03d", idx++);
            dump_tex_wh_w162(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: Dual Vertex + Fragment Argument Buffers (500 tests)
    // =========================================================================
    {
        id<MTLFunction> vsFn = [lib newFunctionWithName:@"vs_w162_darg"];
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w162_darg"];
        id<MTLArgumentEncoder> vsEnc = [vsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLArgumentEncoder> fsEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLRenderPipelineState> pDarg = make_pso(dev, lib, @"vs_w162_darg", @"fs_w162_darg", MTLPixelFormatRGBA8Unorm, nil, nil);

        float qv[6 * 4] = {-1,-1,0.5f,1, 1,-1,0.5f,1, 1,1,0.5f,1, -1,-1,0.5f,1, 1,1,0.5f,1, -1,1,0.5f,1};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];

        id<MTLTexture> texs[2];
        for (int t = 0; t < 2; ++t) {
            texs[t] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[64 * 4];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                px[o+0]=(uint8_t)(t ? (230-x*24) : (30+x*28)); px[o+1]=(uint8_t)(30+y*28); px[o+2]=(uint8_t)(t ? 200 : 120); px[o+3]=255;
            }
            [texs[t] replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

        id<MTLBuffer> vsAB = [dev newBufferWithLength:vsEnc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLBuffer> fsAB = [dev newBufferWithLength:fsEnc.encodedLength options:MTLResourceStorageModeShared];
        for (int k = 0; k < 500; ++k) {
            [vsEnc setArgumentBuffer:vsAB offset:0];
            [vsEnc setBuffer:vbQ offset:0 atIndex:0];
            float *xf = (float *)[vsEnc constantDataAtIndex:1];
            xf[0] = (k & 2) ? 0.5f : 1.0f; xf[1] = (k & 4) ? 0.5f : 1.0f;
            xf[2] = (k & 2) ? ((k & 8) ? 0.5f : -0.5f) : 0.0f;
            xf[3] = (k & 4) ? ((k & 16) ? 0.5f : -0.5f) : 0.0f;

            [fsEnc setArgumentBuffer:fsAB offset:0];
            [fsEnc setTexture:texs[k & 1] atIndex:0];
            [fsEnc setSamplerState:smp atIndex:1];
            float *tn = (float *)[fsEnc constantDataAtIndex:2];
            tn[0] = 0.35f + 0.06f * (float)(k % 10);
            tn[1] = 0.40f + 0.05f * (float)((k / 10) % 10);
            tn[2] = 0.45f + 0.08f * (float)((k / 100) % 5);
            tn[3] = (float)(k % 4);

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.05, 0.09, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pDarg];
            [enc useResource:vbQ usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [enc useResource:texs[k & 1] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [enc setVertexBuffer:vsAB offset:0 atIndex:0];
            [enc setFragmentBuffer:fsAB offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w162_darg_%03d", k);
            dump_tex_wh_w162(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: Render ICB + resetWithRange: (250) & Compute ICB ConcurrentDispatch (250)
    // =========================================================================
    {
        int idx = 0;
        // C1: 250 Render ICB with resetWithRange: reuse across draws
        MTLRenderPipelineDescriptor *ipd = [MTLRenderPipelineDescriptor new];
        ipd.vertexFunction = [lib newFunctionWithName:@"vs_w153_icb"];
        ipd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        ipd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        ipd.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> pIcb = [dev newRenderPipelineStateWithDescriptor:ipd error:nil];

        float qv[6 * 4] = {-0.5f,-0.5f,0.5f,1, 0.5f,-0.5f,0.5f,1, 0.5f,0.5f,0.5f,1, -0.5f,-0.5f,0.5f,1, 0.5f,0.5f,0.5f,1, -0.5f,0.5f,0.5f,1};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];
        MTLIndirectCommandBufferDescriptor *ridsc = [MTLIndirectCommandBufferDescriptor new];
        ridsc.commandTypes = MTLIndirectCommandTypeDraw;
        ridsc.inheritBuffers = NO; ridsc.inheritPipelineState = NO;
        ridsc.maxVertexBufferBindCount = 4; ridsc.maxFragmentBufferBindCount = 2;
        id<MTLIndirectCommandBuffer> ricb = [dev newIndirectCommandBufferWithDescriptor:ridsc maxCommandCount:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> uBufs[4];
        for (int c = 0; c < 4; ++c) uBufs[c] = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];

        for (int k = 0; k < 250; ++k) {
            [ricb resetWithRange:NSMakeRange(0, 4)];
            int nDraw = 1 + (k & 3);
            for (int c = 0; c < nDraw; ++c) {
                struct { float col[4]; float sx, sy, ox, oy; } u = {
                    {0.2f + 0.18f * ((k + c) % 5), 0.85f - 0.15f * c, 0.25f + 0.12f * ((k / 5 + c) % 5), 1.0f},
                    0.5f, 0.5f, (c & 1) ? 0.5f : -0.5f, (c & 2) ? 0.5f : -0.5f
                };
                memcpy(uBufs[c].contents, &u, sizeof(u));
                id<MTLIndirectRenderCommand> rc = [ricb indirectRenderCommandAtIndex:(NSUInteger)c];
                [rc setRenderPipelineState:pIcb];
                [rc setVertexBuffer:vbQ offset:0 atIndex:0];
                [rc setVertexBuffer:uBufs[c] offset:0 atIndex:1];
                [rc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:0];
            }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.05, 0.09, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc useResource:vbQ usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            for (int c = 0; c < 4; ++c) [enc useResource:uBufs[c] usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [enc executeCommandsInBuffer:ricb withRange:NSMakeRange(0, 4)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w162_icb2_%03d", idx++);
            dump_tex_wh_w162(out_dir, tname, rt, S, S);
        }

        // C2: 250 Compute ICB ConcurrentDispatch + setBarrier
        MTLComputePipelineDescriptor *cpd1 = [MTLComputePipelineDescriptor new];
        cpd1.computeFunction = [lib newFunctionWithName:@"cs_w162_icb_s1"]; cpd1.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithDescriptor:cpd1 options:0 reflection:nil error:nil];
        MTLComputePipelineDescriptor *cpd2 = [MTLComputePipelineDescriptor new];
        cpd2.computeFunction = [lib newFunctionWithName:@"cs_w162_icb_s2"]; cpd2.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithDescriptor:cpd2 options:0 reflection:nil error:nil];

        MTLIndirectCommandBufferDescriptor *cidsc = [MTLIndirectCommandBufferDescriptor new];
        cidsc.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
        cidsc.inheritBuffers = NO; cidsc.inheritPipelineState = NO; cidsc.maxKernelBufferBindCount = 4;
        id<MTLIndirectCommandBuffer> cicb = [dev newIndirectCommandBufferWithDescriptor:cidsc maxCommandCount:2 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bIn  = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bMid = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bK   = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

        for (int k = 0; k < 250; ++k) {
            uint32_t *ip = (uint32_t *)bIn.contents;
            for (uint32_t i = 0; i < 32; ++i) ip[i] = i * 11u + (uint32_t)k * 3u + 1u;
            ((uint32_t *)bK.contents)[0] = (uint32_t)(k + 1);
            [cicb resetWithRange:NSMakeRange(0, 2)];
            id<MTLIndirectComputeCommand> c0 = [cicb indirectComputeCommandAtIndex:0];
            [c0 setComputePipelineState:cps1];
            [c0 setKernelBuffer:bIn offset:0 atIndex:0]; [c0 setKernelBuffer:bMid offset:0 atIndex:1]; [c0 setKernelBuffer:bK offset:0 atIndex:2];
            [c0 concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            id<MTLIndirectComputeCommand> c1 = [cicb indirectComputeCommandAtIndex:1];
            [c1 setBarrier]; [c1 setComputePipelineState:cps2];
            [c1 setKernelBuffer:bMid offset:0 atIndex:0]; [c1 setKernelBuffer:bOut offset:0 atIndex:1]; [c1 setKernelBuffer:bK offset:0 atIndex:2];
            [c1 concurrentDispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
            [ce useResource:bIn usage:MTLResourceUsageRead];
            [ce useResource:bMid usage:MTLResourceUsageRead | MTLResourceUsageWrite];
            [ce useResource:bOut usage:MTLResourceUsageWrite];
            [ce useResource:bK usage:MTLResourceUsageRead];
            [ce executeCommandsInBuffer:cicb withRange:NSMakeRange(0, 2)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w162_icb2_%03d", idx++);
            write_raw(out_dir, tname, bOut.contents, 32 * 4, "u32");
        }
    }

    // =========================================================================
    // Section D: Draw -> Tile -> Resume Draw (250) + Tile External Texture + Atomic Buffer (250)
    // =========================================================================
    {
        int idx = 0;
        id<MTLRenderPipelineState> pGrad = make_pso(dev, lib, @"vs_w125_fs_quad", @"fs_w125_grad", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pOver = make_pso(dev, lib, @"vs_w154_quad_z", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLTileRenderPipelineDescriptor *tpd1 = [MTLTileRenderPipelineDescriptor new];
        tpd1.tileFunction = [lib newFunctionWithName:@"tile_w153_post"]; tpd1.threadgroupSizeMatchesTileSize = YES;
        tpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pTile1 = [dev newRenderPipelineStateWithTileDescriptor:tpd1 options:0 reflection:nil error:nil];

        MTLTileRenderPipelineDescriptor *tpd2 = [MTLTileRenderPipelineDescriptor new];
        tpd2.tileFunction = [lib newFunctionWithName:@"tile_w162_tex_atom"]; tpd2.threadgroupSizeMatchesTileSize = YES;
        tpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pTile2 = [dev newRenderPipelineStateWithTileDescriptor:tpd2 options:0 reflection:nil error:nil];

        float subQ[6 * 4] = {-0.5f,-0.5f,0.5f,1, 0.5f,-0.5f,0.5f,1, 0.5f,0.5f,0.5f,1, -0.5f,-0.5f,0.5f,1, 0.5f,0.5f,0.5f,1, -0.5f,0.5f,0.5f,1};
        id<MTLBuffer> vbSub = [dev newBufferWithBytes:subQ length:sizeof(subQ) options:MTLResourceStorageModeShared];

        // D1: 250 Draw -> Tile Shader -> Resume Draw in the SAME RenderPass
        id<MTLTexture> rt16 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        for (int k = 0; k < 250; ++k) {
            float tp[4] = {0.1f + 0.03f * (k % 25), 0.7f + 0.05f * ((k / 25) % 5), 0.05f * (k % 5), 1.0f};
            float oc[4] = {0.9f - 0.06f * (k % 10), 0.2f + 0.07f * ((k / 10) % 10), 0.5f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt16, 0, 0, 0, 1);
            rp.tileWidth = 16; rp.tileHeight = 16;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pGrad];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setRenderPipelineState:pTile1];
            [enc setTileBytes:tp length:16 atIndex:0];
            [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
            [enc setRenderPipelineState:pOver];
            [enc setVertexBuffer:vbSub offset:0 atIndex:0]; [enc setVertexBytes:oc length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w162_tile2_%03d", idx++);
            dump_tex_wh_w162(out_dir, tname, rt16, 16, 16);
        }

        // D2: 250 Tile Shader sampling external texture + atomic buffer accumulation
        id<MTLTexture> extT = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        uint8_t epx[64 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int o = (y * 8 + x) * 4;
            epx[o+0]=(uint8_t)(40+x*26); epx[o+1]=(uint8_t)(220-y*24); epx[o+2]=(uint8_t)(80+(x^y)*20); epx[o+3]=255;
        }
        [extT replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:epx bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> extS = [dev newSamplerStateWithDescriptor:sd];
        id<MTLBuffer> sumB = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];

        for (int k = 0; k < 250; ++k) {
            ((uint32_t *)sumB.contents)[0] = 0u;
            float tp[4] = {0.1f + 0.03f * (k % 25), 0.1f * (float)((k / 25) % 10), 0, 0};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt16, 0, 0, 0, 1);
            rp.tileWidth = 16; rp.tileHeight = 16;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pGrad];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setRenderPipelineState:pTile2];
            [enc setTileTexture:extT atIndex:0]; [enc setTileSamplerState:extS atIndex:0];
            [enc setTileBuffer:sumB offset:0 atIndex:0]; [enc setTileBytes:tp length:16 atIndex:1];
            [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w162_tile2_%03d", idx++);
            dump_tex_wh_w162(out_dir, tname, rt16, 16, 16);
        }
    }
}
