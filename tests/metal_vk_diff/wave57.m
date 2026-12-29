// Wave 57 (2149..2188, 2200 TOTAL MILESTONE)

static id<MTLTexture> make_rt_w57(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w57(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w57(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w57] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w57] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave57_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, id<MTLBuffer>, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, id<MTLBuffer> in_buf, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w57(dev, lib, [NSString stringWithUTF8String:fn]);
        if (!cps) return;
        id<MTLBuffer> ob = [dev newBufferWithLength:out_u32s * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, out_u32s * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        if (in_buf) { [ce setBuffer:in_buf offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1]; }
        else { [ce setBuffer:ob offset:0 atIndex:0]; }
        [ce dispatchThreads:MTLSizeMake(n_threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, name, ob, out_u32s);
    };
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter flt, MTLSamplerMipFilter mip, MTLSamplerAddressMode addr) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = flt; sd.magFilter = flt; sd.mipFilter = mip;
        sd.sAddressMode = addr; sd.tAddressMode = addr; sd.rAddressMode = addr;
        return [dev newSamplerStateWithDescriptor:sd];
    };

    // 2149..2155: Subword clamp/minmax/abs, i64 abs/minmax/clamp, mul24/mad24, vector SIMD & quad ops
    run_comp_u32("cs_subword_clamp_minmax_abs_w57", 16, 16, 16 * 6, nil, "2149_comp_subword_clamp_minmax_abs");
    run_comp_u32("cs_i64_abs_minmax_clamp_w57", 16, 16, 16 * 6, nil, "2150_comp_i64_u64_abs_minmax_clamp");
    run_comp_u32("cs_mul24_mad24_all_w57", 16, 16, 16 * 6, nil, "2151_comp_mul24_mad24_signed_unsigned_vec4");
    run_comp_u32("cs_simd_reduce_vecs_w57", 4, 4, 4, nil, "2152_comp_simd_reduce_float4_int4_uint4_half2");
    run_comp_u32("cs_quad_shuf_vecs_w57", 16, 16, 16 * 4, nil, "2153_comp_quad_shuffle_broadcast_vecs");
    run_comp_u32("cs_simd_prefix_vecs_w57", 4, 4, 4 * 4, nil, "2154_comp_simd_prefix_sum_float2_uint2");
    run_comp_u32("cs_simd_shuf_fill_w57", 4, 4, 4 * 2, nil, "2155_comp_simd_shuffle_and_fill_up_down");

    // 2156: Explicit gradient sampling on 2DArray, 3D, Cube
    {
        MTLTextureDescriptor *d2a = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
        d2a.textureType = MTLTextureType2DArray; d2a.arrayLength = 2; d2a.mipmapLevelCount = 3; d2a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2a = [dev newTextureWithDescriptor:d2a];
        const uint8_t mcols[3][4] = { {230,50,50,255}, {50,230,50,255}, {50,80,235,255} };
        for (int sl = 0; sl < 2; ++sl) for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m; uint8_t px[8*8*4];
            for (int i = 0; i < sz*sz; ++i) memcpy(&px[i*4], mcols[m], 4);
            [t2a replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)sl withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
        }
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 8; d3.mipmapLevelCount = 3; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m; uint8_t px[8*8*8*4];
            for (int i = 0; i < sz*sz*sz; ++i) { px[i*4+0]=mcols[m][2]; px[i*4+1]=mcols[m][0]; px[i*4+2]=mcols[m][1]; px[i*4+3]=255; }
            [t3 replaceRegion:MTLRegionMake3D(0,0,0,(NSUInteger)sz,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:0 withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
        }
        MTLTextureDescriptor *dcb = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:YES];
        dcb.mipmapLevelCount = 3; dcb.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tcb = [dev newTextureWithDescriptor:dcb];
        for (int f = 0; f < 6; ++f) for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m; uint8_t px[8*8*4];
            for (int i = 0; i < sz*sz; ++i) { px[i*4+0]=mcols[m][1]; px[i*4+1]=mcols[m][2]; px[i*4+2]=mcols[m][0]; px[i*4+3]=255; }
            [tcb replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)f withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex_grad_2da_3d_cube_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:t2a atIndex:0]; [re setFragmentTexture:t3 atIndex:1]; [re setFragmentTexture:tcb atIndex:2];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2156_frag_tex_grad_2da_3d_cube", 4);
    }

    // 2157: depthcube gather_compare
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:8 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        for (int f = 0; f < 6; ++f) {
            float dpx[64];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8+x] = (((x + y + f) & 1) ? 0.25f : 0.75f);
            [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)f withBytes:dpx bytesPerRow:32 bytesPerImage:256];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_depthcube_gather_cmp_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0];
        [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2157_frag_depthcube_gather_compare", 4);
    }

    // 2158: depth2d::read + depth2d_array::read + get_num_mip_levels + get_array_size
    {
        MTLTextureDescriptor *dd0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:YES];
        dd0.mipmapLevelCount = 3; dd0.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> d0 = [dev newTextureWithDescriptor:dd0];
        float dpx[64];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8+x] = (float)(x + y) / 14.0f;
        [d0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:dpx bytesPerRow:32];
        MTLTextureDescriptor *dd1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd1.textureType = MTLTextureType2DArray; dd1.arrayLength = 3; dd1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> d1 = [dev newTextureWithDescriptor:dd1];
        for (int sl = 0; sl < 3; ++sl) {
            for (int i = 0; i < 64; ++i) dpx[i] = 0.2f + (float)sl * 0.3f;
            [d1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:dpx bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_depth_read_and_queries_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:d0 atIndex:0]; [re setFragmentTexture:d1 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2158_frag_depth2d_and_2da_read_and_queries", 4);
    }

    // 2159: texture1d_array compute write -> fragment read & sample
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = make_cps_w57(dev, lib, @"cs_write_tex1da_w57");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_sample_tex1da_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 2, 1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2159_comp_write_tex1d_array_frag_read_sample", 4);
    }

    // 2160: Fragment shader writing to device atomic_uint* + writable device uint* SSBO
    {
        id<MTLBuffer> cnt = [dev newBufferWithLength:4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> grd = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(cnt.contents, 0, 4); memset(grd.contents, 0, 64 * 4);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_ssbo_atomic_and_write_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentBuffer:cnt offset:0 atIndex:0]; [re setFragmentBuffer:grd offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> ob = [dev newBufferWithLength:65 * 4 options:MTLResourceStorageModeShared];
        memcpy(ob.contents, cnt.contents, 4);
        memcpy((uint8_t *)ob.contents + 4, grd.contents, 64 * 4);
        dump_buf_u32(out_dir, "2160_frag_ssbo_atomic_and_grid_write", ob, 65);
    }

    // 2161: Unnormalized sampler coordinates (normalizedCoordinates = NO)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[64 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = y * 8 + x;
            px[i*4+0] = (uint8_t)(x * 32 + 12); px[i*4+1] = (uint8_t)(y * 32 + 12); px[i*4+2] = 180; px[i*4+3] = 255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.normalizedCoordinates = NO;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_unnorm_sampler_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2161_frag_sampler_unnormalized_coords", 4);
    }

    // 2162: MTLTextureSwizzleChannels view (BGRA & RRR1)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        uint8_t px[64 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = y * 8 + x;
            px[i*4+0] = (uint8_t)(x * 32 + 10); px[i*4+1] = (uint8_t)(y * 32 + 10); px[i*4+2] = 220; px[i*4+3] = 255;
        }
        [base replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        id<MTLTexture> sw0 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                          levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                         swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        id<MTLTexture> sw1 = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                          levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)
                                                         swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleZero, MTLTextureSwizzleOne, MTLTextureSwizzleOne)];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:sw0 atIndex:0]; [re setFragmentTexture:sw1 atIndex:1];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2162_frag_texture_swizzle_channels_view", 4);
    }

    // 2163: Sampler lodMinClamp / lodMaxClamp + maxAnisotropy
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        const uint8_t cols[4][4] = { {230,40,40,255}, {40,230,40,255}, {40,60,235,255}, {235,220,40,255} };
        for (int m = 0; m < 4; ++m) {
            int sz = 16 >> m; uint8_t px[16*16*4];
            for (int i = 0; i < sz*sz; ++i) memcpy(&px[i*4], cols[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:px bytesPerRow:(NSUInteger)(sz*4)];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest; sd.maxAnisotropy = 4;
        sd.lodMinClamp = 2.0f; sd.lodMaxClamp = 2.0f;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0]; [re setFragmentTexture:t atIndex:1];
        [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2163_frag_sampler_lod_clamp_and_anisotropy", 4);
    }

    // 2164: Render to RGB10A2Unorm, RGB10A2Uint, RG11B10Float render targets
    {
        id<MTLTexture> t0 = make_rt_w57(dev, 32, 32, MTLPixelFormatRGB10A2Unorm);
        id<MTLTexture> t1 = make_rt_w57(dev, 32, 32, MTLPixelFormatRGB10A2Uint);
        id<MTLTexture> t2 = make_rt_w57(dev, 32, 32, MTLPixelFormatRG11B10Float);
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rgb10a2u_write_w57", MTLPixelFormatRGB10A2Unorm, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rgb10a2_uint_write_w57", MTLPixelFormatRGB10A2Uint, nil, nil);
        id<MTLRenderPipelineState> p2 = make_pso(dev, lib, @"vs_fullscreen", @"fs_rgb10a2u_write_w57", MTLPixelFormatRG11B10Float, nil, nil);
        id<MTLRenderPipelineState> pc = make_pso(dev, lib, @"vs_fullscreen", @"fs_comp_3packed_rts_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(t0, MTLClearColorMake(0,0,0,1))];
        [re0 setRenderPipelineState:p0]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(t1, MTLClearColorMake(0,0,0,0))];
        [re1 setRenderPipelineState:p1]; [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(t2, MTLClearColorMake(0,0,0,1))];
        [re2 setRenderPipelineState:p2]; [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re2 endEncoding];
        id<MTLRenderCommandEncoder> re3 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re3 setRenderPipelineState:pc]; [re3 setFragmentTexture:t0 atIndex:0]; [re3 setFragmentTexture:t1 atIndex:1]; [re3 setFragmentTexture:t2 atIndex:2];
        [re3 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re3 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2164_rp_packed_rts_rgb10a2_rg11b10f", 4);
    }

    // 2165: Render to R8Unorm, RG8Unorm, R16Unorm, RG16Unorm, RGBA16Unorm, RGBA8Snorm
    {
        const MTLPixelFormat fmts[6] = {
            MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm, MTLPixelFormatR16Unorm,
            MTLPixelFormatRG16Unorm, MTLPixelFormatRGBA16Unorm, MTLPixelFormatBGRA8Unorm
        };
        id<MTLTexture> rts[6];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int i = 0; i < 6; ++i) {
            rts[i] = make_rt_w57(dev, 32, 32, fmts[i]);
            id<MTLRenderPipelineState> pw = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", fmts[i], nil, nil);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rts[i], MTLClearColorMake(0,0,0,1))];
            [re setRenderPipelineState:pw]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        }
        id<MTLRenderPipelineState> pc = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_6float_comp_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> out_rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(out_rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pc];
        for (int i = 0; i < 6; ++i) [re setFragmentTexture:rts[i] atIndex:(NSUInteger)i];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_rt, out_dir, "2165_rp_6_unorm_snorm_rt_formats", 4);
    }

    // 2166: Heterogeneous textures (2D + 2DArray + 3D + Cube) simultaneously in 1 fragment shader
    {
        uint8_t px[8*8*4];
        for (int i = 0; i < 64; ++i) { px[i*4+0]=220; px[i*4+1]=(uint8_t)(i*3); px[i*4+2]=40; px[i*4+3]=255; }
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        d2.usage = MTLTextureUsageShaderRead; id<MTLTexture> t2 = [dev newTextureWithDescriptor:d2];
        [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLTextureDescriptor *d2a = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        d2a.textureType = MTLTextureType2DArray; d2a.arrayLength = 2; d2a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2a = [dev newTextureWithDescriptor:d2a];
        for (int i = 0; i < 64; ++i) { px[i*4+0]=40; px[i*4+1]=220; px[i*4+2]=(uint8_t)(i*3); px[i*4+3]=255; }
        [t2a replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:1 withBytes:px bytesPerRow:32 bytesPerImage:256];
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm; d3.width = 4; d3.height = 4; d3.depth = 4; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        uint8_t px3[4*4*4*4]; for (int i = 0; i < 64; ++i) { px3[i*4+0]=50; px3[i*4+1]=80; px3[i*4+2]=235; px3[i*4+3]=255; }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:px3 bytesPerRow:16 bytesPerImage:64];
        MTLTextureDescriptor *dcb = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:4 mipmapped:NO];
        dcb.usage = MTLTextureUsageShaderRead; id<MTLTexture> tcb = [dev newTextureWithDescriptor:dcb];
        uint8_t pxc[4*4*4]; for (int i = 0; i < 16; ++i) { pxc[i*4+0]=235; pxc[i*4+1]=210; pxc[i*4+2]=50; pxc[i*4+3]=255; }
        for (int f = 0; f < 6; ++f) [tcb replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)f withBytes:pxc bytesPerRow:16 bytesPerImage:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_hetero_4tex_types_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:t2 atIndex:0]; [re setFragmentTexture:t2a atIndex:1];
        [re setFragmentTexture:t3 atIndex:2]; [re setFragmentTexture:tcb atIndex:3];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2166_frag_heterogeneous_4_texture_types", 4);
    }

    // 2167: Deep nested struct-of-struct-of-array device buffer R/W
    {
        typedef struct { float v[2]; uint32_t tag; uint32_t pad; } LeafHostW57;
        typedef struct { LeafHostW57 items[2]; float w[4]; uint32_t id; uint32_t pad[3]; } NodeHostW57;
        NodeHostW57 ns[8]; memset(ns, 0, sizeof(ns));
        for (int i = 0; i < 8; ++i) {
            ns[i].items[0].v[0] = (float)i * 0.25f; ns[i].items[0].v[1] = 1.0f; ns[i].items[0].tag = (uint32_t)(i + 1);
            ns[i].items[1].v[0] = 0.5f; ns[i].items[1].v[1] = (float)i * 0.5f; ns[i].items[1].tag = (uint32_t)(i + 10);
            ns[i].w[0] = 0.25f; ns[i].w[1] = 0.5f; ns[i].w[2] = 0.75f; ns[i].w[3] = 1.0f;
            ns[i].id = (uint32_t)(i * 17 + 3);
        }
        id<MTLBuffer> ib = [dev newBufferWithBytes:ns length:sizeof(ns) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_nested_struct_arr_w57", 8, 8, 16, ib, "2167_comp_nested_struct_of_struct_array_rw");
    }

    // 2168..2170: Switch16 nested, early return (compute+frag), diamond noinline
    run_comp_u32("cs_switch16_nested_w57", 16, 16, 16, nil, "2168_comp_switch16_nested_in_loop");
    run_comp_u32("cs_early_return_w57", 16, 16, 16, nil, "2169_comp_early_return_if_for");
    run_comp_u32("cs_diamond_noinline_w57", 16, 16, 16, nil, "2170_comp_diamond_noinline_call_graph");

    // 2171: Constant-buffer float4x4 + float3x3 + float2x4 * float4x2
    {
        float ubo[16 + 12]; // float4x4 (16 floats) + float3x3 (3 x float4 = 12 floats in Metal!)
        memset(ubo, 0, sizeof(ubo));
        ubo[0]=0.8f; ubo[5]=0.7f; ubo[10]=0.9f; ubo[15]=1.0f; ubo[12]=0.1f; ubo[13]=0.15f;
        ubo[16+0]=0.6f; ubo[16+5]=0.6f; ubo[16+10]=0.9f; ubo[16+2]=0.2f; ubo[16+6]=0.3f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_ubo_mat_ops_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentBytes:ubo length:sizeof(ubo) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2171_frag_ubo_mat4x4_mat3x3_nonsq_mul", 4);
    }

    // 2172: 2D non-power-of-two threadgroup float tile[16][17] transpose (256 threads)
    {
        id<MTLComputePipelineState> cps = make_cps_w57(dev, lib, @"cs_tg_transpose_16x17_w57");
        id<MTLBuffer> ob = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 256 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2172_comp_tg_2d_float_16x17_transpose", ob, 256);
    }

    // 2173: 2D threadgroup uint4[4][4]
    {
        id<MTLComputePipelineState> cps = make_cps_w57(dev, lib, @"cs_tg_uvec4_2d_w57");
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2173_comp_tg_2d_uint4_4x4_barrier", ob, 16);
    }

    // 2174: Vector+scalar overloads
    run_fs("fs_vec_scalar_overloads_w57", "2174_frag_clamp_mix_step_smoothstep_vec_scalar");

    // 2175: texture3d write -> fragment read
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 4; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cps = make_cps_w57(dev, lib, @"cs_write_tex3d_w57");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_tex3d_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t atIndex:0];
        [ce dispatchThreads:MTLSizeMake(8, 8, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 2)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2175_comp_write_tex3d_frag_read", 4);
    }

    // 2176: Depth-only render pass (no color attachment!) -> depth2d::sample_compare
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> sh = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_depth_only_w57"];
        rp0.fragmentFunction = nil;
        rp0.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        const float tri[3 * 4] = { -0.7f,-0.7f,0.3f,1,  0.7f,-0.7f,0.3f,1,  0.0f,0.7f,0.3f,1 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_shadow_cmp_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear;
        rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:p0]; [re0 setDepthStencilState:dss]; [re0 setVertexBuffer:vb offset:0 atIndex:0];
        [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:p1]; [re1 setFragmentTexture:sh atIndex:0];
        [re1 setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2176_rp_depth_only_pass_and_shadow_compare", 4);
    }

    // 2177: Vertex shader sampling texture2d_array & texture3d
    {
        MTLTextureDescriptor *d2a = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        d2a.textureType = MTLTextureType2DArray; d2a.arrayLength = 2; d2a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2a = [dev newTextureWithDescriptor:d2a];
        uint8_t p0[64], p1[64];
        for (int i = 0; i < 16; ++i) { p0[i*4]=240; p0[i*4+1]=40; p0[i*4+2]=40; p0[i*4+3]=255; p1[i*4]=40; p1[i*4+1]=240; p1[i*4+2]=40; p1[i*4+3]=255; }
        [t2a replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:0 withBytes:p0 bytesPerRow:16 bytesPerImage:64];
        [t2a replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:1 withBytes:p1 bytesPerRow:16 bytesPerImage:64];
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm; d3.width = 4; d3.height = 4; d3.depth = 4; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        uint8_t p3[4*4*4*4]; for (int i = 0; i < 64; ++i) { p3[i*4]=40; p3[i*4+1]=80; p3[i*4+2]=240; p3[i*4+3]=255; }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:p3 bytesPerRow:16 bytesPerImage:64];
        const float pts[6] = { -0.8f,-0.8f,  0.8f,-0.8f,  0.0f,0.8f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_sample_2da_3d_w57", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re setVertexTexture:t2a atIndex:0]; [re setVertexTexture:t3 atIndex:1];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2177_vert_sample_tex2d_array_and_tex3d", 4);
    }

    // 2178: MTLTriangleFillModeLines wireframe rendering (axis-aligned quad so edges are horizontal/vertical)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float quad[6 * 8] = {
            -0.5f,-0.5f,0,1, 1,0.2f,0.2f,1,   0.5f,-0.5f,0,1, 0.2f,1,0.2f,1,   0.5f, 0.5f,0,1, 0.2f,0.4f,1,1,
            -0.5f,-0.5f,0,1, 1,0.2f,0.2f,1,   0.5f, 0.5f,0,1, 0.2f,0.4f,1,1,  -0.5f, 0.5f,0,1, 1,0.9f,0.2f,1
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setTriangleFillMode:MTLTriangleFillModeLines];
        [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2178_rp_triangle_fill_mode_lines_wireframe", 4);
    }

    // 2179: Blit copyFromBuffer:toTexture with non-zero offset, padded bytesPerRow, non-zero destinationOrigin
    {
        // 4x4 region placed at (2, 2) in 8x8 texture, source stride = 32 bytes (padded from 16), sourceOffset = 16
        uint8_t sbuf[16 + 4 * 32]; memset(sbuf, 0, sizeof(sbuf));
        for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            uint8_t *p = &sbuf[16 + y * 32 + x * 4];
            p[0] = (uint8_t)(x * 60 + 30); p[1] = (uint8_t)(y * 60 + 30); p[2] = 200; p[3] = 255;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:sbuf length:sizeof(sbuf) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t z[8*8*4]; memset(z, 32, sizeof(z));
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:z bytesPerRow:32];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:16 sourceBytesPerRow:32 sourceBytesPerImage:128 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0]; [re setFragmentTexture:t atIndex:1];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2179_blit_buf_to_tex_padded_stride_nonzero_origin", 4);
    }

    // 2180: Blit copyFromTexture:toBuffer with non-zero sourceOrigin, destinationOffset, padded bytesPerRow
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[8*8*4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int i = y * 8 + x; px[i*4+0]=(uint8_t)(x*30+1); px[i*4+1]=(uint8_t)(y*30+2); px[i*4+2]=(uint8_t)(i+5); px[i*4+3]=255;
        }
        [t replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        id<MTLBuffer> db = [dev newBufferWithLength:16 + 4 * 32 options:MTLResourceStorageModeShared];
        memset(db.contents, 0, 16 + 4 * 32);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3,2,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:db destinationOffset:16 destinationBytesPerRow:32 destinationBytesPerImage:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2180_blit_tex_to_buf_padded_stride_nonzero_origin", db, 36);
    }

    // 2181: pack/unpack in VS & FS
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pack_w57", @"fs_unpack_pack_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2181_rp_pack_unpack_in_vs_and_fs", 4);
    }

    // 2182: depth2d_ms<float> (MSAA 4x depth) get_num_samples + read(coord, sample)
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dms = [dev newTextureWithDescriptor:md];
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_depth_only_w57"];
        rp0.fragmentFunction = nil;
        rp0.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        rp0.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        const float tri[3 * 4] = { -0.8f,-0.8f,0.4f,1,  0.8f,-0.8f,0.4f,1,  0.0f,0.8f,0.4f,1 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_depth_msaa4_read_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = dms; rpd0.depthAttachment.loadAction = MTLLoadActionClear;
        rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 0.9;
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:p0]; [re0 setDepthStencilState:dss]; [re0 setVertexBuffer:vb offset:0 atIndex:0];
        [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:p1]; [re1 setFragmentTexture:dms atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2182_frag_depth2d_msaa4_read_and_num_samples", 4);
    }

    // 2183: simd_ballot + prefix + broadcast stream compaction
    run_comp_u32("cs_simd_stream_compact_w57", 4, 4, 9, nil, "2183_comp_simd_stream_compaction");

    // 2184: Fragment early return
    run_fs("fs_early_return_w57", "2184_frag_early_return_if_for");

    // 2185: 4-MRT 16-bit integer attachments (R16Sint, RG16Uint, RGBA16Sint, RGBA16Uint)
    {
        id<MTLTexture> t0 = make_rt_w57(dev, 64, 64, MTLPixelFormatR16Sint);
        id<MTLTexture> t1 = make_rt_w57(dev, 64, 64, MTLPixelFormatRG16Uint);
        id<MTLTexture> t2 = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA16Sint);
        id<MTLTexture> t3 = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA16Uint);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_int4_mrt_subword_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR16Sint;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Uint;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Sint;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatRGBA16Uint;
        id<MTLRenderPipelineState> pw = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_int4_mrt_read_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) { rpd.colorAttachments[i].texture = ts[i]; rpd.colorAttachments[i].loadAction = MTLLoadActionClear; rpd.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re0 setRenderPipelineState:pw]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pr]; for (int i = 0; i < 4; ++i) [re1 setFragmentTexture:ts[i] atIndex:(NSUInteger)i];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2185_rp_4mrt_16bit_int_r16s_rg16u_rgba16s_rgba16u", 4);
    }

    // 2186: 4-MRT 32-bit integer attachments (R32Uint, RG32Sint, RGBA32Uint, R32Sint)
    {
        id<MTLTexture> t0 = make_rt_w57(dev, 64, 64, MTLPixelFormatR32Uint);
        id<MTLTexture> t1 = make_rt_w57(dev, 64, 64, MTLPixelFormatRG32Sint);
        id<MTLTexture> t2 = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA32Uint);
        id<MTLTexture> t3 = make_rt_w57(dev, 64, 64, MTLPixelFormatR32Sint);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_int4_mrt32_w57"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG32Sint;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA32Uint;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatR32Sint;
        id<MTLRenderPipelineState> pw = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> pr = make_pso(dev, lib, @"vs_fullscreen", @"fs_int4_mrt32_read_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) { rpd.colorAttachments[i].texture = ts[i]; rpd.colorAttachments[i].loadAction = MTLLoadActionClear; rpd.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re0 setRenderPipelineState:pw]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pr]; for (int i = 0; i < 4; ++i) [re1 setFragmentTexture:ts[i] atIndex:(NSUInteger)i];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2186_rp_4mrt_32bit_int_r32u_rg32s_rgba32u_r32s", 4);
    }

    // 2187: setBlendColor with ConstantAlpha / OneMinusConstantAlpha + Subtract
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationSubtract;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendAlpha;
        rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0.4,0.3,0.2,1.0))];
        [re setRenderPipelineState:pso]; [re setBlendColorRed:0.2f green:0.4f blue:0.6f alpha:0.75f];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2187_rp_blend_constant_alpha_subtract", 4);
    }

    // 2188: E2E 2200th Milestone — Depth-only shadow map + Lit 3D Scene (shadow compare + specular + rim)
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> sh = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_depth_only_w57"];
        rp0.fragmentFunction = nil;
        rp0.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_scene_2200_w57", @"fs_scene_2200_w57", MTLPixelFormatRGBA8Unorm, nil, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        const float occluder[3 * 4] = { -0.5f,-0.5f,0.35f,1,  0.5f,-0.5f,0.35f,1,  0.0f,0.5f,0.35f,1 };
        // Ground quad (2 triangles) + elevated lit triangle
        const float scene[9 * 8] = {
            -0.9f,-0.9f,0.6f,1,  0,0,1,0,   0.9f,-0.9f,0.6f,1,  0,0,1,0,   0.9f, 0.9f,0.6f,1,  0,0,1,0,
            -0.9f,-0.9f,0.6f,1,  0,0,1,0,   0.9f, 0.9f,0.6f,1,  0,0,1,0,  -0.9f, 0.9f,0.6f,1,  0,0,1,0,
            -0.5f,-0.5f,0.35f,1, -0.3f,-0.2f,0.9f,0,  0.5f,-0.5f,0.35f,1, 0.3f,-0.2f,0.9f,0,  0.0f,0.5f,0.35f,1, 0.0f,0.4f,0.9f,0,
        };
        id<MTLBuffer> b_occ = [dev newBufferWithBytes:occluder length:sizeof(occluder) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b_scn = [dev newBufferWithBytes:scene length:sizeof(scene) options:MTLResourceStorageModeShared];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLTexture> rt = make_rt_w57(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.depthAttachment.texture = sh; rpd0.depthAttachment.loadAction = MTLLoadActionClear;
        rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:p0]; [re0 setDepthStencilState:dss]; [re0 setVertexBuffer:b_occ offset:0 atIndex:0];
        [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w57(rt, MTLClearColorMake(0.05,0.06,0.1,1))];
        [re1 setRenderPipelineState:p1]; [re1 setVertexBuffer:b_scn offset:0 atIndex:0];
        [re1 setFragmentTexture:sh atIndex:0]; [re1 setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:9]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2188_e2e_2200th_depth_only_shadow_lit_scene", 4);
    }
}
