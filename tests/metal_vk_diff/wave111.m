// Wave 111: P1 #1 — MTLArgumentDescriptor + Argument Buffer Resource Arrays (+6 tests)

static void run_wave111_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.78f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.7f, 2.2f, 3.4f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);

    MTLSamplerDescriptor *sd_cl = [MTLSamplerDescriptor new];
    sd_cl.minFilter = MTLSamplerMinMagFilterLinear; sd_cl.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd_cl.supportArgumentBuffers = YES;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    id<MTLTexture> t0 = w110_make_checker_tex(dev, 235, 60, 50,  245, 190, 60);
    id<MTLTexture> t1 = w110_make_checker_tex(dev, 40,  210, 90, 130, 240, 150);
    id<MTLTexture> t2 = w110_make_checker_tex(dev, 45,  95,  235, 120, 200, 250);
    id<MTLTexture> t3 = w110_make_checker_tex(dev, 200, 60,  220, 245, 160, 235);

    // ---- 01: [dev newArgumentEncoderWithArguments:] factory ----
    {
        MTLArgumentDescriptor *d0 = [MTLArgumentDescriptor argumentDescriptor];
        d0.index = 0; d0.dataType = MTLDataTypeTexture; d0.textureType = MTLTextureType2D; d0.access = MTLBindingAccessReadOnly;
        MTLArgumentDescriptor *d1 = [MTLArgumentDescriptor argumentDescriptor];
        d1.index = 1; d1.dataType = MTLDataTypeSampler; d1.access = MTLBindingAccessReadOnly;
        MTLArgumentDescriptor *d2 = [MTLArgumentDescriptor argumentDescriptor];
        d2.index = 2; d2.dataType = MTLDataTypeFloat4; d2.access = MTLBindingAccessReadOnly;
        MTLArgumentDescriptor *d3 = [MTLArgumentDescriptor argumentDescriptor];
        d3.index = 3; d3.dataType = MTLDataTypePointer; d3.access = MTLBindingAccessReadOnly;
        id<MTLArgumentEncoder> argEnc = [dev newArgumentEncoderWithArguments:@[d0, d1, d2, d3]];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        float specData[4] = {20.0f, 0.55f, 1.0f, 0.6f};
        id<MTLBuffer> specBuf = [dev newBufferWithBytes:specData length:sizeof(specData) options:MTLResourceStorageModeShared];

        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:t1 atIndex:0];
        [argEnc setSamplerState:smp_cl atIndex:1];
        float *tp = (float *)[argEnc constantDataAtIndex:2];
        tp[0] = 0.9f; tp[1] = 0.95f; tp[2] = 0.85f; tp[3] = 1.0f;
        [argEnc setBuffer:specBuf offset:0 atIndex:3];

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w110_argbuf_mat", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e useResource:t1 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:specBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:argBuf offset:0 atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w111_01_argbuf_desc_device_factory_3d", rt, W, H);
    }

    // ---- 02: array<texture2d<float>, 4> via newArgumentEncoderWithBufferIndex: + setTextures:withRange: ----
    {
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w111_argbuf_texarr4"];
        id<MTLArgumentEncoder> argEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLTexture> texs[4] = {t0, t1, t2, t3};
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTextures:texs withRange:NSMakeRange(0, 4)];
        [argEnc setSamplerState:smp_cl atIndex:4];
        float *wp = (float *)[argEnc constantDataAtIndex:5];
        wp[0] = 0.35f; wp[1] = 0.25f; wp[2] = 0.25f; wp[3] = 0.15f;

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w111_argbuf_texarr4", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        for (int i = 0; i < 4; ++i) [e useResource:texs[i] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:argBuf offset:0 atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w111_02_argbuf_tex_array4_blend_3d", rt, W, H);
    }

    // ---- 03: array<texture2d<float>, 4> via [dev newArgumentEncoderWithArguments:] (arrayLength=4) ----
    {
        MTLArgumentDescriptor *d0 = [MTLArgumentDescriptor argumentDescriptor];
        d0.index = 0; d0.dataType = MTLDataTypeTexture; d0.arrayLength = 4; d0.textureType = MTLTextureType2D; d0.access = MTLBindingAccessReadOnly;
        MTLArgumentDescriptor *d1 = [MTLArgumentDescriptor argumentDescriptor];
        d1.index = 4; d1.dataType = MTLDataTypeSampler; d1.access = MTLBindingAccessReadOnly;
        MTLArgumentDescriptor *d2 = [MTLArgumentDescriptor argumentDescriptor];
        d2.index = 5; d2.dataType = MTLDataTypeFloat4; d2.access = MTLBindingAccessReadOnly;
        id<MTLArgumentEncoder> argEnc = [dev newArgumentEncoderWithArguments:@[d0, d1, d2]];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLTexture> texs[4] = {t2, t3, t0, t1};
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTextures:texs withRange:NSMakeRange(0, 4)];
        [argEnc setSamplerState:smp_cl atIndex:4];
        float *wp = (float *)[argEnc constantDataAtIndex:5];
        wp[0] = 0.40f; wp[1] = 0.30f; wp[2] = 0.20f; wp[3] = 0.10f;

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w111_argbuf_texarr4", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        for (int i = 0; i < 4; ++i) [e useResource:texs[i] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:argBuf offset:0 atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w111_03_argbuf_desc_tex_array4_3d", rt, W, H);
    }

    // ---- 04: array<const device float *, 3> in Compute Argument Buffer (exact u32) ----
    {
        id<MTLFunction> csFn = [lib newFunctionWithName:@"cs_w111_argbuf_bufarr3"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:csFn error:nil];
        id<MTLArgumentEncoder> argEnc = [csFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];

        float s0[16], s1[16], s2[16];
        for (int i = 0; i < 16; ++i) {
            s0[i] = (float)(i + 1) * 0.25f;
            s1[i] = (float)(16 - i) * 0.5f;
            s2[i] = (float)((i & 3) + 1) * 0.125f;
        }
        id<MTLBuffer> bufs[3] = {
            [dev newBufferWithBytes:s0 length:sizeof(s0) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:s1 length:sizeof(s1) options:MTLResourceStorageModeShared],
            [dev newBufferWithBytes:s2 length:sizeof(s2) options:MTLResourceStorageModeShared],
        };
        NSUInteger offs[3] = {0, 0, 0};
        id<MTLBuffer> bDst = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bDst.contents, 0, 64);

        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setBuffers:bufs offsets:offs withRange:NSMakeRange(0, 3)];
        [argEnc setBuffer:bDst offset:0 atIndex:3];
        float *cp = (float *)[argEnc constantDataAtIndex:4];
        cp[0] = 2.0f; cp[1] = 1.0f; cp[2] = 4.0f; cp[3] = 0.5f;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        for (int i = 0; i < 3; ++i) [ce useResource:bufs[i] usage:MTLResourceUsageRead];
        [ce useResource:bDst usage:MTLResourceUsageWrite];
        [ce setBuffer:argBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w111_04_argbuf_buf_array3_compute", bDst, 16);
    }

    // ---- 05: texturecube<float> inside an Argument Buffer ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cubeTex = [dev newTextureWithDescriptor:cd];
        const uint8_t fcols[6][3] = {{230,70,60},{60,210,80},{60,110,235},{235,210,60},{210,70,220},{60,210,220}};
        for (int f = 0; f < 6; ++f) {
            uint8_t px[8 * 8 * 4];
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    uint8_t *p = &px[(y * 8 + x) * 4];
                    p[0] = fcols[f][0]; p[1] = fcols[f][1]; p[2] = fcols[f][2]; p[3] = 255;
                }
            [cubeTex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        }
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w111_argbuf_cube"];
        id<MTLArgumentEncoder> argEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:cubeTex atIndex:0];
        [argEnc setSamplerState:smp_cl atIndex:1];
        float *tp = (float *)[argEnc constantDataAtIndex:2];
        tp[0] = 0.95f; tp[1] = 0.92f; tp[2] = 0.98f; tp[3] = 1.0f;

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w111_argbuf_cube", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e useResource:cubeTex usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:argBuf offset:0 atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w111_05_argbuf_cubemap_and_sampler_3d", rt, W, H);
    }

    // ---- 06: texture2d_array<float> inside an Argument Buffer ----
    {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 3; ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:ad];
        const uint8_t scols[3][6] = {{230,50,50,240,150,60}, {40,200,80,100,240,180}, {50,90,235,140,180,250}};
        for (int s = 0; s < 3; ++s) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    float w = 0.5f * ((float)x / 15.0f + (float)y / 15.0f);
                    uint8_t *p = &px[(y * 16 + x) * 4];
                    p[0] = (uint8_t)(scols[s][0] + (int)((scols[s][3] - scols[s][0]) * w));
                    p[1] = (uint8_t)(scols[s][1] + (int)((scols[s][4] - scols[s][1]) * w));
                    p[2] = (uint8_t)(scols[s][2] + (int)((scols[s][5] - scols[s][2]) * w));
                    p[3] = 255;
                }
            [arrTex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:(NSUInteger)s withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w111_argbuf_t2da"];
        id<MTLArgumentEncoder> argEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:arrTex atIndex:0];
        [argEnc setSamplerState:smp_cl atIndex:1];
        float *wp = (float *)[argEnc constantDataAtIndex:2];
        wp[0] = 0.45f; wp[1] = 0.35f; wp[2] = 0.20f; wp[3] = 1.0f;

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w111_argbuf_t2da", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e useResource:arrTex usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:argBuf offset:0 atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w111_06_argbuf_tex2d_array_3d", rt, W, H);
    }
    } // @autoreleasepool
}
