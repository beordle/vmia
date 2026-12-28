// Wave 19 differential tests: Tests 629..668 (+40 tests -> 680 total!)
// Included directly by runner.m

static void run_wave19_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                             id<MTLLibrary> lib, const char *out_dir,
                             const char *w_filter) {
    id<MTLFunction> vs_fsq = [lib newFunctionWithName:@"vs_fullscreen"];

    #define RUN_FSQ_W19(NAME, FNAME, BIND_BLOCK) do { \
        if (!w_filter || strstr(NAME, w_filter)) { \
            id<MTLFunction> fn = [lib newFunctionWithName:@FNAME]; \
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new]; \
            rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = fn; \
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; \
            id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil]; \
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO]; \
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; \
            id<MTLTexture> rt = [dev newTextureWithDescriptor:td]; \
            id<MTLCommandBuffer> cb = [queue commandBuffer]; \
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor]; \
            rp.colorAttachments[0].texture = rt; \
            rp.colorAttachments[0].loadAction = MTLLoadActionClear; \
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1); \
            rp.colorAttachments[0].storeAction = MTLStoreActionStore; \
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp]; \
            [enc setRenderPipelineState:pso]; \
            BIND_BLOCK \
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; \
            [enc endEncoding]; \
            [cb commit]; [cb waitUntilCompleted]; \
            dump_tex2d_rgba8(out_dir, NAME, rt, (uint32_t)W, (uint32_t)H); \
        } \
    } while (0)

    // ---- 629..637: Fragment math, bitops, pack/unpack, mat4, struct ref helpers ----
    RUN_FSQ_W19("629_frag_frexp_ldexp_modf",      "fs_frexp_ldexp_modf_w19",    {});
    RUN_FSQ_W19("630_frag_hadd_rhadd_absdiff_sat", "fs_hadd_sat_w19",           {});
    RUN_FSQ_W19("631_frag_short_ushort_bitops",   "fs_u16_bitops_w19",          {});
    RUN_FSQ_W19("632_frag_extract_insert_bits_signed", "fs_bitfield_signed_w19",{});
    RUN_FSQ_W19("633_frag_pack_unpack_all_snorm_unorm", "fs_pack_unpack_all_w19",{});
    RUN_FSQ_W19("634_frag_max3_min3_median3_int_half", "fs_min3_max3_med3_w19", {});
    RUN_FSQ_W19("635_frag_log10_exp10_fmod_step", "fs_log10_exp10_fmod_w19",    {});
    RUN_FSQ_W19("636_frag_mat4x4_inv_det_and_outer", "fs_mat4_ops_w19",         {});
    RUN_FSQ_W19("637_frag_struct_return_and_inout_ref", "fs_struct_ref_helper_w19", {});

    // ---- 638: Nested struct + array inside constant buffer ----
    if (!w_filter || strstr("638_frag_nested_struct_const_buf", w_filter)) {
        typedef struct {
            float tint[4];
            float scale;
            uint32_t mode;
            float bias[2];
        } InnerHostW19;
        typedef struct {
            InnerHostW19 items[4];
            float global_offset[4];
        } OuterHostW19;
        OuterHostW19 u = {
            .items = {
                {{0.8f, 0.2f, 0.1f, 1.0f}, 0.9f, 1u, {0.05f, 0.02f}},
                {{0.2f, 0.8f, 0.3f, 1.0f}, 0.7f, 2u, {0.02f, 0.08f}},
                {{0.1f, 0.3f, 0.9f, 1.0f}, 0.8f, 3u, {0.04f, 0.04f}},
                {{0.7f, 0.7f, 0.2f, 1.0f}, 0.6f, 4u, {0.06f, 0.01f}},
            },
            .global_offset = {0.05f, 0.05f, 0.05f, 0.0f},
        };
        id<MTLBuffer> ubo = [dev newBufferWithBytes:&u length:sizeof(u) options:MTLResourceStorageModeShared];
        RUN_FSQ_W19("638_frag_nested_struct_const_buf", "fs_nested_cbuf_w19", {
            [enc setFragmentBuffer:ubo offset:0 atIndex:0];
        });
    }

    // ---- 639: depthcube sample_compare across 6 faces ----
    if (!w_filter || strstr("639_tex_cube_depth_sample_cmp", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> dc = [dev newTextureWithDescriptor:td];
        float px[16 * 16];
        for (uint32_t f = 0; f < 6; ++f) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x)
                    px[y * 16 + x] = (f % 2 == 0) ? (x < 8 ? 0.25f : 0.75f) : (y < 8 ? 0.75f : 0.25f);
            [dc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("639_tex_cube_depth_sample_cmp", "fs_depth_cube_cmp_w19", {
            [enc setFragmentTexture:dc atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 640: texturecube gather across 6 faces ----
    if (!w_filter || strstr("640_tex_cube_gather_all_faces", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tc = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (uint32_t f = 0; f < 6; ++f) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t i = (y * 16 + x) * 4;
                    px[i + 0] = (uint8_t)(40 + f * 35);
                    px[i + 1] = (uint8_t)(20 + x * 14);
                    px[i + 2] = (uint8_t)(20 + y * 14);
                    px[i + 3] = 255;
                }
            [tc replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("640_tex_cube_gather_all_faces", "fs_cube_gather_w19", {
            [enc setFragmentTexture:tc atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 641: depth2d gather_compare with offset ----
    if (!w_filter || strstr("641_tex_2d_depth_gather_cmp", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:td];
        float px[16 * 16];
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x)
                px[y * 16 + x] = ((x + y) % 4 < 2) ? 0.3f : 0.8f;
        [dt replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("641_tex_2d_depth_gather_cmp", "fs_depth_2d_gather_cmp_w19", {
            [enc setFragmentTexture:dt atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 642: texture3d sample with explicit level(lod) & int3 ConstOffset ----
    if (!w_filter || strstr("642_tex_3d_sample_lod_and_offset", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8; td.mipmapLevelCount = 2;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        uint8_t m0[8 * 8 * 8 * 4];
        for (uint32_t z = 0; z < 8; ++z)
            for (uint32_t y = 0; y < 8; ++y)
                for (uint32_t x = 0; x < 8; ++x) {
                    uint32_t i = ((z * 8 + y) * 8 + x) * 4;
                    m0[i + 0] = (uint8_t)(x * 32 + 16);
                    m0[i + 1] = (uint8_t)(y * 32 + 16);
                    m0[i + 2] = (uint8_t)(z * 32 + 16);
                    m0[i + 3] = 255;
                }
        [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0 withBytes:m0 bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        uint8_t m1[4 * 4 * 4 * 4];
        for (uint32_t z = 0; z < 4; ++z)
            for (uint32_t y = 0; y < 4; ++y)
                for (uint32_t x = 0; x < 4; ++x) {
                    uint32_t i = ((z * 4 + y) * 4 + x) * 4;
                    m1[i + 0] = (uint8_t)(255 - x * 64);
                    m1[i + 1] = (uint8_t)(y * 64 + 32);
                    m1[i + 2] = (uint8_t)(z * 64 + 32);
                    m1[i + 3] = 255;
                }
        [t3 replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 4) mipmapLevel:1 slice:0 withBytes:m1 bytesPerRow:4 * 4 bytesPerImage:4 * 4 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeRepeat;
        sd.tAddressMode = MTLSamplerAddressModeRepeat;
        sd.rAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("642_tex_3d_sample_lod_and_offset", "fs_sample_3d_lod_off_w19", {
            [enc setFragmentTexture:t3 atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 643: texture1d_array sample with repeat/mirror sampler ----
    if (!w_filter || strstr("643_tex_1d_array_sample_linear_wrap", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1da = [dev newTextureWithDescriptor:td];
        uint8_t row[16 * 4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t x = 0; x < 16; ++x) {
                row[x * 4 + 0] = (uint8_t)(x * 16 + sl * 10);
                row[x * 4 + 1] = (uint8_t)(255 - x * 15);
                row[x * 4 + 2] = (uint8_t)(40 + sl * 60);
                row[x * 4 + 3] = 255;
            }
            [t1da replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:sl withBytes:row bytesPerRow:0 bytesPerImage:0];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeMirrorRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("643_tex_1d_array_sample_linear_wrap", "fs_sample_1da_w19", {
            [enc setFragmentTexture:t1da atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 644: texture2d<uint/int, access::read_write> in-place compute RMW ----
    if (!w_filter || strstr("644_tex_2d_rw_uint_sint_inplace", w_filter)) {
        MTLTextureDescriptor *tdu = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:32 height:32 mipmapped:NO];
        tdu.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        tdu.storageMode = MTLStorageModeShared;
        id<MTLTexture> tu = [dev newTextureWithDescriptor:tdu];
        MTLTextureDescriptor *tds = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG32Sint width:32 height:32 mipmapped:NO];
        tds.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        tds.storageMode = MTLStorageModeShared;
        id<MTLTexture> ts = [dev newTextureWithDescriptor:tds];
        uint32_t initu[32 * 32];
        int32_t inits[32 * 32 * 2];
        for (uint32_t y = 0; y < 32; ++y)
            for (uint32_t x = 0; x < 32; ++x) {
                initu[y * 32 + x] = y * 5u + 10u;
                inits[(y * 32 + x) * 2 + 0] = (int32_t)(y * 3) - 20;
                inits[(y * 32 + x) * 2 + 1] = (int32_t)(x * 3) - 60;
            }
        [tu replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:initu bytesPerRow:32 * 4];
        [ts replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:inits bytesPerRow:32 * 8];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_rw_tex_uint_sint_w19"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setTexture:tu atIndex:0];
        [ce setTexture:ts atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W19("644_tex_2d_rw_uint_sint_inplace", "fs_read_rw_uint_sint_w19", {
            [enc setFragmentTexture:tu atIndex:0];
            [enc setFragmentTexture:ts atIndex:1];
        });
    }

    // ---- 645: texture2d_array<uint> write in compute + read in fragment ----
    if (!w_filter || strstr("645_tex_2d_array_rw_uint_compute", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_write_2da_uint_w19"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setTexture:t atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 4) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W19("645_tex_2d_array_rw_uint_compute", "fs_read_2da_uint_w19", {
            [enc setFragmentTexture:t atIndex:0];
        });
    }

    // ---- 646: RGBA16Unorm & RG16Unorm render target + sample ----
    if (!w_filter || strstr("646_tex_rgba16unorm_rg16unorm_rt", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm width:32 height:32 mipmapped:NO];
        td0.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm width:32 height:32 mipmapped:NO];
        td1.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        id<MTLFunction> fs_w = [lib newFunctionWithName:@"fs_write_16u_rt_w19"];
        MTLRenderPipelineDescriptor *rpd0 = [MTLRenderPipelineDescriptor new];
        rpd0.vertexFunction = vs_fsq; rpd0.fragmentFunction = fs_w; rpd0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Unorm;
        id<MTLRenderPipelineState> pso0 = [dev newRenderPipelineStateWithDescriptor:rpd0 error:nil];
        MTLRenderPipelineDescriptor *rpd1 = [MTLRenderPipelineDescriptor new];
        rpd1.vertexFunction = vs_fsq; rpd1.fragmentFunction = fs_w; rpd1.colorAttachments[0].pixelFormat = MTLPixelFormatRG16Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:rpd1 error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = t0; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso0]; [e0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e0 endEncoding];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = t1; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("646_tex_rgba16unorm_rg16unorm_rt", "fs_sample_two_norm16_w19", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 647: RGBA16Snorm & RG16Snorm upload + sample ----
    if (!w_filter || strstr("647_tex_rgba16snorm_rg16snorm_sample", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Snorm width:16 height:16 mipmapped:NO];
        td0.usage = MTLTextureUsageShaderRead; td0.storageMode = MTLStorageModeShared;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Snorm width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead; td1.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        int16_t p0[16 * 16 * 4], p1[16 * 16 * 2];
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                uint32_t idx = y * 16 + x;
                p0[idx * 4 + 0] = (int16_t)((int)x * 4000 - 30000);
                p0[idx * 4 + 1] = (int16_t)((int)y * 4000 - 30000);
                p0[idx * 4 + 2] = (int16_t)(((int)x - (int)y) * 2000);
                p0[idx * 4 + 3] = 32767;
                p1[idx * 2 + 0] = (int16_t)(30000 - (int)x * 4000);
                p1[idx * 2 + 1] = (int16_t)((int)y * 4000 - 30000);
            }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p0 bytesPerRow:16 * 8];
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:16 * 4];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("647_tex_rgba16snorm_rg16snorm_sample", "fs_sample_two_snorm16_w19", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 648: RGB10A2Uint + R16Uint + R16Sint upload + read ----
    if (!w_filter || strstr("648_tex_rgb10a2uint_r16uint_r16sint", w_filter)) {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Uint width:16 height:16 mipmapped:NO];
        td0.usage = MTLTextureUsageShaderRead; td0.storageMode = MTLStorageModeShared;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Uint width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead; td1.storageMode = MTLStorageModeShared;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Sint width:16 height:16 mipmapped:NO];
        td2.usage = MTLTextureUsageShaderRead; td2.storageMode = MTLStorageModeShared;
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:td2];
        uint32_t p0[16 * 16]; uint16_t p1[16 * 16]; int16_t p2[16 * 16];
        for (uint32_t y = 0; y < 16; ++y)
            for (uint32_t x = 0; x < 16; ++x) {
                uint32_t idx = y * 16 + x;
                uint32_t r = x * 64u + 30u, g = y * 64u + 30u, b = ((x ^ y) * 60u + 20u) & 1023u, a = (x + y) & 3u;
                p0[idx] = (r & 1023u) | ((g & 1023u) << 10) | ((b & 1023u) << 20) | ((a & 3u) << 30);
                p1[idx] = (uint16_t)(idx * 250u + 100u);
                p2[idx] = (int16_t)((int)idx * 240 - 30000);
            }
        [t0 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p0 bytesPerRow:16 * 4];
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:16 * 2];
        [t2 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:p2 bytesPerRow:16 * 2];
        RUN_FSQ_W19("648_tex_rgb10a2uint_r16uint_r16sint", "fs_read_int_fmts_w19", {
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentTexture:t2 atIndex:2];
        });
    }

    // ---- 649: Blit copyFromBuffer -> 3D texture -> copyFromTexture -> buffer ----
    if (!w_filter || strstr("649_blit_copy_buf_to_tex3d_and_back", w_filter)) {
        uint32_t src_px[4 * 4 * 4];
        for (uint32_t i = 0; i < 64; ++i) src_px[i] = 0xFF000000u | (i * 0x010305u);
        id<MTLBuffer> bsrc = [dev newBufferWithBytes:src_px length:sizeof(src_px) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bdst = [dev newBufferWithLength:sizeof(src_px) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 4; td.height = 4; td.depth = 4;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:bsrc sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64
                sourceSize:MTLSizeMake(4, 4, 4) toTexture:t3 destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl copyFromTexture:t3 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(4, 4, 4) toBuffer:bdst destinationOffset:0
          destinationBytesPerRow:16 destinationBytesPerImage:64];
        [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "649_blit_copy_buf_to_tex3d_and_back", bdst, 64);
    }

    // ---- 650: Blit copyFromTexture slice-to-slice within texture2d_array ----
    if (!w_filter || strstr("650_blit_copy_tex2da_slice_to_slice", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16 * 16 * 4];
        for (uint32_t sl = 0; sl < 4; ++sl) {
            for (uint32_t y = 0; y < 16; ++y)
                for (uint32_t x = 0; x < 16; ++x) {
                    uint32_t i = (y * 16 + x) * 4;
                    px[i + 0] = (sl == 0) ? (uint8_t)(x * 16) : (uint8_t)(sl * 60);
                    px[i + 1] = (sl == 1) ? (uint8_t)(y * 16) : (uint8_t)(240 - sl * 50);
                    px[i + 2] = (uint8_t)(30 + sl * 55);
                    px[i + 3] = 255;
                }
            [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(2, 2, 0) sourceSize:MTLSizeMake(12, 12, 1)
                  toTexture:t destinationSlice:2 destinationLevel:0 destinationOrigin:MTLOriginMake(2, 2, 0)];
        [bl copyFromTexture:t sourceSlice:1 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(16, 16, 1)
                  toTexture:t destinationSlice:3 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("650_blit_copy_tex2da_slice_to_slice", "fs_sample_2da_4slices_w19", {
            [enc setFragmentTexture:t atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 651: Blit fillBuffer unaligned ranges + copyFromBuffer with non-zero offsets ----
    if (!w_filter || strstr("651_blit_fill_buf_unaligned_copy", w_filter)) {
        id<MTLBuffer> b0 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0x11, 256);
        memset(b1.contents, 0x22, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:b0 range:NSMakeRange(3, 19) value:0xA5];
        [bl fillBuffer:b0 range:NSMakeRange(37, 41) value:0x5A];
        [bl fillBuffer:b0 range:NSMakeRange(101, 29) value:0xC3];
        [bl copyFromBuffer:b0 sourceOffset:1 toBuffer:b1 destinationOffset:5 size:140];
        [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "651_blit_fill_buf_unaligned_copy", b1, 64);
    }

    // ---- 652: Texture queries on texture1d, texture1d_array, depth2d_array, depthcube ----
    if (!w_filter || strstr("652_tex_query_1d_depth_cube_dims", w_filter)) {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm; d1.width = 48; d1.height = 1; d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1d = [dev newTextureWithDescriptor:d1];
        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatRGBA8Unorm; d1a.width = 32; d1a.height = 1; d1a.arrayLength = 5; d1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1da = [dev newTextureWithDescriptor:d1a];
        MTLTextureDescriptor *dd2a = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:16 height:24 mipmapped:NO];
        dd2a.textureType = MTLTextureType2DArray; dd2a.arrayLength = 3; dd2a.mipmapLevelCount = 3; dd2a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> d2da = [dev newTextureWithDescriptor:dd2a];
        MTLTextureDescriptor *ddc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:YES];
        ddc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dcb = [dev newTextureWithDescriptor:ddc];
        RUN_FSQ_W19("652_tex_query_1d_depth_cube_dims", "fs_query_dims_all_w19", {
            [enc setFragmentTexture:t1d atIndex:0];
            [enc setFragmentTexture:t1da atIndex:1];
            [enc setFragmentTexture:d2da atIndex:2];
            [enc setFragmentTexture:dcb atIndex:3];
        });
    }

    // ---- 653: Vertex format Int1010102Normalized & UInt1010102Normalized ----
    if (!w_filter || strstr("653_vtx_format_int1010102_norm", w_filter)) {
        uint32_t (^pack_sn10)(int, int, int, int) = ^uint32_t(int x, int y, int z, int w) {
            return ((uint32_t)(x & 1023)) | (((uint32_t)(y & 1023)) << 10) |
                   (((uint32_t)(z & 1023)) << 20) | (((uint32_t)(w & 3)) << 30);
        };
        uint32_t (^pack_un10)(uint32_t, uint32_t, uint32_t, uint32_t) = ^uint32_t(uint32_t x, uint32_t y, uint32_t z, uint32_t w) {
            return (x & 1023u) | ((y & 1023u) << 10) | ((z & 1023u) << 20) | ((w & 3u) << 30);
        };
        typedef struct { float pos[2]; uint32_t sn; uint32_t un; } V10;
        V10 verts[6] = {
            {{-0.9f, -0.9f}, pack_sn10(-511,  511,    0, 1), pack_un10(1023,  200,  100, 3)},
            {{ 0.9f, -0.9f}, pack_sn10( 511, -511,  255, 1), pack_un10( 200, 1023,  300, 3)},
            {{ 0.9f,  0.9f}, pack_sn10(   0,  255,  511, 1), pack_un10( 100,  300, 1023, 3)},
            {{-0.9f, -0.9f}, pack_sn10(-511,  511,    0, 1), pack_un10(1023,  200,  100, 3)},
            {{ 0.9f,  0.9f}, pack_sn10(   0,  255,  511, 1), pack_un10( 100,  300, 1023, 3)},
            {{-0.9f,  0.9f}, pack_sn10( 255,  255, -511, 1), pack_un10( 800,  800,  200, 3)},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatInt1010102Normalized; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(V10);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_1010102_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "653_vtx_format_int1010102_norm", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 654: Vertex format Short2Normalized, UShort4Normalized, Half3 ----
    if (!w_filter || strstr("654_vtx_format_short2n_ushort4n_half3", w_filter)) {
        typedef struct { int16_t p[2]; uint16_t u4[4]; uint16_t h3[4]; } VM;
        // half: 0.25=0x3400, 0.5=0x3800, 0.75=0x3A00, 1.0=0x3C00
        VM verts[6] = {
            {{-29000, -29000}, {65535, 10000, 10000, 65535}, {0x3C00, 0x3400, 0x3400, 0}},
            {{ 29000, -29000}, {10000, 65535, 10000, 65535}, {0x3400, 0x3C00, 0x3800, 0}},
            {{ 29000,  29000}, {10000, 10000, 65535, 65535}, {0x3400, 0x3800, 0x3C00, 0}},
            {{-29000, -29000}, {65535, 10000, 10000, 65535}, {0x3C00, 0x3400, 0x3400, 0}},
            {{ 29000,  29000}, {10000, 10000, 65535, 65535}, {0x3400, 0x3800, 0x3C00, 0}},
            {{-29000,  29000}, {50000, 50000, 15000, 65535}, {0x3A00, 0x3A00, 0x3400, 0}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatShort2Normalized; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 4; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatHalf3; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VM);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_vfmt_mixed_norm_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "654_vtx_format_short2n_ushort4n_half3", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 655: TriangleStrip with uint16 0xFFFF & uint32 0xFFFFFFFF primitive restart ----
    if (!w_filter || strstr("655_vtx_tri_strip_prim_restart_u16_u32", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 verts[8] = {
            // Strip 0 (left quad, red)
            {{-0.85f, -0.7f, 0}, {0.9f, 0.2f, 0.2f, 1}},
            {{-0.15f, -0.7f, 0}, {0.9f, 0.3f, 0.2f, 1}},
            {{-0.85f,  0.7f, 0}, {0.9f, 0.2f, 0.4f, 1}},
            {{-0.15f,  0.7f, 0}, {0.9f, 0.4f, 0.3f, 1}},
            // Strip 1 (right quad, blue)
            {{ 0.15f, -0.7f, 0}, {0.2f, 0.3f, 0.9f, 1}},
            {{ 0.85f, -0.7f, 0}, {0.2f, 0.5f, 0.9f, 1}},
            {{ 0.15f,  0.7f, 0}, {0.3f, 0.4f, 0.9f, 1}},
            {{ 0.85f,  0.7f, 0}, {0.2f, 0.7f, 0.9f, 1}},
        };
        uint16_t idx16[9] = {0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7};
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd; rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "655_vtx_tri_strip_prim_restart_u16_u32", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 656: LineStrip + Point list in single render pass ----
    if (!w_filter || strstr("656_vtx_line_strip_and_point_list", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 lines[5] = {
            {{-0.6875f, -0.6875f, 0}, {1, 0.2f, 0.2f, 1}},
            {{ 0.6875f, -0.6875f, 0}, {0.2f, 1, 0.2f, 1}},
            {{ 0.6875f,  0.6875f, 0}, {0.2f, 0.2f, 1, 1}},
            {{-0.6875f,  0.6875f, 0}, {1, 1, 0.2f, 1}},
            {{-0.6875f, -0.6875f, 0}, {1, 0.2f, 0.2f, 1}},
        };
        VP3 pts[4] = {
            {{-0.35f, -0.35f, 0}, {1, 0.5f, 0, 1}},
            {{ 0.35f, -0.35f, 0}, {0, 1, 0.5f, 1}},
            {{ 0.35f,  0.35f, 0}, {0.5f, 0, 1, 1}},
            {{-0.35f,  0.35f, 0}, {1, 1, 1, 1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpdL = [MTLRenderPipelineDescriptor new];
        rpdL.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpdL.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpdL.vertexDescriptor = vd; rpdL.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoL = [dev newRenderPipelineStateWithDescriptor:rpdL error:nil];
        MTLRenderPipelineDescriptor *rpdP = [MTLRenderPipelineDescriptor new];
        rpdP.vertexFunction = [lib newFunctionWithName:@"vs_pt_col_w19"];
        rpdP.fragmentFunction = [lib newFunctionWithName:@"fs_pt_col_w19"];
        rpdP.vertexDescriptor = vd; rpdP.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoP = [dev newRenderPipelineStateWithDescriptor:rpdP error:nil];
        id<MTLBuffer> vbl = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbp = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:psoL]; [enc setVertexBuffer:vbl offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:5];
        [enc setRenderPipelineState:psoP]; [enc setVertexBuffer:vbp offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:4];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "656_vtx_line_strip_and_point_list", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 657: BlendFactor BlendColor / OneMinusBlendColor / BlendAlpha / OneMinusBlendAlpha ----
    if (!w_filter || strstr("657_rp_blend_const_color_alpha_all", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q1[6] = {
            {{-0.9f,-0.9f,0},{0.8f,0.6f,0.4f,1}}, {{ 0.0f,-0.9f,0},{0.8f,0.6f,0.4f,1}}, {{ 0.0f, 0.9f,0},{0.8f,0.6f,0.4f,1}},
            {{-0.9f,-0.9f,0},{0.8f,0.6f,0.4f,1}}, {{ 0.0f, 0.9f,0},{0.8f,0.6f,0.4f,1}}, {{-0.9f, 0.9f,0},{0.8f,0.6f,0.4f,1}},
        };
        VP3 q2[6] = {
            {{ 0.0f,-0.9f,0},{0.3f,0.7f,0.9f,1}}, {{ 0.9f,-0.9f,0},{0.3f,0.7f,0.9f,1}}, {{ 0.9f, 0.9f,0},{0.3f,0.7f,0.9f,1}},
            {{ 0.0f,-0.9f,0},{0.3f,0.7f,0.9f,1}}, {{ 0.9f, 0.9f,0},{0.3f,0.7f,0.9f,1}}, {{ 0.0f, 0.9f,0},{0.3f,0.7f,0.9f,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *r1 = [MTLRenderPipelineDescriptor new];
        r1.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        r1.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        r1.vertexDescriptor = vd; r1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        r1.colorAttachments[0].blendingEnabled = YES;
        r1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        r1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:r1 error:nil];
        MTLRenderPipelineDescriptor *r2 = [MTLRenderPipelineDescriptor new];
        r2.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        r2.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        r2.vertexDescriptor = vd; r2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        r2.colorAttachments[0].blendingEnabled = YES;
        r2.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendAlpha;
        r2.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:r2 error:nil];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.2, 0.3, 0.8, 1.0);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setBlendColorRed:0.75f green:0.5f blue:0.25f alpha:0.6f];
        [enc setRenderPipelineState:pso1]; [enc setVertexBuffer:b1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:pso2]; [enc setVertexBuffer:b2 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "657_rp_blend_const_color_alpha_all", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 658: 2-MRT with distinct writeMask per attachment ----
    if (!w_filter || strstr("658_rp_color_write_mask_per_mrt", w_filter)) {
        id<MTLTexture> rt0 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt1 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq;
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt2_mask_w19"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskBlue;
        rpd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.colorAttachments[1].writeMask = MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt0; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.4, 0.1, 1.0);
        rp.colorAttachments[1].texture = rt1; rp.colorAttachments[1].loadAction = MTLLoadActionClear; rp.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp.colorAttachments[1].clearColor = MTLClearColorMake(0.3, 0.1, 0.2, 0.2);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("658_rp_color_write_mask_per_mrt", "fs_mrt2_combine_w19", {
            [enc setFragmentTexture:rt0 atIndex:0];
            [enc setFragmentTexture:rt1 atIndex:1];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    // ---- 659: setDepthBias:slopeScale:clamp: separating two coplanar tilted quads ----
    if (!w_filter || strstr("659_rp_depth_bias_slope_clamp", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q1[6] = {
            {{-0.8f,-0.8f,0.2f},{0.9f,0.2f,0.2f,1}}, {{ 0.8f,-0.8f,0.8f},{0.9f,0.2f,0.2f,1}}, {{ 0.8f, 0.8f,0.8f},{0.9f,0.2f,0.2f,1}},
            {{-0.8f,-0.8f,0.2f},{0.9f,0.2f,0.2f,1}}, {{ 0.8f, 0.8f,0.8f},{0.9f,0.2f,0.2f,1}}, {{-0.8f, 0.8f,0.2f},{0.9f,0.2f,0.2f,1}},
        };
        VP3 q2[6] = {
            {{-0.5f,-0.5f,0.3125f},{0.2f,0.9f,0.3f,1}}, {{ 0.5f,-0.5f,0.6875f},{0.2f,0.9f,0.3f,1}}, {{ 0.5f, 0.5f,0.6875f},{0.2f,0.9f,0.3f,1}},
            {{-0.5f,-0.5f,0.3125f},{0.2f,0.9f,0.3f,1}}, {{ 0.5f, 0.5f,0.6875f},{0.2f,0.9f,0.3f,1}}, {{-0.5f, 0.5f,0.3125f},{0.2f,0.9f,0.3f,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:q1 length:sizeof(q1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:q2 length:sizeof(q2) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1.0);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBuffer:b1 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Pull coplanar q2 closer via negative depth bias so green cleanly wins
        [enc setDepthBias:-20.0f slopeScale:-4.0f clamp:0.0f];
        [enc setVertexBuffer:b2 offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "659_rp_depth_bias_slope_clamp", rt, (uint32_t)W, (uint32_t)H);
    }

    // ---- 660: Viewport custom depth range [0.2, 0.8] verified via depth readback ----
    if (!w_filter || strstr("660_rp_viewport_depth_range_02_08", w_filter)) {
        typedef struct { float p[3]; float c[4]; } VP3;
        VP3 q[6] = {
            {{-1,-1,0.0f},{1,1,1,1}}, {{ 1,-1,1.0f},{1,1,1,1}}, {{ 1, 1,1.0f},{1,1,1,1}},
            {{-1,-1,0.0f},{1,1,1,1}}, {{ 1, 1,1.0f},{1,1,1,1}}, {{-1, 1,0.0f},{1,1,1,1}},
        };
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 12; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VP3);
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos3_col_w19"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_vcol_w16"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLTexture> ctmp = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = make_rpd_clear(ctmp, 0, 0, 0, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.clearDepth = 1.0; rp.depthAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setViewport:(MTLViewport){0, 0, (double)W, (double)H, 0.2, 0.8}];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        RUN_FSQ_W19("660_rp_viewport_depth_range_02_08", "fs_depth_vis_w19", {
            [enc setFragmentTexture:dt atIndex:0];
        });
    }

    // ---- 661: device atomic_uint sub, and, or, xor, exchange ----
    if (!w_filter || strstr("661_comp_atomic_u32_sub_and_or_xor_xchg", w_filter)) {
        uint32_t init[5] = {1000u, 0xFFFFFFFFu, 0u, 0x12345678u, 0xDEADBEEFu};
        id<MTLBuffer> acc = [dev newBufferWithBytes:init length:sizeof(init) options:MTLResourceStorageModeShared];
        id<MTLBuffer> out = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 32);
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_atomic_u32_ops_w19"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:acc offset:0 atIndex:0];
        [ce setBuffer:out offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        uint32_t res[7];
        memcpy(res, acc.contents, 20);
        memcpy(res + 5, out.contents, 8);
        id<MTLBuffer> bres = [dev newBufferWithBytes:res length:sizeof(res) options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "661_comp_atomic_u32_sub_and_or_xor_xchg", bres, 7);
    }

    // ---- 662: threadgroup atomic_uint 16-bin histogram ----
    if (!w_filter || strstr("662_comp_atomic_tg_hist_and_barrier", w_filter)) {
        uint32_t in_d[64];
        for (uint32_t i = 0; i < 64; ++i) in_d[i] = (i * 7u + (i >> 2)) & 15u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_d length:sizeof(in_d) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_hist_w19"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cpso];
        [ce setBuffer:bi offset:0 atIndex:0];
        [ce setBuffer:bo offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "662_comp_atomic_tg_hist_and_barrier", bo, 16);
    }

    // ---- 663..667: SIMD rotate, SIMD ballot/all/any/bcast, quad_sum, int64 shift & mul/cmp ----
    #define RUN_COMP_OUT_W19(NAME, FNAME, NTHREADS, NWORDS) do { \
        if (!w_filter || strstr(NAME, w_filter)) { \
            id<MTLBuffer> bo = [dev newBufferWithLength:(NWORDS)*4 options:MTLResourceStorageModeShared]; \
            memset(bo.contents, 0, (NWORDS)*4); \
            id<MTLComputePipelineState> cpso = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@FNAME] error:nil]; \
            id<MTLCommandBuffer> cb = [queue commandBuffer]; \
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; \
            [ce setComputePipelineState:cpso]; \
            [ce setBuffer:bo offset:0 atIndex:0]; \
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(NTHREADS, 1, 1)]; \
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted]; \
            dump_buf_u32(out_dir, NAME, bo, NWORDS); \
        } \
    } while (0)

    RUN_COMP_OUT_W19("663_comp_simd_shuffle_rotate_up_down", "cs_simd_rot_w19",        32, 16);
    RUN_COMP_OUT_W19("664_comp_simd_ballot_all_any_bcast",   "cs_simd_vote_w19",       32, 16);
    RUN_COMP_OUT_W19("665_comp_quad_sum_and_bcast_f32_i32",  "cs_quad_sum_f32_i32_w19", 16, 16);
    RUN_COMP_OUT_W19("666_comp_int64_bitwise_shift_cross32", "cs_int64_bit_shift_w19", 16, 64);
    RUN_COMP_OUT_W19("667_comp_int64_mul_and_cmp_branch",    "cs_int64_mul_cmp_w19",   16, 32);

    #undef RUN_COMP_OUT_W19

    // ---- 668: E2E compute mipmap downsample chain + explicit level() sample ----
    if (!w_filter || strstr("668_e2e_mip_downsample_cs_and_sample", w_filter)) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        td.mipmapLevelCount = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> m0 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> m1 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> m2 = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(2, 1) slices:NSMakeRange(0, 1)];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_fsq; rpd.fragmentFunction = [lib newFunctionWithName:@"fs_proc_scene_w19"];
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso_scene = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];
        id<MTLComputePipelineState> cpso_ds = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_downsample_2x2_w19"] error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pass 1: render procedural scene into mip 0
        MTLRenderPassDescriptor *rp = make_rpd_clear(m0, 0, 0, 0, 1);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
        [re setRenderPipelineState:pso_scene]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding];
        // Pass 2: downsample mip 0 -> mip 1 (32x32)
        id<MTLComputeCommandEncoder> ce1 = [cb computeCommandEncoder];
        [ce1 setComputePipelineState:cpso_ds]; [ce1 setTexture:m0 atIndex:0]; [ce1 setTexture:m1 atIndex:1];
        [ce1 dispatchThreadgroups:MTLSizeMake(4, 4, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce1 endEncoding];
        // Pass 3: downsample mip 1 -> mip 2 (16x16)
        id<MTLComputeCommandEncoder> ce2 = [cb computeCommandEncoder];
        [ce2 setComputePipelineState:cpso_ds]; [ce2 setTexture:m1 atIndex:0]; [ce2 setTexture:m2 atIndex:1];
        [ce2 dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        RUN_FSQ_W19("668_e2e_mip_downsample_cs_and_sample", "fs_sample_3mips_w19", {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        });
    }

    #undef RUN_FSQ_W19
}
