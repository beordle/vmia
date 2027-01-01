// Wave 149 (+900 tests): Complete Render Pipeline State, Blend, Depth/Stencil, Pixel Format,
// Texture View/Swizzle, Rasterizer, Viewport/Scissor & Vertex Format Differential Matrix

static void dump_tex_wh_w149(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave149_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 16;
    char tname[96];

    // =========================================================================
    // Section A: Color Blend Matrix (240 tests: w149_blend_000 .. 239)
    // =========================================================================
    {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        float q[6 * 8] = {
            -1,-1,0,1, 0.72f,0.36f,0.84f,0.62f,   1,-1,0,1, 0.24f,0.88f,0.48f,0.44f,   1, 1,0,1, 0.92f,0.64f,0.20f,0.78f,
            -1,-1,0,1, 0.72f,0.36f,0.84f,0.62f,   1, 1,0,1, 0.92f,0.64f,0.20f,0.78f,  -1, 1,0,1, 0.40f,0.28f,0.96f,0.35f,
        };
        id<MTLBuffer> qb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        static const MTLBlendFactor srcFactors[15] = {
            MTLBlendFactorZero, MTLBlendFactorOne,
            MTLBlendFactorSourceColor, MTLBlendFactorOneMinusSourceColor,
            MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
            MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor,
            MTLBlendFactorDestinationAlpha, MTLBlendFactorOneMinusDestinationAlpha,
            MTLBlendFactorSourceAlphaSaturated,
            MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendColor,
            MTLBlendFactorBlendAlpha, MTLBlendFactorOneMinusBlendAlpha,
        };
        static const MTLBlendFactor dstFactors[8] = {
            MTLBlendFactorZero, MTLBlendFactorOne,
            MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha,
            MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusDestinationColor,
            MTLBlendFactorBlendColor, MTLBlendFactorOneMinusBlendAlpha,
        };
        static const MTLBlendOperation blendOps[5] = {
            MTLBlendOperationAdd, MTLBlendOperationSubtract, MTLBlendOperationReverseSubtract,
            MTLBlendOperationMin, MTLBlendOperationMax,
        };
        int idx = 0;

        // A1: 15 src x 8 dst = 120 tests
        for (int si = 0; si < 15; ++si) {
            for (int di = 0; di < 8; ++di) {
                id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_grad", MTLPixelFormatRGBA8Unorm, nil,
                    ^(MTLRenderPipelineDescriptor *d) {
                        d.colorAttachments[0].blendingEnabled = YES;
                        d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
                        d.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
                        d.colorAttachments[0].sourceRGBBlendFactor = srcFactors[si];
                        d.colorAttachments[0].destinationRGBBlendFactor = dstFactors[di];
                        d.colorAttachments[0].sourceAlphaBlendFactor = srcFactors[si];
                        d.colorAttachments[0].destinationAlphaBlendFactor = dstFactors[di];
                    });
                if (!pso) continue;
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.30, 0.55, 0.70, 0.50);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setBlendColorRed:0.65f green:0.40f blue:0.80f alpha:0.55f];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_blend_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, rt, S, S);
            }
        }

        // A2: 5 ops x 12 factor pairs = 60 tests
        for (int oi = 0; oi < 5; ++oi) {
            for (int pi = 0; pi < 12; ++pi) {
                MTLBlendFactor sf = srcFactors[(pi * 3 + oi) % 15];
                MTLBlendFactor df = dstFactors[(pi + oi) % 8];
                id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
                    ^(MTLRenderPipelineDescriptor *d) {
                        d.colorAttachments[0].blendingEnabled = YES;
                        d.colorAttachments[0].rgbBlendOperation = blendOps[oi];
                        d.colorAttachments[0].alphaBlendOperation = blendOps[(oi + 1) % 5];
                        d.colorAttachments[0].sourceRGBBlendFactor = sf;
                        d.colorAttachments[0].destinationRGBBlendFactor = df;
                        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                    });
                if (!pso) continue;
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.45, 0.35, 0.60, 0.70);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setBlendColorRed:0.50f green:0.75f blue:0.30f alpha:0.60f];
                [enc setVertexBuffer:qb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_blend_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, rt, S, S);
            }
        }

        // A3: 16 writeMasks x 2 (blend off/on) = 32 tests
        for (int wm = 0; wm < 16; ++wm) {
            for (int be = 0; be < 2; ++be) {
                id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
                    ^(MTLRenderPipelineDescriptor *d) {
                        d.colorAttachments[0].blendingEnabled = (be != 0);
                        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                        d.colorAttachments[0].writeMask = (MTLColorWriteMask)wm;
                    });
                if (!pso) continue;
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.20, 0.40, 0.60, 0.80);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:qb offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_blend_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, rt, S, S);
            }
        }

        // A4: 28 tests — separate RGB/Alpha blend + BlendColor + WriteMask combinations
        for (int k = 0; k < 28; ++k) {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_grad", MTLPixelFormatRGBA8Unorm, nil,
                ^(MTLRenderPipelineDescriptor *d) {
                    d.colorAttachments[0].blendingEnabled = YES;
                    d.colorAttachments[0].rgbBlendOperation = blendOps[k % 5];
                    d.colorAttachments[0].alphaBlendOperation = blendOps[(k * 2 + 1) % 5];
                    d.colorAttachments[0].sourceRGBBlendFactor = srcFactors[k % 15];
                    d.colorAttachments[0].destinationRGBBlendFactor = dstFactors[(k * 3) % 8];
                    d.colorAttachments[0].sourceAlphaBlendFactor = srcFactors[(k + 5) % 15];
                    d.colorAttachments[0].destinationAlphaBlendFactor = dstFactors[(k + 2) % 8];
                    if (k >= 20) d.colorAttachments[0].writeMask = (MTLColorWriteMask)(1 + ((k - 20) * 2 % 15));
                });
            if (!pso) continue;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.35, 0.50, 0.65, 0.75);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setBlendColorRed:0.30f + 0.02f * k green:0.80f - 0.02f * k blue:0.50f alpha:0.65f];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w149_blend_%03d", idx++);
            dump_tex_wh_w149(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: Depth & Stencil Matrix (220 tests: w149_ds_000 .. 219)
    // =========================================================================
    {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                       width:S height:S mipmapped:NO];
        dsd.storageMode = MTLStorageModePrivate;
        dsd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsd];
        id<MTLRenderPipelineState> psoDS = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            });
        MTLCompareFunction cmps[8] = {
            MTLCompareFunctionNever, MTLCompareFunctionLess, MTLCompareFunctionEqual, MTLCompareFunctionLessEqual,
            MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways,
        };
        MTLStencilOperation sops[8] = {
            MTLStencilOperationKeep, MTLStencilOperationZero, MTLStencilOperationReplace, MTLStencilOperationIncrementClamp,
            MTLStencilOperationDecrementClamp, MTLStencilOperationInvert, MTLStencilOperationIncrementWrap, MTLStencilOperationDecrementWrap,
        };
        int idx = 0;

        // B1: 8 depth compare x 2 write x 2 clear(0.5/0.25) x 2 clipMode(Clip/Clamp) = 64 tests
        for (int ci = 0; ci < 8; ++ci) {
            for (int dw = 0; dw < 2; ++dw) {
                for (int cz = 0; cz < 2; ++cz) {
                    for (int cm = 0; cm < 2; ++cm) {
                        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
                        dd.depthCompareFunction = cmps[ci];
                        dd.depthWriteEnabled = (dw != 0);
                        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
                        // First quad z=0.5 (or clamped z=-0.2..1.2), second quad slopes 0.1..0.9
                        float z1 = (cm == 1) ? -0.15f : 0.50f;
                        float q1[6 * 8] = {
                            -0.8f,-0.8f,z1,1, 0.9f,0.2f,0.1f,1,  0.8f,-0.8f,z1,1, 0.9f,0.2f,0.1f,1,  0.8f,0.8f,z1,1, 0.9f,0.2f,0.1f,1,
                            -0.8f,-0.8f,z1,1, 0.9f,0.2f,0.1f,1,  0.8f, 0.8f,z1,1, 0.9f,0.2f,0.1f,1, -0.8f,0.8f,z1,1, 0.9f,0.2f,0.1f,1,
                        };
                        float q2[6 * 8] = {
                            -0.9f,-0.9f,0.1f,1, 0.1f,0.85f,0.3f,1,  0.9f,-0.9f,0.9f,1, 0.1f,0.85f,0.3f,1,  0.9f,0.9f,0.9f,1, 0.1f,0.85f,0.3f,1,
                            -0.9f,-0.9f,0.1f,1, 0.1f,0.85f,0.3f,1,  0.9f, 0.9f,0.9f,1, 0.1f,0.85f,0.3f,1, -0.9f,0.9f,0.1f,1, 0.1f,0.85f,0.3f,1,
                        };
                        id<MTLCommandBuffer> cb = [queue commandBuffer];
                        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.2, 1.0);
                        rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear;
                        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = (cz == 0) ? 0.5 : 0.25;
                        rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear;
                        rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                        [enc setRenderPipelineState:psoDS];
                        [enc setDepthClipMode:(cm == 1) ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
                        [enc setDepthStencilState:dss];
                        [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0];
                        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                        snprintf(tname, sizeof(tname), "w149_ds_%03d", idx++);
                        dump_tex_wh_w149(out_dir, tname, rt, S, S);
                    }
                }
            }
        }

        // B2: 8 stencil ops x 8 stencil compare = 64 tests
        for (int oi = 0; oi < 8; ++oi) {
            for (int ci = 0; ci < 8; ++ci) {
                MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
                d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
                d1.frontFaceStencil.depthStencilPassOperation = sops[oi];
                d1.backFaceStencil = d1.frontFaceStencil;
                id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1];

                MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
                d2.frontFaceStencil.stencilCompareFunction = cmps[ci];
                d2.backFaceStencil = d2.frontFaceStencil;
                id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:d2];

                float q1[6 * 8] = {
                    -0.75f,-0.75f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.75f,-0.75f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.75f,0.75f,0.5f,1, 0.3f,0.3f,0.3f,1,
                    -0.75f,-0.75f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.75f, 0.75f,0.5f,1, 0.3f,0.3f,0.3f,1, -0.75f,0.75f,0.5f,1, 0.3f,0.3f,0.3f,1,
                };
                float q2[6 * 8] = {
                    -1,-1,0.5f,1, 0.2f,0.85f,0.75f,1,  1,-1,0.5f,1, 0.2f,0.85f,0.75f,1,  1,1,0.5f,1, 0.2f,0.85f,0.75f,1,
                    -1,-1,0.5f,1, 0.2f,0.85f,0.75f,1,  1, 1,0.5f,1, 0.2f,0.85f,0.75f,1, -1,1,0.5f,1, 0.2f,0.85f,0.75f,1,
                };
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.15, 1.0);
                rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
                rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear;
                rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = (oi == 4 || oi == 7) ? 0 : 254;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoDS];
                [enc setDepthStencilState:dss1];
                [enc setStencilReferenceValue:5];
                [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setDepthStencilState:dss2];
                [enc setStencilReferenceValue:5];
                [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_ds_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, rt, S, S);
            }
        }

        // B3: 6 mask pairs x 8 ops = 48 tests
        uint32_t rmasks[6] = {0xFF, 0x0F, 0xFF, 0x55, 0x03, 0xF0};
        uint32_t wmasks[6] = {0xFF, 0xFF, 0x0F, 0xAA, 0x07, 0x0F};
        for (int mi = 0; mi < 6; ++mi) {
            for (int oi = 0; oi < 8; ++oi) {
                MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
                d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
                d1.frontFaceStencil.depthStencilPassOperation = sops[oi];
                d1.frontFaceStencil.readMask = rmasks[mi];
                d1.frontFaceStencil.writeMask = wmasks[mi];
                d1.backFaceStencil = d1.frontFaceStencil;
                id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1];

                MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
                d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
                d2.frontFaceStencil.readMask = rmasks[mi];
                d2.backFaceStencil = d2.frontFaceStencil;
                id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:d2];

                float q[6 * 8] = {
                    -0.75f,-0.75f,0.5f,1, 0.85f,0.5f,0.2f,1,  0.75f,-0.75f,0.5f,1, 0.85f,0.5f,0.2f,1,  0.75f,0.75f,0.5f,1, 0.85f,0.5f,0.2f,1,
                    -0.75f,-0.75f,0.5f,1, 0.85f,0.5f,0.2f,1,  0.75f, 0.75f,0.5f,1, 0.85f,0.5f,0.2f,1, -0.75f,0.75f,0.5f,1, 0.85f,0.5f,0.2f,1,
                };
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.15, 0.1, 0.25, 1.0);
                rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
                rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear;
                rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0x3A;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoDS];
                [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:0x55];
                [enc setVertexBytes:q length:sizeof(q) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:0x55];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_ds_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, rt, S, S);
            }
        }

        // B4: 24 separate front/back stencil + 20 depth bias tests = 44 tests
        for (int k = 0; k < 24; ++k) {
            MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
            d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d1.frontFaceStencil.depthStencilPassOperation = sops[k % 8];
            d1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d1.backFaceStencil.depthStencilPassOperation = sops[(k + 3) % 8];
            id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:d1];
            MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
            d2.frontFaceStencil.stencilCompareFunction = cmps[(k + 1) % 8];
            d2.backFaceStencil.stencilCompareFunction = cmps[(k + 4) % 8];
            id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:d2];
            float quads[12 * 8] = {
                -0.8f,-0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.0f,-0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.0f, 0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,
                -0.8f,-0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.0f, 0.8f,0.5f,1, 0.3f,0.3f,0.3f,1, -0.8f, 0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,
                 0.0f,-0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.8f, 0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.8f,-0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,
                 0.0f,-0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.0f, 0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,  0.8f, 0.8f,0.5f,1, 0.3f,0.3f,0.3f,1,
            };
            float qf[6 * 8] = {
                -1,-1,0.5f,1, 0.9f,0.2f,0.4f,1,  1,-1,0.5f,1, 0.9f,0.2f,0.4f,1,  1,1,0.5f,1, 0.9f,0.2f,0.4f,1,
                -1,-1,0.5f,1, 0.9f,0.2f,0.4f,1,  1, 1,0.5f,1, 0.9f,0.2f,0.4f,1, -1,1,0.5f,1, 0.9f,0.2f,0.4f,1,
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.15, 0.2, 1.0);
            rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 2;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:psoDS];
            [enc setCullMode:MTLCullModeNone];
            [enc setDepthStencilState:dss1];
            [enc setStencilFrontReferenceValue:(uint32_t)(3 + (k & 7)) backReferenceValue:(uint32_t)(10 + (k & 7))];
            [enc setVertexBytes:quads length:sizeof(quads) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
            [enc setDepthStencilState:dss2];
            [enc setVertexBytes:qf length:sizeof(qf) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w149_ds_%03d", idx++);
            dump_tex_wh_w149(out_dir, tname, rt, S, S);
        }
        for (int k = 0; k < 20; ++k) {
            MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
            dd.depthCompareFunction = MTLCompareFunctionLessEqual;
            dd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dd];
            float q1[6 * 8] = {
                -0.8f,-0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,  0.8f,-0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,  0.8f,0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,
                -0.8f,-0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,  0.8f, 0.8f,0.5f,1, 0.85f,0.2f,0.2f,1, -0.8f,0.8f,0.5f,1, 0.85f,0.2f,0.2f,1,
            };
            float q2[6 * 8] = {
                -0.5f,-0.5f,0.5f,1, 0.2f,0.9f,0.3f,1,  0.5f,-0.5f,0.5f,1, 0.2f,0.9f,0.3f,1,  0.5f,0.5f,0.5f,1, 0.2f,0.9f,0.3f,1,
                -0.5f,-0.5f,0.5f,1, 0.2f,0.9f,0.3f,1,  0.5f, 0.5f,0.5f,1, 0.2f,0.9f,0.3f,1, -0.5f,0.5f,0.5f,1, 0.2f,0.9f,0.3f,1,
            };
            float bias = (k % 2 == 0) ? -4.0f * (1 + k / 4) : 4.0f * (1 + k / 4);
            float slope = (k % 4 < 2) ? 0.0f : 1.0f;
            float clamp = (k >= 10) ? 0.001f : 0.0f;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.1, 0.1, 0.2, 1.0);
            rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:psoDS];
            [enc setDepthStencilState:dss];
            [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
            [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setDepthBias:bias slopeScale:slope clamp:clamp];
            [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w149_ds_%03d", idx++);
            dump_tex_wh_w149(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: Pixel Format & Texture View / Swizzle Matrix (240 tests: w149_fmt_000 .. 239)
    // =========================================================================
    {
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> psoSample = make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_vis_f", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> psoReadU = make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_vis_u", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> psoReadS = make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_vis_s", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> psoMsU = make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_vis_ms_u", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> psoMsS = make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_vis_ms_s", MTLPixelFormatRGBA8Unorm, nil, nil);

        MTLSamplerDescriptor *sdN = [MTLSamplerDescriptor new];
        sdN.minFilter = MTLSamplerMinMagFilterNearest; sdN.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smpN = [dev newSamplerStateWithDescriptor:sdN];
        MTLSamplerDescriptor *sdL = [MTLSamplerDescriptor new];
        sdL.minFilter = MTLSamplerMinMagFilterLinear; sdL.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smpL = [dev newSamplerStateWithDescriptor:sdL];
        int idx = 0;

        // C1: 20 float/norm/srgb formats x 6 ops = 120 tests
        MTLPixelFormat ffmts[20] = {
            MTLPixelFormatRGBA8Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB, MTLPixelFormatBGRA8Unorm_sRGB,
            MTLPixelFormatRGBA8Snorm, MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm, MTLPixelFormatR8Snorm,
            MTLPixelFormatRG8Snorm, MTLPixelFormatRGB10A2Unorm, MTLPixelFormatRG11B10Float, MTLPixelFormatR16Float,
            MTLPixelFormatRG16Float, MTLPixelFormatRGBA16Float, MTLPixelFormatR32Float, MTLPixelFormatRG32Float,
            MTLPixelFormatRGBA32Float, MTLPixelFormatR16Unorm, MTLPixelFormatRG16Unorm, MTLPixelFormatRGBA16Unorm,
        };
        for (int fi = 0; fi < 20; ++fi) {
            MTLPixelFormat pf = ffmts[fi];
            int is_snorm = (pf == MTLPixelFormatRGBA8Snorm || pf == MTLPixelFormatR8Snorm || pf == MTLPixelFormatRG8Snorm);
            int is_f32 = (pf == MTLPixelFormatR32Float || pf == MTLPixelFormatRG32Float || pf == MTLPixelFormatRGBA32Float);
            MTLTextureUsage u = is_snorm ? MTLTextureUsageShaderRead : (MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> t = make_tex2d(dev, pf, S, S, u, 1, 1);
            id<MTLRenderPipelineState> pGrad = is_snorm ? nil : make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_grad", pf, nil, nil);
            id<MTLRenderPipelineState> pBlend = is_snorm ? nil : make_pso(dev, lib, @"vs_fullscreen", @"fs_w149_grad", pf, nil,
                ^(MTLRenderPipelineDescriptor *d) {
                    if (!is_f32) {
                        d.colorAttachments[0].blendingEnabled = YES;
                        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                    }
                });
            for (int op = 0; op < 6; ++op) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                if (is_snorm) {
                    int bpp_s = (pf == MTLPixelFormatR8Snorm) ? 1 : ((pf == MTLPixelFormatRG8Snorm) ? 2 : 4);
                    int8_t spx[16 * 16 * 4];
                    for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                        int i = (y * 16 + x) * bpp_s;
                        spx[i + 0] = (int8_t)(-100 + x * 12 + op * 4);
                        if (bpp_s >= 2) spx[i + 1] = (int8_t)(100 - y * 12);
                        if (bpp_s >= 4) { spx[i + 2] = (int8_t)(-40 + op * 15); spx[i + 3] = 127; }
                    }
                    [t replaceRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0 withBytes:spx bytesPerRow:S * (NSUInteger)bpp_s];
                } else {
                    MTLRenderPassDescriptor *rp1 = make_rpd_clear(t, 0.25, 0.55, 0.75, 1.0);
                    id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                    if (op == 1 || op >= 3) {
                        [e1 setRenderPipelineState:pGrad];
                        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    } else if (op == 2 && pBlend) {
                        [e1 setRenderPipelineState:pBlend];
                        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    }
                    [e1 endEncoding];
                }

                id<MTLTexture> srcTex = t;
                if (op == 5) {
                    MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleOne);
                    srcTex = [t newTextureViewWithPixelFormat:pf textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
                }
                uint32_t bias_flag = is_snorm ? 1u : 0u;
                MTLRenderPassDescriptor *rp2 = make_rpd_clear(out, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                [e2 setRenderPipelineState:psoSample];
                [e2 setFragmentTexture:srcTex atIndex:0];
                [e2 setFragmentSamplerState:(op == 4 && !is_f32) ? smpL : smpN atIndex:0];
                [e2 setFragmentBytes:&bias_flag length:4 atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_fmt_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, out, S, S);
            }
        }

        // C2: 12 integer formats x 5 ops = 60 tests
        MTLPixelFormat ifmts[12] = {
            MTLPixelFormatR8Uint, MTLPixelFormatR8Sint, MTLPixelFormatRG8Uint, MTLPixelFormatRG8Sint,
            MTLPixelFormatRGBA8Uint, MTLPixelFormatRGBA8Sint, MTLPixelFormatR16Uint, MTLPixelFormatR16Sint,
            MTLPixelFormatRG16Uint, MTLPixelFormatRG16Sint, MTLPixelFormatR32Uint, MTLPixelFormatR32Sint,
        };
        for (int fi = 0; fi < 12; ++fi) {
            MTLPixelFormat pf = ifmts[fi];
            int is_s = (fi & 1);
            id<MTLTexture> t1 = make_tex2d(dev, pf, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            MTLTextureDescriptor *msd = [MTLTextureDescriptor new];
            msd.textureType = MTLTextureType2DMultisample;
            msd.pixelFormat = pf; msd.width = S; msd.height = S; msd.sampleCount = 4;
            msd.storageMode = MTLStorageModePrivate;
            msd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> tms = [dev newTextureWithDescriptor:msd];
            id<MTLRenderPipelineState> pWr = make_pso(dev, lib, @"vs_fullscreen", is_s ? @"fs_w149_wr_s4" : @"fs_w149_wr_u4", pf, nil, nil);
            id<MTLRenderPipelineState> pWrMS = make_pso(dev, lib, @"vs_fullscreen", is_s ? @"fs_w149_wr_s4" : @"fs_w149_wr_u4", pf, nil,
                ^(MTLRenderPipelineDescriptor *d) { d.rasterSampleCount = 4; });
            for (int op = 0; op < 5; ++op) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                int use_ms = (op == 4);
                id<MTLTexture> tgt = use_ms ? tms : t1;
                MTLRenderPassDescriptor *rp1 = make_rpd_clear(tgt, is_s ? -20.0 + op * 5.0 : 20.0 + op * 15.0,
                                                              is_s ? 30.0 : 60.0, is_s ? -10.0 : 90.0, is_s ? 40.0 : 120.0);
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                if (op == 1 || op == 2 || op == 4) {
                    int32_t param = is_s ? (-35 + op * 25) : (40 + op * 30);
                    [e1 setRenderPipelineState:use_ms ? pWrMS : pWr];
                    if (op == 2) [e1 setScissorRect:(MTLScissorRect){4, 4, 8, 8}];
                    [e1 setFragmentBytes:&param length:4 atIndex:0];
                    [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
                [e1 endEncoding];

                MTLRenderPassDescriptor *rp2 = make_rpd_clear(out, 0, 0, 0, 1);
                id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
                if (use_ms) [e2 setRenderPipelineState:is_s ? psoMsS : psoMsU];
                else [e2 setRenderPipelineState:is_s ? psoReadS : psoReadU];
                [e2 setFragmentTexture:tgt atIndex:0];
                [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e2 endEncoding];
                [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_fmt_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, out, S, S);
            }
        }

        // C3: 60 texture view swizzle & format reinterpretation tests
        MTLTextureSwizzle swz[6] = {
            MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
            MTLTextureSwizzleAlpha, MTLTextureSwizzleZero, MTLTextureSwizzleOne,
        };
        id<MTLTexture> baseTex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, 1, 1);
        uint8_t bpx[16 * 16 * 4];
        fill_pattern_rgba8(bpx, S, S, 7);
        [baseTex replaceRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0 withBytes:bpx bytesPerRow:S * 4];
        for (int k = 0; k < 60; ++k) {
            MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(
                swz[k % 6], swz[(k / 6) % 6], swz[(k * 5 + 2) % 6], swz[(k * 3 + 3) % 6]);
            MTLPixelFormat vfmt = (k >= 48) ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
            id<MTLTexture> v = [baseTex newTextureViewWithPixelFormat:vfmt textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
            uint32_t zero_f = 0u;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(out, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:psoSample];
            [enc setFragmentTexture:v atIndex:0];
            [enc setFragmentSamplerState:smpN atIndex:0];
            [enc setFragmentBytes:&zero_f length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w149_fmt_%03d", idx++);
            dump_tex_wh_w149(out_dir, tname, out, S, S);
        }
    }

    // =========================================================================
    // Section D: Rasterizer, Viewport/Scissor & Vertex Format Matrix (200 tests: w149_rast_000 .. 199)
    // =========================================================================
    {
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> psoSolid = make_pso(dev, lib, @"vs_tri_list", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        int idx = 0;

        // D1: 3 cull x 2 winding x 2 fill x 2 orient x 3 topo = 72 tests
        MTLCullMode culls[3] = {MTLCullModeNone, MTLCullModeFront, MTLCullModeBack};
        MTLWinding winds[2] = {MTLWindingClockwise, MTLWindingCounterClockwise};
        MTLTriangleFillMode fills[2] = {MTLTriangleFillModeFill, MTLTriangleFillModeLines};
        float vCCW[6 * 8] = {
            -0.75f,-0.75f,0,1, 0.9f,0.2f,0.1f,1,  0.75f,-0.75f,0,1, 0.2f,0.9f,0.2f,1,  0.75f,0.75f,0,1, 0.1f,0.3f,0.9f,1,
            -0.75f,-0.75f,0,1, 0.9f,0.2f,0.1f,1,  0.75f, 0.75f,0,1, 0.1f,0.3f,0.9f,1, -0.75f,0.75f,0,1, 0.9f,0.8f,0.1f,1,
        };
        float vCW[6 * 8] = {
            -0.75f,-0.75f,0,1, 0.9f,0.2f,0.1f,1,  0.75f, 0.75f,0,1, 0.1f,0.3f,0.9f,1,  0.75f,-0.75f,0,1, 0.2f,0.9f,0.2f,1,
            -0.75f,-0.75f,0,1, 0.9f,0.2f,0.1f,1, -0.75f, 0.75f,0,1, 0.9f,0.8f,0.1f,1,  0.75f, 0.75f,0,1, 0.1f,0.3f,0.9f,1,
        };
        uint16_t idx16[7] = {0, 1, 2, 0xFFFF, 3, 4, 5};
        id<MTLBuffer> ib16 = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
        for (int ci = 0; ci < 3; ++ci) {
            for (int wi = 0; wi < 2; ++wi) {
                for (int fi = 0; fi < 2; ++fi) {
                    for (int oi = 0; oi < 2; ++oi) {
                        for (int ti = 0; ti < 3; ++ti) {
                            id<MTLCommandBuffer> cb = [queue commandBuffer];
                            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08, 0.08, 0.15, 1.0);
                            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                            [enc setRenderPipelineState:psoSolid];
                            [enc setCullMode:culls[ci]];
                            [enc setFrontFacingWinding:winds[wi]];
                            [enc setTriangleFillMode:fills[fi]];
                            [enc setVertexBytes:(oi == 0 ? vCCW : vCW) length:sizeof(vCCW) atIndex:0];
                            if (ti == 0) {
                                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                            } else if (ti == 1) {
                                [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                            } else {
                                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:7 indexType:MTLIndexTypeUInt16 indexBuffer:ib16 indexBufferOffset:0];
                            }
                            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                            snprintf(tname, sizeof(tname), "w149_rast_%03d", idx++);
                            dump_tex_wh_w149(out_dir, tname, rt, S, S);
                        }
                    }
                }
            }
        }

        // D2: 16 viewports x 3 scissors = 48 tests
        for (int vi = 0; vi < 16; ++vi) {
            double vx = (double)((vi & 3) * 2);
            double vy = (double)(((vi >> 2) & 3) * 2);
            double vw = (double)(S - (NSUInteger)vx - (vi & 1) * 2);
            double vh = (double)(S - (NSUInteger)vy - ((vi >> 1) & 1) * 2);
            for (int si = 0; si < 3; ++si) {
                NSUInteger sx = (NSUInteger)(si * 2), sy = (NSUInteger)(si * 2);
                NSUInteger sw = S - sx * 2, sh = S - sy * 2;
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.1, 0.15, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:psoSolid];
                [enc setViewport:(MTLViewport){vx, vy, vw, vh, 0.0, 1.0}];
                [enc setScissorRect:(MTLScissorRect){sx, sy, sw, sh}];
                [enc setVertexBytes:vCCW length:sizeof(vCCW) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_rast_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, rt, S, S);
            }
        }

        // D3: 20 MTLVertexFormat x 4 offset/instancing modes = 80 tests
        MTLVertexFormat vfmts[20] = {
            MTLVertexFormatFloat2, MTLVertexFormatFloat3, MTLVertexFormatFloat4,
            MTLVertexFormatHalf2, MTLVertexFormatHalf4,
            MTLVertexFormatUChar4Normalized, MTLVertexFormatChar4Normalized,
            MTLVertexFormatUShort2Normalized, MTLVertexFormatUShort4Normalized,
            MTLVertexFormatShort2Normalized, MTLVertexFormatShort4Normalized,
            MTLVertexFormatUChar4, MTLVertexFormatChar4,
            MTLVertexFormatUShort2, MTLVertexFormatUShort4,
            MTLVertexFormatShort2, MTLVertexFormatShort4,
            MTLVertexFormatUInt4, MTLVertexFormatInt4,
            MTLVertexFormatUChar4Normalized_BGRA,
        };
        for (int vi = 0; vi < 20; ++vi) {
            MTLVertexFormat vf = vfmts[vi];
            int is_uint_a = (vf == MTLVertexFormatUChar4 || vf == MTLVertexFormatUShort2 || vf == MTLVertexFormatUShort4 || vf == MTLVertexFormatUInt4);
            int is_sint_a = (vf == MTLVertexFormatChar4 || vf == MTLVertexFormatShort2 || vf == MTLVertexFormatShort4 || vf == MTLVertexFormatInt4);
            NSString *vsN = is_uint_a ? @"vs_w149_vfmt_u" : (is_sint_a ? @"vs_w149_vfmt_s" : @"vs_w149_vfmt_f");
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = vf; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
            vd.layouts[0].stride = 32;
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, vsN, @"fs_solid", MTLPixelFormatRGBA8Unorm, vd, nil);
            if (!pso) continue;
            uint8_t raw[64 + 6 * 32];
            memset(raw, 0, sizeof(raw));
            float pos[6][2] = {{-0.8f,-0.8f},{0.8f,-0.8f},{0.8f,0.8f},{-0.8f,-0.8f},{0.8f,0.8f},{-0.8f,0.8f}};
            for (int m = 0; m < 4; ++m) {
                size_t off = (size_t)(m * 16);
                for (int k = 0; k < 6; ++k) {
                    uint8_t *dst = raw + off + k * 32;
                    memcpy(dst, pos[k], 8);
                    uint8_t *a = dst + 8;
                    if (vf == MTLVertexFormatFloat2 || vf == MTLVertexFormatFloat3 || vf == MTLVertexFormatFloat4) {
                        float fv[4] = {0.2f + 0.1f * k, 0.8f - 0.1f * m, 0.5f, 1.0f};
                        memcpy(a, fv, 16);
                    } else if (vf == MTLVertexFormatHalf2 || vf == MTLVertexFormatHalf4) {
                        uint16_t hv[4] = {0x3800, 0x3A00, 0x3400, 0x3C00}; // 0.5, 0.75, 0.25, 1.0
                        memcpy(a, hv, 8);
                    } else if (vf == MTLVertexFormatUChar4Normalized || vf == MTLVertexFormatUChar4Normalized_BGRA || vf == MTLVertexFormatUChar4) {
                        uint8_t uv[4] = {(uint8_t)(40 + k * 30), (uint8_t)(200 - m * 30), 120, 255};
                        memcpy(a, uv, 4);
                    } else if (vf == MTLVertexFormatChar4Normalized || vf == MTLVertexFormatChar4) {
                        int8_t sv[4] = {(int8_t)(-60 + k * 25), (int8_t)(80 - m * 20), 40, 120};
                        memcpy(a, sv, 4);
                    } else if (vf == MTLVertexFormatUShort2Normalized || vf == MTLVertexFormatUShort4Normalized || vf == MTLVertexFormatUShort2 || vf == MTLVertexFormatUShort4) {
                        uint16_t uv[4] = {(uint16_t)(8000 + k * 8000), (uint16_t)(50000 - m * 8000), 30000, 65535};
                        memcpy(a, uv, 8);
                    } else if (vf == MTLVertexFormatShort2Normalized || vf == MTLVertexFormatShort4Normalized || vf == MTLVertexFormatShort2 || vf == MTLVertexFormatShort4) {
                        int16_t sv[4] = {(int16_t)(-16000 + k * 6000), (int16_t)(20000 - m * 5000), 10000, 32000};
                        memcpy(a, sv, 8);
                    } else if (vf == MTLVertexFormatUInt4) {
                        uint32_t uv[4] = {(uint32_t)(50 + k * 30), (uint32_t)(200 - m * 30), 100, 255};
                        memcpy(a, uv, 16);
                    } else if (vf == MTLVertexFormatInt4) {
                        int32_t sv[4] = {-60 + k * 25, 80 - m * 20, 40, 120};
                        memcpy(a, sv, 16);
                    }
                }
                id<MTLBuffer> vb = [dev newBufferWithBytes:raw length:sizeof(raw) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:vb offset:off atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w149_rast_%03d", idx++);
                dump_tex_wh_w149(out_dir, tname, rt, S, S);
            }
        }
    }
}
