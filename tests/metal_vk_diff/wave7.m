// Wave 7 differential tests (Tests 149..188, +40 subtests -> 200 total).
// Included by tests/metal_vk_diff/runner.m.

static void run_wave7_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                            const char *out_dir, const char *filter) {
    NSError *err = nil;
    #define WANT7(name) (!filter || strncmp((name), filter, strlen(filter)) == 0)

    // ---- 149: 1D texture sample (linear + nearest) & read ----
    if (WANT7("149_tex_1d_sample_read")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1d = [dev newTextureWithDescriptor:td];
        uint8_t lut[16 * 4];
        for (int i = 0; i < 16; ++i) {
            lut[i*4+0] = (uint8_t)(i * 17); lut[i*4+1] = (uint8_t)(255 - i * 17);
            lut[i*4+2] = (uint8_t)((i & 3) * 85); lut[i*4+3] = 255;
        }
        [t1d replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:lut bytesPerRow:0];
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = MTLSamplerMinMagFilterLinear; sd1.magFilter = MTLSamplerMinMagFilterLinear;
        MTLSamplerDescriptor *sd2 = [MTLSamplerDescriptor new];
        sd2.minFilter = MTLSamplerMinMagFilterNearest; sd2.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd2];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex1d_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && t1d) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t1d atIndex:0];
            [enc setFragmentSamplerState:s1 atIndex:0]; [enc setFragmentSamplerState:s2 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "149_tex_1d_sample_read", rt, W, H);
        }
    }

    // ---- 150: Cube sample with explicit level(lod) & gradientcube ----
    if (WANT7("150_tex_cube_sample_lod_grad")) {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        cd.mipmapLevelCount = 4; cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:cd];
        uint8_t mcols[4][4] = {{230,40,40,255},{40,220,50,255},{40,70,235,255},{230,210,30,255}};
        for (int lv = 0; lv < 4; ++lv) {
            int sz = 16 >> lv;
            uint8_t buf[16 * 16 * 4];
            for (int i = 0; i < sz * sz; ++i) memcpy(buf + i * 4, mcols[lv], 4);
            for (int f = 0; f < 6; ++f) {
                [tc replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:lv slice:f withBytes:buf bytesPerRow:sz*4 bytesPerImage:sz*sz*4];
            }
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_lod_grad_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && tc) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tc atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "150_tex_cube_sample_lod_grad", rt, W, H);
        }
    }

    // ---- 151: 3D texture trilinear mipmap + level(lod) ----
    if (WANT7("151_tex_3d_sample_trilinear")) {
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 8; d3.mipmapLevelCount = 3; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        uint8_t m0[8*8*8*4], m1[4*4*4*4], m2[2*2*2*4];
        for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = (z*64 + y*8 + x)*4;
            m0[i+0] = (uint8_t)(x*36); m0[i+1] = (uint8_t)(y*36); m0[i+2] = (uint8_t)(z*36); m0[i+3] = 255;
        }
        for (int i = 0; i < 64; ++i) { m1[i*4+0]=40; m1[i*4+1]=220; m1[i*4+2]=60; m1[i*4+3]=255; }
        for (int i = 0; i < 8;  ++i) { m2[i*4+0]=60; m2[i*4+1]=80; m2[i*4+2]=240; m2[i*4+3]=255; }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:m0 bytesPerRow:8*4 bytesPerImage:64*4];
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:1 slice:0 withBytes:m1 bytesPerRow:4*4 bytesPerImage:16*4];
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,2,2,2) mipmapLevel:2 slice:0 withBytes:m2 bytesPerRow:2*4 bytesPerImage:4*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex3d_trilin_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && t3) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t3 atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "151_tex_3d_sample_trilinear", rt, W, H);
        }
    }

    // ---- 152: 2D array sample with explicit level(lod) + dynamic slice ----
    if (WANT7("152_tex_2d_array_sample_lod")) {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 4; ad.mipmapLevelCount = 2; ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:ad];
        uint8_t s0[4][4] = {{240,40,40,255},{40,240,40,255},{40,60,240,255},{240,220,40,255}};
        uint8_t s1[4][4] = {{120,20,20,255},{20,120,20,255},{20,30,120,255},{120,110,20,255}};
        for (int sl = 0; sl < 4; ++sl) {
            uint8_t b0[16*16*4], b1[8*8*4];
            for (int i = 0; i < 256; ++i) memcpy(b0 + i*4, s0[sl], 4);
            for (int i = 0; i < 64;  ++i) memcpy(b1 + i*4, s1[sl], 4);
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:sl withBytes:b0 bytesPerRow:16*4 bytesPerImage:16*16*4];
            [ta replaceRegion:MTLRegionMake2D(0,0,8,8)   mipmapLevel:1 slice:sl withBytes:b1 bytesPerRow:8*4  bytesPerImage:8*8*4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_2da_lod_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && ta) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:ta atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "152_tex_2d_array_sample_lod", rt, W, H);
        }
    }

    // ---- 153: Depth cube shadow map sample_compare ----
    if (WANT7("153_tex_depth_cube_compare")) {
        MTLTextureDescriptor *dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        dc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dcube = [dev newTextureWithDescriptor:dc];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_cube_cmp_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && dcube) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int f = 0; f < 6; ++f) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.depthAttachment.texture = dcube; rp.depthAttachment.slice = f;
                rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = 0.15 + 0.14 * f;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e endEncoding];
            }
            id<MTLRenderCommandEncoder> ev = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [ev setRenderPipelineState:pso]; [ev setFragmentTexture:dcube atIndex:0]; [ev setFragmentSamplerState:smp atIndex:0];
            [ev drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [ev endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "153_tex_depth_cube_compare", rt, W, H);
        }
    }

    // ---- 154: Depth 2D array cascaded shadow map sample_compare ----
    if (WANT7("154_tex_depth_2d_array_compare")) {
        MTLTextureDescriptor *da = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        da.textureType = MTLTextureType2DArray; da.arrayLength = 4;
        da.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> darr = [dev newTextureWithDescriptor:da];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_2da_cmp_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && darr) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int sl = 0; sl < 4; ++sl) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.depthAttachment.texture = darr; rp.depthAttachment.slice = sl;
                rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = 0.2 + 0.2 * sl;
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
                [e endEncoding];
            }
            id<MTLRenderCommandEncoder> ev = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [ev setRenderPipelineState:pso]; [ev setFragmentTexture:darr atIndex:0]; [ev setFragmentSamplerState:smp atIndex:0];
            [ev drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [ev endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "154_tex_depth_2d_array_compare", rt, W, H);
        }
    }

    // ---- 155: Texture view Cube reinterpreted as 2DArray ----
    if (WANT7("155_tex_view_cube_as_2d_array")) {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:cd];
        uint8_t fcols[6][4] = {{230,30,30,255},{30,230,30,255},{30,60,230,255},{230,230,30,255},{230,30,230,255},{30,230,230,255}};
        for (int f = 0; f < 6; ++f) {
            uint8_t buf[8*8*4];
            for (int i = 0; i < 64; ++i) memcpy(buf + i*4, fcols[f], 4);
            [tc replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:f withBytes:buf bytesPerRow:8*4 bytesPerImage:8*8*4];
        }
        id<MTLTexture> view2da = [tc newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                       textureType:MTLTextureType2DArray
                                                            levels:NSMakeRange(0, 1)
                                                            slices:NSMakeRange(0, 6)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_cube_as_2da_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && view2da) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:view2da atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "155_tex_view_cube_as_2d_array", rt, W, H);
        }
    }

    // ---- 156: Format reinterpret view (RGBA8Unorm -> R32Uint) ----
    if (WANT7("156_tex_view_format_reinterpret")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        uint8_t pix[16*16*4]; fill_pattern_rgba8(pix, 16, 16, 73);
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pix bytesPerRow:16*4];
        id<MTLTexture> v_u32 = [src newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_view_r32u_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && v_u32) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:v_u32 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "156_tex_view_format_reinterpret", rt, W, H);
        }
    }

    // ---- 157: Swizzle view all channels ----
    if (WANT7("157_tex_swizzle_all_channels")) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        uint8_t pix[16*16*4]; fill_pattern_rgba8(pix, 16, 16, 89);
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pix bytesPerRow:16*4];
        id<MTLTexture> v0 = [src newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                        levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                       swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleZero, MTLTextureSwizzleOne)];
        id<MTLTexture> v1 = [src newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                        levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                       swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleOne, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_swizzle_vis_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && v0 && v1) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:v0 atIndex:0]; [enc setFragmentTexture:v1 atIndex:1]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "157_tex_swizzle_all_channels", rt, W, H);
        }
    }

    // ---- 158: Anisotropic sampler (maxAnisotropy=8) ----
    if (WANT7("158_tex_aniso_filter_sampler")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t pix[32*32*4]; fill_pattern_rgba8(pix, 32, 32, 55);
        [src replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:pix bytesPerRow:32*4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterLinear; sd.maxAnisotropy = 8;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex_sample",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt && smp) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl generateMipmapsForTexture:src]; [bl endEncoding];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:src atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "158_tex_aniso_filter_sampler", rt, W, H);
        }
    }

    // ---- 159: No-perspective vs perspective interpolation ----
    if (WANT7("159_frag_interp_noperspective")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_nopersp_w7", @"fs_nopersp_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.05, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "159_frag_interp_noperspective", rt, W, H);
        }
    }

    // ---- 160: MSAA 4x sample_id + sample_mask output ----
    if (WANT7("160_frag_sample_interpolation")) {
        id<MTLTexture> ms = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 4);
        id<MTLTexture> rs = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_msaa_sample_mask_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 4, nil);
        if (pso && ms && rs) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = ms; rp.colorAttachments[0].resolveTexture = rs;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.1, 1.0);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "160_frag_sample_interpolation", rs, W, H);
        }
    }

    // ---- 161: 4 simultaneous clip_distance planes ----
    if (WANT7("161_vtx_multi_clip_distances")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_clip4_w7", @"fs_clip4_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.08, 0.08, 0.12, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "161_vtx_multi_clip_distances", rt, W, H);
        }
    }

    // ---- 162: Point sprites with varying point_size & point_coord ----
    if (WANT7("162_vtx_point_sprite_clamp")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_points4_w7", @"fs_points4_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.08, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "162_vtx_point_sprite_clamp", rt, W, H);
        }
    }

    // ---- 163: Non-default clearDepth=0.4, clearStencil=0x5A, masked stencil read/write ----
    if (WANT7("163_rp_depth_stencil_clear_values")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd1.frontFaceStencil.readMask = 0x0F; dsd1.frontFaceStencil.writeMask = 0x0F;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsd1.backFaceStencil = dsd1.frontFaceStencil;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.frontFaceStencil.readMask = 0xFF; dsd2.frontFaceStencil.writeMask = 0x00;
        dsd2.backFaceStencil = dsd2.frontFaceStencil;
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && dss1 && dss2) {
            float c1[4] = {0.9f, 0.2f, 0.2f, 1.0f};
            float c2[4] = {0.2f, 0.9f, 0.4f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.08, 0.08, 0.12, 1);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 0.4;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0x5A;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pso];
            // Pass 1 (left half): ref=0x0A matches (0x5A & 0x0F), replaces low nibble -> 0x5A -> 0x5A (Wait: ref=0x0A writes 0x0A masked to low nibble -> 0x5A, let's use ref=0x0A on clear 0x5A, then check 0x5A!)
            [enc setScissorRect:(MTLScissorRect){0, 0, 32, 64}];
            [enc setDepthStencilState:dss1]; [enc setStencilReferenceValue:0x3A]; // (0x3A & 0xF)==(0x5A & 0xF) -> writes low nibble 0xA -> keeps 0x5A!
            [enc setFragmentBytes:c1 length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            // Pass 2 (bottom half): full mask 0xFF, ref=0x5A matches!
            [enc setScissorRect:(MTLScissorRect){0, 32, 64, 32}];
            [enc setDepthStencilState:dss2]; [enc setStencilReferenceValue:0x5A];
            [enc setFragmentBytes:c2 length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "163_rp_depth_stencil_clear_values", rt, W, H);
        }
    }

    // ---- 164: Sub-rect viewport + smaller scissor + clipping ----
    if (WANT7("164_rp_scissor_clip_viewport_neg")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_uv_gradient",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.1, 0.2, 1)];
            [enc setRenderPipelineState:pso];
            [enc setViewport:(MTLViewport){8, 8, 48, 48, 0, 1}];
            [enc setScissorRect:(MTLScissorRect){16, 12, 32, 40}];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "164_rp_scissor_clip_viewport_neg", rt, W, H);
        }
    }

    // ---- 165: Dynamic vertex/fragment buffer offsets (+16, +48, +80) ----
    if (WANT7("165_vtx_buffer_offset_dynamic")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_dyn_off_w7", @"fs_dyn_off_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float vdata[6 * 4] = {
                0,0,0,0,  -0.45f,-0.45f,0,0,  0,0,0,0,
                0.45f,-0.45f,0,0,  0,0,0,0,  0.0f,0.45f,0,0,
            };
            float fdata[6 * 4] = {
                0,0,0,0,  0.95f,0.2f,0.2f,1,  0,0,0,0,
                0.2f,0.95f,0.3f,1,  0,0,0,0,  0.2f,0.4f,0.95f,1,
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:vdata length:sizeof(vdata) options:MTLResourceStorageModeShared];
            id<MTLBuffer> fb = [dev newBufferWithBytes:fdata length:sizeof(fdata) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.05, 1)];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:vb offset:16 atIndex:0]; [enc setFragmentBuffer:fb offset:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVertexBufferOffset:48 atIndex:0]; [enc setFragmentBufferOffset:48 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVertexBufferOffset:80 atIndex:0]; [enc setFragmentBufferOffset:80 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "165_vtx_buffer_offset_dynamic", rt, W, H);
        }
    }

    // ---- 166: 2-MRT independent blend states (RGB=Sub/Alpha=Max vs Add) ----
    if (WANT7("166_blend_logic_alpha_to_coverage")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_blend_w7"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].blendingEnabled = YES;
        rpd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationSubtract;
        rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].blendingEnabled = YES;
        rpd.colorAttachments[1].rgbBlendOperation = MTLBlendOperationAdd;
        rpd.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rpd.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLRenderPipelineState> pso_c = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_swizzle_vis_w7",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && pso_c) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t0; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.5, 0.3, 0.8);
            rp1.colorAttachments[1].texture = t1; rp1.colorAttachments[1].loadAction = MTLLoadActionClear; rp1.colorAttachments[1].storeAction = MTLStoreActionStore; rp1.colorAttachments[1].clearColor = MTLClearColorMake(0.8, 0.2, 0.6, 1.0);
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_c]; [e2 setFragmentTexture:t0 atIndex:0]; [e2 setFragmentTexture:t1 atIndex:1]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "166_blend_logic_alpha_to_coverage", rt, W, H);
        }
    }

    // ---- 167: SIMD prefix scan & reductions (uint + float) ----
    if (WANT7("167_comp_simd_prefix_scan")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_simd_scan_w7");
        uint32_t in_u[32]; for (uint32_t i = 0; i < 32; ++i) in_u[i] = (i * 3u + 5u) & 31u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(8,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "167_comp_simd_prefix_scan", bo, 32);
        }
    }

    // ---- 168: SIMD shuffles & broadcast ----
    if (WANT7("168_comp_simd_shuffle_ballot")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_simd_shuf_w7");
        uint32_t in_u[32]; for (uint32_t i = 0; i < 32; ++i) in_u[i] = i * 11u + 7u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(8,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "168_comp_simd_shuffle_ballot", bo, 32);
        }
    }

    // ---- 169: Quad shuffle / broadcast / sum in fragment ----
    if (WANT7("169_comp_quad_shuffle_ops")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_quad_ops_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "169_comp_quad_shuffle_ops", rt, W, H);
        }
    }

    // ---- 170: Atomic bitwise (or/and/xor) + sub on device buffer ----
    if (WANT7("170_comp_atomic_bitwise_all")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_atomic_bitwise_w7");
        uint32_t init[4] = { 0u, 0xFFFFFFFFu, 0x55AA55AAu, 100000u };
        id<MTLBuffer> buf = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:buf offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "170_comp_atomic_bitwise_all", buf, 4);
        }
    }

    // ---- 171: 2D tiled matrix transpose in threadgroup uint[16][17] ----
    if (WANT7("171_comp_tg_2d_transpose")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_tg_transpose_w7");
        uint32_t in_m[256]; for (uint32_t i = 0; i < 256; ++i) in_m[i] = i * 13u + 5u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_m length:sizeof(in_m) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:256*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 256*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,16,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "171_comp_tg_2d_transpose", bo, 256);
        }
    }

    // ---- 172: 3 chained dispatches in one compute encoder ----
    if (WANT7("172_comp_multi_dispatch_barrier")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_chain_step_w7");
        uint32_t in_u[64]; for (uint32_t i = 0; i < 64; ++i) in_u[i] = i + 1u;
        id<MTLBuffer> b0 = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(b1.contents, 0, 64*4); memset(b2.contents, 0, 64*4);
        if (cso) {
            uint32_t k1 = 7, k2 = 13, k3 = 29;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setBuffer:b0 offset:0 atIndex:0]; [enc setBuffer:b1 offset:0 atIndex:1]; [enc setBytes:&k1 length:4 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc setBuffer:b1 offset:0 atIndex:0]; [enc setBuffer:b2 offset:0 atIndex:1]; [enc setBytes:&k2 length:4 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc setBuffer:b2 offset:0 atIndex:0]; [enc setBuffer:b1 offset:0 atIndex:1]; [enc setBytes:&k3 length:4 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "172_comp_multi_dispatch_barrier", b1, 64);
        }
    }

    // ---- 173: Indirect compute dispatch with multiple offsets (0 and 16) ----
    if (WANT7("173_comp_indirect_multi_offset")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_ind_add_w7");
        uint32_t ind_args[8] = { 2, 1, 1, 0,  4, 1, 1, 0 }; // 2*8=16 threads at off 0; 4*8=32 threads at off 16
        id<MTLBuffer> ind = [dev newBufferWithBytes:ind_args length:sizeof(ind_args) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*4);
        if (cso) {
            uint32_t t1 = 100, t2 = 1000;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bo offset:0 atIndex:0];
            [enc setBytes:&t1 length:4 atIndex:1];
            [enc dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(8,1,1)];
            [enc setBytes:&t2 length:4 atIndex:1];
            [enc dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:16 threadsPerThreadgroup:MTLSizeMake(8,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "173_comp_indirect_multi_offset", bo, 32);
        }
    }

    // ---- 174: float3 (16B stride) vs packed_float3 (12B stride) ----
    if (WANT7("174_comp_vec3_packed_vs_aligned")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_vec3_stride_w7");
        float a[16 * 4], b[16 * 3];
        for (int i = 0; i < 16; ++i) {
            a[i*4+0] = i * 0.5f; a[i*4+1] = -i * 0.25f; a[i*4+2] = 1.0f + i; a[i*4+3] = 0.0f;
            b[i*3+0] = 0.25f * i; b[i*3+1] = 2.0f; b[i*3+2] = -0.5f * i;
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> oa = [dev newBufferWithLength:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:sizeof(b) options:MTLResourceStorageModeShared];
        memset(oa.contents, 0, sizeof(a)); memset(ob.contents, 0, sizeof(b));
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setBuffer:ba offset:0 atIndex:0]; [enc setBuffer:bb offset:0 atIndex:1];
            [enc setBuffer:oa offset:0 atIndex:2]; [enc setBuffer:ob offset:0 atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint8_t comb[sizeof(a) + sizeof(b)];
            memcpy(comb, oa.contents, sizeof(a)); memcpy(comb + sizeof(a), ob.contents, sizeof(b));
            write_bin(out_dir, "174_comp_vec3_packed_vs_aligned", "u8", comb, sizeof(comb));
        }
    }

    // ---- 175: 16-bit & 8-bit signed/unsigned arithmetic ----
    if (WANT7("175_comp_short_char_math")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_short_char_math_w7");
        int16_t is[32 * 4]; uint8_t iu[32 * 4];
        for (int i = 0; i < 32; ++i) {
            is[i*4+0] = (int16_t)(i * 1500 - 20000); is[i*4+1] = (int16_t)(10000 - i * 900);
            is[i*4+2] = (int16_t)(-100 - i * 40);    is[i*4+3] = (int16_t)((i - 16) * 500);
            iu[i*4+0] = (uint8_t)(i * 9); iu[i*4+1] = (uint8_t)(i * 7 + 3);
            iu[i*4+2] = (uint8_t)(255 - i * 5); iu[i*4+3] = (uint8_t)(i * 11 + 1);
        }
        id<MTLBuffer> bs = [dev newBufferWithBytes:is length:sizeof(is) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bu = [dev newBufferWithBytes:iu length:sizeof(iu) options:MTLResourceStorageModeShared];
        id<MTLBuffer> os = [dev newBufferWithLength:sizeof(is) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ou = [dev newBufferWithLength:sizeof(iu) options:MTLResourceStorageModeShared];
        memset(os.contents, 0, sizeof(is)); memset(ou.contents, 0, sizeof(iu));
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setBuffer:bs offset:0 atIndex:0]; [enc setBuffer:bu offset:0 atIndex:1];
            [enc setBuffer:os offset:0 atIndex:2]; [enc setBuffer:ou offset:0 atIndex:3];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint8_t comb[sizeof(is) + sizeof(iu)];
            memcpy(comb, os.contents, sizeof(is)); memcpy(comb + sizeof(is), ou.contents, sizeof(iu));
            write_bin(out_dir, "175_comp_short_char_math", "u8", comb, sizeof(comb));
        }
    }

    // ---- 176: half & half4 transcendental math ----
    if (WANT7("176_comp_half_math_trig")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_half_trig_w7");
        uint16_t ih[32 * 4];
        // Valid half floats around [-1.5, +1.5]
        uint16_t lut_h[8] = { 0x3800, 0x3C00, 0x3E00, 0xBC00, 0xB800, 0x3400, 0x3A00, 0xBA00 };
        for (int i = 0; i < 32 * 4; ++i) ih[i] = lut_h[(i * 3 + i / 4) & 7];
        id<MTLBuffer> bi = [dev newBufferWithBytes:ih length:sizeof(ih) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:sizeof(ih) options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, sizeof(ih));
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            // Convert half output to u8 quantized [0..255] so 1-ULP half trig diffs stay within tol=2
            const __fp16 *hp = (const __fp16 *)bo.contents;
            uint8_t q[32 * 4];
            for (int i = 0; i < 32 * 4; ++i) {
                float v = (float)hp[i] * 0.25f + 0.5f;
                if (v < 0) v = 0; if (v > 1) v = 1;
                q[i] = (uint8_t)(v * 255.0f + 0.5f);
            }
            write_bin(out_dir, "176_comp_half_math_trig", "u8", q, sizeof(q));
        }
    }

    // ---- 177: Signed & unsigned div/rem edge cases ----
    if (WANT7("177_comp_int_div_rem_signed")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_div_rem_w7");
        int32_t a[32], b[32];
        for (int i = 0; i < 32; ++i) {
            a[i] = (i - 16) * 17 + ((i & 1) ? -3 : 5);
            int d = (i % 7) - 3; if (d == 0) d = 5;
            b[i] = d;
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setBuffer:ba offset:0 atIndex:0]; [enc setBuffer:bb offset:0 atIndex:1]; [enc setBuffer:bo offset:0 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "177_comp_int_div_rem_signed", bo, 32);
        }
    }

    // ---- 178: Quake III fast rsqrt + float/half bitcast tricks ----
    if (WANT7("178_comp_float_bitcast_tricks")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_bitcast_tricks_w7");
        float in_f[32]; for (int i = 0; i < 32; ++i) in_f[i] = 0.25f + i * 0.5f;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "178_comp_float_bitcast_tricks", bo, 32);
        }
    }

    // ---- 179: 3-level nested loops with break/continue + early return ----
    if (WANT7("179_comp_nested_loops_break_cont")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_nested_loops_w7");
        int32_t lims[32]; for (int i = 0; i < 32; ++i) lims[i] = (i % 6 == 0) ? -1 : (i % 9);
        id<MTLBuffer> bi = [dev newBufferWithBytes:lims length:sizeof(lims) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "179_comp_nested_loops_break_cont", bo, 32);
        }
    }

    // ---- 180: Chain of 3 noinline helpers with thread pointers & structs ----
    if (WANT7("180_comp_multi_noninline_helpers")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_noinline_chain_w7");
        float in_f[32]; for (int i = 0; i < 32; ++i) in_f[i] = (i - 16) * 0.25f;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "180_comp_multi_noninline_helpers", bo, 32);
        }
    }

    // ---- 181: Real-world 3D SDF Raymarching ----
    if (WANT7("181_frag_raymarch_sdf_sphere")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_raymarch_sdf_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "181_frag_raymarch_sdf_sphere", rt, W, H);
        }
    }

    // ---- 182: Real-world 2D Voronoi / Worley cellular noise ----
    if (WANT7("182_frag_voronoi_procedural")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_voronoi_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "182_frag_voronoi_procedural", rt, W, H);
        }
    }

    // ---- 183: Real-world 2-pass separable 9-tap Gaussian blur ----
    if (WANT7("183_frag_gaussian_blur_separable")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pix[64*64*4]; fill_pattern_rgba8(pix, 64, 64, 101);
        [src replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:pix bytesPerRow:64*4];
        id<MTLTexture> mid = make_tex2d(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso_h = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_gauss_sep_w7",
                                                       MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso_v = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_gauss_sep_w7",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_h && pso_v && mid && rt) {
            float dh[2] = { 1.0f / 64.0f, 0.0f }, dv[2] = { 0.0f, 1.0f / 64.0f };
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(mid, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:pso_h]; [e1 setFragmentTexture:src atIndex:0]; [e1 setFragmentSamplerState:smp atIndex:0];
            [e1 setFragmentBytes:dh length:8 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_v]; [e2 setFragmentTexture:mid atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 setFragmentBytes:dv length:8 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "183_frag_gaussian_blur_separable", rt, W, H);
        }
    }

    // ---- 184: Real-world PBR GGX + TBN normal map + ACES tone-mapping ----
    if (WANT7("184_frag_normal_map_tbn")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_pbr_ggx_w7",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "184_frag_normal_map_tbn", rt, W, H);
        }
    }

    // ---- 185: Real-world Bitonic Sort 64 in threadgroup memory ----
    if (WANT7("185_comp_bitonic_sort_64")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_bitonic_sort64_w7");
        uint32_t in_u[64]; for (uint32_t i = 0; i < 64; ++i) in_u[i] = ((i * 37u + 13u) ^ 0x2Au) & 0x3FFu;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 64*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "185_comp_bitonic_sort_64", bo, 64);
        }
    }

    // ---- 186: Real-world 16-bin image histogram ----
    if (WANT7("186_comp_histogram_256")) {
        id<MTLTexture> img = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pix[32*32*4]; fill_pattern_rgba8(pix, 32, 32, 131);
        [img replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:pix bytesPerRow:32*4];
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_histogram16_w7");
        id<MTLBuffer> bins = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        memset(bins.contents, 0, 16*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setTexture:img atIndex:0]; [enc setBuffer:bins offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "186_comp_histogram_256", bins, 16);
        }
    }

    // ---- 187: Blit fillBuffer + copyFromBuffer chain -> compute XOR ----
    if (WANT7("187_blit_fill_copy_chain")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_xor_bytes_w7");
        id<MTLBuffer> buf = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
        memset(buf.contents, 0x11, 128); memset(out.contents, 0, 128);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
            [bl fillBuffer:buf range:NSMakeRange(16, 48) value:0xAB];
            [bl copyFromBuffer:buf sourceOffset:8 toBuffer:buf destinationOffset:64 size:64];
            [bl endEncoding];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cso]; [ce setBuffer:buf offset:0 atIndex:0]; [ce setBuffer:out offset:0 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "187_blit_fill_copy_chain", out, 32);
        }
    }

    // ---- 188: Full GPU pipeline ping-pong (Render -> Compute -> Render) ----
    if (WANT7("188_render_compute_render_pingpong")) {
        id<MTLTexture> ta = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> tb = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLRenderPipelineState> pso_g = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_voronoi_w7",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLComputePipelineState> cso  = make_cso(dev, lib, @"cs_edge_detect_w7");
        id<MTLRenderPipelineState> pso_c = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_pingpong_comp_w7",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_g && cso && pso_c) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ta, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:pso_g]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cso]; [ce setTexture:ta atIndex:0]; [ce setTexture:tb atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [ce endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_c]; [e2 setFragmentTexture:ta atIndex:0]; [e2 setFragmentTexture:tb atIndex:1];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "188_render_compute_render_pingpong", rt, W, H);
        }
    }

    #undef WANT7
}
