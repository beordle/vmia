// Wave 58 (2189..2228, 2240 TOTAL)

static id<MTLTexture> make_rt_w58(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w58(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w58(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w58] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w58] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave58_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;

    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0,0,0,1))];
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
    id<MTLTexture> (^mk_mip2d)(void) = ^{
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        const uint8_t cols[4][4] = { {230,40,40,255}, {40,230,40,255}, {40,60,235,255}, {235,220,40,255} };
        for (int m = 0; m < 4; ++m) {
            int sz = 16 >> m; uint8_t px[16*16*4];
            for (int i = 0; i < sz*sz; ++i) memcpy(&px[i*4], cols[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:px bytesPerRow:(NSUInteger)(sz*4)];
        }
        return t;
    };
    const float two_tris[12 * 2] = {
        -0.875f,-0.75f,  0.0f,-0.75f,  0.0f,0.75f,   -0.875f,-0.75f,  0.0f,0.75f, -0.875f,0.75f,
         0.0f,-0.75f,   0.875f,-0.75f, 0.875f,0.75f,  0.0f,-0.75f,    0.875f,0.75f, 0.0f,0.75f
    };
    id<MTLBuffer> vb_2tri = [dev newBufferWithBytes:two_tris length:sizeof(two_tris) options:MTLResourceStorageModeShared];

    // 2189: Vertex shader texture2d::sample(gradient2d)
    {
        id<MTLTexture> t = mk_mip2d();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_tex2d_grad_w58", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb_2tri offset:0 atIndex:0];
        [re setVertexTexture:t atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2189_vert_tex2d_sample_gradient2d", 4);
    }

    // 2190: Vertex shader depth2d::sample_compare & gather_compare
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        float dpx[64];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8+x] = (x < 4) ? 0.25f : 0.75f;
        [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:dpx bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_depth2d_cmp_gather_w58", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb_2tri offset:0 atIndex:0];
        [re setVertexTexture:dt atIndex:0]; [re setVertexSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2190_vert_depth2d_sample_and_gather_compare", 4);
    }

    // 2191: Vertex shader texture2d_ms::read & get_num_samples
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:md];
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp0.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_tex2d_ms_read_w58", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = ms; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:p0]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re1 setRenderPipelineState:p1]; [re1 setVertexBuffer:vb_2tri offset:0 atIndex:0]; [re1 setVertexTexture:ms atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2191_vert_tex2d_msaa4_read_and_num_samples", 4);
    }

    // 2192: Vertex shader texture2d<int>::read + texture2d<uint>::read + dims
    {
        MTLTextureDescriptor *di = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:8 height:8 mipmapped:NO];
        di.usage = MTLTextureUsageShaderRead; id<MTLTexture> ti = [dev newTextureWithDescriptor:di];
        MTLTextureDescriptor *du = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
        du.usage = MTLTextureUsageShaderRead; id<MTLTexture> tu = [dev newTextureWithDescriptor:du];
        int32_t pi[64]; uint32_t pu[64];
        for (int i = 0; i < 64; ++i) { pi[i] = i * 3 - 90; pu[i] = (uint32_t)(i * 4); }
        [ti replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:pi bytesPerRow:32];
        [tu replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:pu bytesPerRow:32];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_int_tex_read_dims_w58", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb_2tri offset:0 atIndex:0];
        [re setVertexTexture:ti atIndex:0]; [re setVertexTexture:tu atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2192_vert_int_uint_tex2d_read_and_dims", 4);
    }

    // 2193: Vertex shader texturecube::sample
    {
        MTLTextureDescriptor *dcb = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:4 mipmapped:NO];
        dcb.usage = MTLTextureUsageShaderRead; id<MTLTexture> tcb = [dev newTextureWithDescriptor:dcb];
        for (int f = 0; f < 6; ++f) {
            uint8_t px[16*4]; for (int i = 0; i < 16; ++i) { px[i*4]=(uint8_t)(40+f*40); px[i*4+1]=(uint8_t)(230-f*35); px[i*4+2]=120; px[i*4+3]=255; }
            [tcb replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:16 bytesPerImage:64];
        }
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_sample_cube_w58", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb_2tri offset:0 atIndex:0];
        [re setVertexTexture:tcb atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2193_vert_sample_texcube", 4);
    }

    // 2194: Compute shader texture2d::sample(gradient2d) + gather
    {
        id<MTLTexture> t = mk_mip2d();
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, @"cs_tex2d_grad_gather_w58");
        id<MTLBuffer> ob = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 32 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:t atIndex:0];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2194_comp_tex2d_grad_and_gather", ob, 32);
    }

    // 2195: Compute shader depth2d::sample_compare + gather_compare + read
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead; id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        float dpx[64]; for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dpx[y*8+x] = ((x + y) & 1) ? 0.25f : 0.75f;
        [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:dpx bytesPerRow:32];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, @"cs_depth2d_ops_w58");
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:dt atIndex:0];
        [ce setSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2195_comp_depth2d_cmp_gather_read", ob, 16);
    }

    // 2196: Compute shader cube + 3D + 2DArray sample
    {
        MTLTextureDescriptor *dcb = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:4 mipmapped:NO];
        dcb.usage = MTLTextureUsageShaderRead; id<MTLTexture> tcb = [dev newTextureWithDescriptor:dcb];
        uint8_t px[16*4]; for (int i = 0; i < 16; ++i) { px[i*4]=200; px[i*4+1]=100; px[i*4+2]=50; px[i*4+3]=255; }
        for (int f = 0; f < 6; ++f) [tcb replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:16 bytesPerImage:64];
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm; d3.width = 4; d3.height = 4; d3.depth = 4; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        uint8_t px3[4*4*4*4]; for (int i = 0; i < 64; ++i) { px3[i*4]=50; px3[i*4+1]=180; px3[i*4+2]=90; px3[i*4+3]=255; }
        [t3 replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:px3 bytesPerRow:16 bytesPerImage:64];
        MTLTextureDescriptor *d2a = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        d2a.textureType = MTLTextureType2DArray; d2a.arrayLength = 2; d2a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2a = [dev newTextureWithDescriptor:d2a];
        for (int sl = 0; sl < 2; ++sl) {
            for (int i = 0; i < 16; ++i) { px[i*4]=40; px[i*4+1]=60; px[i*4+2]=(uint8_t)(100 + sl*100); px[i*4+3]=255; }
            [t2a replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:16 bytesPerImage:64];
        }
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, @"cs_sample_cube_3d_2da_w58");
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setTexture:tcb atIndex:0]; [ce setTexture:t3 atIndex:1]; [ce setTexture:t2a atIndex:2];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2196_comp_sample_cube_3d_2darray", ob, 16);
    }

    // 2197: Compute shader MSAA4 color & depth read + get_num_samples
    {
        MTLTextureDescriptor *mc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        mc.textureType = MTLTextureType2DMultisample; mc.sampleCount = 4; mc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> msc = [dev newTextureWithDescriptor:mc];
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msd = [dev newTextureWithDescriptor:md];
        MTLRenderPipelineDescriptor *rp0 = [MTLRenderPipelineDescriptor new];
        rp0.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp0.fragmentFunction = [lib newFunctionWithName:@"fs_rt_float_write_w55"];
        rp0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; rp0.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; rp0.rasterSampleCount = 4;
        id<MTLRenderPipelineState> p0 = [dev newRenderPipelineStateWithDescriptor:rp0 error:nil];
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, @"cs_read_msaa_col_depth_w58");
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd0.colorAttachments[0].texture = msc; rpd0.colorAttachments[0].loadAction = MTLLoadActionClear; rpd0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd0.depthAttachment.texture = msd; rpd0.depthAttachment.loadAction = MTLLoadActionClear; rpd0.depthAttachment.storeAction = MTLStoreActionStore; rpd0.depthAttachment.clearDepth = 0.6;
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd0];
        [re0 setRenderPipelineState:p0]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setTexture:msc atIndex:0]; [ce setTexture:msd atIndex:1];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2197_comp_read_msaa4_color_and_depth", ob, 16);
    }

    // 2198: Compute shader texture1d & texture1d_array sample + read
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm; d1.width = 16; d1.height = 1; d1.depth = 1; d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        uint8_t px[16*4]; for (int i = 0; i < 16; ++i) { px[i*4]=(uint8_t)(i*15+10); px[i*4+1]=120; px[i*4+2]=(uint8_t)(250-i*14); px[i*4+3]=255; }
        [t1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:px bytesPerRow:0];
        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatRGBA8Unorm; d1a.width = 16; d1a.height = 1; d1a.depth = 1; d1a.arrayLength = 4; d1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1a = [dev newTextureWithDescriptor:d1a];
        for (int sl = 0; sl < 4; ++sl) {
            for (int i = 0; i < 16; ++i) { px[i*4]=80; px[i*4+1]=(uint8_t)(40+sl*55); px[i*4+2]=90; px[i*4+3]=255; }
            [t1a replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:0 bytesPerImage:0];
        }
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, @"cs_tex1d_and_array_w58");
        id<MTLBuffer> ob = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 16 * 4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0];
        [ce setTexture:t1 atIndex:0]; [ce setTexture:t1a atIndex:1];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2198_comp_tex1d_and_tex1d_array_sample_read", ob, 16);
    }

    // 2199..2212: Quad/SIMD vector ops, 32-bit int4 intrinsics, subword bitfield, i64 loop, LUTs, tg/local arrays
    run_comp_u32("cs_quad_reduce_vecs_w58", 16, 16, 16 * 4, "2199_comp_quad_reduce_float2_int2_uint2");
    run_comp_u32("cs_quad_prefix_vecs_w58", 16, 16, 16 * 4, "2200_comp_quad_prefix_sum_prod_float2_int2_uint2");
    run_comp_u32("cs_simd_prefix_prod_vecs_w58", 4, 4, 4 * 4, "2201_comp_simd_prefix_prod_float2_uint2");
    run_comp_u32("cs_simd_bcast_vec4_w58", 4, 4, 4 * 4, "2202_comp_simd_broadcast_vec4_all_types");
    run_comp_u32("cs_simd_shuf_xor_vec4_w58", 4, 4, 4 * 4, "2203_comp_simd_shuffle_xor_vec4_all_types");
    run_comp_u32("cs_quad_shuf_dyn_vec2_w58", 16, 16, 16 * 4, "2204_comp_quad_shuffle_dynamic_vec2_all_types");
    run_comp_u32("cs_i32_vec4_minmax_clamp_w58", 16, 16, 16 * 3, "2205_comp_i32_u32_vec4_abs_minmax_clamp_median3");
    run_comp_u32("cs_i32_vec4_sat_hadd_mulhi_w58", 16, 16, 16 * 4, "2206_comp_i32_u32_vec4_hadd_sat_absdiff_mulhi");
    run_comp_u32("cs_i32_vec4_bitops_w58", 16, 16, 16 * 3, "2207_comp_i32_u32_vec4_clz_ctz_popcnt_rev_bitfield");
    run_comp_u32("cs_subword_vec4_bitfield_w58", 16, 16, 16 * 4, "2208_comp_subword_vec4_extract_insert_bits");
    run_comp_u32("cs_i64_loop_intrins_w58", 16, 16, 16 * 2, "2209_comp_i64_u64_loop_mulhi_hadd_sat_absdiff");
    run_comp_u32("cs_const_vec4_luts_w58", 16, 16, 16 * 4, "2210_comp_const_int4_short4_uchar4_half4_luts");
    run_comp_u32("cs_tg_mixed_vec4_arrs_w58", 8, 8, 8 * 4, "2211_comp_tg_int_float4_int4_uint4_arrays");
    run_comp_u32("cs_local_mixed_arrs_w58", 16, 16, 16 * 4, "2212_comp_local_int_float4_int4_uint4_arrays");

    // 2213: Vertex shader reading device struct with uint64_t + half4 + float4
    {
        typedef struct { float pos[4]; uint64_t mask; uint16_t col[4]; } Vtx64HostW58;
        Vtx64HostW58 v[3] = {
            { {-0.8f,-0.8f,0,1}, 0x000000C000000001ULL, {0x3C00, 0x3800, 0x3400, 0x3C00} },
            { { 0.8f,-0.8f,0,1}, 0x0000004000000002ULL, {0x3800, 0x3C00, 0x3400, 0x3C00} },
            { { 0.0f, 0.8f,0,1}, 0x000000FF00000003ULL, {0x3400, 0x3800, 0x3C00, 0x3C00} },
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_struct_i64_w58", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2213_vert_device_struct_u64_half4", 4);
    }

    // 2214 & 2215: Fragment i64 LUT & fragment noinline ptr+struct
    run_fs("fs_i64_const_lut_w58", "2214_frag_i64_const_lut_and_bitops");
    run_fs("fs_noinline_ptr_struct_w58", "2215_frag_noinline_thread_ptr_struct_ret");

    // 2216: Compute 3 buffers with non-zero setBufferOffset (16, 64, 256)
    {
        uint32_t d0[64], d1[64];
        for (uint32_t i = 0; i < 64; ++i) { d0[i] = i * 7u + 1u; d1[i] = i * 11u + 3u; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:512 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0, 512);
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, @"cs_3buf_nonzero_offsets_w58");
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:b0 offset:16 atIndex:0]; [ce setBuffer:b1 offset:64 atIndex:1]; [ce setBuffer:ob offset:256 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)]; [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        id<MTLBuffer> slice = [dev newBufferWithBytes:(uint8_t *)ob.contents + 256 length:64 options:MTLResourceStorageModeShared];
        dump_buf_u32(out_dir, "2216_comp_3buf_nonzero_offsets_16_64_256", slice, 16);
    }

    // 2217: Alpha-to-coverage MSAA 4x with resolve
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:md];
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_bands_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.rasterSampleCount = 4; rp.alphaToCoverageEnabled = YES;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = ms; rpd.colorAttachments[0].resolveTexture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2217_rp_msaa4_alpha_to_coverage_resolve", 4);
    }

    // 2218: Combined Depth32Float_Stencil8 attachment with BOTH depth & stencil test
    {
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        MTLTextureDescriptor *dsd_t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:64 height:64 mipmapped:NO];
        dsd_t.usage = MTLTextureUsageRenderTarget; dsd_t.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dstex = [dev newTextureWithDescriptor:dsd_t];
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rp.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        MTLDepthStencilDescriptor *ds0 = [MTLDepthStencilDescriptor new];
        ds0.depthCompareFunction = MTLCompareFunctionLess; ds0.depthWriteEnabled = YES;
        ds0.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ds0.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementClamp;
        ds0.backFaceStencil = ds0.frontFaceStencil;
        id<MTLDepthStencilState> s0 = [dev newDepthStencilStateWithDescriptor:ds0];
        MTLDepthStencilDescriptor *ds1 = [MTLDepthStencilDescriptor new];
        ds1.depthCompareFunction = MTLCompareFunctionLess; ds1.depthWriteEnabled = YES;
        ds1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        ds1.backFaceStencil = ds1.frontFaceStencil;
        id<MTLDepthStencilState> s1 = [dev newDepthStencilStateWithDescriptor:ds1];
        const float t0[3*8] = { -0.8f,-0.8f,0.6f,1, 0.2f,0.3f,0.9f,1,  0.8f,-0.8f,0.6f,1, 0.2f,0.3f,0.9f,1,  0.0f,0.8f,0.6f,1, 0.2f,0.3f,0.9f,1 };
        const float t1[3*8] = { -0.9f,-0.4f,0.4f,1, 0.95f,0.75f,0.15f,1, 0.9f,-0.4f,0.4f,1, 0.95f,0.75f,0.15f,1, 0.0f,0.9f,0.4f,1, 0.95f,0.75f,0.15f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:t0 length:sizeof(t0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:t1 length:sizeof(t1) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.depthAttachment.texture = dstex; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        rpd.stencilAttachment.texture = dstex; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s0]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setDepthStencilState:s1]; [re setStencilReferenceValue:1]; [re setVertexBuffer:b1 offset:0 atIndex:0]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2218_rp_depth32f_stencil8_combined_test", 4);
    }

    // 2219: Stencil readMask (0x0F) & writeMask (0x03)
    {
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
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
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.frontFaceStencil.writeMask = 0x03u; dw.backFaceStencil = dw.frontFaceStencil;
        id<MTLDepthStencilState> s_w = [dev newDepthStencilStateWithDescriptor:dw];
        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dt.frontFaceStencil.readMask = 0x0Fu; dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> s_t = [dev newDepthStencilStateWithDescriptor:dt];
        const float tri[3*8] = { -0.7f,-0.7f,0,1, 0.3f,0.3f,0.3f,1,  0.7f,-0.7f,0,1, 0.3f,0.3f,0.3f,1,  0.0f,0.7f,0,1, 0.3f,0.3f,0.3f,1 };
        const float fs[3*8]  = { -1,-1,0,1, 0.2f,0.9f,0.4f,1,  3,-1,0,1, 0.2f,0.9f,0.4f,1,  -1,3,0,1, 0.2f,0.9f,0.4f,1 };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:fs length:sizeof(fs) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1));
        rpd.stencilAttachment.texture = st; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0x10;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setDepthStencilState:s_w]; [re setStencilReferenceValue:0xFF]; [re setVertexBuffer:b0 offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; // writes 0x03 -> stencil becomes 0x13
        [re setDepthStencilState:s_t]; [re setStencilReferenceValue:0xF3]; [re setVertexBuffer:b1 offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; // (0x13 & 0x0F)==(0xF3 & 0x0F) == 3 -> PASS inside tri!
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2219_rp_stencil_read_write_masks", 4);
    }

    // 2220: Independent RGB vs Alpha blend operations & factors
    {
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_a2c_grad_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[0].blendingEnabled = YES;
        rp.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        rp.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        rp.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        rp.colorAttachments[0].alphaBlendOperation = MTLBlendOperationReverseSubtract;
        rp.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        rp.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.2,0.5,0.8,0.9))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2220_rp_independent_rgb_alpha_blend_ops", 4);
    }

    // 2221: MTLVertexStepFunctionConstant attribute
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[1].stepRate = 0;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_const_step_attr_w58"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        const float pos[6] = { -0.8f,-0.8f,  0.8f,-0.8f,  0.0f,0.8f };
        const float ccol[4] = { 0.85f, 0.35f, 0.75f, 1.0f };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:ccol length:sizeof(ccol) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2221_vert_step_function_constant_attr", 4);
    }

    // 2222: 10 vertex attributes across 2 vertex buffers
    {
        typedef struct { float a0[2]; float a1; float a2[3]; float a3[4]; } VB0W58;
        typedef struct { uint16_t a4[2]; uint16_t a5[4]; int32_t a6; uint32_t a7; int32_t a8[2]; uint32_t a9[2]; } VB1W58;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatFloat3; vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatFloat4; vd.attributes[3].offset = 24; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(VB0W58); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[4].format = MTLVertexFormatHalf2;  vd.attributes[4].offset = 0;  vd.attributes[4].bufferIndex = 1;
        vd.attributes[5].format = MTLVertexFormatHalf4;  vd.attributes[5].offset = 4;  vd.attributes[5].bufferIndex = 1;
        vd.attributes[6].format = MTLVertexFormatInt;    vd.attributes[6].offset = 12; vd.attributes[6].bufferIndex = 1;
        vd.attributes[7].format = MTLVertexFormatUInt;   vd.attributes[7].offset = 16; vd.attributes[7].bufferIndex = 1;
        vd.attributes[8].format = MTLVertexFormatInt2;   vd.attributes[8].offset = 20; vd.attributes[8].bufferIndex = 1;
        vd.attributes[9].format = MTLVertexFormatUInt2;  vd.attributes[9].offset = 28; vd.attributes[9].bufferIndex = 1;
        vd.layouts[1].stride = sizeof(VB1W58); vd.layouts[1].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_10_vattrs_w58"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.vertexDescriptor = vd; rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        VB0W58 d0[3] = {
            {{-0.8f,-0.8f}, 0.9f, {0.8f,0.2f,0.1f}, {0.1f,0.8f,0.2f,1}},
            {{ 0.8f,-0.8f}, 0.2f, {0.3f,0.9f,0.2f}, {0.2f,0.3f,0.9f,1}},
            {{ 0.0f, 0.8f}, 0.5f, {0.5f,0.5f,0.9f}, {0.9f,0.6f,0.3f,1}},
        };
        VB1W58 d1[3] = {
            {{0x3C00,0x3800}, {0x3800,0x3C00,0x3400,0x3C00}, -20, 80, {10,20}, {30,70}},
            {{0x3800,0x3C00}, {0x3C00,0x3400,0x3800,0x3C00},  60, 20, {-10,5}, {80,40}},
            {{0x3400,0x3800}, {0x3400,0x3800,0x3C00,0x3C00},  90, 50, {40,-5}, {20,90}},
        };
        id<MTLBuffer> b0 = [dev newBufferWithBytes:d0 length:sizeof(d0) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:d1 length:sizeof(d1) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2222_vert_10_attributes_across_2_vbos", 4);
    }

    // 2223: Mixed MTLLoadActionClear (MRT0) + MTLLoadActionLoad (MRT1) in same render pass
    {
        id<MTLTexture> m0 = make_rt_w58(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        id<MTLTexture> m1 = make_rt_w58(dev, 32, 32, MTLPixelFormatRGBA8Unorm);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_col_vbuf_w55"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_col_vout_w48"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> p_pre = make_pso(dev, lib, @"vs_fullscreen", @"fs_rt_float_write_w55", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLRenderPipelineState> p_mrt = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> p_cmp = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_2tex_w53", MTLPixelFormatRGBA8Unorm, nil, nil);
        const float tri[3*8] = { -0.5f,-0.5f,0,1, 0.9f,0.2f,0.2f,1,  0.5f,-0.5f,0,1, 0.9f,0.2f,0.2f,1,  0.0f,0.5f,0,1, 0.9f,0.7f,0.2f,1 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        // Pre-fill m1
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(m1, MTLClearColorMake(0,0,0,1))];
        [re0 setRenderPipelineState:p_pre]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        // Pass 2: Clear m0, Load m1
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = m0; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1,0.2,0.5,1);
        rpd.colorAttachments[1].texture = m1; rpd.colorAttachments[1].loadAction = MTLLoadActionLoad;  rpd.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re1 setRenderPipelineState:p_mrt]; [re1 setVertexBuffer:vb offset:0 atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0,0,0,1))];
        [re2 setRenderPipelineState:p_cmp]; [re2 setFragmentTexture:m0 atIndex:0]; [re2 setFragmentTexture:m1 atIndex:1];
        [re2 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2223_rp_mrt_mixed_clear_and_load_actions", 4);
    }

    // 2224: Blit copyFromTexture:toTexture between 2D and Cube face 3
    {
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        d2.usage = MTLTextureUsageShaderRead; id<MTLTexture> t2 = [dev newTextureWithDescriptor:d2];
        uint8_t px[64*4]; for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) { int i=y*8+x; px[i*4]=(uint8_t)(x*32); px[i*4+1]=(uint8_t)(y*32); px[i*4+2]=220; px[i*4+3]=255; }
        [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLTextureDescriptor *dcb = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        dcb.usage = MTLTextureUsageShaderRead; id<MTLTexture> cube = [dev newTextureWithDescriptor:dcb];
        uint8_t z[64*4]; for (int i = 0; i < 64; ++i) { z[i*4]=40; z[i*4+1]=180; z[i*4+2]=60; z[i*4+3]=255; }
        for (int f = 0; f < 6; ++f) [cube replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)f withBytes:z bytesPerRow:32 bytesPerImage:256];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_sample_texcube_6f_w56", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:t2 sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(8,8,1)
                  toTexture:cube destinationSlice:3 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2224_blit_copy_tex2d_to_cube_slice3", 4);
    }

    // 2225: Blit chained buffer copies + partial fillBuffer
    {
        id<MTLBuffer> b0 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        memset(b0.contents, 0, 64); memset(b1.contents, 0, 64); memset(b2.contents, 0, 64);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be fillBuffer:b0 range:NSMakeRange(0, 20) value:0x11u];
        [be fillBuffer:b0 range:NSMakeRange(20, 24) value:0x22u];
        [be fillBuffer:b0 range:NSMakeRange(44, 20) value:0x33u];
        [be copyFromBuffer:b0 sourceOffset:8 toBuffer:b1 destinationOffset:4 size:48];
        [be fillBuffer:b1 range:NSMakeRange(16, 12) value:0x99u];
        [be copyFromBuffer:b1 sourceOffset:0 toBuffer:b2 destinationOffset:0 size:64];
        [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "2225_blit_chained_buf_copies_partial_fill", b2, 16);
    }

    // 2226: 4-MRT heterogeneous formats (R16Unorm, RG16Unorm, RGBA16Float, R32Float)
    {
        id<MTLTexture> t0 = make_rt_w58(dev, 32, 32, MTLPixelFormatR16Unorm);
        id<MTLTexture> t1 = make_rt_w58(dev, 32, 32, MTLPixelFormatRG16Unorm);
        id<MTLTexture> t2 = make_rt_w58(dev, 32, 32, MTLPixelFormatRGBA16Float);
        id<MTLTexture> t3 = make_rt_w58(dev, 32, 32, MTLPixelFormatR32Float);
        MTLRenderPipelineDescriptor *rp = [MTLRenderPipelineDescriptor new];
        rp.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rp.fragmentFunction = [lib newFunctionWithName:@"fs_hetero4_mrt_w58"];
        rp.colorAttachments[0].pixelFormat = MTLPixelFormatR16Unorm;
        rp.colorAttachments[1].pixelFormat = MTLPixelFormatRG16Unorm;
        rp.colorAttachments[2].pixelFormat = MTLPixelFormatRGBA16Float;
        rp.colorAttachments[3].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> pw = [dev newRenderPipelineStateWithDescriptor:rp error:nil];
        id<MTLRenderPipelineState> pc = make_pso(dev, lib, @"vs_fullscreen", @"fs_hetero4_mrt_comp_w58", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        id<MTLTexture> ts[4] = {t0, t1, t2, t3};
        for (int i = 0; i < 4; ++i) { rpd.colorAttachments[i].texture = ts[i]; rpd.colorAttachments[i].loadAction = MTLLoadActionClear; rpd.colorAttachments[i].storeAction = MTLStoreActionStore; }
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:rpd];
        [re0 setRenderPipelineState:pw]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLRenderCommandEncoder> re1 = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0,0,0,1))];
        [re1 setRenderPipelineState:pc]; for (int i = 0; i < 4; ++i) [re1 setFragmentTexture:ts[i] atIndex:(NSUInteger)i];
        [re1 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2226_rp_4mrt_hetero_r16u_rg16u_rgba16f_r32f", 4);
    }

    // 2227: Compute RMW on R32Float, RG32Float, RGBA32Float storage images
    {
        MTLTextureDescriptor *(^mk_rw)(MTLPixelFormat) = ^(MTLPixelFormat fmt) {
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:8 height:8 mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite; return td;
        };
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:mk_rw(MTLPixelFormatR32Float)];
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:mk_rw(MTLPixelFormatRG32Float)];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:mk_rw(MTLPixelFormatRGBA32Float)];
        float d0[64], d1[128], d2[256];
        for (int i = 0; i < 64; ++i) { d0[i]=0.2f; d1[i*2]=0.1f; d1[i*2+1]=0.2f; d2[i*4]=0.4f; d2[i*4+1]=0.5f; d2[i*4+2]=0.6f; d2[i*4+3]=1.0f; }
        [t0 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:d0 bytesPerRow:32];
        [t1 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:d1 bytesPerRow:64];
        [t2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:d2 bytesPerRow:128];
        id<MTLComputePipelineState> cps = make_cps_w58(dev, lib, @"cs_rmw_3float_imgs_w58");
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_read_3float_imgs_w58", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:t0 atIndex:0]; [ce setTexture:t1 atIndex:1]; [ce setTexture:t2 atIndex:2];
        [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce endEncoding];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t0 atIndex:0]; [re setFragmentTexture:t1 atIndex:1]; [re setFragmentTexture:t2 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2227_comp_rmw_r32f_rg32f_rgba32f_storage", 4);
    }

    // 2228: E2E HDR Scene -> Compute Shared-Tile 3x3 Sobel Edge Detect -> Filmic Tonemap Composite
    {
        id<MTLTexture> hdr = make_rt_w58(dev, 32, 32, MTLPixelFormatRGBA16Float);
        MTLTextureDescriptor *ed = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        ed.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> edge = [dev newTextureWithDescriptor:ed];
        id<MTLRenderPipelineState> p0 = make_pso(dev, lib, @"vs_fullscreen", @"fs_hdr_scene_w58", MTLPixelFormatRGBA16Float, nil, nil);
        id<MTLComputePipelineState> c1 = make_cps_w58(dev, lib, @"cs_sobel_edge_w58");
        id<MTLRenderPipelineState> p2 = make_pso(dev, lib, @"vs_fullscreen", @"fs_sobel_tonemap_w58", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w58(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re0 = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(hdr, MTLClearColorMake(0,0,0,1))];
        [re0 setRenderPipelineState:p0]; [re0 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re0 endEncoding];
        id<MTLComputeCommandEncoder> ce1 = [cb computeCommandEncoder];
        [ce1 setComputePipelineState:c1]; [ce1 setTexture:hdr atIndex:0]; [ce1 setTexture:edge atIndex:1];
        [ce1 dispatchThreads:MTLSizeMake(32, 32, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; [ce1 endEncoding];
        id<MTLRenderCommandEncoder> re2 = [cb renderCommandEncoderWithDescriptor:make_rpd_w58(rt, MTLClearColorMake(0,0,0,1))];
        [re2 setRenderPipelineState:p2]; [re2 setFragmentTexture:hdr atIndex:0]; [re2 setFragmentTexture:edge atIndex:1];
        [re2 setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "2228_e2e_hdr_sobel_shared_tile_filmic_tonemap", 4);
    }
}
