// Wave 153 (+700 tests -> >10,300 total):
// Section A (160): Hardware Tessellation Matrix (Quad & Tri, All 4 Partition Modes, Scale, Instanced)
// Section B (160): Tier-1 Argument Buffers (100) + Visible Function Tables Compute Dispatch (60)
// Section C (160): Indirect Command Buffers (80) + Multi-CB MTLSharedEvent & MTLFence Sync (80)
// Section D (220): Metal 3 Tile/Imageblock Shaders (100) + MTLHeap/TextureView/Dynamic Handle Stress >5,200 live objects (120)

static void dump_tex_wh_w153(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static uint16_t w153_f16(float f) {
    uint32_t x = 0; memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = (int32_t)((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | (m >> 13));
}

static void run_wave153_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 16;
    char tname[96];
    id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
    id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
    MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:S height:S mipmapped:NO];
    dsd.storageMode = MTLStorageModePrivate; dsd.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> dtex = [dev newTextureWithDescriptor:dsd];
    MTLDepthStencilDescriptor *ddLess = [MTLDepthStencilDescriptor new];
    ddLess.depthCompareFunction = MTLCompareFunctionLessEqual; ddLess.depthWriteEnabled = YES;
    id<MTLDepthStencilState> dssLess = [dev newDepthStencilStateWithDescriptor:ddLess];

    // =========================================================================
    // Section A: Hardware Tessellation Matrix (160 tests)
    // =========================================================================
    {
        int idx = 0;
        static const MTLTessellationPartitionMode pmodes[4] = {
            MTLTessellationPartitionModeInteger,
            MTLTessellationPartitionModePow2,
            MTLTessellationPartitionModeFractionalEven,
            MTLTessellationPartitionModeFractionalOdd
        };
        id<MTLRenderPipelineState> qPso[8];
        id<MTLRenderPipelineState> tPso[8];
        for (int p = 0; p < 4; ++p) {
            for (int w = 0; w < 2; ++w) {
                MTLRenderPipelineDescriptor *qpd = [MTLRenderPipelineDescriptor new];
                qpd.vertexFunction = [lib newFunctionWithName:@"vs_w153_quad_tess"];
                qpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
                qpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                qpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
                qpd.maxTessellationFactor = 16;
                qpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
                qpd.tessellationPartitionMode = pmodes[p];
                qpd.tessellationOutputWindingOrder = w ? MTLWindingCounterClockwise : MTLWindingClockwise;
                qPso[p * 2 + w] = [dev newRenderPipelineStateWithDescriptor:qpd error:nil];

                MTLRenderPipelineDescriptor *tpd = [MTLRenderPipelineDescriptor new];
                tpd.vertexFunction = [lib newFunctionWithName:@"vs_w153_tri_tess"];
                tpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
                tpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                tpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
                tpd.maxTessellationFactor = 16;
                tpd.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionConstant;
                tpd.tessellationPartitionMode = pmodes[p];
                tpd.tessellationOutputWindingOrder = w ? MTLWindingCounterClockwise : MTLWindingClockwise;
                tpd.tessellationFactorScaleEnabled = (w == 1);
                tPso[p * 2 + w] = [dev newRenderPipelineStateWithDescriptor:tpd error:nil];
            }
        }

        // A1: 80 Quad patch tessellation tests
        for (int k = 0; k < 80; ++k) {
            int p = (k / 20) & 3;
            int w = (k / 10) & 1;
            float e0 = 6.0f + (float)((k % 5) * 2);
            float e1 = 7.0f + (float)(((k + 2) % 5) * 2);
            float in0 = 6.5f + (float)((k % 4) * 2);
            MTLQuadTessellationFactorsHalf qf = {
                .edgeTessellationFactor = {w153_f16(e0), w153_f16(e1), w153_f16(e0), w153_f16(e1)},
                .insideTessellationFactor = {w153_f16(in0), w153_f16(in0 + 1.0f)},
            };
            id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&qf length:sizeof(qf) options:MTLResourceStorageModeShared];
            struct { float freq, amp, phase, bias; } tu = {2.5f + 0.3f * (k % 6), 0.025f, 0.2f * (k % 10), 0.08f * (k % 4)};

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.08, 0.14, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:qPso[p * 2 + w]];
            [enc setDepthStencilState:dssLess];
            [enc setCullMode:MTLCullModeNone];
            [enc setVertexBytes:&tu length:sizeof(tu) atIndex:0];
            [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
            [enc drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_tess_%03d", idx++);
            dump_tex_wh_w153(out_dir, tname, rt, S, S);
        }

        // A2: 80 Triangle patch tessellation tests (incl. scale + instancing)
        for (int k = 0; k < 80; ++k) {
            int p = (k / 20) & 3;
            int w = (k / 10) & 1;
            float e0 = 6.0f + (float)((k % 5) * 2);
            float e1 = 7.0f + (float)(((k + 1) % 5) * 2);
            float in0 = 6.0f + (float)((k % 4) * 2.5f);
            MTLTriangleTessellationFactorsHalf tf = {
                .edgeTessellationFactor = {w153_f16(e0), w153_f16(e1), w153_f16(e0 + 1.0f)},
                .insideTessellationFactor = w153_f16(in0),
            };
            id<MTLBuffer> tfBuf = [dev newBufferWithBytes:&tf length:sizeof(tf) options:MTLResourceStorageModeShared];
            struct { float freq, amp, phase, bias; } tu = {2.0f + 0.4f * (k % 5), 0.025f, 0.25f * (k % 8), 0.06f * (k % 4)};

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.06, 0.12, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:tPso[p * 2 + w]];
            [enc setDepthStencilState:dssLess];
            [enc setCullMode:MTLCullModeNone];
            [enc setVertexBytes:&tu length:sizeof(tu) atIndex:0];
            if (w == 1) [enc setTessellationFactorScale:0.75f + 0.1f * (float)(k % 4)];
            [enc setTessellationFactorBuffer:tfBuf offset:0 instanceStride:0];
            [enc drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0
                instanceCount:(NSUInteger)(1 + (k & 1)) baseInstance:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_tess_%03d", idx++);
            dump_tex_wh_w153(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: Argument Buffers (100) + Visible Function Tables (60) (160 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLTexture> tA = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tB = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pxA[16 * 16 * 4], pxB[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int o = (y * 16 + x) * 4;
            pxA[o+0] = (uint8_t)(40 + x * 13); pxA[o+1] = (uint8_t)(30 + y * 14); pxA[o+2] = (uint8_t)(200 - x * 8); pxA[o+3] = 255;
            pxB[o+0] = (uint8_t)(220 - y * 10); pxB[o+1] = (uint8_t)(50 + x * 12); pxB[o+2] = (uint8_t)(60 + ((x ^ y) & 15) * 12); pxB[o+3] = 255;
        }
        [tA replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:pxA bytesPerRow:64];
        [tB replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:pxB bytesPerRow:64];

        MTLSamplerAddressMode addrs[3] = {MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeMirrorRepeat};
        id<MTLSamplerState> smps[6];
        for (int i = 0; i < 6; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = (i & 1) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
            sd.magFilter = sd.minFilter;
            sd.sAddressMode = addrs[i / 2]; sd.tAddressMode = addrs[i / 2];
            sd.supportArgumentBuffers = YES;
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }

        id<MTLFunction> fsArg = [lib newFunctionWithName:@"fs_w153_argbuf"];
        id<MTLArgumentEncoder> argEnc = [fsArg newArgumentEncoderWithBufferIndex:0];
        id<MTLRenderPipelineState> pArg = make_pso(dev, lib, @"vs_fullscreen", @"fs_w153_argbuf", MTLPixelFormatRGBA8Unorm, nil, nil);
        float exData[8 * 4];
        for (int i = 0; i < 8; ++i) {
            exData[i*4+0] = 0.1f * (float)(i % 4); exData[i*4+1] = 0.15f * (float)((i + 1) % 4);
            exData[i*4+2] = 0.12f * (float)((i + 2) % 4); exData[i*4+3] = 0.5f;
        }
        id<MTLBuffer> exBuf = [dev newBufferWithBytes:exData length:sizeof(exData) options:MTLResourceStorageModeShared];

        // B1: 100 Tier-1 Argument Buffer tests
        for (int k = 0; k < 100; ++k) {
            id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
            [argEnc setArgumentBuffer:argBuf offset:0];
            id<MTLTexture> tx = (k & 1) ? tB : tA;
            [argEnc setTexture:tx atIndex:0];
            [argEnc setSamplerState:smps[k % 6] atIndex:1];
            float *tint = (float *)[argEnc constantDataAtIndex:2];
            tint[0] = 0.4f + 0.12f * (float)(k % 5);
            tint[1] = 0.35f + 0.15f * (float)((k / 5) % 4);
            tint[2] = 0.45f + 0.10f * (float)((k / 20) % 5);
            tint[3] = 1.0f;
            [argEnc setBuffer:exBuf offset:(NSUInteger)((k % 8) * 16) atIndex:3];

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pArg];
            [enc useResource:tx usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [enc useResource:exBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [enc setFragmentBuffer:argBuf offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_arg_%03d", idx++);
            dump_tex_wh_w153(out_dir, tname, rt, S, S);
        }

        // B2: 60 Compute Visible Function Table (VFT) tests
        id<MTLFunction> fOps[4] = {
            [lib newFunctionWithName:@"w153_vft_op0"],
            [lib newFunctionWithName:@"w153_vft_op1"],
            [lib newFunctionWithName:@"w153_vft_op2"],
            [lib newFunctionWithName:@"w153_vft_op3"]
        };
        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
        lf.functions = @[fOps[0], fOps[1], fOps[2], fOps[3]];
        MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
        cpd.computeFunction = [lib newFunctionWithName:@"cs_w153_vft"];
        cpd.linkedFunctions = lf;
        id<MTLComputePipelineState> cpsVft = [dev newComputePipelineStateWithDescriptor:cpd options:0 reflection:nil error:nil];

        MTLVisibleFunctionTableDescriptor *vtd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vtd.functionCount = 4;
        id<MTLVisibleFunctionTable> vfts[4];
        for (int p = 0; p < 4; ++p) {
            vfts[p] = [cpsVft newVisibleFunctionTableWithDescriptor:vtd];
            for (int s = 0; s < 4; ++s) {
                [vfts[p] setFunction:[cpsVft functionHandleWithFunction:fOps[(s + p) & 3]] atIndex:(NSUInteger)s];
            }
        }
        id<MTLBuffer> vftOut = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 60; ++k) {
            uint32_t cfg[4] = {(uint32_t)k, (uint32_t)(3 + (k % 7)), (uint32_t)(11 + k * 2), (uint32_t)(k * 5 + 1)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsVft];
            [ce setBuffer:vftOut offset:0 atIndex:0];
            [ce setBytes:cfg length:16 atIndex:1];
            [ce setVisibleFunctionTable:vfts[k & 3] atBufferIndex:2];
            [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_arg_%03d", idx++);
            write_raw(out_dir, tname, vftOut.contents, 64 * 4, "u32");
        }
    }

    // =========================================================================
    // Section C: Indirect Command Buffers (80) + Multi-CB Sync (80) (160 tests)
    // =========================================================================
    {
        int idx = 0;
        MTLRenderPipelineDescriptor *ipd = [MTLRenderPipelineDescriptor new];
        ipd.vertexFunction = [lib newFunctionWithName:@"vs_w153_icb"];
        ipd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        ipd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        ipd.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> pIcb = [dev newRenderPipelineStateWithDescriptor:ipd error:nil];

        float qv[4 * 4] = {-0.5f,-0.5f,0.5f,1,  0.5f,-0.5f,0.5f,1,  0.5f,0.5f,0.5f,1,  -0.5f,0.5f,0.5f,1};
        uint16_t qi[6] = {0, 1, 2, 0, 2, 3};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:qv length:sizeof(qv) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibQ = [dev newBufferWithBytes:qi length:sizeof(qi) options:MTLResourceStorageModeShared];

        // C1: 80 Render ICB tests (inheritPipelineState=NO/YES, subranges, multi-draw)
        for (int k = 0; k < 80; ++k) {
            BOOL inheritPso = (k & 1) ? YES : NO;
            MTLIndirectCommandBufferDescriptor *idsc = [MTLIndirectCommandBufferDescriptor new];
            idsc.commandTypes = MTLIndirectCommandTypeDrawIndexed;
            idsc.inheritBuffers = NO;
            idsc.inheritPipelineState = inheritPso;
            idsc.maxVertexBufferBindCount = 4;
            idsc.maxFragmentBufferBindCount = 2;
            id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:idsc maxCommandCount:4 options:MTLResourceStorageModeShared];

            id<MTLBuffer> uBufs[4];
            for (int c = 0; c < 4; ++c) {
                struct { float col[4]; float sx, sy, ox, oy; } u = {
                    {0.2f + 0.2f * c, 0.85f - 0.18f * c, 0.25f + 0.15f * ((k + c) % 4), 1.0f},
                    0.5f, 0.5f,
                    (c & 1) ? 0.5f : -0.5f,
                    (c & 2) ? 0.5f : -0.5f
                };
                uBufs[c] = [dev newBufferWithBytes:&u length:sizeof(u) options:MTLResourceStorageModeShared];
                id<MTLIndirectRenderCommand> rc = [icb indirectRenderCommandAtIndex:(NSUInteger)c];
                if (!inheritPso) [rc setRenderPipelineState:pIcb];
                [rc setVertexBuffer:vbQ offset:0 atIndex:0];
                [rc setVertexBuffer:uBufs[c] offset:0 atIndex:1];
                [rc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                              indexBuffer:ibQ indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
            }

            NSUInteger rStart = (NSUInteger)((k / 2) % 3);
            NSUInteger rLen   = (NSUInteger)(1 + ((k / 6) % (4 - (int)rStart)));
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            if (inheritPso) [enc setRenderPipelineState:pIcb];
            [enc useResource:vbQ usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [enc useResource:ibQ usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            for (int c = 0; c < 4; ++c) [enc useResource:uBufs[c] usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [enc executeCommandsInBuffer:icb withRange:NSMakeRange(rStart, rLen)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_icb_%03d", idx++);
            dump_tex_wh_w153(out_dir, tname, rt, S, S);
        }

        // C2: 80 Multi-CB MTLSharedEvent + MTLFence synchronization tests
        id<MTLComputePipelineState> cpsSync = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w153_sync_step"] error:nil];
        id<MTLSharedEvent> ev = [dev newSharedEvent];
        id<MTLFence> fence = [dev newFence];
        uint64_t evVal = 0;
        id<MTLBuffer> bSyncA = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bSyncB = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 80; ++k) {
            uint32_t *pa = (uint32_t *)bSyncA.contents;
            for (uint32_t i = 0; i < 64; ++i) pa[i] = (uint32_t)(k * 17 + i * 3 + 1);
            uint32_t p1[4] = {(uint32_t)(3 + (k % 5)), (uint32_t)(7 + (k % 3)), (uint32_t)(k + 1), 0x1357u};
            uint32_t p2[4] = {(uint32_t)(5 + (k % 4)), (uint32_t)(11 + (k % 5)), (uint32_t)(k * 3), 0x2468u};

            // CB1: Compute -> Fence -> Blit copy A->B -> Signal SharedEvent
            id<MTLCommandBuffer> cb1 = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce1 = [cb1 computeCommandEncoder];
            [ce1 setComputePipelineState:cpsSync];
            [ce1 setBuffer:bSyncA offset:0 atIndex:0];
            [ce1 setBytes:p1 length:16 atIndex:1];
            [ce1 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce1 updateFence:fence];
            [ce1 endEncoding];

            id<MTLBlitCommandEncoder> be1 = [cb1 blitCommandEncoder];
            [be1 waitForFence:fence];
            [be1 copyFromBuffer:bSyncA sourceOffset:0 toBuffer:bSyncB destinationOffset:0 size:64 * 4];
            [be1 endEncoding];
            evVal++;
            [cb1 encodeSignalEvent:ev value:evVal];
            [cb1 commit];

            // CB2: Wait SharedEvent -> Compute on B
            id<MTLCommandBuffer> cb2 = [queue commandBuffer];
            [cb2 encodeWaitForEvent:ev value:evVal];
            id<MTLComputeCommandEncoder> ce2 = [cb2 computeCommandEncoder];
            [ce2 setComputePipelineState:cpsSync];
            [ce2 setBuffer:bSyncB offset:0 atIndex:0];
            [ce2 setBytes:p2 length:16 atIndex:1];
            [ce2 dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce2 endEncoding];
            [cb2 commit]; [cb2 waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_icb_%03d", idx++);
            write_raw(out_dir, tname, bSyncB.contents, 64 * 4, "u32");
        }
    }

    // =========================================================================
    // Section D: Tile/Imageblock Shaders (100) + Heap/View/Handle Stress (120) (220 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLRenderPipelineState> pGrad = make_pso(dev, lib, @"vs_w125_fs_quad", @"fs_w125_grad", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> pGBuf = make_pso(dev, lib, @"vs_w125_fs_quad", @"fs_w125_gbuffer", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm; });

        MTLTileRenderPipelineDescriptor *tpd1 = [MTLTileRenderPipelineDescriptor new];
        tpd1.tileFunction = [lib newFunctionWithName:@"tile_w153_post"];
        tpd1.threadgroupSizeMatchesTileSize = YES;
        tpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pTile1 = [dev newRenderPipelineStateWithTileDescriptor:tpd1 options:0 reflection:nil error:nil];

        MTLTileRenderPipelineDescriptor *tpd2 = [MTLTileRenderPipelineDescriptor new];
        tpd2.tileFunction = [lib newFunctionWithName:@"tile_w153_deferred"];
        tpd2.threadgroupSizeMatchesTileSize = YES;
        tpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        tpd2.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pTile2 = [dev newRenderPipelineStateWithTileDescriptor:tpd2 options:0 reflection:nil error:nil];

        // D1a: 50 Single-RT Tile/Imageblock post-process tests
        for (int k = 0; k < 50; ++k) {
            float params[4] = {0.1f + 0.018f * (float)k, 0.6f + 0.08f * (float)(k % 5), 0.05f * (float)((k / 5) % 5), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            rp.tileWidth = 16; rp.tileHeight = 16;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pGrad];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setRenderPipelineState:pTile1];
            [enc setTileBytes:params length:16 atIndex:0];
            [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_tile_%03d", idx++);
            dump_tex_wh_w153(out_dir, tname, rt, S, S);
        }

        // D1b: 50 2-MRT Tiled Deferred Shading tests
        for (int k = 0; k < 50; ++k) {
            float a = 0.13f * (float)k;
            float light[4] = {cosf(a), sinf(a), 0.7f, (float)(k % 4) * 0.25f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;  rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[1].texture = rt1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
            rp.tileWidth = 16; rp.tileHeight = 16;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pGBuf];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc setRenderPipelineState:pTile2];
            [enc setTileBytes:light length:16 atIndex:0];
            [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w153_tile_%03d", idx++);
            dump_tex_wh_w153(out_dir, tname, rt, S, S);
        }

        // D2a: 60 MTLHeap suballocation + Texture View format aliasing tests
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 2 * 1024 * 1024;
        hd.storageMode = MTLStorageModeShared;
        hd.type = MTLHeapTypeAutomatic;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        id<MTLRenderPipelineState> pView = make_pso(dev, lib, @"vs_fullscreen", @"fs_w153_sample_view", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 60; ++k) {
            @autoreleasepool {
                MTLTextureDescriptor *htd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
                htd.storageMode = MTLStorageModeShared;
                htd.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
                id<MTLTexture> htex = [heap newTextureWithDescriptor:htd];
                uint8_t px[16 * 16 * 4];
                for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                    int o = (y * 16 + x) * 4;
                    px[o+0] = (uint8_t)((x * 16 + k * 7) & 255);
                    px[o+1] = (uint8_t)((y * 16 + k * 11) & 255);
                    px[o+2] = (uint8_t)(((x + y) * 8 + k * 5) & 255);
                    px[o+3] = 255;
                }
                [htex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:64];
                MTLPixelFormat vfmt = (k & 1) ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
                id<MTLTexture> vtex = [htex newTextureViewWithPixelFormat:vfmt];
                float tint[4] = {0.6f + 0.08f * (float)(k % 5), 0.7f + 0.06f * (float)((k / 5) % 4), 0.8f, (float)(k % 3)};
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pView];
                [enc setFragmentTexture:vtex atIndex:0];
                [enc setFragmentBytes:tint length:16 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w153_tile_%03d", idx++);
                dump_tex_wh_w153(out_dir, tname, rt, S, S);
            }
        }

        // D2b: 60 Dynamic Handle Table Stress tests (>5,200 simultaneously live MTLBuffers!)
        id<MTLComputePipelineState> cpsSum = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w153_stress_sum"] error:nil];
        @autoreleasepool {
            const int N_LIVE = 5200;
            NSMutableArray<id<MTLBuffer>> *liveBufs = [NSMutableArray arrayWithCapacity:N_LIVE];
            for (int i = 0; i < N_LIVE; ++i) {
                uint32_t init[16];
                for (int j = 0; j < 16; ++j) init[j] = (uint32_t)((i * 31 + j * 7 + 3) & 0xFFFFu);
                [liveBufs addObject:[dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared]];
            }
            id<MTLBuffer> outBuf = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
            for (int k = 0; k < 60; ++k) {
                // Sample pairs across the entire 0..5199 handle range (including >4096!)
                int iA = (k * 83) % N_LIVE;
                int iB = (4100 + k * 17) % N_LIVE;
                uint32_t kk = (uint32_t)k;
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpsSum];
                [ce setBuffer:liveBufs[iA] offset:0 atIndex:0];
                [ce setBuffer:liveBufs[iB] offset:0 atIndex:1];
                [ce setBuffer:outBuf offset:0 atIndex:2];
                [ce setBytes:&kk length:4 atIndex:3];
                [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w153_tile_%03d", idx++);
                write_raw(out_dir, tname, outBuf.contents, 16 * 4, "u32");
            }
            [liveBufs removeAllObjects];
        }
    }
}
