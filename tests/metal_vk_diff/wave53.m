// Wave 53 (1989..2028, 2040 TOTAL)

static id<MTLComputePipelineState> make_cps_w53(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w53] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w53] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave53_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, id<MTLBuffer>, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s,
          id<MTLBuffer> in_buf, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w53(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };

    // 1989: fp classify (isinf, isnan, isfinite, isnormal, signbit)
    {
        float inp[16] = { 0.0f, -0.0f, 1.5f, -3.25f, INFINITY, -INFINITY, NAN, -NAN,
                          1e-4f, -1e-4f, 65504.0f, -65504.0f, 1024.0f, -1024.0f, 0.5f, -0.5f };
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_fp_classify_w53", 16, 16, 64, ib, "1989_comp_fp_classify_isinf_isnan_isfinite_signbit");
    }
    // 1990..1993
    run_fs("fs_fp_transcendental_ext_w53", "1990_frag_powr_exp10_log10_rsqrt_f32_half");
    run_comp_u32("cs_pack_10a2_and_half_norm_w53", 16, 16, 96, nil, "1991_comp_pack_unorm10a2_and_half_norm");
    run_comp_u32("cs_ivec_mul24_mad24_w53",        16, 16, 64, nil, "1992_comp_ivec_uvec_mul24_mad24");
    run_comp_u32("cs_ivec_bitops_all_w53",         16, 16, 64, nil, "1993_comp_ivec_uvec_pop_clz_ctz_rev_rot");

    // 1994: scalar as_type short/ushort<->half, int<->float
    {
        uint32_t inp[16] = { 0x3C003800u, 0xBC004000u, 0x4200C200u, 0x7C00FC00u,
                             0x38008000u, 0x3555B555u, 0x5640D640u, 0x3F800000u,
                             0xBF800000u, 0x40490FDBu, 0xC1200000u, 0x7F800000u,
                             0xFF800000u, 0x3E200000u, 0x447A0000u, 0x00000000u };
        id<MTLBuffer> ib = [dev newBufferWithBytes:inp length:sizeof(inp) options:MTLResourceStorageModeShared];
        run_comp_u32("cs_astype_scalar_half_f32_w53", 16, 16, 32, ib, "1994_comp_astype_scalar_half_short_f32_int");
    }
    // 1995..2000
    run_comp_u32("cs_select_vec_all_w53",          16, 16, 64, nil, "1995_comp_select_vec_f4_i3_u2_any_all");
    run_comp_u32("cs_vec_cmp_all_w53",             16, 16, 64, nil, "1996_comp_vec_cmp_eq_lt_ge_f4_i4_u4_h4");
    run_comp_u32("cs_ivec23_sat_hadd_absdiff_w53", 16, 16, 64, nil, "1997_comp_ivec23_sat_hadd_absdiff_clamp");
    run_fs("fs_deriv_vecs_w53", "1998_frag_dfdx_dfdy_fwidth_vec234_half4");
    run_comp_u32("cs_simd_ballot_prefix_int_w53",   4,  4, 20, nil, "1999_comp_simd_ballot_and_prefix_int_uint");
    run_comp_u32("cs_quad_shuf_all_types_w53",     16, 16, 64, nil, "2000_comp_quad_broadcast_shuf_f32_i32_u32_half");

    // 2001: device struct with int64_t/uint64_t
    {
        id<MTLComputePipelineState> cps = make_cps_w53(dev, lib, @"cs_dev_struct_i64_rw_w53");
        if (cps) {
            struct { int64_t a; uint64_t b; uint32_t c; uint32_t d; } recs[16];
            for (int i = 0; i < 16; ++i) {
                recs[i].a = (int64_t)(i - 8) * 0x001000000007LL;
                recs[i].b = (uint64_t)(i + 1) * 0x110000000023ULL;
                recs[i].c = (uint32_t)(i * 19 + 3); recs[i].d = (uint32_t)(500 - i * 11);
            }
            id<MTLBuffer> ib = [dev newBufferWithBytes:recs length:sizeof(recs) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ob = [dev newBufferWithLength:sizeof(recs) options:MTLResourceStorageModeShared];
            id<MTLBuffer> chk = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
            memset(ob.contents, 0, sizeof(recs)); memset(chk.contents, 0, 32 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:ib offset:0 atIndex:0]; [ce setBuffer:ob offset:0 atIndex:1]; [ce setBuffer:chk offset:0 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "2001_comp_dev_struct_i64_u64_rw", chk, 32);
        }
    }

    // 2002..2007
    run_comp_u32("cs_tg_subword_vec4_w53",      8,  8, 24, nil, "2002_comp_tg_short4_uchar4_half4_arrays");
    run_comp_u32("cs_tg_atomic_uint_all_w53",  16, 16,  8, nil, "2003_comp_tg_atomic_uint_all_ops_and_cas");
    run_comp_u32("cs_noinline_3level_ptr_w53", 16, 16, 32, nil, "2004_comp_noinline_3level_thread_ptr_chain");
    run_fs("fs_switch12_neg_fall_w53",          "2005_frag_switch12_negative_fallthrough");
    run_fs("fs_nested_loops_all_w53",           "2006_frag_nested_dowhile_while_for_break_cont");
    run_fs("fs_const_mat_struct_lut_w53",       "2007_frag_const_float2x2_and_struct_luts");

    // 2008: texture2d<int> & texture2d<uint> read(coord, lod) mip 0 & 1
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_int_tex_read_lod_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *di = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:8 height:8 mipmapped:YES];
            di.mipmapLevelCount = 2; di.usage = MTLTextureUsageShaderRead;
            MTLTextureDescriptor *du = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:YES];
            du.mipmapLevelCount = 2; du.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> ti = [dev newTextureWithDescriptor:di], tu = [dev newTextureWithDescriptor:du];
            int32_t i0[64], i1[16]; uint32_t u0[64], u1[16];
            for (int k = 0; k < 64; ++k) { i0[k] = k * 3 - 96; u0[k] = (uint32_t)(k * 4); }
            for (int k = 0; k < 16; ++k) { i1[k] = 90 - k * 12; u1[k] = (uint32_t)(240 - k * 14); }
            [ti replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:i0 bytesPerRow:8*4];
            [ti replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:1 withBytes:i1 bytesPerRow:4*4];
            [tu replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:u0 bytesPerRow:8*4];
            [tu replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:1 withBytes:u1 bytesPerRow:4*4];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:ti atIndex:0]; [re setFragmentTexture:tu atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2008_frag_tex2d_int_uint_read_lod01", 4);
        }
    }

    // 2009: compute write(val, coord, lod) into mip 0 & 1
    {
        id<MTLComputePipelineState> cps = make_cps_w53(dev, lib, @"cs_write_tex2d_lod_w53");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_tex2d_lod01_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (cps && pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:YES];
            td.mipmapLevelCount = 2; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            id<MTLTexture> mip1 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0]; [ce setTexture:mip1 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2009_comp_write_tex2d_explicit_lod01", 4);
        }
    }

    // 2010: texture2d_array<int/uint> compute write + fragment read
    {
        id<MTLComputePipelineState> cps = make_cps_w53(dev, lib, @"cs_write_2da_iu_w53");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_2da_iu_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (cps && pso) {
            MTLTextureDescriptor *di = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:8 height:8 mipmapped:NO];
            di.textureType = MTLTextureType2DArray; di.arrayLength = 3; di.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            MTLTextureDescriptor *du = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
            du.textureType = MTLTextureType2DArray; du.arrayLength = 3; du.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> ti = [dev newTextureWithDescriptor:di], tu = [dev newTextureWithDescriptor:du];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:ti atIndex:0]; [ce setTexture:tu atIndex:1];
            [ce dispatchThreads:MTLSizeMake(8, 8, 3) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:ti atIndex:0]; [re setFragmentTexture:tu atIndex:1];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2010_comp_write_2da_int_uint_and_frag_read", 4);
        }
    }

    // 2011: texture3d<float, access::read_write> in-place RMW
    {
        id<MTLComputePipelineState> cps = make_cps_w53(dev, lib, @"cs_rw_tex3d_inplace_w53");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_tex3d_rw_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (cps && pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor new];
            td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
            td.width = 4; td.height = 4; td.depth = 4; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t init_px[4*4*4*4];
            for (int z = 0; z < 4; ++z) for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
                int i = ((z*4+y)*4+x)*4;
                init_px[i+0] = (uint8_t)(x*60+20); init_px[i+1] = (uint8_t)(y*50+10); init_px[i+2] = (uint8_t)(z*55+30); init_px[i+3] = 255;
            }
            [tex replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:init_px bytesPerRow:16 bytesPerImage:64];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2011_comp_rw_tex3d_inplace_and_sample", 4);
        }
    }

    // 2012: texturecube<float, access::write> writing all 6 faces
    {
        id<MTLComputePipelineState> cps = make_cps_w53(dev, lib, @"cs_write_cube_w53");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_texcube_mip_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (cps && pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps]; [ce setTexture:tex atIndex:0];
            [ce dispatchThreads:MTLSizeMake(8, 8, 6) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2012_comp_write_texcube_6faces_and_sample", 4);
        }
    }

    // 2013: Sampler lodMinClamp=1, lodMaxClamp=2 on 5-mip distinct-colored texture
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex2d_grad_mip_w52", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
            td.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t mc[5][4] = {{230,40,40,255},{40,220,60,255},{40,80,235,255},{230,210,40,255},{210,50,220,255}};
            for (int m = 0; m < 5; ++m) {
                int sz = 16 >> m; uint8_t buf[16*16*4];
                for (int k = 0; k < sz*sz; ++k) memcpy(&buf[k*4], mc[m], 4);
                [tex replaceRegion:MTLRegionMake2D(0,0,sz,sz) mipmapLevel:m withBytes:buf bytesPerRow:sz*4];
            }
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            sd.mipFilter = MTLSamplerMipFilterNearest; sd.lodMinClamp = 1.0f; sd.lodMaxClamp = 2.0f;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0]; [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2013_frag_sampler_lod_min_max_clamp", 4);
        }
    }

    // 2014: Sampler ClampToBorderColor (TransparentBlack, OpaqueBlack, OpaqueWhite) + MirrorClampToEdge
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sampler_border_mirror_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[8*8*4];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int i = (y*8+x)*4; px[i+0]=(uint8_t)(x*30+30); px[i+1]=(uint8_t)(y*30+30); px[i+2]=180; px[i+3]=255;
            }
            [tex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:8*4];
            id<MTLSamplerState> smps[4];
            MTLSamplerBorderColor bcs[3] = { MTLSamplerBorderColorTransparentBlack, MTLSamplerBorderColorOpaqueBlack, MTLSamplerBorderColorOpaqueWhite };
            for (int k = 0; k < 4; ++k) {
                MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
                sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
                if (k < 3) { sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.borderColor = bcs[k]; }
                else { sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge; }
                smps[k] = [dev newSamplerStateWithDescriptor:sd];
            }
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:tex atIndex:0];
            for (int k = 0; k < 4; ++k) [re setFragmentSamplerState:smps[k] atIndex:k];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2014_frag_sampler_border_colors_and_mirror_clamp", 4);
        }
    }

    // 2015: Read UNORM 8/16-bit formats (R8Unorm, RG8Unorm, RGBA16Unorm, R16Unorm, RG16Unorm)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_5tex_norm_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA16Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatR16Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t4 = make_tex2d(dev, MTLPixelFormatRG16Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            uint8_t b0[64], b1[128]; uint16_t b2[256], b3[64], b4[128];
            for (int k = 0; k < 64; ++k) {
                b0[k] = (uint8_t)(k * 4);
                b1[k*2+0] = (uint8_t)(k * 3); b1[k*2+1] = (uint8_t)(255 - k * 3);
                b2[k*4+0] = (uint16_t)(k * 1000); b2[k*4+1] = (uint16_t)(65000 - k * 900); b2[k*4+2] = 32768; b2[k*4+3] = 65535;
                b3[k] = (uint16_t)(65535 - k * 1000);
                b4[k*2+0] = (uint16_t)(k * 900); b4[k*2+1] = (uint16_t)(10000 + k * 800);
            }
            [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b0 bytesPerRow:8];
            [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b1 bytesPerRow:16];
            [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b2 bytesPerRow:64];
            [t3 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b3 bytesPerRow:16];
            [t4 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b4 bytesPerRow:32];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentTexture:t0 atIndex:0]; [re setFragmentTexture:t1 atIndex:1]; [re setFragmentTexture:t2 atIndex:2];
            [re setFragmentTexture:t3 atIndex:3]; [re setFragmentTexture:t4 atIndex:4];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2015_frag_tex2d_read_unorm_8_16_formats", 4);
        }
    }

    // 2016: Read SNORM 8/16-bit formats (R8Snorm, RG8Snorm, RGBA8Snorm, R16Snorm, RGBA16Snorm)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_5tex_norm_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatR8Snorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatRG8Snorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t3 = make_tex2d(dev, MTLPixelFormatR16Snorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t4 = make_tex2d(dev, MTLPixelFormatRGBA16Snorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            int8_t b0[64], b1[128], b2[256]; int16_t b3[64], b4[256];
            for (int k = 0; k < 64; ++k) {
                b0[k] = (int8_t)(k * 3 - 96);
                b1[k*2+0] = (int8_t)(k * 2 - 64); b1[k*2+1] = (int8_t)(64 - k * 2);
                b2[k*4+0] = (int8_t)(k * 3 - 90); b2[k*4+1] = (int8_t)(90 - k * 3); b2[k*4+2] = 40; b2[k*4+3] = 127;
                b3[k] = (int16_t)(k * 900 - 28000);
                b4[k*4+0] = (int16_t)(k * 800 - 25000); b4[k*4+1] = (int16_t)(25000 - k * 800); b4[k*4+2] = 0; b4[k*4+3] = 32767;
            }
            [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b0 bytesPerRow:8];
            [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b1 bytesPerRow:16];
            [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b2 bytesPerRow:32];
            [t3 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b3 bytesPerRow:16];
            [t4 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:b4 bytesPerRow:64];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso];
            [re setFragmentTexture:t0 atIndex:0]; [re setFragmentTexture:t1 atIndex:1]; [re setFragmentTexture:t2 atIndex:2];
            [re setFragmentTexture:t3 atIndex:3]; [re setFragmentTexture:t4 atIndex:4];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2016_frag_tex2d_read_snorm_8_16_formats", 4);
        }
    }

    // 2017: Sample RGBA8Unorm_sRGB & BGRA8Unorm_sRGB (hardware sRGB decode)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, 8, 8, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[8*8*4];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int i = (y*8+x)*4; px[i+0]=(uint8_t)(x*32+16); px[i+1]=(uint8_t)(y*32+16); px[i+2]=128; px[i+3]=255;
            }
            [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
            [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setFragmentTexture:t0 atIndex:0]; [re setFragmentTexture:t1 atIndex:1];
            [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2017_frag_sample_rgba8_bgra8_srgb_decode", 4);
        }
    }

    // 2018: Render to RGBA8Unorm_sRGB & BGRA8Unorm_sRGB (hardware sRGB encode) + sample back
    {
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_srgb_grad_w53", MTLPixelFormatRGBA8Unorm_sRGB, nil, nil);
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_srgb_grad_w53", MTLPixelFormatBGRA8Unorm_sRGB, nil, nil);
        id<MTLRenderPipelineState> pc = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (p0 && p1 && pc) {
            id<MTLTexture> t0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm_sRGB, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatBGRA8Unorm_sRGB, W, H, MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead, 1, 1);
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp0.colorAttachments[0].texture = t0; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
            [e0 setRenderPipelineState:p0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e0 endEncoding];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t1; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:p1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            MTLRenderPassDescriptor *rpc = [MTLRenderPassDescriptor renderPassDescriptor];
            rpc.colorAttachments[0].texture = rt; rpc.colorAttachments[0].loadAction = MTLLoadActionClear; rpc.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> ec = [cb renderCommandEncoderWithDescriptor:rpc];
            [ec setRenderPipelineState:pc]; [ec setFragmentTexture:t0 atIndex:0]; [ec setFragmentTexture:t1 atIndex:1];
            [ec setFragmentSamplerState:smp atIndex:0];
            [ec drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [ec endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2018_rp_render_to_srgb_rgba8_bgra8_targets", 4);
        }
    }

    // 2019: UInt1010102Normalized, Int1010102Normalized, UChar4Normalized_BGRA vertex attrs
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt1010102Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUChar4Normalized_BGRA; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = 20; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_pack10_bgra_vattr_w53", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, vd, nil);
        if (pso) {
            struct { float x, y; uint32_t u10, s10; uint8_t b, g, r, a; } v[6] = {
                {-0.8f,-0.8f, (3u<<30)|(200u<<20)|(800u<<10)|900u, (1u<<30)|(100u<<20)|(300u<<10)|200u, 40,200,240,255},
                { 0.8f,-0.8f, (3u<<30)|(900u<<20)|(200u<<10)|100u, (1u<<30)|(400u<<20)|((-200&1023u)<<10)|100u, 240,120,40,255},
                {-0.8f, 0.8f, (3u<<30)|(500u<<20)|(900u<<10)|400u, (1u<<30)|((-100&1023u)<<20)|(400u<<10)|300u, 120,240,160,255},
                { 0.8f,-0.8f, (3u<<30)|(900u<<20)|(200u<<10)|100u, (1u<<30)|(400u<<20)|((-200&1023u)<<10)|100u, 240,120,40,255},
                { 0.8f, 0.8f, (3u<<30)|(700u<<20)|(600u<<10)|800u, (1u<<30)|(200u<<20)|(100u<<10)|400u, 200,80,220,255},
                {-0.8f, 0.8f, (3u<<30)|(500u<<20)|(900u<<10)|400u, (1u<<30)|((-100&1023u)<<20)|(400u<<10)|300u, 120,240,160,255},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2019_vert_1010102_and_bgra_norm_attrs", 4);
        }
    }

    // 2020: SourceAlphaSaturated + Min/Max blend ops
    {
        id<MTLRenderPipelineState> p_sat = make_pso(dev, lib, @"vs_fullscreen", @"fs_blend_const_revsub_w52", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
                d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
            });
        id<MTLRenderPipelineState> p_min = make_pso(dev, lib, @"vs_fullscreen", @"fs_srgb_grad_w53", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.colorAttachments[0].blendingEnabled = YES;
                d.colorAttachments[0].rgbBlendOperation = MTLBlendOperationMin;
                d.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
            });
        if (p_sat && p_min) {
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.4, 0.3, 0.5, 0.4);
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:p_sat]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re setRenderPipelineState:p_min]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2020_rp_blend_src_alpha_sat_and_min_max", 4);
        }
    }

    // 2021 & 2023: Interpolation qualifiers (flat, center_perspective, center_no_perspective) + [[position]].xyzw
    {
        float v[6 * 4] = {
            -0.8f,-0.8f, 0.1f, 1.0f,   0.8f,-0.8f, 0.9f, 1.0f,  -0.5f, 0.8f, 0.2f, 3.0f,
             0.8f,-0.8f, 0.9f, 1.0f,   0.5f, 0.8f, 0.8f, 3.0f,  -0.5f, 0.8f, 0.2f, 3.0f,
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        const char *fns[2] = { "fs_interp_qual_w53", "fs_frag_pos_xyzw_w53" };
        const char *nms[2] = { "2021_frag_interp_flat_persp_nopersp_trapezoid", "2023_frag_position_xyzw_inv_w" };
        for (int k = 0; k < 2; ++k) {
            id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_interp_qual_w53", [NSString stringWithUTF8String:fns[k]], MTLPixelFormatRGBA8Unorm, nil, nil);
            if (!pso) continue;
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, nms[k], 4);
        }
    }

    // 2022: [[front_facing]] with MTLCullModeNone on CW & CCW triangles
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_depth_clip_w52", @"fs_front_facing_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (pso) {
            float v[6 * 4] = {
                -0.75f,-0.5f,0,0,  -0.25f,-0.5f,0,0,  -0.5f, 0.5f,0,0, // CCW
                 0.25f,-0.5f,0,0,   0.5f,  0.5f,0,0,   0.75f,-0.5f,0,0, // CW
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setCullMode:MTLCullModeNone]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2022_frag_front_facing_cw_vs_ccw", 4);
        }
    }

    // 2024: [[depth(greater)]] conservative depth output vs existing depth=0.55
    {
        id<MTLRenderPipelineState> p_bg = make_pso(dev, lib, @"vs_depth_clip_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        id<MTLRenderPipelineState> p_gr = make_pso(dev, lib, @"vs_fullscreen", @"fs_depth_greater_w53", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        if (p_bg && p_gr) {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            float q[6*4] = { -1,-1,0.55f,0.2f, 1,-1,0.55f,0.2f, -1,1,0.55f,0.2f,  1,-1,0.55f,0.2f, 1,1,0.55f,0.2f, -1,1,0.55f,0.2f };
            id<MTLBuffer> qb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setDepthStencilState:dss];
            [re setRenderPipelineState:p_bg]; [re setVertexBuffer:qb offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re setRenderPipelineState:p_gr]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2024_frag_conservative_depth_greater", 4);
        }
    }

    // 2025: setDepthBias:slopeScale:clamp: resolving coplanar quads (z=0.5)
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_depth_clip_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) { d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; });
        if (pso) {
            MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
            dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
            id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
            float q1[6*4] = { -0.8f,-0.8f,0.5f,0.1f,  0.8f,-0.8f,0.5f,0.1f, -0.8f,0.8f,0.5f,0.1f,
                               0.8f,-0.8f,0.5f,0.1f,  0.8f, 0.8f,0.5f,0.1f, -0.8f,0.8f,0.5f,0.1f };
            float q2[6*4] = { -0.6f,-0.6f,0.5f,0.9f, -0.1f,-0.6f,0.5f,0.9f, -0.6f,0.6f,0.5f,0.9f,
                              -0.1f,-0.6f,0.5f,0.9f, -0.1f, 0.6f,0.5f,0.9f, -0.6f,0.6f,0.5f,0.9f };
            float q3[6*4] = {  0.1f,-0.6f,0.5f,0.8f,  0.6f,-0.6f,0.5f,0.8f,  0.1f,0.6f,0.5f,0.8f,
                               0.6f,-0.6f,0.5f,0.8f,  0.6f, 0.6f,0.5f,0.8f,  0.1f,0.6f,0.5f,0.8f };
            id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b3 = [dev newBufferWithBytes:q3 length:sizeof(q3) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:pso]; [re setDepthStencilState:dss];
            [re setDepthBias:0.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [re setDepthBias:-100.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b2 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // closer -> visible
            [re setDepthBias:100.0f slopeScale:0.0f clamp:0.0f]; [re setVertexBuffer:b3 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; // farther -> occluded
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2025_rp_depth_bias_neg_vs_pos_coplanar", 4);
        }
    }

    // 2026: Depth32Float_Stencil8 combined loadActionLoad across 2 passes
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_depth_clip_w52", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil,
            ^(MTLRenderPipelineDescriptor *d) {
                d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
                d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            });
        if (pso) {
            MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
            d1.depthCompareFunction = MTLCompareFunctionLess; d1.depthWriteEnabled = YES;
            d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
            d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
            d1.backFaceStencil = d1.frontFaceStencil;
            MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
            d2.depthCompareFunction = MTLCompareFunctionLess; d2.depthWriteEnabled = YES;
            d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
            d2.backFaceStencil = d2.frontFaceStencil;
            id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:d1];
            id<MTLDepthStencilState> s2 = [dev newDepthStencilStateWithDescriptor:d2];
            float q1[6*4] = { -0.8f,-0.8f,0.6f,0.2f,  0.3f,-0.8f,0.6f,0.2f, -0.8f,0.8f,0.6f,0.2f,
                               0.3f,-0.8f,0.6f,0.2f,  0.3f, 0.8f,0.6f,0.2f, -0.8f,0.8f,0.6f,0.2f };
            float q2[6*4] = { -0.5f,-0.5f,0.4f,0.95f, 0.8f,-0.5f,0.4f,0.95f, -0.5f,0.5f,0.4f,0.95f,
                               0.8f,-0.5f,0.4f,0.95f, 0.8f, 0.5f,0.4f,0.95f, -0.5f,0.5f,0.4f,0.95f };
            id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
            id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp1.depthAttachment.texture = ds; rp1.depthAttachment.loadAction = MTLLoadActionClear; rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
            rp1.stencilAttachment.texture = ds; rp1.stencilAttachment.loadAction = MTLLoadActionClear; rp1.stencilAttachment.storeAction = MTLStoreActionStore; rp1.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:s1]; [e1 setStencilReferenceValue:7];
            [e1 setVertexBuffer:b1 offset:0 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp2.depthAttachment.texture = ds; rp2.depthAttachment.loadAction = MTLLoadActionLoad; rp2.depthAttachment.storeAction = MTLStoreActionStore;
            rp2.stencilAttachment.texture = ds; rp2.stencilAttachment.loadAction = MTLLoadActionLoad; rp2.stencilAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:s2]; [e2 setStencilReferenceValue:7];
            [e2 setVertexBuffer:b2 offset:0 atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2026_rp_d32f_s8_combined_load_action_load", 4);
        }
    }

    // 2027: Blit buf<->tex RGBA16Float with non-zero offset & bytesPerRow padding
    {
        id<MTLTexture> tex = make_tex2d(dev, MTLPixelFormatRGBA16Float, 4, 4, MTLTextureUsageShaderRead, 1, 1);
        id<MTLBuffer> src = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> dst = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(src.contents, 0, 256); memset(dst.contents, 0, 256);
        uint16_t *sp = (uint16_t *)((uint8_t *)src.contents + 16); // offset 16, row pitch 48 bytes (24 u16s, 16 used + 8 pad)
        for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
            uint16_t *p = sp + y * 24 + x * 4;
            p[0] = (uint16_t)(0x3C00 + x * 0x100); p[1] = (uint16_t)(0x3800 + y * 0x100);
            p[2] = 0x4000; p[3] = 0x3C00;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:src sourceOffset:16 sourceBytesPerRow:48 sourceBytesPerImage:192 sourceSize:MTLSizeMake(4,4,1)
                 toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,4,1)
                   toBuffer:dst destinationOffset:32 destinationBytesPerRow:32 destinationBytesPerImage:128];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2027_blit_buf_tex_rgba16f_offset_padded_row", dst, 40);
    }

    // 2028: E2E HDR procedural -> 2-pass separable Gaussian blur -> Bloom composite + vignette + gamma
    {
        id<MTLComputePipelineState> c_gen = make_cps_w53(dev, lib, @"cs_hdr_gen_w53");
        id<MTLComputePipelineState> c_blr = make_cps_w53(dev, lib, @"cs_blur_sep_w53");
        id<MTLRenderPipelineState> p_cmp = make_pso(dev, lib, @"vs_fullscreen", @"fs_bloom_comp_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        if (c_gen && c_blr && p_cmp) {
            id<MTLTexture> hdr = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite, 1, 1);
            id<MTLTexture> tmp = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite, 1, 1);
            id<MTLTexture> blm = make_tex2d(dev, MTLPixelFormatRGBA16Float, 32, 32, MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite, 1, 1);
            id<MTLTexture> rt  = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
            uint32_t h1 = 1u, h0 = 0u;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:c_gen]; [ce setTexture:hdr atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce setComputePipelineState:c_blr]; [ce setTexture:hdr atIndex:0]; [ce setTexture:tmp atIndex:1];
            [ce setBytes:&h1 length:4 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce setTexture:tmp atIndex:0]; [ce setTexture:blm atIndex:1];
            [ce setBytes:&h0 length:4 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setRenderPipelineState:p_cmp]; [re setFragmentTexture:hdr atIndex:0]; [re setFragmentTexture:blm atIndex:1];
            [re setFragmentSamplerState:smp atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "2028_e2e_hdr_separable_blur_bloom_vignette", 4);
        }
    }
}
