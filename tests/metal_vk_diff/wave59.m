// Wave 59 (2229..2268, 2280 TOTAL)

static id<MTLTexture> make_rt_w59(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w59(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w59(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w59] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w59] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave59_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w59(dev, lib, [NSString stringWithUTF8String:fn]);
        if (!cps) return;
        id<MTLBuffer> ob = [dev newBufferWithLength:out_u32s * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, out_u32s * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce dispatchThreads:MTLSizeMake(n_threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg_x, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, name, ob, out_u32s);
    };
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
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

    // 2229: Fragment shader quad ops
    run_fs("fs_quad_ops_w59", "2229_frag_quad_sum_min_max_bcast_shuf");

    // 2230: Fragment shader simd ops
    run_fs("fs_simd_ops_w59", "2230_frag_simd_min_max_bcast_shuf");

    // 2231: Compute shader simd_min/max/and/or/xor on int3/uint3/short4/ushort4/char4/uchar4
    run_comp_u32("cs_simd_reduce_vec3_subword_w59", 4, 4, 24, "2231_comp_simd_reduce_vec3_subword");

    // 2232: Compute shader simd_sum/product/prefix on float3/int3/uint3/half2/half4
    run_comp_u32("cs_simd_sum_prod_vec3_half_w59", 4, 4, 20, "2232_comp_simd_sum_prod_vec3_half");

    // 2233: Compute shader quad_reduce on int4/uint4/float3/half2/half4
    run_comp_u32("cs_quad_reduce_vec34_half_w59", 8, 8, 40, "2233_comp_quad_reduce_vec34_half");

    // 2234: Fragment shader texture2d_array<int> & texture2d_array<uint> read + dims
    {
        MTLTextureDescriptor *di = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:8 height:8 mipmapped:NO];
        di.textureType = MTLTextureType2DArray; di.arrayLength = 2; di.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ti = [dev newTextureWithDescriptor:di];
        MTLTextureDescriptor *du = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
        du.textureType = MTLTextureType2DArray; du.arrayLength = 2; du.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:du];
        for (int s = 0; s < 2; ++s) {
            int32_t pi[64]; uint32_t pu[64];
            for (int i = 0; i < 64; ++i) { pi[i] = (s == 0 ? i * 2 - 60 : 80 - i * 2); pu[i] = (uint32_t)(s * 120 + i * 2); }
            [ti replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)s withBytes:pi bytesPerRow:32 bytesPerImage:256];
            [tu replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)s withBytes:pu bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2da_int_uint_w59", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ti atIndex:0]; [re setFragmentTexture:tu atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2234_frag_tex2d_array_int_uint_read_dims", 4);
    }

    // 2235: Compute shader texture3d<int> & texture3d<uint> read + dims
    {
        MTLTextureDescriptor *di = [MTLTextureDescriptor new];
        di.textureType = MTLTextureType3D; di.pixelFormat = MTLPixelFormatR32Sint;
        di.width = 4; di.height = 4; di.depth = 4; di.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ti = [dev newTextureWithDescriptor:di];
        MTLTextureDescriptor *du = [MTLTextureDescriptor new];
        du.textureType = MTLTextureType3D; du.pixelFormat = MTLPixelFormatR32Uint;
        du.width = 4; du.height = 4; du.depth = 4; du.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:du];
        int32_t pi[64]; uint32_t pu[64];
        for (int i = 0; i < 64; ++i) { pi[i] = i * 3 - 90; pu[i] = (uint32_t)(i * 17 + 5); }
        [ti replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:pi bytesPerRow:16 bytesPerImage:64];
        [tu replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:pu bytesPerRow:16 bytesPerImage:64];
        id<MTLComputePipelineState> cps = make_cps_w59(dev, lib, @"cs_tex3d_int_uint_w59");
        id<MTLBuffer> ob = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 64 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setTexture:ti atIndex:0]; [ce setTexture:tu atIndex:1];
        [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2235_comp_tex3d_int_uint_read_dims", ob, 64);
    }

    // 2236: Fragment shader texturecube::sample(gradientcube)
    {
        MTLTextureDescriptor *dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:YES];
        dc.mipmapLevelCount = 3; dc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:dc];
        const uint8_t mcol[3][4] = { {230,40,40,255}, {40,230,40,255}, {40,80,235,255} };
        for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m; uint8_t px[8*8*4];
            for (int f = 0; f < 6; ++f) {
                for (int i = 0; i < sz*sz; ++i) {
                    px[i*4+0] = (uint8_t)((mcol[m][0] + f * 15) & 255);
                    px[i*4+1] = mcol[m][1]; px[i*4+2] = mcol[m][2]; px[i*4+3] = 255;
                }
                [tc replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)f
                        withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
            }
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_texcube_grad_w59", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tc atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2236_frag_texcube_sample_gradientcube", 4);
    }

    // 2237: Fragment shader texture3d::sample(gradient3d)
    {
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 8; d3.mipmapLevelCount = 3; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        const uint8_t mcol[3][4] = { {235,60,50,255}, {50,230,70,255}, {55,90,235,255} };
        for (int m = 0; m < 3; ++m) {
            int sz = 8 >> m; uint8_t px[8*8*8*4];
            for (int i = 0; i < sz*sz*sz; ++i) memcpy(&px[i*4], mcol[m], 4);
            [t3 replaceRegion:MTLRegionMake3D(0,0,0,(NSUInteger)sz,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:0
                    withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex3d_grad_w59", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2237_frag_tex3d_sample_gradient3d", 4);
    }

    // 2238: Fragment shader texture2d_array::sample(gradient2d) + gather
    {
        MTLTextureDescriptor *da = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        da.textureType = MTLTextureType2DArray; da.arrayLength = 2; da.mipmapLevelCount = 4; da.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:da];
        const uint8_t mcol[4][4] = { {230,40,40,255}, {40,230,40,255}, {40,70,235,255}, {230,220,40,255} };
        for (int s = 0; s < 2; ++s) {
            for (int m = 0; m < 4; ++m) {
                int sz = 16 >> m; uint8_t px[16*16*4];
                for (int i = 0; i < sz*sz; ++i) {
                    px[i*4+0] = s ? (uint8_t)(255 - mcol[m][0]) : mcol[m][0];
                    px[i*4+1] = mcol[m][1]; px[i*4+2] = mcol[m][2]; px[i*4+3] = 255;
                }
                [ta replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m slice:(NSUInteger)s
                        withBytes:px bytesPerRow:(NSUInteger)(sz*4) bytesPerImage:(NSUInteger)(sz*sz*4)];
            }
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2da_grad_gather_w59", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2238_frag_tex2d_array_grad_and_gather", 4);
    }

    // 2239: Compute shader depth2d_array sample_compare + gather_compare + read
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:4 height:4 mipmapped:NO];
        dd.textureType = MTLTextureType2DArray; dd.arrayLength = 2; dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> da = [dev newTextureWithDescriptor:dd];
        for (int s = 0; s < 2; ++s) {
            float dp[16];
            for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) dp[y*4+x] = (((x + y + s) & 1) ? 0.25f : 0.75f);
            [da replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)s withBytes:dp bytesPerRow:16 bytesPerImage:64];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLComputePipelineState> cps = make_cps_w59(dev, lib, @"cs_depth2da_ops_w59");
        id<MTLBuffer> ob = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 32 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setTexture:da atIndex:0]; [ce setSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2239_comp_depth2d_array_cmp_gather_read", ob, 32);
    }

    // 2240: Fragment shader multi-slot read_write textures (float + uint + int)
    {
        MTLTextureDescriptor *df = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:64 height:64 mipmapped:NO];
        df.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; id<MTLTexture> tf = [dev newTextureWithDescriptor:df];
        MTLTextureDescriptor *du = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint width:64 height:64 mipmapped:NO];
        du.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; id<MTLTexture> tu = [dev newTextureWithDescriptor:du];
        MTLTextureDescriptor *di = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Sint width:64 height:64 mipmapped:NO];
        di.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; id<MTLTexture> ti = [dev newTextureWithDescriptor:di];
        float pf[64*64*4]; uint32_t pu[64*64*4]; int32_t pi[64*64*4];
        for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
            int i = (y*64+x)*4;
            pf[i]=x/128.0f; pf[i+1]=y/128.0f; pf[i+2]=0.2f; pf[i+3]=1.0f;
            pu[i]=(uint32_t)(x*3); pu[i+1]=(uint32_t)(y*3); pu[i+2]=0; pu[i+3]=1;
            pi[i]=x*2-64; pi[i+1]=y*2-64; pi[i+2]=0; pi[i+3]=1;
        }
        [tf replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:pf bytesPerRow:64*16];
        [tu replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:pu bytesPerRow:64*16];
        [ti replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:pi bytesPerRow:64*16];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_rw_tex_w59", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tf atIndex:0]; [re setFragmentTexture:tu atIndex:1]; [re setFragmentTexture:ti atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2240_frag_multi_rw_tex_float_uint_int", 4);
    }

    // 2241..2248: Compute math/subword/i64/half/matrix/pack/bitcast
    run_comp_u32("cs_subword_vec23_minmax_w59",    16, 16, 64, "2241_comp_subword_vec23_minmax_median3");
    run_comp_u32("cs_subword_vec23_sat_mulhi_w59", 16, 16, 64, "2242_comp_subword_vec23_sat_hadd_mulhi");
    run_comp_u32("cs_i32_vec3_bitops_w59",         16, 16, 64, "2243_comp_i32_vec3_bitops_rotate_bitfield");
    run_comp_u32("cs_i64_bitops_minmax3_w59",      16, 16, 32, "2244_comp_i64_minmax3_clz_ctz_popcnt_rev_rot");
    run_comp_u32("cs_half_vec_math_w59",           16, 16, 16, "2245_comp_half234_transcendental_geom");
    run_comp_u32("cs_half_matrices_w59",           16, 16, 16, "2246_comp_half_matrices_2x2_3x3_4x4_2x3");
    run_comp_u32("cs_pack_unpack_all_w59",         16, 16, 64, "2247_comp_pack_unpack_snorm_unorm_4x8_2x16");
    run_comp_u32("cs_astype_vec_bitcasts_w59",     16, 16, 64, "2248_comp_astype_vec_bitcasts");

    // 2249: Vertex shader constant LUT arrays + loop + switch
    {
        const float quads[12 * 2] = {
            -0.875f,-0.75f,  0.0f,-0.75f,  0.0f,0.75f,   -0.875f,-0.75f,  0.0f,0.75f, -0.875f,0.75f,
             0.0f,-0.75f,   0.875f,-0.75f, 0.875f,0.75f,  0.0f,-0.75f,    0.875f,0.75f, 0.0f,0.75f
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:quads length:sizeof(quads) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_const_lut_loop_sw_w59", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2249_vert_const_lut_loop_switch", 4);
    }

    // 2250: Compute shader threadgroup struct array + barrier
    run_comp_u32("cs_tg_struct_array_w59", 16, 16, 48, "2250_comp_tg_struct_array_barrier");

    // 2251: Compute shader local mutable 2D array
    run_comp_u32("cs_local_2d_int_arr_w59", 16, 16, 16, "2251_comp_local_2d_int_array");

    // 2252: Fragment shader nested discard + early return + 2-MRT
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_nested_discard_mrt2_w59"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p_mrt = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p_cmp = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> m0 = make_rt_w59(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w59(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.1,0.2,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionClear; rpd.colorAttachments[1].storeAction = MTLStoreActionStore; rpd.colorAttachments[1].clearColor = MTLClearColorMake(0.2,0.1,0.1,1);
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re0 setRenderPipelineState:p_mrt]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:p_cmp]; [re1 setFragmentTexture:m0 atIndex:0]; [re1 setFragmentTexture:m1 atIndex:1];
        [re1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2252_frag_nested_discard_early_ret_mrt2", 4);
    }

    // 2253: Compute shader 3-deep noinline pointer chain
    {
        uint32_t in_d[16]; for (uint32_t i = 0; i < 16; ++i) in_d[i] = i * 19u + 3u;
        id<MTLBuffer> ib = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16 * 4);
        id<MTLComputePipelineState> cps = make_cps_w59(dev, lib, @"cs_3deep_ptr_chain_w59");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2253_comp_3deep_noinline_dev_thread_tg_ptrs", ob, 16);
    }

    // 2254: Signed device atomic_int & threadgroup atomic_int all ops + CAS
    {
        int32_t init_a[4] = { 0, 1000, -1000, 0 };
        id<MTLBuffer> ab = [dev newBufferWithBytes:init_a length:sizeof(init_a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:12 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 12 * 4);
        id<MTLComputePipelineState> cps = make_cps_w59(dev, lib, @"cs_atomic_signed_int_w59");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ab offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2254_comp_signed_atomic_int_dev_and_tg", ob, 12);
    }

    // 2255: Vertex formats UChar4Norm, Char4Norm, UShort2Norm, Short2Norm, UShort4Norm, Short4Norm
    {
        typedef struct { float p[2]; uint8_t uc4[4]; int8_t sc4[4]; uint16_t us2[2]; int16_t ss2[2]; uint16_t us4[4]; int16_t ss4[4]; } VNW59;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort2Normalized; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatShort2Normalized;  vd.attributes[4].offset = 20; vd.attributes[4].bufferIndex = 0;
        vd.attributes[5].format = MTLVertexFormatUShort4Normalized; vd.attributes[5].offset = 24; vd.attributes[5].bufferIndex = 0;
        vd.attributes[6].format = MTLVertexFormatShort4Normalized;  vd.attributes[6].offset = 32; vd.attributes[6].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VNW59); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_vtx_norm_fmts_w59"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        VNW59 v[6] = {
            {{-0.75f,-0.75f},{240,50,50,255},{100,-50,0,127},{60000,10000},{-20000,25000},{10000,20000,55000,65535},{0,0,0,28000}},
            {{ 0.75f,-0.75f},{50,240,50,255},{-100,100,0,127},{10000,60000},{20000,-25000},{55000,10000,15000,65535},{0,0,0,-20000}},
            {{ 0.75f, 0.75f},{50,50,240,255},{60,60,60,127},{40000,40000},{15000,15000},{30000,30000,45000,65535},{0,0,0,10000}},
            {{-0.75f,-0.75f},{240,50,50,255},{100,-50,0,127},{60000,10000},{-20000,25000},{10000,20000,55000,65535},{0,0,0,28000}},
            {{ 0.75f, 0.75f},{50,50,240,255},{60,60,60,127},{40000,40000},{15000,15000},{30000,30000,45000,65535},{0,0,0,10000}},
            {{-0.75f, 0.75f},{200,200,50,255},{-40,90,0,127},{25000,50000},{-10000,30000},{40000,50000,20000,65535},{0,0,0,-10000}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2255_vert_uchar_char_ushort_short_norm_fmts", 4);
    }

    // 2256: Vertex formats UInt1010102Norm, Int1010102Norm, UChar4, Char4, UShort2, Short2
    {
        typedef struct { float p[2]; uint32_t u10; uint32_t s10; uint8_t uc4[4]; int8_t sc4[4]; uint16_t us2[2]; int16_t ss2[2]; } VPW59;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;                 vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt1010102Normalized;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4;                 vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatChar4;                  vd.attributes[4].offset = 20; vd.attributes[4].bufferIndex = 0;
        vd.attributes[5].format = MTLVertexFormatUShort2;                vd.attributes[5].offset = 24; vd.attributes[5].bufferIndex = 0;
        vd.attributes[6].format = MTLVertexFormatShort2;                 vd.attributes[6].offset = 28; vd.attributes[6].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VPW59); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_vtx_1010102_int_w59"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        uint32_t (^pack_u10)(uint32_t, uint32_t, uint32_t, uint32_t) = ^(uint32_t x, uint32_t y, uint32_t z, uint32_t w) { return (x & 1023u) | ((y & 1023u) << 10u) | ((z & 1023u) << 20u) | ((w & 3u) << 30u); };
        VPW59 v[6] = {
            {{-0.75f,-0.75f}, pack_u10(900,200,100,3), pack_u10(200,400,0,1),   {220,40,10,0}, {50,80,0,0},   {800,100}, {100,300}},
            {{ 0.75f,-0.75f}, pack_u10(150,900,300,3), pack_u10(0,(uint32_t)(-300)&1023u,0,1), {40,220,10,0}, {10,-90,0,0}, {200,700}, {-200,-350}},
            {{ 0.75f, 0.75f}, pack_u10(600,600,900,3), pack_u10(100,250,0,1),   {128,128,128,0}, {0,20,0,0},  {500,500}, {0,100}},
            {{-0.75f,-0.75f}, pack_u10(900,200,100,3), pack_u10(200,400,0,1),   {220,40,10,0}, {50,80,0,0},   {800,100}, {100,300}},
            {{ 0.75f, 0.75f}, pack_u10(600,600,900,3), pack_u10(100,250,0,1),   {128,128,128,0}, {0,20,0,0},  {500,500}, {0,100}},
            {{-0.75f, 0.75f}, pack_u10(400,700,500,3), pack_u10(0,(uint32_t)(-150)&1023u,0,1), {180,60,200,0}, {-40,60,0,0}, {900,300}, {250,-100}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2256_vert_1010102_norm_and_narrow_int_fmts", 4);
    }

    // 2257: Instanced rendering PerVertex + PerInstance(stepRate=2) + baseInstance=1
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float q[12] = { -1,-1, 1,-1, 1,1, -1,-1, 1,1, -1,1 };
        const float cols[4][4] = { {0.9f,0.1f,0.1f,1}, {0.1f,0.9f,0.2f,1}, {0.2f,0.4f,0.95f,1}, {0.95f,0.8f,0.1f,1} };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:6 baseInstance:1]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2257_vert_instanced_steprate2_baseinstance1", 4);
    }

    // 2258: Indexed UInt16 TriangleStrip + primitive restart (0xFFFF) + baseVertex=3 + ibOffset=6
    {
        const float verts[11 * 8] = {
            0,0,0,1, 0,0,0,1,  0,0,0,1, 0,0,0,1,  0,0,0,1, 0,0,0,1, // 3 dummy verts skipped by baseVertex=3
            -0.875f,-0.75f,0,1, 0.9f,0.2f,0.2f,1,  -0.125f,-0.75f,0,1, 0.9f,0.2f,0.2f,1,
            -0.875f, 0.75f,0,1, 0.9f,0.6f,0.2f,1,  -0.125f, 0.75f,0,1, 0.9f,0.6f,0.2f,1,
             0.125f,-0.75f,0,1, 0.2f,0.5f,0.95f,1,  0.875f,-0.75f,0,1, 0.2f,0.5f,0.95f,1,
             0.125f, 0.75f,0,1, 0.2f,0.9f,0.6f,1,   0.875f, 0.75f,0,1, 0.2f,0.9f,0.6f,1,
        };
        const uint16_t idx[12] = { 99,99,99,  0,1,2,3, 0xFFFF, 4,5,6,7 }; // 6B offset skips first 3
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16
                      indexBuffer:ib indexBufferOffset:6 instanceCount:1 baseVertex:3 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2258_rp_indexed_u16_tristrip_restart_basevtx", 4);
    }

    // 2259: Indexed UInt32 Triangle + baseVertex=2 + ibOffset=8 + baseInstance=2
    {
        const float verts[6 * 2] = { 0,0, 0,0,  -1,-1, 1,-1, 1,1, -1,1 }; // 2 dummy verts skipped by baseVertex=2
        const uint32_t idx[8] = { 77, 88,  0,1,2, 0,2,3 }; // 8B offset skips first 2
        const float cols[4][4] = { {0.9f,0.1f,0.1f,1}, {0.1f,0.9f,0.2f,1}, {0.2f,0.4f,0.95f,1}, {0.95f,0.8f,0.1f,1} };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 2;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_inst_steprate2_w59"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLBuffer> b0 = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32
                      indexBuffer:ib indexBufferOffset:8 instanceCount:4 baseVertex:2 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2259_rp_indexed_u32_basevtx_baseinst_offset", 4);
    }

    // 2260: 4 dynamic viewport + scissor switches in one render encoder
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso];
        const MTLViewport vps[4] = { {0,0,32,32,0,1}, {32,0,32,32,0,1}, {0,32,32,32,0,1}, {32,32,32,32,0,1} };
        const MTLScissorRect scs[4] = { {4,4,24,24}, {36,4,24,24}, {4,36,24,24}, {36,36,24,24} };
        for (int i = 0; i < 4; ++i) {
            [re setViewport:vps[i]]; [re setScissorRect:scs[i]];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2260_rp_4_dynamic_viewport_scissor_quadrants", 4);
    }

    // 2261: CullMode Front/Back x Winding CW/CCW (4 quadrants)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_col_vbuf_w55", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        // CCW quad (red) + CW quad (green) overlapping
        const float ccw_q[6*8] = {
            -0.75f,-0.75f,0,1, 0.9f,0.2f,0.2f,1,  0.75f,-0.75f,0,1, 0.9f,0.2f,0.2f,1,  0.75f,0.75f,0,1, 0.9f,0.2f,0.2f,1,
            -0.75f,-0.75f,0,1, 0.9f,0.2f,0.2f,1,  0.75f, 0.75f,0,1, 0.9f,0.2f,0.2f,1, -0.75f,0.75f,0,1, 0.9f,0.2f,0.2f,1,
        };
        const float cw_q[6*8] = {
            -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,  0.5f,0.5f,0,1, 0.2f,0.9f,0.3f,1,  0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1,
            -0.5f,-0.5f,0,1, 0.2f,0.9f,0.3f,1, -0.5f,0.5f,0,1, 0.2f,0.9f,0.3f,1,  0.5f, 0.5f,0,1, 0.2f,0.9f,0.3f,1,
        };
        id<MTLBuffer> b_ccw = [dev newBufferWithBytes:ccw_q length:sizeof(ccw_q) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b_cw  = [dev newBufferWithBytes:cw_q  length:sizeof(cw_q)  options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso];
        const MTLViewport vps[4] = { {0,0,32,32,0,1}, {32,0,32,32,0,1}, {0,32,32,32,0,1}, {32,32,32,32,0,1} };
        const MTLCullMode cm[4] = { MTLCullModeBack, MTLCullModeFront, MTLCullModeBack, MTLCullModeFront };
        const MTLWinding  wd[4] = { MTLWindingCounterClockwise, MTLWindingCounterClockwise, MTLWindingClockwise, MTLWindingClockwise };
        for (int i = 0; i < 4; ++i) {
            [re setViewport:vps[i]]; [re setFrontFacingWinding:wd[i]]; [re setCullMode:cm[i]];
            [re setVertexBuffer:b_ccw offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re setVertexBuffer:b_cw  offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2261_rp_cull_front_back_winding_cw_ccw", 4);
    }

    // 2262: DepthBias + DepthClipMode Clamp vs Clip
    {
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        const float q_base[6*8] = {
            -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.9f,1,  0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.9f,1,  0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.9f,1,
            -0.8f,-0.8f,0.5f,1, 0.2f,0.3f,0.9f,1,  0.8f, 0.8f,0.5f,1, 0.2f,0.3f,0.9f,1, -0.8f,0.8f,0.5f,1, 0.2f,0.3f,0.9f,1,
        };
        const float q_bias[6*8] = {
            -0.5f,-0.5f,0.5f,1, 0.9f,0.3f,0.2f,1,  0.5f,-0.5f,0.5f,1, 0.9f,0.3f,0.2f,1,  0.5f,0.5f,0.5f,1, 0.9f,0.3f,0.2f,1,
            -0.5f,-0.5f,0.5f,1, 0.9f,0.3f,0.2f,1,  0.5f, 0.5f,0.5f,1, 0.9f,0.3f,0.2f,1, -0.5f,0.5f,0.5f,1, 0.9f,0.3f,0.2f,1,
        };
        const float q_clip[6*8] = {
            -0.3f,-0.3f,1.5f,1, 0.2f,0.9f,0.3f,1,  0.3f,-0.3f,1.5f,1, 0.2f,0.9f,0.3f,1,  0.3f,0.3f,1.5f,1, 0.2f,0.9f,0.3f,1,
            -0.3f,-0.3f,1.5f,1, 0.2f,0.9f,0.3f,1,  0.3f, 0.3f,1.5f,1, 0.2f,0.9f,0.3f,1, -0.3f,0.3f,1.5f,1, 0.2f,0.9f,0.3f,1,
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:q_base length:sizeof(q_base) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q_bias length:sizeof(q_bias) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q_clip length:sizeof(q_clip) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setDepthStencilState:dss];
        // Left half: positive depth bias pushes red quad behind blue -> blue wins; depth clip clips z=1.5
        [re setViewport:(MTLViewport){0,0,32,64,0,1}]; [re setDepthClipMode:MTLDepthClipModeClip];
        [re setDepthBias:0.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthBias:100.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthBias:0.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Right half: negative depth bias pulls red quad in front of blue; depth clamp keeps z=1.5 clamped to 1.0
        [re setViewport:(MTLViewport){32,0,32,64,0,1}]; [re setDepthClipMode:MTLDepthClipModeClamp];
        [re setDepthBias:0.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthBias:-100.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2262_rp_depth_bias_and_depth_clip_mode", 4);
    }

    // 2263: Separate front-face and back-face stencil ops & front/back reference values
    {
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:64 height:64 mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> st = [dev newTextureWithDescriptor:sd];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp; // 2 -> 3
        dw.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.backFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementClamp;  // 2 -> 1
        id<MTLDepthStencilState> s_w = [dev newDepthStencilStateWithDescriptor:dw];
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dt.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> s_t = [dev newDepthStencilStateWithDescriptor:dt];
        // Left: CCW (front) -> stencil becomes 3; Right: CW (back) -> stencil becomes 1
        const float q_l[6*8] = { -0.875f,-0.75f,0,1, 0.2f,0.2f,0.2f,1,  0.0f,-0.75f,0,1, 0.2f,0.2f,0.2f,1,  0.0f,0.75f,0,1, 0.2f,0.2f,0.2f,1,
                                 -0.875f,-0.75f,0,1, 0.2f,0.2f,0.2f,1,  0.0f, 0.75f,0,1, 0.2f,0.2f,0.2f,1, -0.875f,0.75f,0,1, 0.2f,0.2f,0.2f,1 };
        const float q_r[6*8] = {  0.0f,-0.75f,0,1, 0.2f,0.2f,0.2f,1,  0.875f,0.75f,0,1, 0.2f,0.2f,0.2f,1,  0.875f,-0.75f,0,1, 0.2f,0.2f,0.2f,1,
                                  0.0f,-0.75f,0,1, 0.2f,0.2f,0.2f,1,  0.0f, 0.75f,0,1, 0.2f,0.2f,0.2f,1,  0.875f, 0.75f,0,1, 0.2f,0.2f,0.2f,1 };
        const float fs_ccw[6*8] = { -1,-1,0,1, 0.9f,0.3f,0.2f,1,  1,-1,0,1, 0.9f,0.3f,0.2f,1,  1,1,0,1, 0.9f,0.3f,0.2f,1,
                                    -1,-1,0,1, 0.9f,0.3f,0.2f,1,  1, 1,0,1, 0.9f,0.3f,0.2f,1, -1,1,0,1, 0.9f,0.3f,0.2f,1 };
        const float fs_cw[6*8]  = { -1,-1,0,1, 0.2f,0.85f,0.9f,1,  1,1,0,1, 0.2f,0.85f,0.9f,1,  1,-1,0,1, 0.2f,0.85f,0.9f,1,
                                    -1,-1,0,1, 0.2f,0.85f,0.9f,1, -1,1,0,1, 0.2f,0.85f,0.9f,1,  1, 1,0,1, 0.2f,0.85f,0.9f,1 };
        id<MTLBuffer> bl = [dev newBufferWithBytes:q_l length:sizeof(q_l) options:MTLResourceStorageModeShared];
        id<MTLBuffer> br = [dev newBufferWithBytes:q_r length:sizeof(q_r) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bf = [dev newBufferWithBytes:fs_ccw length:sizeof(fs_ccw) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:fs_cw  length:sizeof(fs_cw)  options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w59(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 2;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setDepthStencilState:s_w];
        [re setVertexBuffer:bl offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setVertexBuffer:br offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re setDepthStencilState:s_t]; [re setStencilFrontReferenceValue:3 backReferenceValue:1];
        [re setVertexBuffer:bf offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // red where stencil==3
        [re setVertexBuffer:bb offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // cyan where stencil==1
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2263_rp_separate_front_back_stencil_ops_refs", 4);
    }

    // 2264: Per-channel MTLColorWriteMask combinations across 5 draws
    {
        const MTLColorWriteMask masks[5] = {
            MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue,
            MTLColorWriteMaskRed | MTLColorWriteMaskBlue, MTLColorWriteMaskNone
        };
        id<MTLRenderPipelineState> psos[5];
        for (int i = 0; i < 5; ++i) {
            MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
            rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
            rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
            rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rp.colorAttachments[0].writeMask = masks[i];
            psos[i] = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        }
        const float q[6*8] = {
            -0.8f,-0.8f,0,1, 0.9f,0.7f,0.5f,1,  0.8f,-0.8f,0,1, 0.9f,0.7f,0.5f,1,  0.8f,0.8f,0,1, 0.9f,0.7f,0.5f,1,
            -0.8f,-0.8f,0,1, 0.9f,0.7f,0.5f,1,  0.8f, 0.8f,0,1, 0.9f,0.7f,0.5f,1, -0.8f,0.8f,0,1, 0.9f,0.7f,0.5f,1,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.1,0.2,0.3,1))];
        [re setVertexBuffer:vb offset:0 atIndex:0];
        for (int i = 0; i < 5; ++i) {
            [re setViewport:(MTLViewport){i * 12.0, 0, 12.0, 64.0, 0, 1}];
            [re setRenderPipelineState:psos[i]];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2264_rp_color_write_mask_5_combos", 4);
    }

    // 2265: BlendColor constant factors + BlendOperation Min/Max
    {
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp0.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp0.colorAttachments[0].blendingEnabled = YES;
        rp0.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rp0.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        rp0.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        rp0.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
        rp0.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rp0.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];

        MTLRenderPipelineDescriptor *rp1 = [MTLRenderPipelineDescriptor new];
        rp1.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp1.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp1.colorAttachments[0].blendingEnabled = YES;
        rp1.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin;
        rp1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        rp1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> p1 = [dev newRenderPipelineStateWithDescriptor:rp1 error:nil];

        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0.3,0.7,0.5,0.4))];
        [re setBlendColorRed:0.6f green:0.3f blue:0.8f alpha:0.5f];
        [re setViewport:(MTLViewport){0,0,32,64,0,1}]; [re setRenderPipelineState:p0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setViewport:(MTLViewport){32,0,32,64,0,1}]; [re setRenderPipelineState:p1]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2265_rp_blend_color_const_and_min_max_ops", 4);
    }

    // 2266: Blit copyFromBuffer:toTexture: + copyFromTexture:toBuffer: with non-zero offset, padded stride & sub-region
    {
        uint32_t src_b[256];
        for (uint32_t i = 0; i < 256; ++i) src_b[i] = 0xFF000000u | ((i * 7u) & 0xFFu) | (((i * 13u) & 0xFFu) << 8u) | (((i * 29u) & 0xFFu) << 16u);
        id<MTLBuffer> sb = [dev newBufferWithBytes:src_b length:sizeof(src_b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> db = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        memset(db.contents, 0, 256 * 4);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t zero[8*8*4]; memset(zero, 0x33, sizeof(zero));
        [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:zero bytesPerRow:32];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        // Copy 4x4 from sb offset 32 with stride 32 (8 pixels) into tex origin (2,2)
        [be copyFromBuffer:sb sourceOffset:32 sourceBytesPerRow:32 sourceBytesPerImage:128 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(2,2,0)];
        // Copy full 8x8 back to db offset 16 with stride 40 (padded)
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                   toBuffer:db destinationOffset:16 destinationBytesPerRow:40 destinationBytesPerImage:320];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2266_blit_buf_tex_roundtrip_offset_stride_subregion", db, 96);
    }

    // 2267: Blit generateMipmapsForTexture on RGBA8Unorm 32x32 + sample mip 0..3
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        uint8_t px[32*32*4];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int i = (y*32+x)*4;
            int chk = ((x >> 1) ^ (y >> 1)) & 1;
            px[i+0] = chk ? 240 : 20; px[i+1] = (uint8_t)(x * 8); px[i+2] = (uint8_t)(y * 8); px[i+3] = 255;
        }
        [tex replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:px bytesPerRow:32*4];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_mip_4quad_w59", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be generateMipmapsForTexture:tex]; [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2267_blit_generate_mipmaps_and_sample_4_lods", 4);
    }

    // 2268: E2E 3-pass Deferred G-buffer (3-MRT) -> Compute 3x3 AO -> Lighting Composite
    {
        id<MTLTexture> alb = make_rt_w59(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> nrm = make_rt_w59(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> dep = make_rt_w59(dev, 32, 32, MTLPixelFormatR32Float);
        MTLTextureDescriptor *aod = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float width:32 height:32 mipmapped:NO];
        aod.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> ao = [dev newTextureWithDescriptor:aod];
        id<MTLTexture> rt = make_rt_w59(dev, 64, 64, MTLPixelFormatRGBA8Unorm);

        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp0.fragmentFunction = [lib newFunctionWithName:@"fs_gbuf_w59"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp0.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        rp0.colorAttachments[2].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> p_gbuf = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLComputePipelineState> c_ao = make_cps_w59(dev, lib, @"cs_ssao_3x3_w59");
        id<MTLRenderPipelineState> p_lit = make_pso(dev, lib, @"vs_fullscreen", @"fs_deferred_lit_w59", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = alb; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[1].texture = nrm; rpd0.colorAttachments[1].loadAction = MTLLoadActionClear; rpd0.colorAttachments[1].storeAction = MTLStoreActionStore;
        rpd0.colorAttachments[2].texture = dep; rpd0.colorAttachments[2].loadAction = MTLLoadActionClear; rpd0.colorAttachments[2].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:p_gbuf]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];

        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:c_ao]; [ce setTexture:dep atIndex:0]; [ce setTexture:ao atIndex:1];
        [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];

        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w59(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:p_lit];
        [re1 setFragmentTexture:alb atIndex:0]; [re1 setFragmentTexture:nrm atIndex:1];
        [re1 setFragmentTexture:dep atIndex:2]; [re1 setFragmentTexture:ao  atIndex:3];
        [re1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2268_e2e_3pass_deferred_gbuf_ssao_lighting", 4);
    }
}
