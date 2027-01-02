// Wave 119: P3 #3 — 3D/Array/Cube Compute Write, Bitops, Half/Pack & Deferred PBR+ACES (+6 tests)

static void run_wave119_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

    // ---- 01: Compute Write 16x16x16 3D Volume -> Fragment Raymarch on 3D Cube ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 16; td.mipmapLevelCount = 1;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> vol = [dev newTextureWithDescriptor:td];

        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w119_gen_vol3d"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w119_raymarch_vol3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:vol atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.45f, 1.45f, 1.45f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:vol atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w119_01_compute_write_tex3d_raymarch_3d", rt, W, H);
    }

    // ---- 02: Compute Write 3-Slice 2D-Array -> Fragment gather() on 3 Spheres ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];

        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w119_gen_arr2d"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w119_gather_arr", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:arr atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 3) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:arr atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
        for (uint32_t sl = 0; sl < 3; ++sl) {
            W96MVPHost u = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(((float)sl - 1.0f) * 1.15f, 0.0f, 0.0f), w96_mat_scale(0.85f, 0.85f, 0.85f)), 1,1,1,1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e setFragmentBytes:&sl length:sizeof(sl) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w119_02_compute_write_tex2d_array_gather_3d", rt, W, H);
    }

    // ---- 03: Compute Write 6-Face Procedural Sky CubeMap -> Sphere Reflection ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:td];

        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w119_gen_sky_cube"] error:nil];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w116_reflect_cube", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:cube atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 6) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_scale(1.55f, 1.55f, 1.55f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e setFragmentTexture:cube atIndex:0]; [e setFragmentSamplerState:smp atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w119_03_compute_write_cubemap_sky_reflect_3d", rt, W, H);
    }

    // ---- 04: Bitops Compute (popcount/clz/ctz/reverse_bits/extract_bits/insert_bits, exact u32) ----
    {
        uint32_t src[16] = {
            0x00000000u, 0x00000001u, 0x80000000u, 0xFFFFFFFFu,
            0x12345678u, 0x9ABCDEF0u, 0x0F0F0F0Fu, 0xA5A55A5Au,
            0x00FF0000u, 0x0000FF00u, 0x13579BDFu, 0x2468ACE0u,
            0x00010000u, 0x00000080u, 0xDEADBEEFu, 0xCAFEBABEu,
        };
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDst = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bDst.contents, 0, 64);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w119_bitops"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bSrc offset:0 atIndex:0]; [ce setBuffer:bDst offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w119_04_bitops_popcount_clz_ctz_rev_ext_ins_cs", bDst, 16);
    }

    // ---- 05: Half Precision + pack/unpack unorm4x8 & snorm2x16 (exact u32) ----
    {
        float src[16 * 4];
        for (int i = 0; i < 16; ++i) {
            src[i*4+0] = (float)i / 15.0f;
            src[i*4+1] = (float)(15 - i) / 15.0f;
            src[i*4+2] = (float)((i * 7) & 15) / 15.0f;
            src[i*4+3] = 0.5f;
        }
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDst = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(bDst.contents, 0, 64);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w119_half_pack_unpack"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bSrc offset:0 atIndex:0]; [ce setBuffer:bDst offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w119_05_half_pack_unpack_norm_cs", bDst, 16);
    }

    // ---- 06: 3-Pass Deferred PBR (3-MRT G-Buffer -> RGBA16Float HDR -> ACES Filmic Tonemap) ----
    {
        id<MTLTexture> gAlb = w98_mk_rt(dev, W, H), gNrm = w98_mk_rt(dev, W, H), gMR = w98_mk_rt(dev, W, H);
        id<MTLTexture> hdr  = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt   = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt   = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pdG = [MTLRenderPipelineDescriptor new];
        pdG.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdG.fragmentFunction = [lib newFunctionWithName:@"fs_w119_gbuf"];
        pdG.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdG.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdG.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdG.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pdG error:nil];

        MTLRenderPipelineDescriptor *pdP = [MTLRenderPipelineDescriptor new];
        pdP.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdP.fragmentFunction = [lib newFunctionWithName:@"fs_w119_deferred_pbr"];
        pdP.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> psoP = [dev newRenderPipelineStateWithDescriptor:pdP error:nil];

        MTLRenderPipelineDescriptor *pdT = [MTLRenderPipelineDescriptor new];
        pdT.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pdT.fragmentFunction = [lib newFunctionWithName:@"fs_w119_aces_tonemap"];
        pdT.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoT = [dev newRenderPipelineStateWithDescriptor:pdT error:nil];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pass 1: G-Buffer
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = gAlb; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
        rp1.colorAttachments[1].texture = gNrm; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore; rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.5,0.5,1,1);
        rp1.colorAttachments[2].texture = gMR;  rp1.colorAttachments[2].loadAction = MTLLoadActionClear; rp1.colorAttachments[2].storeAction = MTLStoreActionStore; rp1.colorAttachments[2].clearColor = MTLClearColorMake(0,0.5,0,1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:psoG]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost u1 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(-0.78f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 0.92f, 0.72f, 0.25f, 0.90f); // gold metallic
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e1 setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        W96MVPHost u2 = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans( 0.78f, 0.0f, 0.0f), w96_mat_scale(1.05f, 1.05f, 1.05f)), 0.24f, 0.56f, 0.94f, 0.05f); // dielectric blue
        [e1 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e1 setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e1 endEncoding];

        // Pass 2: Deferred PBR HDR
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = hdr; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:psoP];
        [e2 setFragmentTexture:gAlb atIndex:0]; [e2 setFragmentTexture:gNrm atIndex:1]; [e2 setFragmentTexture:gMR atIndex:2];
        [e2 setFragmentSamplerState:smp atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];

        // Pass 3: ACES Filmic Tonemap
        MTLRenderPassDescriptor *rp3 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp3.colorAttachments[0].texture = rt; rp3.colorAttachments[0].loadAction = MTLLoadActionClear; rp3.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e3 = [cb renderCommandEncoderWithDescriptor:rp3];
        [e3 setRenderPipelineState:psoT];
        [e3 setFragmentTexture:hdr atIndex:0]; [e3 setFragmentSamplerState:smp atIndex:0];
        [e3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e3 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w119_06_deferred_pbr_aces_tonemap_3d", rt, W, H);
    }
    } // @autoreleasepool
}
