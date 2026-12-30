// Wave 90 (+100 tests; Function Constants, Inline Samplers, Multi-Texture & 1D/View Queries)

static id<MTLTexture> make_rt_w90(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w90(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w90(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w90] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w90] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave90_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w90(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };
    (void)run_fs;
    id<MTLSamplerState> (^mk_smp)(MTLSamplerMinMagFilter, MTLSamplerMipFilter, MTLSamplerAddressMode) =
        ^(MTLSamplerMinMagFilter f, MTLSamplerMipFilter mf, MTLSamplerAddressMode am) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = f; sd.magFilter = f; sd.mipFilter = mf;
        sd.sAddressMode = am; sd.tAddressMode = am; sd.rAddressMode = am;
        return [dev newSamplerStateWithDescriptor:sd];
    };
    (void)mk_smp;
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 0u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4989_fc_i0_m0_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 0u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4990_fc_i1_m0_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 1u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4991_fc_i0_m1_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 1u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4992_fc_i1_m1_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 2u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4993_fc_i0_m2_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 2u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4994_fc_i1_m2_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 3u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4995_fc_i0_m3_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 3u; float f_sc = 0.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4996_fc_i1_m3_s0", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 0u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4997_fc_i0_m0_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 0u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4998_fc_i1_m0_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 1u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4999_fc_i0_m1_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 1u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5000_fc_i1_m1_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 2u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5001_fc_i0_m2_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 2u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5002_fc_i1_m2_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 3u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5003_fc_i0_m3_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 3u; float f_sc = 0.75f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5004_fc_i1_m3_s1", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 0u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5005_fc_i0_m0_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 0u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5006_fc_i1_m0_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 1u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5007_fc_i0_m1_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 1u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5008_fc_i1_m1_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 2u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5009_fc_i0_m2_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 2u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5010_fc_i1_m2_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 3u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5011_fc_i0_m3_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 3u; float f_sc = 1.00f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5012_fc_i1_m3_s2", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 0u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5013_fc_i0_m0_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 0u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5014_fc_i1_m0_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 1u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5015_fc_i0_m1_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 1u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5016_fc_i1_m1_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 2u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5017_fc_i0_m2_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 2u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5018_fc_i1_m2_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 3u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5019_fc_i0_m3_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 3u; float f_sc = 1.25f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5020_fc_i1_m3_s3", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 0u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5021_fc_i0_m0_s4", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 0u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5022_fc_i1_m0_s4", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 1u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5023_fc_i0_m1_s4", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 1u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5024_fc_i1_m1_s4", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 2u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5025_fc_i0_m2_s4", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 2u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5026_fc_i1_m2_s4", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 0; uint32_t u_mode = 3u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5027_fc_i0_m3_s4", 4);
    }
    {
        MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
        bool b_inv = 1; uint32_t u_mode = 3u; float f_sc = 1.50f;
        [fcv setConstantValue:&b_inv type:MTLDataTypeBool atIndex:90];
        [fcv setConstantValue:&u_mode type:MTLDataTypeUInt atIndex:91];
        [fcv setConstantValue:&f_sc type:MTLDataTypeFloat atIndex:92];
        id<MTLFunction> fs = [lib newFunctionWithName:@"fs_fc_w90" constantValues:fcv error:nil];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"]; pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5028_fc_i1_m3_s4", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+0)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5029_tex_inline_smp_00", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+17)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5030_tex_inline_smp_01", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+34)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5031_tex_inline_smp_02", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+51)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5032_tex_inline_smp_03", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+68)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5033_tex_inline_smp_04", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+85)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5034_tex_inline_smp_05", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+102)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5035_tex_inline_smp_06", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+119)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5036_tex_inline_smp_07", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+136)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5037_tex_inline_smp_08", 4);
    }
    {
        id<MTLTexture> t = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*13+153)&255; px[i*4+1]=(i*7)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_inline_smp_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5038_tex_inline_smp_09", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+90)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5039_tex_multi4_10", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+99)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5040_tex_multi4_11", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+108)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5041_tex_multi4_12", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+117)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5042_tex_multi4_13", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+126)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5043_tex_multi4_14", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+135)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5044_tex_multi4_15", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+144)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5045_tex_multi4_16", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+153)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5046_tex_multi4_17", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+162)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5047_tex_multi4_18", 4);
    }
    {
        id<MTLTexture> ts[4];
        for (int k = 0; k < 4; ++k) {
            ts[k] = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
            uint8_t px[16*16*4];
            for (int i = 0; i < 256; ++i) { px[i*4]=(i*(k*5+3)+171)&255; px[i*4+1]=(i*11+k*40)&255; px[i*4+2]=k*60+30; px[i*4+3]=255; }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_multi_tex4_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int k = 0; k < 4; ++k) [re setFragmentTexture:ts[k] atIndex:k];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeRepeat) atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeMirrorRepeat) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5048_tex_multi4_19", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+0)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5049_tex1d_smp_read_00", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+11)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5050_tex1d_smp_read_01", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+22)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5051_tex1d_smp_read_02", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+33)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5052_tex1d_smp_read_03", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+44)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5053_tex1d_smp_read_04", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+55)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5054_tex1d_smp_read_05", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+66)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5055_tex1d_smp_read_06", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+77)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5056_tex1d_smp_read_07", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+88)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5057_tex1d_smp_read_08", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+99)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5058_tex1d_smp_read_09", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+110)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5059_tex1d_smp_read_10", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+121)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5060_tex1d_smp_read_11", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+132)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5061_tex1d_smp_read_12", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+143)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5062_tex1d_smp_read_13", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.height = 1; td.depth = 1; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[32*4]; for (int i=0;i<32;++i) { px[i*4]=(i*8+154)&255; px[i*4+1]=255-i*8; px[i*4+2]=128; px[i*4+3]=255; }
        [t replaceRegion:MTLRegionMake1D(0,32) mipmapLevel:0 withBytes:px bytesPerRow:128];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1d_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5063_tex1d_smp_read_14", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+105)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5064_tex1da_smp_15", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+112)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5065_tex1da_smp_16", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+119)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5066_tex1da_smp_17", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+126)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5067_tex1da_smp_18", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+133)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5068_tex1da_smp_19", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+140)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5069_tex1da_smp_20", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+147)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5070_tex1da_smp_21", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+154)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5071_tex1da_smp_22", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+161)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5072_tex1da_smp_23", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+168)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5073_tex1da_smp_24", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+175)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5074_tex1da_smp_25", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+182)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5075_tex1da_smp_26", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 1; td.depth = 1; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint8_t px[16*4];
        for (uint32_t sl=0; sl<4; ++sl) {
            for (int i=0;i<16;++i) { px[i*4]=sl*60+20; px[i*4+1]=(i*16+189)&255; px[i*4+2]=200-sl*40; px[i*4+3]=255; }
            [t replaceRegion:MTLRegionMake1D(0,16) mipmapLevel:0 slice:sl withBytes:px bytesPerRow:64 bytesPerImage:64];
        }
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_tex1da_w90", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:t atIndex:0];
        [re setFragmentSamplerState:mk_smp(MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge) atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5076_tex1da_smp_27", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+140)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5077_tex_2da_slice_view_s0_28", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+145)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(1,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5078_tex_2da_slice_view_s1_29", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+150)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(2,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5079_tex_2da_slice_view_s2_30", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+155)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(3,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5080_tex_2da_slice_view_s3_31", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+160)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5081_tex_2da_slice_view_s0_32", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+165)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(1,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5082_tex_2da_slice_view_s1_33", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+170)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(2,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5083_tex_2da_slice_view_s2_34", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+175)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(3,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5084_tex_2da_slice_view_s3_35", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+180)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(0,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5085_tex_2da_slice_view_s0_36", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+185)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(1,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5086_tex_2da_slice_view_s1_37", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+190)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(2,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5087_tex_2da_slice_view_s2_38", 4);
    }
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType2DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta = [dev newTextureWithDescriptor:td];
        uint8_t px[16*16*4];
        for (uint32_t s=0; s<4; ++s) {
            for (int i=0;i<256;++i) { px[i*4]=s*60+15; px[i*4+1]=(i&15)*16; px[i*4+2]=((i>>4)*16+195)&255; px[i*4+3]=255; }
            [ta replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:64 bytesPerImage:1024];
        }
        id<MTLTexture> vw = [ta newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0,1) slices:NSMakeRange(3,1)];
        id<MTLTexture> rt = make_rt_w90(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_vis2d_f_w76", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w90(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:vw atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5088_tex_2da_slice_view_s3_39", 4);
    }
    }
}
