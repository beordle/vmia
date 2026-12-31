// Wave 113: P1 #3 — MSAA Depth Read + Array/Cube Mipgen + Blit Fill & 3D/Slice Copy (+6 tests)

static void run_wave113_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.78f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.7f, 2.2f, 3.4f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);

    MTLSamplerDescriptor *sd_mip = [MTLSamplerDescriptor new];
    sd_mip.minFilter = MTLSamplerMinMagFilterLinear; sd_mip.magFilter = MTLSamplerMinMagFilterLinear;
    sd_mip.mipFilter = MTLSamplerMipFilterLinear;
    sd_mip.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_mip.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd_mip.rAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_mip = [dev newSamplerStateWithDescriptor:sd_mip];

    // ---- 01: 4x MSAA Color + Depth32Float Store + depth2d_ms::read Custom Resolve ----
    {
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> psoMs = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_w113_msaa4_depth_resolve"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoRes = [dev newRenderPipelineStateWithDescriptor:pd2 error:nil];

        MTLTextureDescriptor *tdC = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        tdC.textureType = MTLTextureType2DMultisample; tdC.sampleCount = 4;
        tdC.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        tdC.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msColor = [dev newTextureWithDescriptor:tdC];

        MTLTextureDescriptor *tdD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        tdD.textureType = MTLTextureType2DMultisample; tdD.sampleCount = 4;
        tdD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        tdD.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msDepth = [dev newTextureWithDescriptor:tdD];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = msColor; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1);
        rp1.depthAttachment.texture = msDepth; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoMs]; [e1 setDepthStencilState:dss_less];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.55f, 0.0f, 0.35f), w96_mat_scale(0.95f, 0.95f, 0.95f)), 0.92f, 0.30f, 0.24f, 1);
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0]; [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1];
        [e1 setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0.45f, 0.05f, -0.35f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 0.24f, 0.68f, 0.95f, 1);
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0]; [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1];
        [e1 setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore; rp2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoRes];
        [e2 setFragmentTexture:msColor atIndex:0];
        [e2 setFragmentTexture:msDepth atIndex:1];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w113_01_msaa4_depth_read_custom_resolve_3d", rt, W, H);
    }

    // ---- 02: Blit generateMipmapsForTexture on 2D-Array (3 slices, 32x32, 5 mips) ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3; td.mipmapLevelCount = 5;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:td];
        const uint8_t baseCol[3][6] = {
            {240, 60, 40,  250, 200, 80},
            {40, 220, 90,  180, 240, 70},
            {50, 110, 245, 90, 220, 245},
        };
        for (NSUInteger sl = 0; sl < 3; ++sl) {
            uint8_t px[32 * 32 * 4];
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x) {
                    int ck = ((x / 4) ^ (y / 4)) & 1;
                    int idx = (y * 32 + x) * 4;
                    px[idx+0] = baseCol[sl][ck ? 3 : 0];
                    px[idx+1] = baseCol[sl][ck ? 4 : 1];
                    px[idx+2] = baseCol[sl][ck ? 5 : 2];
                    px[idx+3] = 255;
                }
            [arrTex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:32 * 4 bytesPerImage:32 * 32 * 4];
        }

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_arr_mip", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:arrTex];
        [bl endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:arrTex atIndex:0]; [e setFragmentSamplerState:smp_mip atIndex:0];
        for (uint32_t sl = 0; sl < 3; ++sl) {
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(((float)sl - 1.0f) * 1.15f, 0.0f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f)), 1,1,1,1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e setFragmentBytes:&sl length:sizeof(sl) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w113_02_blit_gen_mipmaps_tex2d_array_3d", rt, W, H);
    }

    // ---- 03: Blit generateMipmapsForTexture on CubeMap (6 faces, 32x32, 6 mips) ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:YES];
        td.mipmapLevelCount = 6;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cubeTex = [dev newTextureWithDescriptor:td];
        const uint8_t faceCol[6][3] = {
            {235, 65, 55}, {55, 225, 85}, {55, 110, 240},
            {240, 215, 55}, {215, 65, 235}, {55, 225, 230},
        };
        for (NSUInteger f = 0; f < 6; ++f) {
            uint8_t px[32 * 32 * 4];
            for (int y = 0; y < 32; ++y)
                for (int x = 0; x < 32; ++x) {
                    int ck = ((x / 4) ^ (y / 4)) & 1;
                    int idx = (y * 32 + x) * 4;
                    px[idx+0] = ck ? faceCol[f][0] : (uint8_t)(faceCol[f][0] / 3 + 30);
                    px[idx+1] = ck ? faceCol[f][1] : (uint8_t)(faceCol[f][1] / 3 + 30);
                    px[idx+2] = ck ? faceCol[f][2] : (uint8_t)(faceCol[f][2] / 3 + 30);
                    px[idx+3] = 255;
                }
            [cubeTex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:f withBytes:px bytesPerRow:32 * 4 bytesPerImage:32 * 32 * 4];
        }

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_cube_mip", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:cubeTex];
        [bl endEncoding];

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
        [e setFragmentTexture:cubeTex atIndex:0]; [e setFragmentSamplerState:smp_mip atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w113_03_blit_gen_mipmaps_cubemap_3d", rt, W, H);
    }

    // ---- 04: Blit fillBuffer (aligned + unaligned ranges) + copyFromBuffer -> Compute verify (exact u32) ----
    {
        id<MTLBuffer> bufA = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bufB = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bufA.contents, 0, 64); memset(bufB.contents, 0, 64); memset(bOut.contents, 0, 64);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w113_verify_fill"] error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:bufA range:NSMakeRange(0, 64) value:0x2A];
        [bl fillBuffer:bufA range:NSMakeRange(5, 19) value:0x7F];
        [bl fillBuffer:bufA range:NSMakeRange(41, 3) value:0xC3];
        [bl copyFromBuffer:bufA sourceOffset:0 toBuffer:bufB destinationOffset:0 size:64];
        [bl endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bufB offset:0 atIndex:0];
        [ce setBuffer:bOut offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w113_04_blit_fill_buffer_aligned_and_unaligned_cs", bOut, 16);
    }

    // ---- 05: Blit copyFromBuffer -> 3D Texture (16x16x8) + copyFromTexture slice 4 -> Buffer ----
    {
        uint8_t vol[16 * 16 * 8 * 4];
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int idx = ((z * 16 + y) * 16 + x) * 4;
                    int ck = ((x / 4) ^ (y / 4) ^ (z / 2)) & 1;
                    vol[idx+0] = (uint8_t)(ck ? (x * 16) : (240 - x * 12));
                    vol[idx+1] = (uint8_t)(y * 16);
                    vol[idx+2] = (uint8_t)(z * 32 + 16);
                    vol[idx+3] = 255;
                }
        id<MTLBuffer> srcBuf = [dev newBufferWithBytes:vol length:sizeof(vol) options:MTLResourceStorageModeShared];
        id<MTLBuffer> rbBuf  = [dev newBufferWithLength:16 * 16 * 4 options:MTLResourceStorageModeShared];
        memset(rbBuf.contents, 0, 16 * 16 * 4);

        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 8; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex3d = [dev newTextureWithDescriptor:td];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_tex3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:srcBuf sourceOffset:0 sourceBytesPerRow:16 * 4 sourceBytesPerImage:16 * 16 * 4
                sourceSize:MTLSizeMake(16, 16, 8) toTexture:tex3d destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl copyFromTexture:tex3d sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 4) sourceSize:MTLSizeMake(16, 16, 1)
                   toBuffer:rbBuf destinationOffset:0 destinationBytesPerRow:16 * 4 destinationBytesPerImage:16 * 16 * 4];
        [bl endEncoding];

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
        [e setFragmentBuffer:rbBuf offset:0 atIndex:0];
        [e setFragmentTexture:tex3d atIndex:0]; [e setFragmentSamplerState:smp_mip atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w113_05_blit_copy_buf_to_tex3d_and_readback_3d", rt, W, H);
    }

    // ---- 06: Render into Array Slice 1 Mip 1 -> Blit copyFromTexture -> Sample on 3D Cube ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 2; td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:td];

        id<MTLTexture> dstTex = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead);
        id<MTLTexture> dtSmall = w96_make_tex(dev, MTLPixelFormatDepth32Float, 32, 32, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLRenderPipelineState> psoLit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLRenderPipelineState> psoTex = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w113_sample_tex2d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pass 1: render 3D sphere into arrTex slice=1, level=1 (32x32)
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = arrTex; rp1.colorAttachments[0].slice = 1; rp1.colorAttachments[0].level = 1;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.28, 0.55, 1.0);
        rp1.depthAttachment.texture = dtSmall; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoLit]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_scale(1.6f, 1.6f, 1.6f), 0.96f, 0.62f, 0.18f, 1);
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e1 setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        // Blit: copy arrTex (slice 1, level 1) -> dstTex (slice 0, level 0)
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:arrTex sourceSlice:1 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(32, 32, 1)
                  toTexture:dstTex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];

        // Pass 2: sample dstTex on a 3D cube
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore; rp2.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionClear;
        rp2.depthAttachment.storeAction = MTLStoreActionDontCare; rp2.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoTex]; [e2 setDepthStencilState:dss_less];
        [e2 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_scale(1.35f, 1.35f, 1.35f), 1,1,1,1);
        [e2 setVertexBytes:&u2 length:sizeof(u2) atIndex:1];
        [e2 setFragmentTexture:dstTex atIndex:0]; [e2 setFragmentSamplerState:smp_mip atIndex:0];
        [e2 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w113_06_blit_copy_tex_mip_slice_to_tex_3d", rt, W, H);
    }
    } // @autoreleasepool
}
