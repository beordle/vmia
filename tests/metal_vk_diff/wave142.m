// Wave 142 (P5 #20): gather2d ConstOffset (float/uint/depth), Blit tex->buf->compute barrier,
// depth2d_array CSM sample_compare & gather_compare, depthAttachment.level=1, texture_buffer 1D (+8 tests)
// 1. texture2d<float>::gather(s, uv, int2(2,-1), component::x/y/z/w) -> u8x4
// 2. texture2d<uint>::gather(s, uv, int2(1,1), component::x) -> bit-exact u32
// 3. depth2d<float>::gather(s, uv, int2(-1,2)) -> u8x4
// 4. Render -> Blit copyFromTexture:toBuffer: -> Compute reading buffer in same CB -> bit-exact u32
// 5. 3-cascade depth2d_array CSM (depthAttachment.slice = 0/1/2) + sample_compare -> u8x4
// 6. 2-slice depth2d_array + gather_compare 4-tap PCF -> u8x4
// 7. Depth-only pass into depthAttachment.level = 1 of 32x32 mipmapped depth2d -> u8x4
// 8. texture_buffer<uint, access::read> + texture_buffer<uint, access::write> + get_width() -> bit-exact u32

static int w142_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave142_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: texture2d<float>::gather with non-zero int2 ConstOffset across all 4 components ----
    if (w142_match(filter, "w142_01_gather_2d_const_offset_components_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w142_gather_off_comp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        id<MTLTexture> tex = w139_make_checker(dev);
        id<MTLTexture> rt = w128_make_rt(dev);
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:tex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w142_01_gather_2d_const_offset_components_3d", 4);
    }

    // ---- Test 2: texture2d<uint>::gather with non-zero int2(1, 1) ConstOffset ----
    if (w142_match(filter, "w142_02_gather_2d_uint_const_offset_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w142_gather_u32_off"] error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ut = [dev newTextureWithDescriptor:td];
        uint32_t data[64];
        for (uint32_t y = 0; y < 8; ++y)
            for (uint32_t x = 0; x < 8; ++x)
                data[y * 8 + x] = (y + 1u) * 100u + (x + 1u);
        [ut replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:data bytesPerRow:8 * sizeof(uint32_t)];
        id<MTLBuffer> bOut = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bOut.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:ut atIndex:0];
        [enc setBuffer:bOut offset:0 atIndex:0];
        [enc dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w142_02_gather_2d_uint_const_offset_exact", bOut, 16);
    }

    // ---- Test 3: depth2d<float>::gather with non-zero int2(-1, 2) ConstOffset ----
    if (w142_match(filter, "w142_03_gather_depth_2d_const_offset_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w142_gather_depth_off"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert occ[4] = {{{-0.5f,-0.5f,0.25f},{0,0,0}}, {{0.5f,-0.5f,0.25f},{0,0,0}}, {{-0.5f,0.5f,0.25f},{0,0,0}}, {{0.5f,0.5f,0.25f},{0,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dt;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 1.0;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setDepthStencilState:dss];
        [e1 setVertexBuffer:vbOcc offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:dt atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w142_03_gather_depth_2d_const_offset_3d", 4);
    }

    // ---- Test 4: Render -> Blit copyFromTexture:toBuffer: -> Compute reading buffer in same CB ----
    if (w142_match(filter, "w142_04_blit_tex_to_buf_then_compute_exact")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w142_sum_u32"] error:&err];

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLBuffer> tmpBuf = [dev newBufferWithLength:8 * 8 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:4 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(tmpBuf.contents, 0, 8 * 8 * 4);
        memset(outBuf.contents, 0, 4 * sizeof(uint32_t));

        W128Vert fq[4] = {{{-1,-1,0},{0.2f,0.4f,0.8f}}, {{1,-1,0},{0.2f,0.4f,0.8f}}, {{-1,1,0},{0.2f,0.4f,0.8f}}, {{1,1,0},{0.2f,0.4f,0.8f}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:rpso];
        [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [re endEncoding];

        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:rt sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(8, 8, 1) toBuffer:tmpBuf destinationOffset:0
           destinationBytesPerRow:8 * 4 destinationBytesPerImage:8 * 8 * 4];
        [be endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:tmpBuf offset:0 atIndex:0];
        [ce setBuffer:outBuf offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w142_04_blit_tex_to_buf_then_compute_exact", outBuf, 4);
    }

    // ---- Test 5: 3-cascade depth2d_array CSM (depthAttachment.slice = 0,1,2) + sample_compare ----
    if (w142_match(filter, "w142_05_depth2d_array_csm_sample_compare_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w142_csm_sample_compare"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.textureType = MTLTextureType2DArray;
        dd.arrayLength = 3;
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> csm = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        float zs[3] = {0.20f, 0.45f, 0.80f};
        id<MTLBuffer> vbs[3];
        for (int s = 0; s < 3; ++s) {
            W128Vert q[4] = {{{-0.5f,-0.5f,zs[s]},{0,0,0}}, {{0.5f,-0.5f,zs[s]},{0,0,0}}, {{-0.5f,0.5f,zs[s]},{0,0,0}}, {{0.5f,0.5f,zs[s]},{0,0,0}}};
            vbs[s] = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        }
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 3; ++s) {
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.depthAttachment.texture = csm;
            rp1.depthAttachment.slice = s;
            rp1.depthAttachment.loadAction = MTLLoadActionClear;
            rp1.depthAttachment.clearDepth = 1.0;
            rp1.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso1];
            [e1 setDepthStencilState:dss];
            [e1 setVertexBuffer:vbs[s] offset:0 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [e1 endEncoding];
        }
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:csm atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w142_05_depth2d_array_csm_sample_compare_3d", 4);
    }

    // ---- Test 6: 2-slice depth2d_array + gather_compare 4-tap PCF ----
    if (w142_match(filter, "w142_06_depth2d_array_gather_compare_pcf_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w142_csm_gather_compare"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        dd.textureType = MTLTextureType2DArray;
        dd.arrayLength = 2;
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> csm = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert q0[4] = {{{-0.5f,-0.5f,0.2f},{0,0,0}}, {{0.5f,-0.5f,0.2f},{0,0,0}}, {{-0.5f,0.5f,0.2f},{0,0,0}}, {{0.5f,0.5f,0.2f},{0,0,0}}};
        W128Vert q1[4] = {{{-0.25f,-0.75f,0.3f},{0,0,0}}, {{0.75f,-0.75f,0.3f},{0,0,0}}, {{-0.25f,0.25f,0.3f},{0,0,0}}, {{0.75f,0.25f,0.3f},{0,0,0}}};
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:q0 length:sizeof(q0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBuffer> vbs[2] = {vb0, vb1};
        for (uint32_t s = 0; s < 2; ++s) {
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.depthAttachment.texture = csm;
            rp1.depthAttachment.slice = s;
            rp1.depthAttachment.loadAction = MTLLoadActionClear;
            rp1.depthAttachment.clearDepth = 1.0;
            rp1.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso1];
            [e1 setDepthStencilState:dss];
            [e1 setVertexBuffer:vbs[s] offset:0 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [e1 endEncoding];
        }
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:csm atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w142_06_depth2d_array_gather_compare_pcf_3d", 4);
    }

    // ---- Test 7: Depth-only render pass into depthAttachment.level = 1 of mipmapped depth2d ----
    if (w142_match(filter, "w142_07_depth_mip_level1_render_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w142_depth_mip1"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:YES];
        dd.mipmapLevelCount = 3;
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert occ[4] = {{{-0.5f,-0.5f,0.35f},{0,0,0}}, {{0.5f,-0.5f,0.35f},{0,0,0}}, {{-0.5f,0.5f,0.35f},{0,0,0}}, {{0.5f,0.5f,0.35f},{0,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbOcc = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dt;
        rp1.depthAttachment.level = 1;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 0.85;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setDepthStencilState:dss];
        [e1 setVertexBuffer:vbOcc offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:dt atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w142_07_depth_mip_level1_render_3d", 4);
    }

    // ---- Test 8: texture_buffer<uint> read + write + get_width() ----
    if (w142_match(filter, "w142_08_texture_buffer_1d_rw_exact")) {
        NSError *err = nil;
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w142_texbuf_rw"] error:&err];
        uint32_t initData[16];
        for (uint32_t i = 0; i < 16; ++i) initData[i] = (i + 1u) * 11u;
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:initData length:sizeof(initData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDst = [dev newBufferWithLength:sizeof(initData) options:MTLResourceStorageModeShared];
        memset(bDst.contents, 0, sizeof(initData));

        MTLTextureDescriptor *td = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:16
                                                                                resourceOptions:MTLResourceStorageModeShared
                                                                                          usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite];
        id<MTLTexture> tbSrc = [bSrc newTextureWithDescriptor:td offset:0 bytesPerRow:sizeof(initData)];
        id<MTLTexture> tbDst = [bDst newTextureWithDescriptor:td offset:0 bytesPerRow:sizeof(initData)];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setTexture:tbSrc atIndex:0];
        [enc setTexture:tbDst atIndex:1];
        [enc dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w142_08_texture_buffer_1d_rw_exact", bDst, 16);
    }
}
