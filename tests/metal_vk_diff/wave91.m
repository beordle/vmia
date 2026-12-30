// Wave 91 (+100 tests; Advanced Vertex Streams, Per-Instance StepRate, FrontFacing & Multi-Viewport)

static id<MTLTexture> make_rt_w91(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w91(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w91(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w91] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w91] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave91_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w91(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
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
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5089_vtx_inst_sr1_n4_00", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5090_vtx_inst_sr2_n5_01", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5091_vtx_inst_sr3_n6_02", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5092_vtx_inst_sr1_n7_03", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5093_vtx_inst_sr2_n4_04", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5094_vtx_inst_sr3_n5_05", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5095_vtx_inst_sr1_n6_06", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5096_vtx_inst_sr2_n7_07", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5097_vtx_inst_sr3_n4_08", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5098_vtx_inst_sr1_n5_09", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5099_vtx_inst_sr2_n6_10", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5100_vtx_inst_sr3_n7_11", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5101_vtx_inst_sr1_n4_12", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5102_vtx_inst_sr2_n5_13", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5103_vtx_inst_sr3_n6_14", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5104_vtx_inst_sr1_n7_15", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5105_vtx_inst_sr2_n4_16", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5106_vtx_inst_sr3_n5_17", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5107_vtx_inst_sr1_n6_18", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5108_vtx_inst_sr2_n7_19", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5109_vtx_inst_sr3_n4_20", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5110_vtx_inst_sr1_n5_21", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5111_vtx_inst_sr2_n6_22", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5112_vtx_inst_sr3_n7_23", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5113_vtx_inst_sr1_n4_24", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5114_vtx_inst_sr2_n5_25", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5115_vtx_inst_sr3_n6_26", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5116_vtx_inst_sr1_n7_27", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5117_vtx_inst_sr2_n4_28", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5118_vtx_inst_sr3_n5_29", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5119_vtx_inst_sr1_n6_30", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5120_vtx_inst_sr2_n7_31", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5121_vtx_inst_sr3_n4_32", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5122_vtx_inst_sr1_n5_33", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5123_vtx_inst_sr2_n6_34", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5124_vtx_inst_sr3_n7_35", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5125_vtx_inst_sr1_n4_36", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:5]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5126_vtx_inst_sr2_n5_37", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 3;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:6]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5127_vtx_inst_sr3_n6_38", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 1;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_fragcoord_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tri[6] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f};
        float offs[16] = {-0.55f,-0.55f, 0.0f,-0.55f, 0.55f,-0.55f, -0.55f,0.1f, 0.0f,0.1f, 0.55f,0.1f, -0.25f,0.6f, 0.25f,0.6f};
        float cols[32];
        for (int i=0;i<8;++i) { cols[i*4]=(i&1)?0.9f:0.2f; cols[i*4+1]=(i&2)?0.9f:0.2f; cols[i*4+2]=(i&4)?0.9f:0.3f; cols[i*4+3]=1.0f; }
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tri length:sizeof(tri) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0.05,0.05,0.08,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:7]; [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5128_vtx_inst_sr1_n7_39", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5129_vtx_frontfacing_cw_00", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5130_vtx_frontfacing_ccw_01", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5131_vtx_frontfacing_cw_02", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5132_vtx_frontfacing_ccw_03", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5133_vtx_frontfacing_cw_04", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5134_vtx_frontfacing_ccw_05", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5135_vtx_frontfacing_cw_06", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5136_vtx_frontfacing_ccw_07", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5137_vtx_frontfacing_cw_08", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5138_vtx_frontfacing_ccw_09", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5139_vtx_frontfacing_cw_10", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5140_vtx_frontfacing_ccw_11", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5141_vtx_frontfacing_cw_12", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5142_vtx_frontfacing_ccw_13", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5143_vtx_frontfacing_cw_14", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5144_vtx_frontfacing_ccw_15", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5145_vtx_frontfacing_cw_16", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5146_vtx_frontfacing_ccw_17", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5147_vtx_frontfacing_cw_18", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5148_vtx_frontfacing_ccw_19", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5149_vtx_frontfacing_cw_20", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5150_vtx_frontfacing_ccw_21", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5151_vtx_frontfacing_cw_22", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5152_vtx_frontfacing_ccw_23", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5153_vtx_frontfacing_cw_24", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5154_vtx_frontfacing_ccw_25", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5155_vtx_frontfacing_cw_26", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5156_vtx_frontfacing_ccw_27", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5157_vtx_frontfacing_cw_28", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_inst_rate_w91", @"fs_two_sided_w91", MTLPixelFormatRGBA8Unorm, vd, nil);
        float tris[12] = {-0.8f,-0.8f, 0.8f,-0.8f, 0.0f,0.8f,  -0.8f,-0.8f, 0.0f,0.8f, 0.8f,-0.8f};
        float off[4] = {-0.35f, 0.0f, 0.35f, 0.0f};
        float col[8] = {0.9f,0.2f,0.2f,1.0f, 0.2f,0.85f,0.3f,1.0f};
        id<MTLBuffer> b0 = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b1 = [dev newBufferWithBytes:off length:sizeof(off) options:MTLResourceStorageModeShared];
        id<MTLBuffer> b2 = [dev newBufferWithBytes:col length:sizeof(col) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setFrontFacingWinding:MTLWindingCounterClockwise]; [re setCullMode:MTLCullModeNone];
        [re setVertexBuffer:b0 offset:0 atIndex:0]; [re setVertexBuffer:b1 offset:0 atIndex:1]; [re setVertexBuffer:b2 offset:0 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re setVertexBufferOffset:24 atIndex:0]; [re setVertexBufferOffset:8 atIndex:1]; [re setVertexBufferOffset:16 atIndex:2];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5158_vtx_frontfacing_ccw_29", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 0) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5159_vtx_4tile_vp_sc_00", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 1) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5160_vtx_4tile_vp_sc_01", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 2) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5161_vtx_4tile_vp_sc_02", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 3) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5162_vtx_4tile_vp_sc_03", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 4) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5163_vtx_4tile_vp_sc_04", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 5) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5164_vtx_4tile_vp_sc_05", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 6) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5165_vtx_4tile_vp_sc_06", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 7) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5166_vtx_4tile_vp_sc_07", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 8) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5167_vtx_4tile_vp_sc_08", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 9) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5168_vtx_4tile_vp_sc_09", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 10) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5169_vtx_4tile_vp_sc_10", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 11) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5170_vtx_4tile_vp_sc_11", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 12) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5171_vtx_4tile_vp_sc_12", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 13) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5172_vtx_4tile_vp_sc_13", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 14) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5173_vtx_4tile_vp_sc_14", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 15) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5174_vtx_4tile_vp_sc_15", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 16) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5175_vtx_4tile_vp_sc_16", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 17) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5176_vtx_4tile_vp_sc_17", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 18) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5177_vtx_4tile_vp_sc_18", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 19) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5178_vtx_4tile_vp_sc_19", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 20) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5179_vtx_4tile_vp_sc_20", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 21) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5180_vtx_4tile_vp_sc_21", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 22) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5181_vtx_4tile_vp_sc_22", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 23) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5182_vtx_4tile_vp_sc_23", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 24) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5183_vtx_4tile_vp_sc_24", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 25) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5184_vtx_4tile_vp_sc_25", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 26) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5185_vtx_4tile_vp_sc_26", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 27) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5186_vtx_4tile_vp_sc_27", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 28) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5187_vtx_4tile_vp_sc_28", 4);
    }
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_const_col_w82", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w91(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        float cs[4][4] = {{0.9f,0.2f,0.2f,1}, {0.2f,0.9f,0.2f,1}, {0.2f,0.3f,0.95f,1}, {0.9f,0.8f,0.2f,1}};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w91(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso];
        for (int q = 0; q < 4; ++q) {
            uint32_t qx = (q & 1) * 32, qy = (q >> 1) * 32;
            [re setViewport:(MTLViewport){(double)qx, (double)qy, 32.0, 32.0, 0.0, 1.0}];
            [re setScissorRect:(MTLScissorRect){qx + 2, qy + 2, 28, 28}];
            [re setFragmentBytes:cs[(q + 29) & 3] length:16 atIndex:0];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "5188_vtx_4tile_vp_sc_29", 4);
    }
    }
}
