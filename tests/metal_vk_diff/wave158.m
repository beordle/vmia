// Wave 158 (+2,000 tests -> 20,311 total!):
// Section A (500): Exotic Texture Types (1D, 1DArray, 3D, CubeArray, TextureBuffer)
// Section B (500): Gather & GatherCompare Matrix (2D x/y/z/w + ConstOffset, 2DArray, Depth2D GatherCompare)
// Section C (500): Function Constants Specialization Matrix (Render 250 + Compute 250)
// Section D (500): GPU-Driven Indirect Cull (150), 2D Fluid Diffusion (125), Cloth Verlet (125), Gray-Scott Reaction-Diffusion Ping-Pong (100)

static void dump_tex_wh_w158(const char *dir, const char *name, id<MTLTexture> tex, uint32_t w, uint32_t h) {
    size_t sz = (size_t)w * h * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4u fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static void run_wave158_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    const NSUInteger S = 8;
    char tname[96];
    id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);

    // =========================================================================
    // Section A: Exotic Texture Sampling (1D, 1DArray, 3D, CubeArray, TextureBuffer) (500 tests)
    // =========================================================================
    {
        int idx = 0;
        // A1: 100 texture1d<float>
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
        d1.textureType = MTLTextureType1D; d1.pixelFormat = MTLPixelFormatRGBA8Unorm; d1.width = 16; d1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1d = [dev newTextureWithDescriptor:d1];
        uint8_t p1d[16 * 4];
        for (int x = 0; x < 16; ++x) { p1d[x*4+0]=(uint8_t)(x*16); p1d[x*4+1]=(uint8_t)(255-x*15); p1d[x*4+2]=(uint8_t)((x*37)&255); p1d[x*4+3]=255; }
        [t1d replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:p1d bytesPerRow:0];
        id<MTLRenderPipelineState> p1 = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_tex1d", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 100; ++k) {
            float u[2] = {0.5f + 0.15f * (float)(k % 10), 0.07f * (float)(k / 10)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p1]; [enc setFragmentTexture:t1d atIndex:0]; [enc setFragmentBytes:u length:8 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_tex_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        // A2: 100 texture1d_array<float>
        MTLTextureDescriptor *d1a = [MTLTextureDescriptor new];
        d1a.textureType = MTLTextureType1DArray; d1a.pixelFormat = MTLPixelFormatRGBA8Unorm; d1a.width = 16; d1a.arrayLength = 4; d1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1da = [dev newTextureWithDescriptor:d1a];
        for (int sl = 0; sl < 4; ++sl) {
            for (int x = 0; x < 16; ++x) { p1d[x*4+0]=(uint8_t)(sl*60+x*10); p1d[x*4+1]=(uint8_t)(240-sl*40-x*8); p1d[x*4+2]=(uint8_t)(50+x*12); p1d[x*4+3]=255; }
            [t1da replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 slice:(NSUInteger)sl withBytes:p1d bytesPerRow:0 bytesPerImage:0];
        }
        id<MTLRenderPipelineState> p1a = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_tex1da", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 100; ++k) {
            uint32_t sl = (uint32_t)(k & 3); float off = 0.04f * (float)(k / 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p1a]; [enc setFragmentTexture:t1da atIndex:0];
            [enc setFragmentBytes:&sl length:4 atIndex:0]; [enc setFragmentBytes:&off length:4 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_tex_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        // A3: 100 texture3d<float>
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 8; d3.height = 8; d3.depth = 8; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:d3];
        uint8_t p3d[8 * 8 * 8 * 4];
        for (int z = 0; z < 8; ++z) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int o = ((z * 8 + y) * 8 + x) * 4;
            p3d[o+0]=(uint8_t)(x*32+16); p3d[o+1]=(uint8_t)(y*32+16); p3d[o+2]=(uint8_t)(z*32+16); p3d[o+3]=255;
        }
        [t3d replaceRegion:MTLRegionMake3D(0,0,0,8,8,8) mipmapLevel:0 slice:0 withBytes:p3d bytesPerRow:8*4 bytesPerImage:8*8*4];
        id<MTLRenderPipelineState> p3 = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_tex3d", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 100; ++k) {
            float u[2] = {0.05f + 0.045f * (float)(k % 20), 0.6f + 0.08f * (float)(k / 20)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:p3]; [enc setFragmentTexture:t3d atIndex:0]; [enc setFragmentBytes:u length:8 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_tex_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        // A4: 100 texturecube_array<float>
        MTLTextureDescriptor *dca = [MTLTextureDescriptor new];
        dca.textureType = MTLTextureTypeCubeArray; dca.pixelFormat = MTLPixelFormatRGBA8Unorm;
        dca.width = 8; dca.height = 8; dca.arrayLength = 2; dca.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tca = [dev newTextureWithDescriptor:dca];
        uint8_t pc[8 * 8 * 4];
        for (int sl = 0; sl < 12; ++sl) {
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                pc[o+0]=(uint8_t)((sl*21+x*16)&255); pc[o+1]=(uint8_t)((255-sl*18+y*14)&255); pc[o+2]=(uint8_t)(40+sl*17); pc[o+3]=255;
            }
            [tca replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:pc bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLRenderPipelineState> pca = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_cubea", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 100; ++k) {
            uint32_t u[2] = {(uint32_t)(k % 3), (uint32_t)((k / 3) & 1)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pca]; [enc setFragmentTexture:tca atIndex:0]; [enc setFragmentBytes:u length:8 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_tex_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        // A5: 100 texture_buffer<float, access::read>
        uint8_t tbData[64 * 4];
        for (int i = 0; i < 64; ++i) { tbData[i*4+0]=(uint8_t)(i*4); tbData[i*4+1]=(uint8_t)(255-i*3); tbData[i*4+2]=(uint8_t)((i*19)&255); tbData[i*4+3]=255; }
        id<MTLBuffer> rawB = [dev newBufferWithBytes:tbData length:sizeof(tbData) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *tbd = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead];
        id<MTLTexture> tbuf = [rawB newTextureWithDescriptor:tbd offset:0 bytesPerRow:sizeof(tbData)];
        id<MTLRenderPipelineState> ptb = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_texbuf", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 100; ++k) {
            uint32_t base = (uint32_t)(k & 63);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:ptb]; [enc setFragmentTexture:tbuf atIndex:0]; [enc setFragmentBytes:&base length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_tex_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section B: Gather & GatherCompare Matrix (500 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLTexture> tG2 = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 8, 8, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pg[8 * 8 * 4];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            int o = (y * 8 + x) * 4;
            pg[o+0]=(uint8_t)(20+x*30); pg[o+1]=(uint8_t)(20+y*30); pg[o+2]=(uint8_t)(230-(x+y)*14); pg[o+3]=(uint8_t)(40+((x^y)*28));
        }
        [tG2 replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:pg bytesPerRow:32];
        id<MTLRenderPipelineState> pG2 = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_gath2d", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 200; ++k) {
            uint32_t u[2] = {(uint32_t)(k & 3), (uint32_t)((k >> 2) & 1)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pG2]; [enc setFragmentTexture:tG2 atIndex:0]; [enc setFragmentBytes:u length:8 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_gath_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        MTLTextureDescriptor *ga = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
        ga.textureType = MTLTextureType2DArray; ga.arrayLength = 4; ga.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tGA = [dev newTextureWithDescriptor:ga];
        for (int sl = 0; sl < 4; ++sl) {
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                pg[o+0]=(uint8_t)(sl*55+x*12); pg[o+1]=(uint8_t)(220-sl*45+y*8); pg[o+2]=(uint8_t)(30+x*15+y*10); pg[o+3]=255;
            }
            [tGA replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:(NSUInteger)sl withBytes:pg bytesPerRow:32 bytesPerImage:256];
        }
        id<MTLRenderPipelineState> pGA = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_gath2da", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 150; ++k) {
            uint32_t u[2] = {(uint32_t)(k % 3), (uint32_t)((k / 3) & 3)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pGA]; [enc setFragmentTexture:tGA atIndex:0]; [enc setFragmentBytes:u length:8 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_gath_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:8 height:8 mipmapped:NO];
        dd.usage = MTLTextureUsageShaderRead; dd.storageMode = MTLStorageModeShared;
        id<MTLTexture> dTex = [dev newTextureWithDescriptor:dd];
        float dp[64];
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) dp[y * 8 + x] = 0.1f + 0.012f * (float)(y * 8 + x);
        [dTex replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:dp bytesPerRow:32];
        id<MTLRenderPipelineState> pGC = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_gath_cmp", MTLPixelFormatRGBA8Unorm, nil, nil);
        for (int k = 0; k < 150; ++k) {
            float refZ = 0.05f + 0.006f * (float)k;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pGC]; [enc setFragmentTexture:dTex atIndex:0]; [enc setFragmentBytes:&refZ length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_gath_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }
    }

    // =========================================================================
    // Section C: Function Constants Specialization Matrix (Render 250 + Compute 250)
    // =========================================================================
    {
        int idx = 0;
        id<MTLRenderPipelineState> fcR[12];
        id<MTLComputePipelineState> fcC[12];
        for (int p = 0; p < 12; ++p) {
            bool fl = (p & 1) != 0;
            uint32_t md = (uint32_t)((p / 2) % 3);
            float gn = (p >= 6) ? 0.75f : 0.45f;
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            [fcv setConstantValue:&fl type:MTLDataTypeBool atIndex:1580];
            [fcv setConstantValue:&md type:MTLDataTypeUInt atIndex:1581];
            [fcv setConstantValue:&gn type:MTLDataTypeFloat atIndex:1582];
            id<MTLFunction> fsFn = [lib newFunctionWithName:@"fs_w158_fc" constantValues:fcv error:nil];
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            rpd.fragmentFunction = fsFn;
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            fcR[p] = [dev newRenderPipelineStateWithDescriptor:rpd error:nil];

            id<MTLFunction> csFn = [lib newFunctionWithName:@"cs_w158_fc" constantValues:fcv error:nil];
            fcC[p] = [dev newComputePipelineStateWithFunction:csFn error:nil];
        }
        // C1: 250 Render Function Constant tests
        for (int k = 0; k < 250; ++k) {
            float base[4] = {0.15f + 0.03f * (k % 25), 0.85f - 0.03f * (k % 20), 0.25f + 0.05f * (k % 12), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:fcR[k % 12]]; [enc setFragmentBytes:base length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [enc endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_fc_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }
        // C2: 250 Compute Function Constant tests
        id<MTLBuffer> fcOut = [dev newBufferWithLength:32 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 250; ++k) {
            uint32_t seed = (uint32_t)(k * 17 + 3);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:fcC[k % 12]];
            [ce setBuffer:fcOut offset:0 atIndex:0]; [ce setBytes:&seed length:4 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_fc_%03d", idx++);
            write_raw(out_dir, tname, fcOut.contents, 32 * 4, "u32");
        }
    }

    // =========================================================================
    // Section D: GPU-Driven Indirect Cull (150), Fluid (125), Cloth (125), Gray-Scott Ping-Pong (100)
    // =========================================================================
    {
        int idx = 0;
        // D1: 150 GPU Compute Frustum Cull -> drawIndexedPrimitives:indirectBuffer:
        id<MTLComputePipelineState> cpsCull = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w158_cull"] error:nil];
        id<MTLRenderPipelineState> pTopo = make_pso(dev, lib, @"vs_w154_topo", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        float verts[16 * 4];
        for (int q = 0; q < 4; ++q) {
            float ox = (q & 1) ? 0.5f : -0.5f, oy = (q & 2) ? 0.5f : -0.5f;
            float c[4][2] = {{ox-0.4f,oy-0.4f},{ox+0.4f,oy-0.4f},{ox+0.4f,oy+0.4f},{ox-0.4f,oy+0.4f}};
            for (int j = 0; j < 4; ++j) {
                verts[(q*4+j)*4+0]=c[j][0]; verts[(q*4+j)*4+1]=c[j][1]; verts[(q*4+j)*4+2]=0.5f; verts[(q*4+j)*4+3]=0.25f+0.2f*q;
            }
        }
        uint16_t ibData[24];
        for (int q = 0; q < 4; ++q) {
            uint16_t b = (uint16_t)(q * 4);
            uint16_t t[6] = {b, (uint16_t)(b+1), (uint16_t)(b+2), b, (uint16_t)(b+2), (uint16_t)(b+3)};
            memcpy(&ibData[q*6], t, 12);
        }
        id<MTLBuffer> vbC = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibC = [dev newBufferWithBytes:ibData length:sizeof(ibData) options:MTLResourceStorageModeShared];
        id<MTLBuffer> indB = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 150; ++k) {
            uint32_t qStart = (uint32_t)((k % 4) * 6);
            uint32_t qCnt   = (uint32_t)((1 + (k / 4) % (4 - (k % 4))) * 6);
            uint32_t cfg[4] = {qCnt, 1u, qStart, 0u};
            float tint[4] = {0.2f + 0.1f * (k % 8), 0.85f - 0.08f * (k % 7), 0.35f + 0.1f * (k % 5), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsCull];
            [ce setBuffer:indB offset:0 atIndex:0]; [ce setBytes:cfg length:16 atIndex:1];
            [ce dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.04, 0.05, 0.09, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pTopo]; [enc setVertexBuffer:vbC offset:0 atIndex:0]; [enc setVertexBytes:tint length:16 atIndex:1];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ibC indexBufferOffset:0 indirectBuffer:indB indirectBufferOffset:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_sim_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        // D2: 125 2D Fluid Diffusion 3-Step Ping-Pong Compute -> Texture Readback
        id<MTLComputePipelineState> cpsFluid = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w158_fluid"] error:nil];
        id<MTLTexture> fA = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        id<MTLTexture> fB = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1);
        for (int k = 0; k < 125; ++k) {
            uint8_t init[64 * 4];
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int o = (y * 8 + x) * 4;
                init[o+0]=(uint8_t)(((x*31+k*13)&255)); init[o+1]=(uint8_t)(((y*29+k*17)&255)); init[o+2]=(uint8_t)(80+(k&63)); init[o+3]=255;
            }
            [fA replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:init bytesPerRow:32];
            float p[4] = {0.2f + 0.1f * (k % 6), 0.1f * (k % 4), 0.08f * ((k / 4) % 5), 0.05f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsFluid];
            for (int st = 0; st < 3; ++st) {
                [ce setTexture:(st & 1) ? fB : fA atIndex:0];
                [ce setTexture:(st & 1) ? fA : fB atIndex:1];
                [ce setBytes:p length:16 atIndex:0];
                [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            }
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_sim_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, fB, S, S);
        }

        // D3: 125 Spring-Mass Cloth Verlet Integration Compute -> Point Render
        id<MTLComputePipelineState> cpsCloth = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w158_cloth"] error:nil];
        id<MTLRenderPipelineState> pPt = make_pso(dev, lib, @"vs_w154_pt", @"fs_solid", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLBuffer> cA = [dev newBufferWithLength:16 * 16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> cB = [dev newBufferWithLength:16 * 16 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 125; ++k) {
            float *cp = (float *)cA.contents;
            for (int i = 0; i < 16; ++i) {
                cp[i*4+0] = -0.6f + 0.4f * (float)(i & 3);
                cp[i*4+1] = -0.6f + 0.4f * (float)(i >> 2);
                cp[i*4+2] = 0.5f; cp[i*4+3] = 0.25f + 0.04f * (float)i;
            }
            float wind[4] = {0.1f + 0.05f * (k % 5), cosf(0.2f * k), sinf(0.2f * k), 0.0f};
            float tint[4] = {0.9f, 0.35f + 0.05f * (k % 10), 0.25f + 0.06f * ((k / 10) % 10), 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsCloth];
            [ce setBuffer:cA offset:0 atIndex:0]; [ce setBuffer:cB offset:0 atIndex:1]; [ce setBytes:wind length:16 atIndex:2];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.08, 1.0);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pPt]; [enc setVertexBuffer:cB offset:0 atIndex:0]; [enc setVertexBytes:tint length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:16];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_sim_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }

        // D4: 100 Gray-Scott Reaction-Diffusion 4-Step Compute Ping-Pong -> Render
        id<MTLComputePipelineState> cpsGS = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w158_grayscott"] error:nil];
        id<MTLRenderPipelineState> pGS = make_pso(dev, lib, @"vs_fullscreen", @"fs_w158_vis_gs", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLBuffer> gsA = [dev newBufferWithLength:64 * 8 options:MTLResourceStorageModeShared];
        id<MTLBuffer> gsB = [dev newBufferWithLength:64 * 8 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 100; ++k) {
            float *gp = (float *)gsA.contents;
            for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
                int i = y * 8 + x;
                BOOL seed = (x >= 2 && x <= 5 && y >= 2 && y <= 5);
                gp[i*2+0] = seed ? 0.5f : 1.0f;
                gp[i*2+1] = seed ? (0.25f + 0.02f * (k % 10)) : 0.0f;
            }
            float p[4] = {0.8f, 0.4f, 0.03f + 0.005f * (k % 10), 0.055f + 0.004f * (k / 10)};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsGS];
            for (int st = 0; st < 4; ++st) {
                [ce setBuffer:(st & 1) ? gsB : gsA offset:0 atIndex:0];
                [ce setBuffer:(st & 1) ? gsA : gsB offset:0 atIndex:1];
                [ce setBytes:p length:16 atIndex:2];
                [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            }
            [ce endEncoding];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0, 0, 0, 1);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setRenderPipelineState:pGS]; [enc setFragmentBuffer:gsA offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w158_sim_%03d", idx++);
            dump_tex_wh_w158(out_dir, tname, rt, S, S);
        }
    }
}
