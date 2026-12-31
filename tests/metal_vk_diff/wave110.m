// Wave 110: P0 #1 — Tier-1 Argument Buffers (MTLArgumentEncoder + VS/FS/CS + Material Arrays) (+6 tests)

static id<MTLTexture> w110_make_checker_tex(id<MTLDevice> dev, uint8_t r0, uint8_t g0, uint8_t b0,
                                            uint8_t r1, uint8_t g1, uint8_t b1) {
    id<MTLTexture> t = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead);
    uint8_t px[16 * 16 * 4];
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            float fx = (float)x / 15.0f, fy = (float)y / 15.0f;
            float w = 0.5f * fx + 0.5f * fy;
            uint8_t *p = &px[(y * 16 + x) * 4];
            p[0] = (uint8_t)(r0 + (int)((float)(r1 - r0) * w));
            p[1] = (uint8_t)(g0 + (int)((float)(g1 - g0) * w));
            p[2] = (uint8_t)(b0 + (int)((float)(b1 - b0) * w));
            p[3] = 255;
        }
    }
    [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
    return t;
}

static void run_wave110_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    MTLSamplerDescriptor *sd_cl = [MTLSamplerDescriptor new];
    sd_cl.minFilter = MTLSamplerMinMagFilterLinear; sd_cl.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    id<MTLTexture> texWarm = w110_make_checker_tex(dev, 235, 80, 50, 245, 200, 70);
    id<MTLTexture> texCool = w110_make_checker_tex(dev, 45, 110, 235, 70, 225, 180);
    id<MTLTexture> texPurp = w110_make_checker_tex(dev, 190, 60, 230, 240, 150, 220);

    // ---- 01: Fragment Argument Buffer (texture2d + sampler + inline float4 + device buffer*) ----
    {
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w110_argbuf_mat"];
        id<MTLArgumentEncoder> argEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        float specData[4] = {24.0f, 0.65f, 1.0f, 0.5f};
        id<MTLBuffer> specBuf = [dev newBufferWithBytes:specData length:sizeof(specData) options:MTLResourceStorageModeShared];

        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:texWarm atIndex:0];
        [argEnc setSamplerState:smp_cl atIndex:1];
        float *tintP = (float *)[argEnc constantDataAtIndex:2];
        tintP[0] = 0.95f; tintP[1] = 0.88f; tintP[2] = 0.78f; tintP[3] = 1.0f;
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
        [e useResource:texWarm usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:specBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:argBuf offset:0 atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w110_01_argbuf_fs_material_3d", rt, W, H);
    }

    // ---- 02: Dual VS + FS Argument Buffers ----
    {
        id<MTLFunction> vsFn = [lib newFunctionWithName:@"vs_w110_argbuf"];
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w110_argbuf_dual_tex"];
        id<MTLArgumentEncoder> vsEnc = [vsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLArgumentEncoder> fsEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> vsArgBuf = [dev newBufferWithLength:vsEnc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLBuffer> fsArgBuf = [dev newBufferWithLength:fsEnc.encodedLength options:MTLResourceStorageModeShared];

        W96MVPHost u = w98_mk_mvp(vp, w96_mat_roty(0.45f), 1,1,1,1);
        id<MTLBuffer> mvpBuf = [dev newBufferWithBytes:&u length:sizeof(u) options:MTLResourceStorageModeShared];

        [vsEnc setArgumentBuffer:vsArgBuf offset:0];
        [vsEnc setBuffer:vbCube offset:0 atIndex:0];
        [vsEnc setBuffer:mvpBuf offset:0 atIndex:1];
        float *scP = (float *)[vsEnc constantDataAtIndex:2];
        scP[0] = 1.45f; scP[1] = 0.0f; scP[2] = 0.05f; scP[3] = 0.0f;

        [fsEnc setArgumentBuffer:fsArgBuf offset:0];
        [fsEnc setTexture:texWarm atIndex:0];
        [fsEnc setTexture:texCool atIndex:1];
        [fsEnc setSamplerState:smp_cl atIndex:2];
        float *bwP = (float *)[fsEnc constantDataAtIndex:3];
        bwP[0] = 0.45f; bwP[1] = 0.0f; bwP[2] = 0.0f; bwP[3] = 1.0f;

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w110_argbuf", @"fs_w110_argbuf_dual_tex", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e useResource:vbCube usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:mvpBuf usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:texWarm usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:texCool usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setVertexBuffer:vsArgBuf offset:0 atIndex:0];
        [e setFragmentBuffer:fsArgBuf offset:0 atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w110_02_argbuf_vs_and_fs_3d", rt, W, H);
    }

    // ---- 03: Array of 3 Materials in ONE Argument Buffer (setArgumentBuffer:startOffset:arrayElement:) ----
    {
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w110_argbuf_mat"];
        id<MTLArgumentEncoder> argEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        NSUInteger stride = argEnc.encodedLength;
        id<MTLBuffer> matTable = [dev newBufferWithLength:stride * 3 options:MTLResourceStorageModeShared];
        float sp[3][4] = {{16.0f, 0.4f, 1.0f, 0.0f}, {32.0f, 0.6f, 1.0f, 0.5f}, {48.0f, 0.8f, 1.0f, 1.0f}};
        id<MTLBuffer> spBuf[3];
        id<MTLTexture> texs[3] = {texWarm, texCool, texPurp};
        float tints[3][3] = {{1.0f, 0.85f, 0.7f}, {0.75f, 0.95f, 1.0f}, {1.0f, 0.8f, 1.0f}};
        for (int i = 0; i < 3; ++i) {
            spBuf[i] = [dev newBufferWithBytes:sp[i] length:16 options:MTLResourceStorageModeShared];
            [argEnc setArgumentBuffer:matTable startOffset:0 arrayElement:(NSUInteger)i];
            [argEnc setTexture:texs[i] atIndex:0];
            [argEnc setSamplerState:smp_cl atIndex:1];
            float *tp = (float *)[argEnc constantDataAtIndex:2];
            tp[0] = tints[i][0]; tp[1] = tints[i][1]; tp[2] = tints[i][2]; tp[3] = 1.0f;
            [argEnc setBuffer:spBuf[i] offset:0 atIndex:3];
        }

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
        for (int i = 0; i < 3; ++i) {
            [e useResource:texs[i] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [e useResource:spBuf[i] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        }
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentBuffer:matTable offset:0 atIndex:0];
        for (int i = 0; i < 3; ++i) {
            [e setFragmentBufferOffset:(NSUInteger)i * stride atIndex:0];
            float x = (float)(i - 1) * 1.15f;
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(x, 0.0f, 0.0f), w96_mat_mul(w96_mat_roty(0.35f * (float)i), w96_mat_scale(0.82f, 0.82f, 0.82f))), 1,1,1,1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w110_03_argbuf_array_of_materials_3d", rt, W, H);
    }

    // ---- 04: Argument Buffer referencing sub-256B non-zero buffer offset ----
    {
        id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w110_argbuf_mat"];
        id<MTLArgumentEncoder> argEnc = [fsFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        float spTbl[4][4] = {
            {4.0f, 0.0f, 0.0f, 0.0f},
            {8.0f, 0.1f, 0.2f, 0.0f},
            {12.0f, 0.2f, 0.4f, 0.0f},
            {32.0f, 0.85f, 1.0f, 1.0f} // offset = 48 bytes!
        };
        id<MTLBuffer> spBuf = [dev newBufferWithBytes:spTbl length:sizeof(spTbl) options:MTLResourceStorageModeShared];

        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:texCool atIndex:0];
        [argEnc setSamplerState:smp_cl atIndex:1];
        float *tp = (float *)[argEnc constantDataAtIndex:2];
        tp[0] = 0.85f; tp[1] = 0.95f; tp[2] = 1.0f; tp[3] = 1.0f;
        [argEnc setBuffer:spBuf offset:48 atIndex:3];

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
        [e useResource:texCool usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:spBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:argBuf offset:0 atIndex:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w110_04_argbuf_buf_nonzero_offset_3d", rt, W, H);
    }

    // ---- 05: Compute Argument Buffer (buffers + texture + sampler + inline const -> exact u32) ----
    {
        id<MTLFunction> csFn = [lib newFunctionWithName:@"cs_w110_argbuf_compute"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:csFn error:nil];
        id<MTLArgumentEncoder> argEnc = [csFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];

        float srcA[16];
        for (int i = 0; i < 16; ++i) srcA[i] = (float)(i + 1) * 0.25f;
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:srcA length:sizeof(srcA) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDst = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bDst.contents, 0, 64);

        id<MTLTexture> lut = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 16, 1, MTLTextureUsageShaderRead);
        uint8_t lpx[16 * 4];
        for (int i = 0; i < 16; ++i) { lpx[i*4+0] = (uint8_t)(i * 16); lpx[i*4+1] = 0; lpx[i*4+2] = 0; lpx[i*4+3] = 255; }
        [lut replaceRegion:MTLRegionMake2D(0, 0, 16, 1) mipmapLevel:0 withBytes:lpx bytesPerRow:16 * 4];

        MTLSamplerDescriptor *sd_n = [MTLSamplerDescriptor new];
        sd_n.minFilter = MTLSamplerMinMagFilterNearest; sd_n.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp_n = [dev newSamplerStateWithDescriptor:sd_n];

        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setBuffer:bSrc offset:0 atIndex:0];
        [argEnc setBuffer:bDst offset:0 atIndex:1];
        [argEnc setTexture:lut atIndex:2];
        [argEnc setSamplerState:smp_n atIndex:3];
        float *sb = (float *)[argEnc constantDataAtIndex:4];
        sb[0] = 2.0f; sb[1] = 0.5f; sb[2] = 4.0f; sb[3] = 0.0f;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce useResource:bSrc usage:MTLResourceUsageRead];
        [ce useResource:bDst usage:MTLResourceUsageWrite];
        [ce useResource:lut usage:MTLResourceUsageRead];
        [ce setBuffer:argBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w110_05_argbuf_compute_buf_and_tex", bDst, 16);
    }

    // ---- 06: Compute Argument Buffer with Storage Image write -> 3D Sphere ----
    {
        id<MTLFunction> csFn = [lib newFunctionWithName:@"cs_w110_argbuf_stimg"];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:csFn error:nil];
        id<MTLArgumentEncoder> argEnc = [csFn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];

        id<MTLTexture> outTex = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        float pal[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.85f,0.3f,1}, {0.2f,0.45f,0.95f,1}, {0.95f,0.8f,0.15f,1}};
        id<MTLBuffer> palBuf = [dev newBufferWithBytes:pal length:sizeof(pal) options:MTLResourceStorageModeShared];

        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:outTex atIndex:0];
        [argEnc setBuffer:palBuf offset:0 atIndex:1];
        float *pp = (float *)[argEnc constantDataAtIndex:2];
        pp[0] = 0.75f; pp[1] = 0.25f; pp[2] = 0.25f; pp[3] = 1.0f;

        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w108_tex_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce useResource:outTex usage:MTLResourceUsageWrite];
        [ce useResource:palBuf usage:MTLResourceUsageRead];
        [ce setBuffer:argBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:outTex atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w110_06_argbuf_compute_storage_image_3d", rt, W, H);
    }
    } // @autoreleasepool
}
