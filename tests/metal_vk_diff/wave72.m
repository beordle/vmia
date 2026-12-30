// Wave 72 (+100 tests; Waves 65..74 = +1,000 -> 3,500 TOTAL)

static id<MTLTexture> make_rt_w72(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w72(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w72(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w72] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w72] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave72_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w72(dev, lib, [NSString stringWithUTF8String:fn]);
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
    (void)run_comp_u32;
    void (^run_fs)(const char *, const char *) = ^(const char *fn, const char *name) {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", [NSString stringWithUTF8String:fn],
                                                  MTLPixelFormatRGBA8Unorm, nil, nil);
        if (!pso) return;
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    (void)run_fs;
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter flt, MTLSamplerMipFilter mip, MTLSamplerAddressMode addr) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = flt; sd.magFilter = flt; sd.mipFilter = mip;
        sd.sAddressMode = addr; sd.tAddressMode = addr; sd.rAddressMode = addr;
        return [dev newSamplerStateWithDescriptor:sd];
    };
    (void)mk_smp;
    id<MTLTexture> (^mk_pat16)(void) = ^{
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4]; for (int y=0;y<16;++y) for (int x=0;x<16;++x){int i=(y*16+x)*4; px[i]=(uint8_t)(x*16+8); px[i+1]=(uint8_t)(y*16+8); px[i+2]=(uint8_t)(((x^y)&1)?220:60); px[i+3]=255;}
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64]; return t;
    };
    id<MTLTexture> (^mk_mip16)(void) = ^{
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.mipmapLevelCount = 4; td.usage = MTLTextureUsageShaderRead; id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        const uint8_t cols[4][4] = { {230,40,40,255}, {40,230,40,255}, {40,70,235,255}, {235,220,40,255} };
        for (int m=0;m<4;++m){int sz=16>>m; uint8_t px[16*16*4]; for (int i=0;i<sz*sz;++i) memcpy(&px[i*4], cols[m], 4);
            [t replaceRegion:MTLRegionMake2D(0,0,(NSUInteger)sz,(NSUInteger)sz) mipmapLevel:(NSUInteger)m withBytes:px bytesPerRow:(NSUInteger)(sz*4)];}
        return t;
    };
    id<MTLTexture> (^mk_dep8)(void) = ^{
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead; id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];
        float dp[64]; for (int y=0;y<8;++y) for (int x=0;x<8;++x) dp[y*8+x] = (x < 3) ? 0.25f : ((x < 5) ? 0.5f : 0.75f);
        [dt replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:dp bytesPerRow:32]; return dt;
    };
    id<MTLTexture> (^mk_cube4)(void) = ^{
        MTLTextureDescriptor *dc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:4 mipmapped:NO];
        dc.usage = MTLTextureUsageShaderRead; id<MTLTexture> c = [dev newTextureWithDescriptor:dc];
        for (int f=0;f<6;++f){uint8_t px[64]; for (int i=0;i<16;++i){px[i*4]=(uint8_t)(40+f*35);px[i*4+1]=(uint8_t)(230-f*30);px[i*4+2]=160;px[i*4+3]=255;}
            [c replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)f withBytes:px bytesPerRow:16 bytesPerImage:64];}
        return c;
    };
    id<MTLTexture> (^mk_3d4)(void) = ^{
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new]; d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width=4; d3.height=4; d3.depth=4; d3.usage = MTLTextureUsageShaderRead; id<MTLTexture> t = [dev newTextureWithDescriptor:d3];
        uint8_t px[64*4]; for (int z=0;z<4;++z) for (int y=0;y<4;++y) for (int x=0;x<4;++x){int i=((z*4+y)*4+x)*4; px[i]=(uint8_t)(x*64);px[i+1]=(uint8_t)(y*64);px[i+2]=(uint8_t)(z*70+30);px[i+3]=255;}
        [t replaceRegion:MTLRegionMake3D(0,0,0,4,4,4) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:16 bytesPerImage:64]; return t;
    };
    id<MTLTexture> (^mk_2da4)(void) = ^{
        MTLTextureDescriptor *da = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        da.textureType = MTLTextureType2DArray; da.arrayLength = 4; da.usage = MTLTextureUsageShaderRead; id<MTLTexture> t = [dev newTextureWithDescriptor:da];
        for (int s=0;s<4;++s){uint8_t px[64]; for (int i=0;i<16;++i){px[i*4]=(uint8_t)(50+s*55);px[i*4+1]=(uint8_t)(220-s*45);px[i*4+2]=140;px[i*4+3]=255;}
            [t replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 slice:(NSUInteger)s withBytes:px bytesPerRow:16 bytesPerImage:64];}
        return t;
    };

    // 3189: smp_clamp_near_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3189_smp_clamp_near_uv2", 4);
    }
    // 3190: smp_clamp_near_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3190_smp_clamp_near_uv3", 4);
    }
    // 3191: smp_clamp_lin_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3191_smp_clamp_lin_uv2", 4);
    }
    // 3192: smp_clamp_lin_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3192_smp_clamp_lin_uv3", 4);
    }
    // 3193: smp_repeat_near_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3193_smp_repeat_near_uv2", 4);
    }
    // 3194: smp_repeat_near_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3194_smp_repeat_near_uv3", 4);
    }
    // 3195: smp_repeat_lin_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3195_smp_repeat_lin_uv2", 4);
    }
    // 3196: smp_repeat_lin_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeRepeat; sd.tAddressMode = MTLSamplerAddressModeRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3196_smp_repeat_lin_uv3", 4);
    }
    // 3197: smp_mirror_near_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.tAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3197_smp_mirror_near_uv2", 4);
    }
    // 3198: smp_mirror_near_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.tAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3198_smp_mirror_near_uv3", 4);
    }
    // 3199: smp_mirror_lin_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.tAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3199_smp_mirror_lin_uv2", 4);
    }
    // 3200: smp_mirror_lin_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.tAddressMode = MTLSamplerAddressModeMirrorRepeat; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3200_smp_mirror_lin_uv3", 4);
    }
    // 3201: smp_czero_near_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeClampToZero; sd.tAddressMode = MTLSamplerAddressModeClampToZero; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3201_smp_czero_near_uv2", 4);
    }
    // 3202: smp_czero_near_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeClampToZero; sd.tAddressMode = MTLSamplerAddressModeClampToZero; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3202_smp_czero_near_uv3", 4);
    }
    // 3203: smp_czero_lin_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeClampToZero; sd.tAddressMode = MTLSamplerAddressModeClampToZero; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3203_smp_czero_lin_uv2", 4);
    }
    // 3204: smp_czero_lin_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeClampToZero; sd.tAddressMode = MTLSamplerAddressModeClampToZero; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3204_smp_czero_lin_uv3", 4);
    }
    // 3205: smp_bwhite_near_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3205_smp_bwhite_near_uv2", 4);
    }
    // 3206: smp_bwhite_near_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3206_smp_bwhite_near_uv3", 4);
    }
    // 3207: smp_bwhite_lin_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3207_smp_bwhite_lin_uv2", 4);
    }
    // 3208: smp_bwhite_lin_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.tAddressMode = MTLSamplerAddressModeClampToBorderColor; sd.borderColor = MTLSamplerBorderColorOpaqueWhite;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3208_smp_bwhite_lin_uv3", 4);
    }
    // 3209: smp_mclamp_near_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3209_smp_mclamp_near_uv2", 4);
    }
    // 3210: smp_mclamp_near_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3210_smp_mclamp_near_uv3", 4);
    }
    // 3211: smp_mclamp_lin_uv2
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv2_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3211_smp_mclamp_lin_uv2", 4);
    }
    // 3212: smp_mclamp_lin_uv3
    {
        id<MTLTexture> src = mk_pat16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.sAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.tAddressMode = MTLSamplerAddressModeMirrorClampToEdge; sd.borderColor = MTLSamplerBorderColorTransparentBlack;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_smp_uv3_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3212_smp_mclamp_lin_uv3", 4);
    }
    // 3213: tex2d_mip_lod_0
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3213_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3213_tex2d_mip_lod_0", 4);
    }
    // 3214: tex2d_mip_lod_1
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3214_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3214_tex2d_mip_lod_1", 4);
    }
    // 3215: tex2d_mip_lod_2
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3215_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3215_tex2d_mip_lod_2", 4);
    }
    // 3216: tex2d_mip_lod_3
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3216_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3216_tex2d_mip_lod_3", 4);
    }
    // 3217: tex2d_mip_lod_4
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3217_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3217_tex2d_mip_lod_4", 4);
    }
    // 3218: tex2d_mip_lod_5
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3218_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3218_tex2d_mip_lod_5", 4);
    }
    // 3219: tex2d_mip_lod_6
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3219_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3219_tex2d_mip_lod_6", 4);
    }
    // 3220: tex2d_mip_lod_7
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 1.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3220_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3220_tex2d_mip_lod_7", 4);
    }
    // 3221: tex2d_mip_lod_8
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 2.0f; sd.lodMaxClamp = 3.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3221_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3221_tex2d_mip_lod_8", 4);
    }
    // 3222: tex2d_mip_lod_9
    {
        id<MTLTexture> src = mk_mip16();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest; sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMinClamp = 0.0f; sd.lodMaxClamp = 1.0f;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3222_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3222_tex2d_mip_lod_9", 4);
    }
    // 3223: tex2d_gather_x_0
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3223_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3223_tex2d_gather_x_0", 4);
    }
    // 3224: tex2d_gather_y_1
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3224_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3224_tex2d_gather_y_1", 4);
    }
    // 3225: tex2d_gather_z_2
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3225_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3225_tex2d_gather_z_2", 4);
    }
    // 3226: tex2d_gather_w_3
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3226_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3226_tex2d_gather_w_3", 4);
    }
    // 3227: tex2d_gather_x_4
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3227_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3227_tex2d_gather_x_4", 4);
    }
    // 3228: tex2d_gather_y_5
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3228_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3228_tex2d_gather_y_5", 4);
    }
    // 3229: tex2d_gather_z_6
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3229_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3229_tex2d_gather_z_6", 4);
    }
    // 3230: tex2d_gather_x_7
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3230_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3230_tex2d_gather_x_7", 4);
    }
    // 3231: tex2d_gather_y_8
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3231_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3231_tex2d_gather_y_8", 4);
    }
    // 3232: tex2d_gather_z_9
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3232_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3232_tex2d_gather_z_9", 4);
    }
    // 3233: depth2d_cmp_gather_never
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionNever;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3233_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3233_depth2d_cmp_gather_never", 4);
    }
    // 3234: depth2d_cmp_gather_less
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3234_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3234_depth2d_cmp_gather_less", 4);
    }
    // 3235: depth2d_cmp_gather_equal
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionEqual;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3235_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3235_depth2d_cmp_gather_equal", 4);
    }
    // 3236: depth2d_cmp_gather_lessequal
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLessEqual;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3236_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3236_depth2d_cmp_gather_lessequal", 4);
    }
    // 3237: depth2d_cmp_gather_greater
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionGreater;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3237_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3237_depth2d_cmp_gather_greater", 4);
    }
    // 3238: depth2d_cmp_gather_notequal
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionNotEqual;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3238_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3238_depth2d_cmp_gather_notequal", 4);
    }
    // 3239: depth2d_cmp_gather_greaterequal
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionGreaterEqual;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3239_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3239_depth2d_cmp_gather_greaterequal", 4);
    }
    // 3240: depth2d_cmp_gather_always
    {
        id<MTLTexture> dt = mk_dep8();
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionAlways;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3240_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:dt atIndex:0]; [re setFragmentSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3240_depth2d_cmp_gather_always", 4);
    }
    // 3241: constexpr_smp_normalized_clamp_to_edge_nearest_0
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3241_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3241_constexpr_smp_normalized_clamp_to_edge_nearest_0", 4);
    }
    // 3242: constexpr_smp_normalized_clamp_to_edge_linear_1
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3242_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3242_constexpr_smp_normalized_clamp_to_edge_linear_1", 4);
    }
    // 3243: constexpr_smp_normalized_repeat_nearest_2
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3243_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3243_constexpr_smp_normalized_repeat_nearest_2", 4);
    }
    // 3244: constexpr_smp_normalized_repeat_linear_3
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3244_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3244_constexpr_smp_normalized_repeat_linear_3", 4);
    }
    // 3245: constexpr_smp_normalized_mirrored_repeat_nearest_4
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3245_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3245_constexpr_smp_normalized_mirrored_repeat_nearest_4", 4);
    }
    // 3246: constexpr_smp_normalized_mirrored_repeat_linear_5
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3246_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3246_constexpr_smp_normalized_mirrored_repeat_linear_5", 4);
    }
    // 3247: constexpr_smp_normalized_clamp_to_zero_nearest_6
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3247_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3247_constexpr_smp_normalized_clamp_to_zero_nearest_6", 4);
    }
    // 3248: constexpr_smp_normalized_clamp_to_zero_linear_7
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3248_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3248_constexpr_smp_normalized_clamp_to_zero_linear_7", 4);
    }
    // 3249: constexpr_smp_pixel_clamp_to_edge_nearest_8
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3249_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3249_constexpr_smp_pixel_clamp_to_edge_nearest_8", 4);
    }
    // 3250: constexpr_smp_pixel_clamp_to_edge_linear_9
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3250_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3250_constexpr_smp_pixel_clamp_to_edge_linear_9", 4);
    }
    // 3251: constexpr_smp_normalized_repeat_nearest_10
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3251_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3251_constexpr_smp_normalized_repeat_nearest_10", 4);
    }
    // 3252: constexpr_smp_normalized_mirrored_repeat_linear_11
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3252_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3252_constexpr_smp_normalized_mirrored_repeat_linear_11", 4);
    }
    // 3253: texcube_face0_sample
    {
        id<MTLTexture> cube = mk_cube4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3253_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3253_texcube_face0_sample", 4);
    }
    // 3254: texcube_face1_sample
    {
        id<MTLTexture> cube = mk_cube4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3254_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3254_texcube_face1_sample", 4);
    }
    // 3255: texcube_face2_sample
    {
        id<MTLTexture> cube = mk_cube4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3255_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3255_texcube_face2_sample", 4);
    }
    // 3256: texcube_face3_sample
    {
        id<MTLTexture> cube = mk_cube4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3256_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3256_texcube_face3_sample", 4);
    }
    // 3257: texcube_face4_sample
    {
        id<MTLTexture> cube = mk_cube4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3257_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3257_texcube_face4_sample", 4);
    }
    // 3258: texcube_face5_sample
    {
        id<MTLTexture> cube = mk_cube4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3258_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:cube atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3258_texcube_face5_sample", 4);
    }
    // 3259: tex3d_slice0_sample
    {
        id<MTLTexture> t3 = mk_3d4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3259_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3259_tex3d_slice0_sample", 4);
    }
    // 3260: tex3d_slice1_sample
    {
        id<MTLTexture> t3 = mk_3d4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3260_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3260_tex3d_slice1_sample", 4);
    }
    // 3261: tex3d_slice2_sample
    {
        id<MTLTexture> t3 = mk_3d4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3261_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3261_tex3d_slice2_sample", 4);
    }
    // 3262: tex3d_slice3_sample
    {
        id<MTLTexture> t3 = mk_3d4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3262_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t3 atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3262_tex3d_slice3_sample", 4);
    }
    // 3263: tex2da_slice0_sample
    {
        id<MTLTexture> ta = mk_2da4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3263_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3263_tex2da_slice0_sample", 4);
    }
    // 3264: tex2da_slice1_sample
    {
        id<MTLTexture> ta = mk_2da4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3264_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3264_tex2da_slice1_sample", 4);
    }
    // 3265: tex2da_slice2_sample
    {
        id<MTLTexture> ta = mk_2da4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3265_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3265_tex2da_slice2_sample", 4);
    }
    // 3266: tex2da_slice3_sample
    {
        id<MTLTexture> ta = mk_2da4();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3266_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:ta atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3266_tex2da_slice3_sample", 4);
    }
    // 3267: comp_tex_ops_0
    {
        id<MTLTexture> tex = mk_pat16();
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w72(dev, lib, @"cs_t3267_w72");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:tex atIndex:0];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3267_comp_tex_ops_0", ob, 16);
    }
    // 3268: comp_tex_ops_1
    {
        id<MTLTexture> tex = mk_2da4();
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w72(dev, lib, @"cs_t3268_w72");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:tex atIndex:0];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3268_comp_tex_ops_1", ob, 16);
    }
    // 3269: comp_tex_ops_2
    {
        id<MTLTexture> tex = mk_3d4();
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w72(dev, lib, @"cs_t3269_w72");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:tex atIndex:0];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3269_comp_tex_ops_2", ob, 16);
    }
    // 3270: comp_tex_ops_3
    {
        id<MTLTexture> tex = mk_cube4();
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w72(dev, lib, @"cs_t3270_w72");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:tex atIndex:0];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3270_comp_tex_ops_3", ob, 16);
    }
    // 3271: comp_tex_ops_4
    {
        id<MTLTexture> tex = mk_mip16();
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w72(dev, lib, @"cs_t3271_w72");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:tex atIndex:0];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3271_comp_tex_ops_4", ob, 16);
    }
    // 3272: comp_tex_ops_5
    {
        id<MTLTexture> tex = mk_pat16();
        id<MTLBuffer> ob = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared]; memset(ob.contents,0,16*4);
        id<MTLComputePipelineState> cps = make_cps_w72(dev, lib, @"cs_t3272_w72");
        id<MTLCommandBuffer> cb = [queue commandBuffer]; id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:ob offset:0 atIndex:0]; [ce setTexture:tex atIndex:0];
        [ce setSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [ce dispatchThreads:MTLSizeMake(16,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "3272_comp_tex_ops_5", ob, 16);
    }
    // 3273: frag_multitex_2slots_0
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3273_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3273_frag_multitex_2slots_0", 4);
    }
    // 3274: frag_multitex_3slots_1
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3274_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1]; [re setFragmentTexture:src atIndex:2];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3274_frag_multitex_3slots_1", 4);
    }
    // 3275: frag_multitex_4slots_2
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3275_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1]; [re setFragmentTexture:src atIndex:2]; [re setFragmentTexture:src atIndex:3];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3275_frag_multitex_4slots_2", 4);
    }
    // 3276: frag_multitex_5slots_3
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3276_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1]; [re setFragmentTexture:src atIndex:2]; [re setFragmentTexture:src atIndex:3]; [re setFragmentTexture:src atIndex:4];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3276_frag_multitex_5slots_3", 4);
    }
    // 3277: frag_multitex_6slots_4
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3277_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1]; [re setFragmentTexture:src atIndex:2]; [re setFragmentTexture:src atIndex:3]; [re setFragmentTexture:src atIndex:4]; [re setFragmentTexture:src atIndex:5];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3277_frag_multitex_6slots_4", 4);
    }
    // 3278: frag_multitex_2slots_5
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3278_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3278_frag_multitex_2slots_5", 4);
    }
    // 3279: frag_multitex_3slots_6
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3279_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1]; [re setFragmentTexture:src atIndex:2];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3279_frag_multitex_3slots_6", 4);
    }
    // 3280: frag_multitex_4slots_7
    {
        id<MTLTexture> src = mk_pat16();
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_t3280_w72", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:src atIndex:0]; [re setFragmentTexture:src atIndex:1]; [re setFragmentTexture:src atIndex:2]; [re setFragmentTexture:src atIndex:3];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3280_frag_multitex_4slots_7", 4);
    }
    // 3281: vert_tex2d_lod0_0
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3281_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3281_vert_tex2d_lod0_0", 4);
    }
    // 3282: vert_tex2d_lod1_1
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3282_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3282_vert_tex2d_lod1_1", 4);
    }
    // 3283: vert_tex2d_lod2_2
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3283_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3283_vert_tex2d_lod2_2", 4);
    }
    // 3284: vert_tex2d_lod3_3
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3284_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3284_vert_tex2d_lod3_3", 4);
    }
    // 3285: vert_tex2d_lod0_4
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3285_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3285_vert_tex2d_lod0_4", 4);
    }
    // 3286: vert_tex2d_lod1_5
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3286_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3286_vert_tex2d_lod1_5", 4);
    }
    // 3287: vert_tex2d_lod2_6
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3287_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3287_vert_tex2d_lod2_6", 4);
    }
    // 3288: vert_tex2d_lod3_7
    {
        id<MTLTexture> src = mk_mip16();
        const float q[12] = { -0.875f,-0.75f, 0.875f,-0.75f, 0.875f,0.75f, -0.875f,-0.75f, 0.875f,0.75f, -0.875f,0.75f };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_t3288_w72", @"fs_col_vout_w48", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w72(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w72(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0]; [re setVertexTexture:src atIndex:0];
        [re setVertexSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "3288_vert_tex2d_lod3_7", 4);
    }
}
