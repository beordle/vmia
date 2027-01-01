// Wave 161 (+2,000 tests -> 26,311 total):
// Section A (500): 3-Cascade Shadow Maps (CSM depth2d_array + DepthBias + 3x3 PCF)
// Section B (500): Weighted Blended Order-Independent Transparency (2-MRT RGBA16F Accum + R16F Revealage -> Resolve)
// Section C (500): Reverse-Z (200), DepthClipMode Clamp vs Clip (150), Wireframe Overlay (150)
// Section D (500): Multi-Viewport & Multi-Scissor [[viewport_array_index]] (250) + 2-Sided Stencil Shadow Volumes (250)

static void dump_tex_wh_w161(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave161_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: 3-Cascade Shadow Maps (CSM + PCF) (500 tests)
    // =========================================================================
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:S height:S mipmapped:NO];
        cd.textureType = MTLTextureType2DArray; cd.arrayLength = 3;
        cd.storageMode = MTLStorageModePrivate; cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> csmTex = [dev newTextureWithDescriptor:cd];

        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_w161_csm_depth"];
        dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pDepth = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        id<MTLRenderPipelineState> pLit = make_pso(dev, lib, @"vs_fullscreen", @"fs_w161_csm_lit", MTLPixelFormatRGBA8Unorm, nil, nil);

        MTLDepthStencilDescriptor *ddL = [MTLDepthStencilDescriptor new];
        ddL.depthCompareFunction = MTLCompareFunctionLessEqual; ddL.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssL = [dev newDepthStencilStateWithDescriptor:ddL];

        float occl[6 * 4] = {-0.5f,-0.5f,0.4f,1, 0.5f,-0.5f,0.4f,1, 0.5f,0.5f,0.4f,1, -0.5f,-0.5f,0.4f,1, 0.5f,0.5f,0.4f,1, -0.5f,0.5f,0.4f,1};
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:occl length:sizeof(occl) options:MTLResourceStorageModeShared];

        for (int k = 0; k < 500; ++k) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger c = 0; c < 3; ++c) {
                MTLRenderPassDescriptor *drp = [MTLRenderPassDescriptor renderPassDescriptor];
                drp.depthAttachment.texture = csmTex; drp.depthAttachment.slice = c;
                drp.depthAttachment.loadAction = MTLLoadActionClear; drp.depthAttachment.storeAction = MTLStoreActionStore;
                drp.depthAttachment.clearDepth = 1.0;
                float off[4] = {0.5f + 0.25f * (float)c, -0.25f + 0.25f * (float)((k + (int)c) % 3), 0.0f, 0.05f * (float)c};
                id<MTLRenderCommandEncoder> de = [cb renderCommandEncoderWithDescriptor:drp];
                [de setRenderPipelineState:pDepth]; [de setDepthStencilState:dssL];
                [de setDepthBias:(float)(k % 3) slopeScale:0.5f clamp:0.0f];
                [de setVertexBuffer:vbOcc offset:0 atIndex:0]; [de setVertexBytes:off length:16 atIndex:1];
                [de drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [de endEncoding];
            }
            float lu[4] = {0.25f + 0.02f * (float)(k % 25), 0.25f + 0.02f * (float)((k / 25) % 20), 0, 0};
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> le = [cb renderCommandEncoderWithDescriptor:rp];
            [le setRenderPipelineState:pLit]; [le setFragmentTexture:csmTex atIndex:0]; [le setFragmentBytes:lu length:16 atIndex:0];
            [le drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [le endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w161_csm_%03d", k);
            dump_tex_wh_w161(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: Weighted Blended Order-Independent Transparency (OIT) (500 tests)
    // =========================================================================
    {
        id<MTLTexture> accTex = make_tex2d(dev, MTLPixelFormatRGBA16Float, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> revTex = make_tex2d(dev, MTLPixelFormatR16Float, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLRenderPipelineState> pOit = make_pso(dev, lib, @"vs_w154_quad_z", @"fs_w161_oit_layer", MTLPixelFormatRGBA16Float, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne; d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne; d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[1].pixelFormat = MTLPixelFormatR16Float;
                d.colorAttachments[1].blendingEnabled = YES;
                d.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorZero; d.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceColor;
                d.colorAttachments[1].sourceAlphaBlendFactor = MTLBlendFactorZero; d.colorAttachments[1].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            });
        id<MTLRenderPipelineState> pRes = make_pso(dev, lib, @"vs_fullscreen", @"fs_w161_oit_resolve", MTLPixelFormatRGBA8Unorm, nil, nil);

        float qL[6 * 4] = {-1,-1,0.5f,1,  0.5f,-1,0.5f,1,  0.5f, 1,0.5f,1,  -1,-1,0.5f,1,  0.5f, 1,0.5f,1, -1, 1,0.5f,1};
        float qR[6 * 4] = {-0.5f,-1,0.5f,1, 1,-1,0.5f,1,  1, 1,0.5f,1,  -0.5f,-1,0.5f,1,  1, 1,0.5f,1, -0.5f, 1,0.5f,1};
        float qT[6 * 4] = {-1,-0.5f,0.5f,1, 1,-0.5f,0.5f,1, 1,1,0.5f,1,  -1,-0.5f,0.5f,1, 1,1,0.5f,1, -1,1,0.5f,1};
        id<MTLBuffer> vbs[3] = {
            [dev newBufferWithBytes:qL length:sizeof(qL) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qR length:sizeof(qR) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:qT length:sizeof(qT) options:MTLResourceStorageModeShared]
        };

        for (int k = 0; k < 500; ++k) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = accTex; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            rp1.colorAttachments[1].texture = revTex; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore;
            rp1.colorAttachments[1].clearColor = MTLClearColorMake(1, 1, 1, 1);
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pOit];
            for (int l = 0; l < 3; ++l) {
                float col[4] = {(l == 0) ? 0.9f : 0.15f, (l == 1) ? 0.85f : 0.2f, (l == 2) ? 0.95f : 0.2f, 0.25f + 0.05f * (float)((k + l * 3) % 10)};
                float z = 0.2f + 0.25f * (float)((l + k) % 3);
                [e1 setVertexBuffer:vbs[l] offset:0 atIndex:0]; [e1 setVertexBytes:col length:16 atIndex:1];
                [e1 setFragmentBytes:col length:16 atIndex:0]; [e1 setFragmentBytes:&z length:4 atIndex:1];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pRes];
            [e2 setFragmentTexture:accTex atIndex:0]; [e2 setFragmentTexture:revTex atIndex:1];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w161_oit_%03d", k);
            dump_tex_wh_w161(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: Reverse-Z (200), DepthClip Clamp vs Clip (150), Wireframe Overlay (150)
    // =========================================================================
    {
        int idx = 0;
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:S height:S mipmapped:NO];
        dsd.storageMode = MTLStorageModePrivate; dsd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dtex = [dev newTextureWithDescriptor:dsd];

        id<MTLRenderPipelineState> pZ = make_pso(dev, lib, @"vs_w154_quad_z", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        MTLDepthStencilDescriptor *ddGE = [MTLDepthStencilDescriptor new];
        ddGE.depthCompareFunction = MTLCompareFunctionGreaterEqual; ddGE.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssGE = [dev newDepthStencilStateWithDescriptor:ddGE];
        MTLDepthStencilDescriptor *ddLE = [MTLDepthStencilDescriptor new];
        ddLE.depthCompareFunction = MTLCompareFunctionLessEqual; ddLE.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssLE = [dev newDepthStencilStateWithDescriptor:ddLE];

        // C1: 200 Reverse-Z overlapping quads
        for (int k = 0; k < 200; ++k) {
            float z0 = 0.1f + 0.04f * (float)(k % 20);
            float z1 = 0.9f - 0.04f * (float)((k / 10) % 20);
            float q0[6 * 4] = {-1,-1,z0,1, 0.5f,-1,z0,1, 0.5f,1,z0,1, -1,-1,z0,1, 0.5f,1,z0,1, -1,1,z0,1};
            float q1[6 * 4] = {-0.5f,-1,z1,1, 1,-1,z1,1, 1,1,z1,1, -0.5f,-1,z1,1, 1,1,z1,1, -0.5f,1,z1,1};
            float c0[4] = {0.85f, 0.25f, 0.2f, 1.0f}, c1[4] = {0.2f, 0.75f, 0.9f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.08, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 0.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pZ]; [enc setDepthStencilState:dssGE];
            [enc setVertexBytes:q0 length:sizeof(q0) atIndex:0]; [enc setVertexBytes:c0 length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0]; [enc setVertexBytes:c1 length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w161_z_%03d", idx++);
            dump_tex_wh_w161(out_dir, tname, rt, S, S);
        }

        // C2: 150 DepthClipMode Clamp vs Clip (z outside [0, 1])
        for (int k = 0; k < 150; ++k) {
            float z = (k % 3 == 0) ? -0.35f : ((k % 3 == 1) ? 1.35f : 0.5f);
            float q[6 * 4] = {-0.75f,-0.75f,z,1, 0.75f,-0.75f,z,1, 0.75f,0.75f,z,1, -0.75f,-0.75f,z,1, 0.75f,0.75f,z,1, -0.75f,0.75f,z,1};
            float c[4] = {0.2f + 0.05f * (k % 15), 0.8f - 0.04f * (k % 12), 0.4f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.06, 0.08, 0.12, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pZ]; [enc setDepthStencilState:dssLE];
            [enc setDepthClipMode:(k & 1) ? MTLDepthClipModeClamp : MTLDepthClipModeClip];
            [enc setVertexBytes:q length:sizeof(q) atIndex:0]; [enc setVertexBytes:c length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w161_z_%03d", idx++);
            dump_tex_wh_w161(out_dir, tname, rt, S, S);
        }

        // C3: 150 Wireframe (MTLTriangleFillModeLines) overlay on solid quad
        for (int k = 0; k < 150; ++k) {
            float s = 0.5f + 0.25f * (float)(k & 1);
            float q[6 * 4] = {-s,-s,0.5f,1, s,-s,0.5f,1, s,s,0.5f,1, -s,-s,0.5f,1, s,s,0.5f,1, -s,s,0.5f,1};
            float cFill[4] = {0.15f + 0.04f * (k % 10), 0.35f, 0.65f, 1.0f};
            float cWire[4] = {0.95f, 0.85f - 0.05f * (k % 10), 0.15f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.04, 0.08, 1.0);
            rp.depthAttachment.texture = dtex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pZ]; [enc setDepthStencilState:dssLE];
            [enc setTriangleFillMode:MTLTriangleFillModeFill];
            [enc setVertexBytes:q length:sizeof(q) atIndex:0]; [enc setVertexBytes:cFill length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setTriangleFillMode:MTLTriangleFillModeLines];
            [enc setVertexBytes:cWire length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w161_z_%03d", idx++);
            dump_tex_wh_w161(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section D: Multi-Viewport/Scissor [[viewport_array_index]] (250) + Stencil Shadow Volumes (250)
    // =========================================================================
    {
        int idx = 0;
        // D1: 250 Multi-Viewport & Multi-Scissor 4-way split-screen
        id<MTLRenderPipelineState> pVP = make_pso(dev, lib, @"vs_w161_multivp", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLViewport vps[4] = {{0,0,4,4,0,1},{4,0,4,4,0,1},{0,4,4,4,0,1},{4,4,4,4,0,1}};
        for (int k = 0; k < 250; ++k) {
            MTLScissorRect scs[4] = {
                {0, 0, (NSUInteger)(3 + (k & 1)), 4},
                {4, 0, 4, (NSUInteger)(3 + ((k >> 1) & 1))},
                {(NSUInteger)(k & 1), 4, (NSUInteger)(4 - (k & 1)), 4},
                {4, (NSUInteger)(4 + ((k >> 2) & 1)), 4, (NSUInteger)(4 - ((k >> 2) & 1))}
            };
            float seed[4] = {0.05f * (k % 10), 0.06f * ((k / 10) % 10), 0.1f + 0.04f * (k % 8), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.05, 0.09, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pVP];
            [enc setViewports:vps count:4];
            [enc setScissorRects:scs count:4];
            [enc setVertexBytes:seed length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w161_vp_%03d", idx++);
            dump_tex_wh_w161(out_dir, tname, rt, S, S);
        }

        // D2: 250 2-Sided Stencil Shadow Volumes (Z-Pass IncWrap front / DecWrap back -> stencil!=0 shadow darken)
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:S height:S mipmapped:NO];
        dsd.storageMode = MTLStorageModePrivate; dsd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsd];
        id<MTLRenderPipelineState> pLit = make_pso(dev, lib, @"vs_w154_quad_z", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            });
        id<MTLRenderPipelineState> pVol = make_pso(dev, lib, @"vs_w154_quad_z", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
                d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            });
        MTLDepthStencilDescriptor *ddBase = [MTLDepthStencilDescriptor new];
        ddBase.depthCompareFunction = MTLCompareFunctionLessEqual; ddBase.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dssBase = [dev newDepthStencilStateWithDescriptor:ddBase];

        MTLDepthStencilDescriptor *ddVol = [MTLDepthStencilDescriptor new];
        ddVol.depthCompareFunction = MTLCompareFunctionLess; ddVol.depthWriteEnabled = NO;
        MTLStencilDescriptor *sf = [MTLStencilDescriptor new];
        sf.stencilCompareFunction = MTLCompareFunctionAlways; sf.depthStencilPassOperation = MTLStencilOperationIncrementWrap; sf.writeMask = 0xFF;
        MTLStencilDescriptor *sb = [MTLStencilDescriptor new];
        sb.stencilCompareFunction = MTLCompareFunctionAlways; sb.depthStencilPassOperation = MTLStencilOperationDecrementWrap; sb.writeMask = 0xFF;
        ddVol.frontFaceStencil = sf; ddVol.backFaceStencil = sb;
        id<MTLDepthStencilState> dssVol = [dev newDepthStencilStateWithDescriptor:ddVol];

        MTLDepthStencilDescriptor *ddSh = [MTLDepthStencilDescriptor new];
        ddSh.depthCompareFunction = MTLCompareFunctionAlways; ddSh.depthWriteEnabled = NO;
        MTLStencilDescriptor *snz = [MTLStencilDescriptor new];
        snz.stencilCompareFunction = MTLCompareFunctionNotEqual; snz.readMask = 0xFF; snz.writeMask = 0;
        ddSh.frontFaceStencil = snz; ddSh.backFaceStencil = snz;
        id<MTLDepthStencilState> dssSh = [dev newDepthStencilStateWithDescriptor:ddSh];

        float fsQ[6 * 4] = {-1,-1,0.6f,1, 1,-1,0.6f,1, 1,1,0.6f,1, -1,-1,0.6f,1, 1,1,0.6f,1, -1,1,0.6f,1};
        id<MTLBuffer> vbFS = [dev newBufferWithBytes:fsQ length:sizeof(fsQ) options:MTLResourceStorageModeShared];
        for (int k = 0; k < 250; ++k) {
            float x0 = -0.75f + 0.25f * (float)(k % 4);
            float x1 = x0 + 0.75f;
            float zFront = 0.3f, zBack = (k & 1) ? 0.8f : 0.45f; // zBack > 0.6 stays in shadow; zBack < 0.6 cancels out!
            float vF[6 * 4] = {x0,-1,zFront,1, x1,-1,zFront,1, x1,1,zFront,1, x0,-1,zFront,1, x1,1,zFront,1, x0,1,zFront,1}; // CCW front
            float vB[6 * 4] = {x0,-1,zBack,1,  x1, 1,zBack,1,  x1,-1,zBack,1, x0,-1,zBack,1, x0,1,zBack,1,  x1,1,zBack,1};  // CW back
            float cLit[4] = {0.85f, 0.75f - 0.03f * (k % 10), 0.55f, 1.0f};
            float cShd[4] = {0.15f, 0.18f, 0.28f + 0.03f * (k % 8), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.08, 1.0);
            rp.depthAttachment.texture = dsTex; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = dsTex; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setCullMode:MTLCullModeNone];
            // 1. Render lit scene
            [enc setRenderPipelineState:pLit]; [enc setDepthStencilState:dssBase];
            [enc setVertexBuffer:vbFS offset:0 atIndex:0]; [enc setVertexBytes:cLit length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // 2. Render shadow volume front + back faces into stencil
            [enc setRenderPipelineState:pVol]; [enc setDepthStencilState:dssVol];
            [enc setVertexBytes:vF length:sizeof(vF) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVertexBytes:vB length:sizeof(vB) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            // 3. Darken pixels where stencil != 0
            [enc setRenderPipelineState:pLit]; [enc setDepthStencilState:dssSh]; [enc setStencilReferenceValue:0];
            [enc setVertexBuffer:vbFS offset:0 atIndex:0]; [enc setVertexBytes:cShd length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w161_vp_%03d", idx++);
            dump_tex_wh_w161(out_dir, tname, rt, S, S);
        }
    }
}
