// Wave 146 (P5 #24): Integer MSAA (texture2d_ms<uint/int> on R32Uint/R32Sint/RGBA8Uint),
// Blit Copy Depth32Float, texture1d & texture1d_array, Depth Bias, Scissor Clip (+8 tests)
// 1. 4x MSAA R32Uint object-ID render target -> texture2d_ms<uint>::read(coord, sample) + get_num_samples() -> u8x4
// 2. 4x MSAA R32Sint signed-ID render target -> texture2d_ms<int>::read(coord, sample) -> u8x4
// 3. 4x MSAA RGBA8Uint render target -> texture2d_ms<uint>::read(coord, sample) -> u8x4
// 4. Depth-only pass -> Blit copyFromTexture:toTexture: (Depth32Float) -> sample copied depth -> u8x4
// 5. texture1d<float>::sample (LUT) + texture1d<float>::read + get_width() -> u8x4
// 6. texture1d_array<float>::sample(s, u, slice) + get_array_size() -> u8x4
// 7. setDepthBias:slopeScale:clamp: eliminating Z-fighting on coplanar 3D triangles -> u8x4
// 8. setScissorRect: clipping a 3D gradient quad to an off-center sub-rect -> bit-exact u8x4

static int w146_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave146_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: 4x MSAA R32Uint -> texture2d_ms<uint>::read + get_num_samples() ----
    if (w146_match(filter, "w146_01_msaa_uint_gbuffer_read_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w146_write_r32u"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w146_read_ms_u32"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msU = [dev newTextureWithDescriptor:md];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert quad[4] = {{{-0.5f,-0.5f,0},{1,0,0}}, {{0.5f,-0.5f,0},{1,0,0}}, {{-0.5f,0.5f,0},{1,0,0}}, {{0.5f,0.5f,0},{1,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbO = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = msU;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(20, 0, 0, 0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setVertexBuffer:vbO offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:msU atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w146_01_msaa_uint_gbuffer_read_3d", 4);
    }

    // ---- Test 2: 4x MSAA R32Sint -> texture2d_ms<int>::read ----
    if (w146_match(filter, "w146_02_msaa_sint_gbuffer_read_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w146_write_r32s"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatR32Sint;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w146_read_ms_s32"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msS = [dev newTextureWithDescriptor:md];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert quad[4] = {{{-0.5f,-0.5f,0},{1,0,0}}, {{0.5f,-0.5f,0},{1,0,0}}, {{-0.5f,0.5f,0},{1,0,0}}, {{0.5f,0.5f,0},{1,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbO = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = msS;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(-40, 0, 0, 0);
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setVertexBuffer:vbO offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:msS atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w146_02_msaa_sint_gbuffer_read_3d", 4);
    }

    // ---- Test 3: 4x MSAA RGBA8Uint -> texture2d_ms<uint>::read ----
    if (w146_match(filter, "w146_03_msaa_rgba8uint_read_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = [lib newFunctionWithName:@"fs_w146_write_rgba8u"];
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.rasterSampleCount = 4;
        rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Uint;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w146_read_ms_rgba8u"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms4 = [dev newTextureWithDescriptor:md];
        id<MTLTexture> outRt = w128_make_rt(dev);

        W128Vert quad[4] = {{{-0.5f,-0.5f,0},{1,0,0}}, {{0.5f,-0.5f,0},{1,0,0}}, {{-0.5f,0.5f,0},{1,0,0}}, {{0.5f,0.5f,0},{1,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbO = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = ms4;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].clearColor = MTLClearColorMake(20, 40, 80, 255);
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setVertexBuffer:vbO offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outRt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:ms4 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(outRt, out_dir, "w146_03_msaa_rgba8uint_read_3d", 4);
    }

    // ---- Test 4: Blit copyFromTexture:toTexture: on Depth32Float ----
    if (w146_match(filter, "w146_04_blit_copy_depth32f_tex_to_tex_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd1.fragmentFunction = nil;
        rpd1.vertexDescriptor = w128_vdesc();
        rpd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:&err];

        MTLRenderPipelineDescriptor *rpd2 = [MTLRenderPipelineDescriptor new];
        rpd2.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd2.fragmentFunction = [lib newFunctionWithName:@"fs_w146_vis_depth"];
        rpd2.vertexDescriptor = w128_vdesc();
        rpd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:rpd2 error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dSrc = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> dDst = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        W128Vert occ[4] = {{{-0.5f,-0.5f,0.25f},{0,0,0}}, {{0.5f,-0.5f,0.25f},{0,0,0}}, {{-0.5f,0.5f,0.25f},{0,0,0}}, {{0.5f,0.5f,0.25f},{0,0,0}}};
        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vbO = [dev newBufferWithBytes:occ length:sizeof(occ) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.depthAttachment.texture = dSrc;
        rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.clearDepth = 0.85;
        rp1.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setDepthStencilState:dss];
        [e1 setVertexBuffer:vbO offset:0 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e1 endEncoding];

        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:dSrc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(32, 32, 1) toTexture:dDst destinationSlice:0 destinationLevel:0
          destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt;
        rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setVertexBuffer:vbQ offset:0 atIndex:0];
        [e2 setFragmentTexture:dDst atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w146_04_blit_copy_depth32f_tex_to_tex_3d", 4);
    }

    // ---- Test 5: texture1d<float>::sample + read + get_width() ----
    if (w146_match(filter, "w146_05_texture1d_sample_and_read_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w146_tex1d"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td];
        uint8_t lut[16 * 4];
        for (int i = 0; i < 16; ++i) {
            lut[i * 4 + 0] = (uint8_t)(i * 16 + 8);
            lut[i * 4 + 1] = (uint8_t)(248 - i * 16);
            lut[i * 4 + 2] = (i & 2) ? 200 : 60;
            lut[i * 4 + 3] = 255;
        }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:lut bytesPerRow:0];

        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:t1 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w146_05_texture1d_sample_and_read_3d", 4);
    }

    // ---- Test 6: texture1d_array<float>::sample + get_array_size() ----
    if (w146_match(filter, "w146_06_texture1d_array_sample_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w146_tex1da"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:td];
        uint8_t row[16 * 4];
        for (uint32_t s = 0; s < 3; ++s) {
            for (int i = 0; i < 16; ++i) {
                row[i * 4 + 0] = (s == 0) ? (uint8_t)(40 + i * 13) : 30;
                row[i * 4 + 1] = (s == 1) ? (uint8_t)(40 + i * 13) : 30;
                row[i * 4 + 2] = (s == 2) ? (uint8_t)(40 + i * 13) : 30;
                row[i * 4 + 3] = 255;
            }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:s withBytes:row bytesPerRow:0 bytesPerImage:0];
        }

        W128Vert fq[4] = {{{-1,-1,0},{0,1,0}}, {{1,-1,0},{1,1,0}}, {{-1,1,0},{0,0,0}}, {{1,1,0},{1,0,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setFragmentTexture:t1a atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w146_06_texture1d_array_sample_3d", 4);
    }

    // ---- Test 7: setDepthBias:slopeScale:clamp: on coplanar 3D quads ----
    if (w146_match(filter, "w146_07_depth_bias_slope_clamp_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> rt = w128_make_rt(dev);

        // Two coplanar quads at z=0.5; second uses negative depthBias so it cleanly wins depth test
        W128Vert q1[4] = {{{-0.75f,-0.75f,0.5f},{0.8f,0.2f,0.2f}}, {{0.75f,-0.75f,0.5f},{0.8f,0.2f,0.2f}}, {{-0.75f,0.75f,0.5f},{0.8f,0.2f,0.2f}}, {{0.75f,0.75f,0.5f},{0.8f,0.2f,0.2f}}};
        W128Vert q2[4] = {{{-0.375f,-0.375f,0.5f},{0.2f,0.9f,0.3f}}, {{0.375f,-0.375f,0.5f},{0.2f,0.9f,0.3f}}, {{-0.375f,0.375f,0.5f},{0.2f,0.9f,0.3f}}, {{0.375f,0.375f,0.5f},{0.2f,0.9f,0.3f}}};
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.2, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:vb1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc setDepthBias:-4.0f slopeScale:-1.0f clamp:0.0f];
        [enc setVertexBuffer:vb2 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w146_07_depth_bias_slope_clamp_3d", 4);
    }

    // ---- Test 8: setScissorRect: clipping a gradient quad ----
    if (w146_match(filter, "w146_08_scissor_rect_clip_3d")) {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert fq[4] = {{{-1,-1,0},{1,0,0}}, {{1,-1,0},{0,1,0}}, {{-1,1,0},{0,0,1}}, {{1,1,0},{1,1,0}}};
        id<MTLBuffer> vb = [dev newBufferWithBytes:fq length:sizeof(fq) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.14, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        MTLScissorRect sc = {12, 16, 36, 28};
        [enc setScissorRect:sc];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w146_08_scissor_rect_clip_3d", 4);
    }
}
