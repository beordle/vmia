// Wave 81 (+100 tests; Vertex Pipeline, Formats, Instancing, Indexing & Topologies)

static id<MTLTexture> make_rt_w81(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w81(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w81(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w81] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w81] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave81_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w81(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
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
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 0) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 0) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4089_vtx_f32x4_inst1_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 11) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 7) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4090_vtx_u8x4n_inst2_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 22) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 14) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4091_vtx_u16x4n_inst3_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 33) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 21) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4092_vtx_s8x4n_inst4_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 44) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 28) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4093_vtx_f32x4_inst1_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 55) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 35) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4094_vtx_u8x4n_inst2_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 66) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 42) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4095_vtx_u16x4n_inst3_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 77) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 49) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4096_vtx_s8x4n_inst4_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 88) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 56) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4097_vtx_f32x4_inst1_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 99) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 63) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4098_vtx_u8x4n_inst2_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 110) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 70) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4099_vtx_u16x4n_inst3_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 121) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 77) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4100_vtx_s8x4n_inst4_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 132) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 84) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4101_vtx_f32x4_inst1_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 143) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 91) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4102_vtx_u8x4n_inst2_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 154) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 98) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4103_vtx_u16x4n_inst3_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 165) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 105) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4104_vtx_s8x4n_inst4_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 176) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 112) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4105_vtx_f32x4_inst1_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 187) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 119) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4106_vtx_u8x4n_inst2_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 198) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 126) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4107_vtx_u16x4n_inst3_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 209) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 133) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4108_vtx_s8x4n_inst4_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 220) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 140) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4109_vtx_f32x4_inst1_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 231) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 147) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4110_vtx_u8x4n_inst2_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 242) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 154) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4111_vtx_u16x4n_inst3_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 253) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 161) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4112_vtx_s8x4n_inst4_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 264) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 168) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4113_vtx_f32x4_inst1_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 275) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 175) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4114_vtx_u8x4n_inst2_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 286) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 182) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4115_vtx_u16x4n_inst3_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 297) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 189) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4116_vtx_s8x4n_inst4_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 308) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 196) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4117_vtx_f32x4_inst1_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 319) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 203) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4118_vtx_u8x4n_inst2_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 330) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 210) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4119_vtx_u16x4n_inst3_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 341) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 217) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:1];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4120_vtx_s8x4n_inst4_bi1", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 352) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 224) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4121_vtx_f32x4_inst1_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 363) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 231) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4122_vtx_u8x4n_inst2_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 374) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 238) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4123_vtx_u16x4n_inst3_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 385) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 245) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:2];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4124_vtx_s8x4n_inst4_bi2", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 16;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 396) & 255);
        if (16 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 252) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4125_vtx_f32x4_inst1_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 407) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 259) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4126_vtx_u8x4n_inst2_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUShort4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 8;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 418) & 255);
        if (8 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 266) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4127_vtx_u16x4n_inst3_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8; vd.layouts[1].stride = 4;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float pos[6] = {-0.7f, -0.7f, 0.7f, -0.7f, 0.0f, 0.7f};
        id<MTLBuffer> bp = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
        uint8_t cbuf[64];
        for (int i = 0; i < 64; ++i) cbuf[i] = (uint8_t)((i * 37 + 429) & 255);
        if (4 == 16) {
            float *fp = (float *)cbuf;
            for (int i = 0; i < 12; ++i) fp[i] = (float)((i * 19 + 273) % 100) / 100.0f;
        }
        id<MTLBuffer> bc = [dev newBufferWithBytes:cbuf length:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0.05,0.05,0.1,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:bp offset:0 atIndex:0]; [re setVertexBuffer:bc offset:0 atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4128_vtx_s8x4n_inst4_bi0", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4129_vtx_idx_u16_00", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4130_vtx_idx_u32_01", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4131_vtx_idx_u16_02", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4132_vtx_idx_u32_03", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:2 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4133_vtx_idx_u16_04", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:8 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4134_vtx_idx_u32_05", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4135_vtx_idx_u16_06", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4136_vtx_idx_u32_07", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4137_vtx_idx_u16_08", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4138_vtx_idx_u32_09", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:2 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4139_vtx_idx_u16_10", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:8 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4140_vtx_idx_u32_11", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4141_vtx_idx_u16_12", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4142_vtx_idx_u32_13", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:4 instanceCount:1 baseVertex:0 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4143_vtx_idx_u16_14", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4144_vtx_idx_u32_15", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:2 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4145_vtx_idx_u16_16", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:8 instanceCount:1 baseVertex:1 baseInstance:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4146_vtx_idx_u32_17", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t args[4] = {3u, 2u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:16 options:MTLResourceStorageModeShared];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4147_vtx_ind_u16_18", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t iargs[5] = {6u, 1u, 0u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:iargs length:20 options:MTLResourceStorageModeShared];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:4 indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4148_vtx_ind_u32_19", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t args[4] = {3u, 2u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:16 options:MTLResourceStorageModeShared];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4149_vtx_ind_u16_20", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t iargs[5] = {6u, 1u, 0u, 1u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:iargs length:20 options:MTLResourceStorageModeShared];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0 indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4150_vtx_ind_u32_21", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t args[4] = {3u, 2u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:16 options:MTLResourceStorageModeShared];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4151_vtx_ind_u16_22", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t iargs[5] = {6u, 1u, 0u, 1u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:iargs length:20 options:MTLResourceStorageModeShared];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:8 indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4152_vtx_ind_u32_23", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t args[4] = {3u, 2u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:16 options:MTLResourceStorageModeShared];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4153_vtx_ind_u16_24", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t iargs[5] = {6u, 1u, 0u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:iargs length:20 options:MTLResourceStorageModeShared];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:4 indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4154_vtx_ind_u32_25", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t args[4] = {3u, 2u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:16 options:MTLResourceStorageModeShared];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4155_vtx_ind_u16_26", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t iargs[5] = {6u, 1u, 0u, 1u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:iargs length:20 options:MTLResourceStorageModeShared];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0 indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4156_vtx_ind_u32_27", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t args[4] = {3u, 2u, 0u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:16 options:MTLResourceStorageModeShared];
        [re drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4157_vtx_ind_u16_28", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[5 * 6] = {
            -0.8f,-0.8f, 1,0.1f,0.1f,1,  0.8f,-0.8f, 0.1f,1,0.1f,1,  0.8f,0.8f, 0.1f,0.1f,1,1,
            -0.8f,0.8f, 1,1,0.1f,1,      0.0f,0.0f, 1,0.1f,1,1
        };
        uint16_t i16[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        uint32_t i32[12] = {0,1,2, 0,2,3, 0,1,4, 1,2,4};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        
        uint32_t iargs[5] = {6u, 1u, 0u, 1u, 0u};
        id<MTLBuffer> ind = [dev newBufferWithBytes:iargs length:20 options:MTLResourceStorageModeShared];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:8 indirectBuffer:ind indirectBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4158_vtx_ind_u32_29", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-0.8f,-0.8f, 1,0.2f,0.1f,1, 0.8f,-0.8f, 0.2f,1,0.1f,1, -0.8f,0.8f, 0.1f,0.2f,1,1, 0.8f,0.8f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4159_vtx_topo_tristrip_00", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 2.5f,-0.25f, 0.2f,1,0.1f,1, -2.5f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4160_vtx_topo_line_01", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 0.0f,-0.25f, 0.2f,1,0.1f,1, 0.0f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4161_vtx_topo_linestrip_02", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-0.8f,-0.8f, 1,0.2f,0.1f,1, 0.8f,-0.8f, 0.2f,1,0.1f,1, -0.8f,0.8f, 0.1f,0.2f,1,1, 0.8f,0.8f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4162_vtx_topo_tristrip_03", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 2.5f,-0.25f, 0.2f,1,0.1f,1, -2.5f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4163_vtx_topo_line_04", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 0.0f,-0.25f, 0.2f,1,0.1f,1, 0.0f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4164_vtx_topo_linestrip_05", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-0.8f,-0.8f, 1,0.2f,0.1f,1, 0.8f,-0.8f, 0.2f,1,0.1f,1, -0.8f,0.8f, 0.1f,0.2f,1,1, 0.8f,0.8f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4165_vtx_topo_tristrip_06", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 2.5f,-0.25f, 0.2f,1,0.1f,1, -2.5f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4166_vtx_topo_line_07", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 0.0f,-0.25f, 0.2f,1,0.1f,1, 0.0f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4167_vtx_topo_linestrip_08", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-0.8f,-0.8f, 1,0.2f,0.1f,1, 0.8f,-0.8f, 0.2f,1,0.1f,1, -0.8f,0.8f, 0.1f,0.2f,1,1, 0.8f,0.8f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4168_vtx_topo_tristrip_09", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 2.5f,-0.25f, 0.2f,1,0.1f,1, -2.5f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4169_vtx_topo_line_10", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vfmt_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[4 * 6] = {-2.5f,-0.25f, 1,0.2f,0.1f,1, 0.0f,-0.25f, 0.2f,1,0.1f,1, 0.0f,0.25f, 0.1f,0.2f,1,1, 2.5f,0.25f, 1,1,0.2f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:4];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4170_vtx_topo_linestrip_11", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.4f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4171_vtx_flat_12", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.6f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4172_vtx_flat_13", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.8f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4173_vtx_flat_14", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.0f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4174_vtx_flat_15", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.2f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4175_vtx_flat_16", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.4f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4176_vtx_flat_17", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.6f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4177_vtx_flat_18", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.8f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4178_vtx_flat_19", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.0f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4179_vtx_flat_20", 4);
    }
    {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 8; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 24;
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vflat_w81", @"fs_vflat_w81", MTLPixelFormatRGBA8Unorm, vd, nil);
        float verts[3 * 6] = {-0.8f,-0.8f, 0.2f,0.9f,0.2f,1, 0.8f,-0.8f, 0.2f,0.3f,0.9f,1, 0.0f,0.8f, 0.9f,0.2f,0.8f,1};
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4180_vtx_flat_21", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+286)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4181_vtx_tex_read_22", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+299)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4182_vtx_tex_read_23", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+312)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4183_vtx_tex_read_24", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+325)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4184_vtx_tex_read_25", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+338)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4185_vtx_tex_read_26", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+351)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4186_vtx_tex_read_27", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+364)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4187_vtx_tex_read_28", 4);
    }
    {
        id<MTLTexture> vt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t px[16*16*4];
        for (int i = 0; i < 256; ++i) { px[i*4]=(i*7+377)&255; px[i*4+1]=(i*11)&255; px[i*4+2]=180; px[i*4+3]=255; }
        [vt replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_vtx_tex_w81", @"fs_vcol_w81", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = make_rt_w81(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w81(rt, MTLClearColorMake(0,0,0,1))];
        [re setRenderPipelineState:pso]; [re setVertexTexture:vt atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "4188_vtx_tex_read_29", 4);
    }
    }
}
