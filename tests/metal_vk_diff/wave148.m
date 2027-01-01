// Wave 148: depth2d_array::gather + ConstOffset, depth2d_array::gather_compare + ConstOffset,
// depthcube::gather, texture2d_array<uint/int/float>::gather + ConstOffset, compute array gather

static void run_wave148_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 64;

    // Shared 2-slice Depth32Float 2D array (16x16) rendered with crisp depth steps
    MTLTextureDescriptor *dad = [MTLTextureDescriptor new];
    dad.textureType = MTLTextureType2DArray;
    dad.pixelFormat = MTLPixelFormatDepth32Float;
    dad.width = 16; dad.height = 16; dad.arrayLength = 2;
    dad.storageMode = MTLStorageModePrivate;
    dad.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> depthArr = [dev newTextureWithDescriptor:dad];
    {
        MTLRenderPipelineDescriptor *dpd = [MTLRenderPipelineDescriptor new];
        dpd.vertexFunction = [lib newFunctionWithName:@"vs_tri_list"];
        dpd.fragmentFunction = nil;
        dpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> dpso = [dev newRenderPipelineStateWithDescriptor:dpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        if (depthArr && dpso && dss) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            float zs[2] = {0.25f, 0.70f};
            for (NSUInteger sl = 0; sl < 2; ++sl) {
                float z = zs[sl];
                float q[6 * 8] = {
                    -0.5f,-0.5f,z,1, 1,1,1,1,  0.5f,-0.5f,z,1, 1,1,1,1,  0.5f, 0.5f,z,1, 1,1,1,1,
                    -0.5f,-0.5f,z,1, 1,1,1,1,  0.5f, 0.5f,z,1, 1,1,1,1, -0.5f, 0.5f,z,1, 1,1,1,1,
                };
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.depthAttachment.texture = depthArr;
                rp.depthAttachment.slice = sl;
                rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = (sl == 0) ? 0.85 : 0.35;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:dpso];
                [enc setDepthStencilState:dss];
                [enc setVertexBytes:q length:sizeof(q) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
                [enc endEncoding];
            }
            [cb commit]; [cb waitUntilCompleted];
        }
    }

    // 1. w148_01_depth2d_array_gather_offset_3d
    {
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w148_depth2da_gather_off", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (depthArr && out && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:depthArr atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_01_depth2d_array_gather_offset_3d", 4);
        }
    }

    // 2. w148_02_depth2d_array_gather_compare_offset_3d
    {
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w148_depth2da_gcmp_off", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (depthArr && out && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:depthArr atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_02_depth2d_array_gather_compare_offset_3d", 4);
        }
    }

    // 3. w148_03_depthcube_gather_3d
    {
        MTLTextureDescriptor *dcd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        dcd.storageMode = MTLStorageModePrivate;
        dcd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> depthCube = [dev newTextureWithDescriptor:dcd];
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w148_depthcube_gather", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (depthCube && out && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            double faceD[6] = {0.15, 0.30, 0.45, 0.60, 0.75, 0.90};
            for (NSUInteger f = 0; f < 6; ++f) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.depthAttachment.texture = depthCube;
                rp.depthAttachment.slice = f;
                rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = faceD[f];
                [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
            }
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = out; rp2.colorAttachments[0].loadAction = MTLLoadActionClear; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp2];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:depthCube atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_03_depthcube_gather_3d", 4);
        }
    }

    // 4. w148_04_tex2d_array_uint_gather_offset_3d
    {
        MTLTextureDescriptor *ud = [MTLTextureDescriptor new];
        ud.textureType = MTLTextureType2DArray;
        ud.pixelFormat = MTLPixelFormatRGBA8Uint;
        ud.width = 16; ud.height = 16; ud.arrayLength = 2;
        ud.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> uarr = [dev newTextureWithDescriptor:ud];
        uint8_t s0[16 * 16 * 4], s1[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                s0[i+0] = (uint8_t)(x * 16); s0[i+1] = (uint8_t)(y * 16); s0[i+2] = 60;  s0[i+3] = 255;
                s1[i+0] = (uint8_t)(240 - x * 15); s1[i+1] = (uint8_t)(240 - y * 15); s1[i+2] = 180; s1[i+3] = 255;
            }
        }
        [uarr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:0 withBytes:s0 bytesPerRow:16 * 4 bytesPerImage:0];
        [uarr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:1 withBytes:s1 bytesPerRow:16 * 4 bytesPerImage:0];

        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w148_2da_uint_gather", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (uarr && out && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:uarr atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_04_tex2d_array_uint_gather_offset_3d", 4);
        }
    }

    // 5. w148_05_tex2d_array_sint_gather_offset_3d
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor new];
        sd.textureType = MTLTextureType2DArray;
        sd.pixelFormat = MTLPixelFormatRG16Sint;
        sd.width = 16; sd.height = 16; sd.arrayLength = 2;
        sd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> sarr = [dev newTextureWithDescriptor:sd];
        int16_t s0[16 * 16 * 2], s1[16 * 16 * 2];
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 2;
                s0[i+0] = (int16_t)(x * 16 - 120); s0[i+1] = (int16_t)(y * 16 - 120);
                s1[i+0] = (int16_t)(120 - x * 16); s1[i+1] = (int16_t)(120 - y * 16);
            }
        }
        [sarr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:0 withBytes:s0 bytesPerRow:16 * 4 bytesPerImage:0];
        [sarr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:1 withBytes:s1 bytesPerRow:16 * 4 bytesPerImage:0];

        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w148_2da_sint_gather", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (sarr && out && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:sarr atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_05_tex2d_array_sint_gather_offset_3d", 4);
        }
    }

    // 6. w148_06_tex2d_array_float_gather_offset_3d
    {
        MTLTextureDescriptor *fd = [MTLTextureDescriptor new];
        fd.textureType = MTLTextureType2DArray;
        fd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        fd.width = 16; fd.height = 16; fd.arrayLength = 2;
        fd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> farr = [dev newTextureWithDescriptor:fd];
        uint8_t s0[16 * 16 * 4], s1[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                s0[i+0] = (uint8_t)(x * 16); s0[i+1] = (uint8_t)(y * 16); s0[i+2] = (uint8_t)((x + y) * 8); s0[i+3] = 255;
                s1[i+0] = (uint8_t)(240 - y * 15); s1[i+1] = (uint8_t)(x * 15); s1[i+2] = (uint8_t)(240 - x * 12); s1[i+3] = 255;
            }
        }
        [farr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:0 withBytes:s0 bytesPerRow:16 * 4 bytesPerImage:0];
        [farr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:1 withBytes:s1 bytesPerRow:16 * 4 bytesPerImage:0];

        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w148_2da_float_gather", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (farr && out && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:farr atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_06_tex2d_array_float_gather_offset_3d", 4);
        }
    }

    // 7. w148_07_depth2d_array_sample_compare_offset_3d
    {
        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w148_depth2da_scmp_off", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (depthArr && out && pso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = out; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:depthArr atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_07_depth2d_array_sample_compare_offset_3d", 4);
        }
    }

    // 8. w148_08_tex2d_array_gather_compute_3d
    {
        MTLTextureDescriptor *ud = [MTLTextureDescriptor new];
        ud.textureType = MTLTextureType2DArray;
        ud.pixelFormat = MTLPixelFormatRGBA8Uint;
        ud.width = 16; ud.height = 16; ud.arrayLength = 2;
        ud.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> uarr = [dev newTextureWithDescriptor:ud];
        uint8_t s0[16 * 16 * 4], s1[16 * 16 * 4];
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                s0[i+0] = (uint8_t)(x * 16); s0[i+1] = (uint8_t)(y * 16); s0[i+2] = 100; s0[i+3] = 255;
                s1[i+0] = (uint8_t)(240 - x * 15); s1[i+1] = (uint8_t)(y * 15); s1[i+2] = 200; s1[i+3] = 255;
            }
        }
        [uarr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:0 withBytes:s0 bytesPerRow:16 * 4 bytesPerImage:0];
        [uarr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:1 withBytes:s1 bytesPerRow:16 * 4 bytesPerImage:0];

        id<MTLTexture> out = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, 1, 1);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w148_2da_gather"] error:nil];
        if (depthArr && uarr && out && cps) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setTexture:uarr atIndex:0];
            [ce setTexture:depthArr atIndex:1];
            [ce setTexture:out atIndex:2];
            [ce dispatchThreads:MTLSizeMake(S, S, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(out, out_dir, "w148_08_tex2d_array_gather_compute_3d", 4);
        }
    }
}
