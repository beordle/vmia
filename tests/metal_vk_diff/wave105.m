// Wave 105: Compute 3D/Cube/Array Storage Pipelines, Mipmap Compute+Blit, MSAA Depth & Procedural 3D (+12 tests)

static void run_wave105_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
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

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.mipFilter = MTLSamplerMipFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeRepeat; sd_lin.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_rep = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_cl = [MTLSamplerDescriptor new];
    sd_cl.minFilter = MTLSamplerMinMagFilterLinear; sd_cl.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cl.mipFilter = MTLSamplerMipFilterLinear;
    sd_cl.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cl.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd_cl.rAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cl = [dev newSamplerStateWithDescriptor:sd_cl];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: Compute Write Mip 0 of Mipmapped Texture -> generateMipmaps -> 3D Floor ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w105_write_mip0"] error:nil];
        id<MTLRenderPipelineState> pso_t = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_tex3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:tex];
        [bl endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_t]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentTexture:tex atIndex:0]; [e setFragmentSamplerState:smp_rep atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_trans(0, -0.30f, 0), w96_mat_scale(4.2f, 0.08f, 4.2f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_01_compute_write_mipmapped_tex_and_genmips", rt, W, H);
    }

    // ---- 02: Compute Write 16x16x16 3D SDF Volume -> 3D Raymarch ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 16;
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> vol = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w105_write_sdf3d"] error:nil];
        id<MTLRenderPipelineState> pso_rm = make_pso(dev, lib, @"vs_fullscreen", @"fs_w105_raymarch_sdf3d", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:vol atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_rm];
        [e setFragmentTexture:vol atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_02_compute_write_3d_sdf_raymarch", rt, W, H);
    }

    // ---- 03: Compute Write 4-Layer 2D Array Terrain Splat -> 3D Sphere ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w105_write_2da"] error:nil];
        id<MTLRenderPipelineState> pso_sp = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w105_terrain_splat", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:arr atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 4) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_sp]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:arr atIndex:0]; [e setFragmentSamplerState:smp_rep atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_03_compute_write_2d_array_terrain_splat", rt, W, H);
    }

    // ---- 04: Compute Write Mipmapped CubeMap (6 Faces) -> generateMipmaps -> 3D IBL Sphere ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        cd.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> env = [dev newTextureWithDescriptor:cd];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w105_write_cube"] error:nil];
        id<MTLRenderPipelineState> pso_cr = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_cube_reflect", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:env atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 6) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:env];
        [bl endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_cr]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:env atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_04_compute_write_cubemap_mipmapped_ibl", rt, W, H);
    }

    // ---- 05: 4x MSAA Depth Texture Read Edge Detection (depth2d_ms<float>) ----
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor new];
        md.textureType = MTLTextureType2DMultisample; md.pixelFormat = MTLPixelFormatDepth32Float;
        md.width = W; md.height = H; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> msDep = [dev newTextureWithDescriptor:md];

        MTLRenderPipelineDescriptor *pdM = [MTLRenderPipelineDescriptor new];
        pdM.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdM.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pdM.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso_ms = [dev newRenderPipelineStateWithDescriptor:pdM error:nil];
        id<MTLRenderPipelineState> pso_ed = make_pso(dev, lib, @"vs_fullscreen", @"fs_w105_msaa_depth_edge", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.depthAttachment.texture = msDep; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_ms]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e0 setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_ed]; [e1 setFragmentTexture:msDep atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_05_msaa4x_depth_read_edge_3d", rt, W, H);
    }

    // ---- 06: Compute Mip-Chain Downsample via Per-Mip Texture Views ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> v0 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> v1 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> v2 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(2,1) slices:NSMakeRange(0,1)];
        id<MTLComputePipelineState> cpsW = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w105_write_mip0"] error:nil];
        id<MTLComputePipelineState> cpsD = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w105_downsample"] error:nil];
        id<MTLRenderPipelineState> pso_t = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w104_tex3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpsW]; [ce setTexture:v0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce setComputePipelineState:cpsD]; [ce setTexture:v0 atIndex:0]; [ce setTexture:v1 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce setTexture:v1 atIndex:0]; [ce setTexture:v2 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_t]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentTexture:v2 atIndex:0]; [e setFragmentSamplerState:smp_cl atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_06_tex_view_mip_slice_compute_downsample", rt, W, H);
    }

    // ---- 07: Procedural 3D Planet + Atmosphere + Night City Lights ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w105_planet", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.02, 0.03, 0.06, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.60f, 1.60f, 1.60f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_07_procedural_3d_planet_atmosphere", rt, W, H);
    }

    // ---- 08: 3D Parallax Ice Refraction + Internal Cracks ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w105_ice_parallax", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.50f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float cam[4] = {2.7f, 2.2f, 3.4f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_08_3d_parallax_ice_refraction", rt, W, H);
    }

    // ---- 09: 3D Voronoi Underwater Pool Caustics ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w105_voronoi_caustics", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.16, 0.28, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96MVPHost uF = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0, -0.65f, 0), w96_mat_scale(4.6f, 0.12f, 4.6f)), 0.14f, 0.42f, 0.58f, 1);
        [e setVertexBytes:&uF length:sizeof(uF) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost uS = w98_mk_mvp(vp, w96_mat_trans(0, 0.15f, 0), 0.72f, 0.65f, 0.45f, 1);
        [e setVertexBytes:&uS length:sizeof(uS) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_09_3d_caustics_voronoi_pool", rt, W, H);
    }

    // ---- 10: 3D Subdivided Cloth Wave with Analytical Vertex Normals + Two-Sided [[front_facing]] ----
    {
        const int N = 12;
        W96VertHost gv[169]; uint16_t gi[864];
        int nv = 0, ni = 0;
        for (int z = 0; z <= N; ++z) for (int x = 0; x <= N; ++x) {
            float fx = -1.6f + 3.2f * (float)x / (float)N;
            float fz = -1.6f + 3.2f * (float)z / (float)N;
            memset(&gv[nv], 0, sizeof(W96VertHost));
            gv[nv].pos[0]=fx; gv[nv].pos[1]=0; gv[nv].pos[2]=fz; gv[nv]._p0=1;
            gv[nv].nrm[1]=1; gv[nv].uv[0]=(float)x/N; gv[nv].uv[1]=(float)z/N;
            nv++;
        }
        for (int z = 0; z < N; ++z) for (int x = 0; x < N; ++x) {
            uint16_t a=(uint16_t)(z*(N+1)+x), b=a+1, c=(uint16_t)((z+1)*(N+1)+x), d=c+1;
            gi[ni++]=a; gi[ni++]=c; gi[ni++]=b; gi[ni++]=b; gi[ni++]=c; gi[ni++]=d;
        }
        id<MTLBuffer> vbG = [dev newBufferWithBytes:gv length:(size_t)nv*sizeof(W96VertHost) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibG = [dev newBufferWithBytes:gi length:(size_t)ni*sizeof(uint16_t) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w105_cloth_wave", @"fs_w105_cloth_twosided", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.07, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less]; [e setCullMode:MTLCullModeNone];
        [e setVertexBuffer:vbG offset:0 atIndex:0];
        W96MVPHost u = w98_mk_mvp(vp, w96_mat_rotx(0.35f), 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)ni indexType:MTLIndexTypeUInt16 indexBuffer:ibG indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_10_3d_cloth_wave_vertex_normals", rt, W, H);
    }

    // ---- 11: 2-Pass 3D Radial Volumetric Light Shafts (God Rays) ----
    {
        id<MTLTexture> occ = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt  = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt  = w98_mk_rt(dev, W, H);
        id<MTLRenderPipelineState> pso_gr = make_pso(dev, lib, @"vs_fullscreen", @"fs_w105_godrays", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = occ; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.09, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_lit]; [e0 setDepthStencilState:dss_less];
        // Bright sun sphere behind dark pillars
        [e0 setVertexBuffer:vbSph offset:0 atIndex:0];
        W96MVPHost uSun = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(0, 0.45f, -1.2f), w96_mat_scale(1.1f, 1.1f, 1.1f)), 1.0f, 0.85f, 0.45f, 1);
        [e0 setVertexBytes:&uSun length:sizeof(uSun) atIndex:1]; [e0 setFragmentBytes:&uSun length:sizeof(uSun) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        float px[3] = {-0.75f, 0.0f, 0.75f};
        for (int i = 0; i < 3; ++i) {
            W96MVPHost uP = w98_mk_mvp(vp, w96_mat_mul(w96_mat_trans(px[i], 0.0f, 0.55f), w96_mat_scale(0.28f, 2.2f, 0.28f)), 0.05f, 0.06f, 0.08f, 1);
            [e0 setVertexBytes:&uP length:sizeof(uP) atIndex:1]; [e0 setFragmentBytes:&uP length:sizeof(uP) atIndex:0];
            [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_gr]; [e1 setFragmentTexture:occ atIndex:0]; [e1 setFragmentSamplerState:smp_cl atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_11_3d_radial_godrays_post", rt, W, H);
    }

    // ---- 12: 4-Frame Sub-Pixel Halton Camera Jitter + Accumulation Blend (TAA Supersampling) ----
    {
        MTLRenderPipelineDescriptor *pdT = [MTLRenderPipelineDescriptor new];
        pdT.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdT.fragmentFunction = [lib newFunctionWithName:@"fs_w105_striped_taa"];
        pdT.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdT.colorAttachments[0].blendingEnabled = YES;
        pdT.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pdT.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pdT.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pdT.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        pdT.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_taa = [dev newRenderPipelineStateWithDescriptor:pdT error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        const float jit[4][2] = {{-0.25f,-0.25f},{0.25f,-0.25f},{-0.25f,0.25f},{0.25f,0.25f}};
        W96Mat4 m = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.55f, 1.55f, 1.55f));
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int f = 0; f < 4; ++f) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt;
            rp.colorAttachments[0].loadAction = (f == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.07, 0.11, 1);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso_taa]; [e setDepthStencilState:dss_less];
            [e setVertexBuffer:vbCube offset:0 atIndex:0];
            W96Mat4 pj = proj;
            pj.m[8]  += jit[f][0] * (2.0f / (float)W);
            pj.m[9]  += jit[f][1] * (2.0f / (float)H);
            W96MVPHost u = w98_mk_mvp(w96_mat_mul(pj, view), m, 1,1,1,1);
            [e setVertexBytes:&u length:sizeof(u) atIndex:1];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w105_12_3d_taa_jitter_blend_accumulate", rt, W, H);
    }
    }
}
