// Wave 147: MTLTextureType2DMultisampleArray (float/uint/sint/depth + HW resolve + compute resolve)
// + Stencil separate front/back reference values + Blend color constants

static void run_wave147_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 64;

    // 1. w147_01_msaa_array_float_read_3d: 4x MSAA RGBA8Unorm arrayLength=3 -> texture2d_ms_array<float>::read + get_array_size + get_num_samples
    {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor new];
        msd.textureType = MTLTextureType2DMultisampleArray;
        msd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        msd.width = S; msd.height = S; msd.sampleCount = 4; msd.arrayLength = 3;
        msd.storageMode = MTLStorageModePrivate;
        msd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_w147_read_ms_arr_f32"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:nil];

        if (ms && out && p1 && p2) {
            float cols[3][4] = {
                {0.9f, 0.2f, 0.1f, 1.0f},
                {0.1f, 0.85f, 0.25f, 1.0f},
                {0.2f, 0.3f, 0.95f, 1.0f},
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger sl = 0; sl < 3; ++sl) {
                float x0 = -0.75f + 0.25f * (float)sl;
                float x1 = x0 + 0.5f;
                float q[6 * 8] = {
                    x0,-0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    x1,-0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    x1, 0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    x0,-0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    x1, 0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    x0, 0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                };
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = ms;
                rp1.colorAttachments[0].slice = sl;
                rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.05 * (sl + 1), 0.05, 0.1, 1.0);
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:p1];
                [e1 setVertexBytes:q length:sizeof(q) atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e1 endEncoding];
            }
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = out;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:p2];
            [e2 setFragmentTexture:ms atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_01_msaa_array_float_read_3d", 4);
        }
    }

    // 2. w147_02_msaa_array_uint_read_3d: 4x MSAA R32Uint arrayLength=2 -> texture2d_ms_array<uint>::read
    {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor new];
        msd.textureType = MTLTextureType2DMultisampleArray;
        msd.pixelFormat = MTLPixelFormatR32Uint;
        msd.width = S; msd.height = S; msd.sampleCount = 4; msd.arrayLength = 2;
        msd.storageMode = MTLStorageModePrivate;
        msd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_w147_write_u32_param"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_w147_read_ms_arr_u32"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:nil];

        if (ms && out && p1 && p2) {
            uint32_t vals[2] = {90u, 210u};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger sl = 0; sl < 2; ++sl) {
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = ms;
                rp1.colorAttachments[0].slice = sl;
                rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp1.colorAttachments[0].clearColor = MTLClearColorMake(20.0 * (sl + 1), 0, 0, 0);
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:p1];
                [e1 setScissorRect:(MTLScissorRect){sl * 16, 12, 32, 40}];
                [e1 setFragmentBytes:&vals[sl] length:sizeof(uint32_t) atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e1 endEncoding];
            }
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = out;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:p2];
            [e2 setFragmentTexture:ms atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_02_msaa_array_uint_read_3d", 4);
        }
    }

    // 3. w147_03_msaa_array_sint_read_3d: 4x MSAA R32Sint arrayLength=2 -> texture2d_ms_array<int>::read
    {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor new];
        msd.textureType = MTLTextureType2DMultisampleArray;
        msd.pixelFormat = MTLPixelFormatR32Sint;
        msd.width = S; msd.height = S; msd.sampleCount = 4; msd.arrayLength = 2;
        msd.storageMode = MTLStorageModePrivate;
        msd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_w147_write_s32_param"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatR32Sint;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_w147_read_ms_arr_s32"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:nil];

        if (ms && out && p1 && p2) {
            int32_t vals[2] = {-40, 100};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger sl = 0; sl < 2; ++sl) {
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = ms;
                rp1.colorAttachments[0].slice = sl;
                rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp1.colorAttachments[0].clearColor = MTLClearColorMake(sl == 0 ? -80.0 : 20.0, 0, 0, 0);
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:p1];
                [e1 setScissorRect:(MTLScissorRect){8 + sl * 16, 8, 32, 48}];
                [e1 setFragmentBytes:&vals[sl] length:sizeof(int32_t) atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e1 endEncoding];
            }
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = out;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:p2];
            [e2 setFragmentTexture:ms atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_03_msaa_array_sint_read_3d", 4);
        }
    }

    // 4. w147_04_msaa_array_depth_read_3d: 4x MSAA Depth32Float arrayLength=2 -> depth2d_ms_array<float>::read
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor new];
        dd.textureType = MTLTextureType2DMultisampleArray;
        dd.pixelFormat = MTLPixelFormatDepth32Float;
        dd.width = S; dd.height = S; dd.sampleCount = 4; dd.arrayLength = 2;
        dd.storageMode = MTLStorageModePrivate;
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> msDepth = [dev newTextureWithDescriptor:dd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd1.fragmentFunction = nil;
        pd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_w147_read_ms_arr_depth"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:nil];

        if (msDepth && out && p1 && dss && p2) {
            float z0[2] = {0.25f, 0.70f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger sl = 0; sl < 2; ++sl) {
                float z = z0[sl];
                float q[6 * 8] = {
                    -0.75f,-0.75f,z,1, 1,1,1,1,  0.75f,-0.75f,z,1, 1,1,1,1,  0.75f, 0.75f,z,1, 1,1,1,1,
                    -0.75f,-0.75f,z,1, 1,1,1,1,  0.75f, 0.75f,z,1, 1,1,1,1, -0.75f, 0.75f,z,1, 1,1,1,1,
                };
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.depthAttachment.texture = msDepth;
                rp1.depthAttachment.slice = sl;
                rp1.depthAttachment.loadAction = MTLLoadActionClear;
                rp1.depthAttachment.storeAction = MTLStoreActionStore;
                rp1.depthAttachment.clearDepth = 0.95;
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:p1];
                [e1 setDepthStencilState:dss];
                [e1 setVertexBytes:q length:sizeof(q) atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e1 endEncoding];
            }
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = out;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:p2];
            [e2 setFragmentTexture:msDepth atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_04_msaa_array_depth_read_3d", 4);
        }
    }

    // 5. w147_05_msaa_array_hw_resolve_slices_3d: 4x MSAA array -> HW MultisampleResolve into 1x 2D array slices
    {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor new];
        msd.textureType = MTLTextureType2DMultisampleArray;
        msd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        msd.width = S; msd.height = S; msd.sampleCount = 4; msd.arrayLength = 2;
        msd.storageMode = MTLStorageModePrivate;
        msd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];

        MTLTextureDescriptor *rd = [MTLTextureDescriptor new];
        rd.textureType = MTLTextureType2DArray;
        rd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        rd.width = S; rd.height = S; rd.arrayLength = 2;
        rd.storageMode = MTLStorageModePrivate;
        rd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> resolved = [dev newTextureWithDescriptor:rd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_w147_vis_2da"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:nil];

        if (ms && resolved && out && p1 && p2) {
            float cols[2][4] = {{0.95f, 0.4f, 0.1f, 1.0f}, {0.15f, 0.75f, 0.95f, 1.0f}};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger sl = 0; sl < 2; ++sl) {
                float q[6 * 8] = {
                    -0.5f,-0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                     0.5f,-0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                     0.5f, 0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    -0.5f,-0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                     0.5f, 0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    -0.5f, 0.5f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                };
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = ms;
                rp1.colorAttachments[0].slice = sl;
                rp1.colorAttachments[0].resolveTexture = resolved;
                rp1.colorAttachments[0].resolveSlice = sl;
                rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1 + 0.15 * sl, 0.2, 1.0);
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:p1];
                [e1 setVertexBytes:q length:sizeof(q) atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e1 endEncoding];
            }
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = out;
            rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:p2];
            [e2 setFragmentTexture:resolved atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_05_msaa_array_hw_resolve_slices_3d", 4);
        }
    }

    // 6. w147_06_msaa_array_compute_resolve_3d: Compute kernel resolving 4x MSAA array into 2D storage texture
    {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor new];
        msd.textureType = MTLTextureType2DMultisampleArray;
        msd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        msd.width = S; msd.height = S; msd.sampleCount = 4; msd.arrayLength = 2;
        msd.storageMode = MTLStorageModePrivate;
        msd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:nil];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w147_resolve_ms_arr"] error:nil];

        if (ms && out && p1 && cps) {
            float cols[2][4] = {{0.8f, 0.2f, 0.6f, 1.0f}, {0.2f, 0.9f, 0.5f, 1.0f}};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (NSUInteger sl = 0; sl < 2; ++sl) {
                float q[6 * 8] = {
                    -0.6f,-0.6f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                     0.6f,-0.6f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                     0.6f, 0.6f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    -0.6f,-0.6f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                     0.6f, 0.6f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                    -0.6f, 0.6f,0,1, cols[sl][0],cols[sl][1],cols[sl][2],1,
                };
                MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
                rp1.colorAttachments[0].texture = ms;
                rp1.colorAttachments[0].slice = sl;
                rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.15, 0.1, 0.15, 1.0);
                id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
                [e1 setRenderPipelineState:p1];
                [e1 setVertexBytes:q length:sizeof(q) atIndex:0];
                [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [e1 endEncoding];
            }
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setTexture:ms atIndex:0];
            [ce setTexture:out atIndex:1];
            [ce dispatchThreads:MTLSizeMake(S, S, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_06_msaa_array_compute_resolve_3d", 4);
        }
    }

    // 7. w147_07_stencil_front_back_ref_3d: Separate front/back stencil reference values on CCW vs CW triangles
    {
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                       width:S height:S mipmapped:NO];
        dsd.storageMode = MTLStorageModePrivate;
        dsd.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ds = [dev newTextureWithDescriptor:dsd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:d1];

        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dssTest = [dev newDepthStencilStateWithDescriptor:d2];

        if (ds && out && pso && dssWrite && dssTest) {
            // Left quad CCW (front -> writes ref 3), right quad CW (back -> writes ref 7)
            float quads[12 * 8] = {
                // Left CCW
                -0.8f,-0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,  0.0f,-0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,  0.0f, 0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,
                -0.8f,-0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,  0.0f, 0.8f,0.5f,1, 0.25f,0.25f,0.25f,1, -0.8f, 0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,
                // Right CW
                 0.0f,-0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,  0.8f, 0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,  0.8f,-0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,
                 0.0f,-0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,  0.0f, 0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,  0.8f, 0.8f,0.5f,1, 0.25f,0.25f,0.25f,1,
            };
            // Fullscreen CCW red (tests front ref == 3)
            float redCCW[6 * 8] = {
                -1,-1,0.5f,1, 0.9f,0.15f,0.15f,1,  1,-1,0.5f,1, 0.9f,0.15f,0.15f,1,  1, 1,0.5f,1, 0.9f,0.15f,0.15f,1,
                -1,-1,0.5f,1, 0.9f,0.15f,0.15f,1,  1, 1,0.5f,1, 0.9f,0.15f,0.15f,1, -1, 1,0.5f,1, 0.9f,0.15f,0.15f,1,
            };
            // Fullscreen CW green (tests back ref == 7)
            float grnCW[6 * 8] = {
                -1,-1,0.5f,1, 0.15f,0.9f,0.25f,1,  1, 1,0.5f,1, 0.15f,0.9f,0.25f,1,  1,-1,0.5f,1, 0.15f,0.9f,0.25f,1,
                -1,-1,0.5f,1, 0.15f,0.9f,0.25f,1, -1, 1,0.5f,1, 0.15f,0.9f,0.25f,1,  1, 1,0.5f,1, 0.15f,0.9f,0.25f,1,
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.3, 1.0);
            rp.depthAttachment.texture = ds;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.depthAttachment.clearDepth = 1.0;
            rp.stencilAttachment.texture = ds;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionDontCare;
            rp.stencilAttachment.clearStencil = 0;

            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFrontFacingWinding:MTLWindingCounterClockwise];
            [enc setCullMode:MTLCullModeNone];
            [enc setDepthStencilState:dssWrite];
            [enc setStencilFrontReferenceValue:3 backReferenceValue:7];
            [enc setVertexBytes:quads length:sizeof(quads) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];

            [enc setDepthStencilState:dssTest];
            [enc setStencilFrontReferenceValue:3 backReferenceValue:7];
            [enc setVertexBytes:redCCW length:sizeof(redCCW) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVertexBytes:grnCW length:sizeof(grnCW) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_07_stencil_front_back_ref_3d", 4);
        }
    }

    // 8. w147_08_blend_color_constant_3d: setBlendColorRed:green:blue:alpha: with BlendColor & OneMinusBlendColor
    {
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        if (out && pso) {
            float q1[6 * 8] = {
                -0.8f,-0.8f,0,1, 1.0f,0.2f,0.0f,1.0f,  0.4f,-0.8f,0,1, 1.0f,0.2f,0.0f,1.0f,  0.4f, 0.4f,0,1, 1.0f,0.2f,0.0f,1.0f,
                -0.8f,-0.8f,0,1, 1.0f,0.2f,0.0f,1.0f,  0.4f, 0.4f,0,1, 1.0f,0.2f,0.0f,1.0f, -0.8f, 0.4f,0,1, 1.0f,0.2f,0.0f,1.0f,
            };
            float q2[6 * 8] = {
                -0.4f,-0.4f,0,1, 0.0f,0.8f,1.0f,1.0f,  0.8f,-0.4f,0,1, 0.0f,0.8f,1.0f,1.0f,  0.8f, 0.8f,0,1, 0.0f,0.8f,1.0f,1.0f,
                -0.4f,-0.4f,0,1, 0.0f,0.8f,1.0f,1.0f,  0.8f, 0.8f,0,1, 0.0f,0.8f,1.0f,1.0f, -0.4f, 0.8f,0,1, 0.0f,0.8f,1.0f,1.0f,
            };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.2, 0.4, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setBlendColorRed:0.75f green:0.50f blue:0.25f alpha:0.60f];
            [enc setVertexBytes:q1 length:sizeof(q1) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setBlendColorRed:0.25f green:0.60f blue:0.80f alpha:0.90f];
            [enc setVertexBytes:q2 length:sizeof(q2) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w147_08_blend_color_constant_3d", 4);
        }
    }
}
