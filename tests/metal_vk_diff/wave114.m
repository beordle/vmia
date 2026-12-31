// Wave 114: P2 #1 — MTLTextureTypeTextureBuffer (texture_buffer<T>) (+6 tests)

static id<MTLTexture> w114_make_texbuf(id<MTLDevice> dev, MTLPixelFormat fmt, NSUInteger width,
                                       MTLTextureUsage usage, id<MTLBuffer> *outBuf, size_t bpp) {
    NSUInteger bpr = width * bpp;
    NSUInteger align = 256;
    NSUInteger bufLen = ((bpr + align - 1) / align) * align;
    id<MTLBuffer> buf = [dev newBufferWithLength:bufLen options:MTLResourceStorageModeShared];
    memset(buf.contents, 0, bufLen);
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    td.textureType = MTLTextureTypeTextureBuffer;
    td.pixelFormat = fmt;
    td.width = width; td.height = 1; td.depth = 1;
    td.mipmapLevelCount = 1; td.arrayLength = 1;
    td.usage = usage;
    td.storageMode = MTLStorageModeShared;
    if (outBuf) *outBuf = buf;
    return [buf newTextureWithDescriptor:td offset:0 bytesPerRow:bpr];
}

static void run_wave114_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    // ---- 01: RGBA32Float texture_buffer read + write + get_width() (exact u32) ----
    {
        id<MTLBuffer> bSrc = nil, bDst = nil;
        id<MTLTexture> tSrc = w114_make_texbuf(dev, MTLPixelFormatRGBA32Float, 16, MTLTextureUsageShaderRead, &bSrc, 16);
        id<MTLTexture> tDst = w114_make_texbuf(dev, MTLPixelFormatRGBA32Float, 16, MTLTextureUsageShaderWrite, &bDst, 16);
        float *sp = (float *)bSrc.contents;
        for (int i = 0; i < 16; ++i) {
            sp[i*4+0] = (float)i * 0.5f;
            sp[i*4+1] = (float)(15 - i) * 0.25f;
            sp[i*4+2] = 1.5f;
            sp[i*4+3] = 2.0f;
        }
        id<MTLBuffer> bOut = [dev newBufferWithLength:20 * 4 options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 20 * 4);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w114_texbuf_f32_rw"] error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:tSrc atIndex:0];
        [ce setTexture:tDst atIndex:1];
        [ce setBuffer:bOut offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];

        // Also check backing buffer readback of tDst in words 17..19!
        float *dp = (float *)bDst.contents;
        uint32_t *op = (uint32_t *)bOut.contents;
        op[17] = (uint32_t)lroundf(dp[3 * 4 + 0] * 10.0f);
        op[18] = (uint32_t)lroundf(dp[3 * 4 + 1] * 10.0f);
        op[19] = (uint32_t)lroundf(dp[15 * 4 + 2] * 10.0f);
        dump_buf_u32(out_dir, "w114_01_texbuf_f32_rw_and_width_cs", bOut, 20);
    }

    // ---- 02: RGBA32Uint texture_buffer read + read_write (exact u32) ----
    {
        id<MTLBuffer> bSrc = nil, bDst = nil;
        id<MTLTexture> tSrc = w114_make_texbuf(dev, MTLPixelFormatRGBA32Uint, 8, MTLTextureUsageShaderRead, &bSrc, 16);
        id<MTLTexture> tDst = w114_make_texbuf(dev, MTLPixelFormatRGBA32Uint, 8, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, &bDst, 16);
        uint32_t *sp = (uint32_t *)bSrc.contents, *dp = (uint32_t *)bDst.contents;
        for (uint32_t i = 0; i < 8; ++i) {
            sp[i*4+0] = i * 10u + 1u; sp[i*4+1] = 0xAA00u + i; sp[i*4+2] = i + 2u; sp[i*4+3] = 7u;
            dp[i*4+0] = 100u + i;     dp[i*4+1] = 0x5500u + i; dp[i*4+2] = 5u;     dp[i*4+3] = 1000u;
        }
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w114_texbuf_u32_rw"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:tSrc atIndex:0]; [ce setTexture:tDst atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w114_02_texbuf_u32_read_write_cs", bDst, 32);
    }

    // ---- 03: RGBA32Sint texture_buffer signed negative read + write (exact u32) ----
    {
        id<MTLBuffer> bSrc = nil, bDst = nil;
        id<MTLTexture> tSrc = w114_make_texbuf(dev, MTLPixelFormatRGBA32Sint, 8, MTLTextureUsageShaderRead, &bSrc, 16);
        id<MTLTexture> tDst = w114_make_texbuf(dev, MTLPixelFormatRGBA32Sint, 8, MTLTextureUsageShaderWrite, &bDst, 16);
        int32_t *sp = (int32_t *)bSrc.contents;
        for (int32_t i = 0; i < 8; ++i) {
            sp[i*4+0] = i - 4; sp[i*4+1] = -20 + i * 3; sp[i*4+2] = -7 * i; sp[i*4+3] = 5 - i * 2;
        }
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w114_texbuf_i32_rw"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:tSrc atIndex:0]; [ce setTexture:tDst atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w114_03_texbuf_i32_signed_rw_cs", bDst, 32);
    }

    // ---- 04: RGBA8Unorm texture_buffer 1D Color-Ramp LUT in 3D Fragment Shader ----
    {
        id<MTLBuffer> bLut = nil;
        id<MTLTexture> tLut = w114_make_texbuf(dev, MTLPixelFormatRGBA8Unorm, 64, MTLTextureUsageShaderRead, &bLut, 4);
        uint8_t *lp = (uint8_t *)bLut.contents;
        for (int i = 0; i < 64; ++i) {
            float t = (float)i / 63.0f;
            lp[i*4+0] = (uint8_t)(40 + 215 * t);
            lp[i*4+1] = (uint8_t)(30 + 200 * (t * t));
            lp[i*4+2] = (uint8_t)(220 - 170 * t);
            lp[i*4+3] = 255;
        }
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w114_texbuf_lut", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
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
        [e setFragmentTexture:tLut atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w114_04_texbuf_unorm8_palette_lut_3d", rt, W, H);
    }

    // ---- 05: RGBA32Float texture_buffer Vertex Pulling (4 Instanced 3D Cubes) ----
    {
        id<MTLBuffer> bInst = nil;
        id<MTLTexture> tInst = w114_make_texbuf(dev, MTLPixelFormatRGBA32Float, 8, MTLTextureUsageShaderRead, &bInst, 16);
        float data[8 * 4] = {
            -1.0f, -0.5f,  0.0f, 0.65f,   0.95f, 0.25f, 0.20f, 1.0f,
             1.0f, -0.5f,  0.0f, 0.65f,   0.25f, 0.88f, 0.35f, 1.0f,
            -0.5f,  0.7f, -0.2f, 0.65f,   0.25f, 0.55f, 0.96f, 1.0f,
             0.6f,  0.7f,  0.2f, 0.65f,   0.96f, 0.80f, 0.20f, 1.0f,
        };
        memcpy(bInst.contents, data, sizeof(data));

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w114_texbuf_pull", @"fs_w114_vcol_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_ident(), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setVertexTexture:tInst atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:4];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w114_05_texbuf_vertex_pulling_3d", rt, W, H);
    }

    // ---- 06: Compute Write RGBA8Unorm texture_buffer -> Same-CB Fragment Read on 3D Sphere ----
    {
        id<MTLBuffer> bPal = nil;
        id<MTLTexture> tPal = w114_make_texbuf(dev, MTLPixelFormatRGBA8Unorm, 64, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, &bPal, 4);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w114_gen_palette"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w114_texbuf_lut", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:tPal atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];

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
        [e setFragmentTexture:tPal atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w114_06_texbuf_compute_write_to_frag_3d", rt, W, H);
    }
    } // @autoreleasepool
}
