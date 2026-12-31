// Wave 125 (P5 #3): Metal 3 Tile Shaders & imageblock (dispatchThreadsPerTile)
// 1. Single-RT imageblock post-process + setTileBytes
// 2. Single-pass Tiled Deferred Shading (2-MRT G-buffer albedo+normal -> lit color(0))
// 3. Draw -> Tile Shader -> Resume Draw in the SAME RenderPass (LOAD_OP_LOAD)
// 4. Tile Shader imageblock read -> device atomic_uint luminance histogram (setTileBuffer)
// 5. Tile Shader sampling external texture2d via setTileTexture + setTileSampler
// 6. Tile Shader 8x8 threadgroup shared-memory tile average + imageblock blend

static int w125_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

static void run_wave125_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;

    id<MTLFunction> vs_quad = [lib newFunctionWithName:@"vs_w125_fs_quad"];

    // Helper: create a graphics PSO for 1 or 2 RGBA8Unorm attachments
    id<MTLRenderPipelineState> (^makeGfxPso)(NSString *, uint32_t, BOOL) = ^id<MTLRenderPipelineState>(NSString *fsName, uint32_t natt, BOOL blend) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = vs_quad;
        rpd.fragmentFunction = [lib newFunctionWithName:fsName];
        for (uint32_t i = 0; i < natt; ++i) {
            rpd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
            if (blend && i == 0) {
                rpd.colorAttachments[0].blendingEnabled = YES;
                rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
                rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            }
        }
        NSError *err = nil;
        return [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
    };

    id<MTLRenderPipelineState> (^makeTilePso)(NSString *, uint32_t) = ^id<MTLRenderPipelineState>(NSString *fnName, uint32_t natt) {
        MTLTileRenderPipelineDescriptor *tpd = [MTLTileRenderPipelineDescriptor new];
        tpd.tileFunction = [lib newFunctionWithName:fnName];
        tpd.threadgroupSizeMatchesTileSize = YES;
        for (uint32_t i = 0; i < natt; ++i) {
            tpd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
        }
        NSError *err = nil;
        return [dev newRenderPipelineStateWithTileDescriptor:tpd options:0 reflection:nil error:&err];
    };

    // ---- Test 1: Single-RT imageblock post-process + setTileBytes ----
    if (w125_match(filter, "w125_01_tile_imageblock_post_process")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> gfx = makeGfxPso(@"fs_w125_grad", 1, NO);
        id<MTLRenderPipelineState> tile = makeTilePso(@"tile_w125_post_process", 1);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfx];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        float params[4] = {0.85f, 0.15f, 0.35f, 1.0f};
        [enc setRenderPipelineState:tile];
        [enc setTileBytes:params length:sizeof(params) atIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w125_01_tile_imageblock_post_process", 4);
    }

    // ---- Test 2: Single-pass Tiled Deferred Shading (2-MRT G-buffer -> lit color(0)) ----
    if (w125_match(filter, "w125_02_tile_deferred_2mrt_lighting")) {
        id<MTLTexture> rt0 = [dev newTextureWithDescriptor:td];
        id<MTLTexture> rt1 = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> gfx = makeGfxPso(@"fs_w125_gbuffer", 2, NO);
        id<MTLRenderPipelineState> tile = makeTilePso(@"tile_w125_deferred_lit", 2);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt0;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.08, 1);
        rp.colorAttachments[1].texture = rt1;
        rp.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp.colorAttachments[1].storeAction = MTLStoreActionDontCare;
        rp.colorAttachments[1].clearColor = MTLClearColorMake(0.5, 0.5, 1.0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfx];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        float light[4] = {0.45f, 0.65f, 0.61f, 0.35f};
        [enc setRenderPipelineState:tile];
        [enc setTileBytes:light length:sizeof(light) atIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt0, out_dir, "w125_02_tile_deferred_2mrt_lighting", 4);
    }

    // ---- Test 3: Draw -> Tile Shader -> Resume Draw in the SAME RenderPass ----
    if (w125_match(filter, "w125_03_tile_draw_tile_draw_resume")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> gfxBg = makeGfxPso(@"fs_w125_grad", 1, NO);
        id<MTLRenderPipelineState> tile = makeTilePso(@"tile_w125_post_process", 1);
        id<MTLRenderPipelineState> gfxFg = makeGfxPso(@"fs_w125_fg_overlay", 1, YES);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfxBg];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        float params[4] = {0.70f, 0.20f, 0.25f, 1.0f};
        [enc setRenderPipelineState:tile];
        [enc setTileBytes:params length:sizeof(params) atIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];

        // Switch back to graphics pipeline and draw blended overlay in the SAME RenderPass!
        [enc setRenderPipelineState:gfxFg];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w125_03_tile_draw_tile_draw_resume", 4);
    }

    // ---- Test 4: Tile Shader imageblock read -> device atomic_uint per-tile histogram ----
    if (w125_match(filter, "w125_04_tile_imageblock_atomic_histogram")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> gfx = makeGfxPso(@"fs_w125_flat_bands", 1, NO);
        id<MTLRenderPipelineState> tile = makeTilePso(@"tile_w125_atomic_hist", 1);

        // 16 tiles (4x4 grid of 16x16 tiles)
        id<MTLBuffer> histBuf = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(histBuf.contents, 0, 16 * sizeof(uint32_t));

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfx];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        [enc setRenderPipelineState:tile];
        [enc setTileBuffer:histBuf offset:0 atIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_buf_u32(out_dir, "w125_04_tile_imageblock_atomic_histogram", histBuf, 16);
    }

    // ---- Test 5: Tile Shader sampling external texture2d via setTileTexture + setTileSampler ----
    if (w125_match(filter, "w125_05_tile_texture_and_sampler")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        MTLTextureDescriptor *srcTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:16 height:16 mipmapped:NO];
        srcTd.usage = MTLTextureUsageShaderRead;
        srcTd.storageMode = MTLStorageModeShared;
        id<MTLTexture> patTex = [dev newTextureWithDescriptor:srcTd];
        uint8_t pat[16 * 16 * 4];
        for (uint32_t y = 0; y < 16; ++y) {
            for (uint32_t x = 0; x < 16; ++x) {
                uint32_t idx = (y * 16 + x) * 4;
                uint32_t chk = ((x >> 2) ^ (y >> 2)) & 1u;
                pat[idx + 0] = chk ? 240 : 40;
                pat[idx + 1] = (uint8_t)(x * 16);
                pat[idx + 2] = (uint8_t)(y * 16);
                pat[idx + 3] = 255;
            }
        }
        [patTex replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:pat bytesPerRow:16 * 4];

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear;
        sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = MTLSamplerAddressModeRepeat;
        sd.tAddressMode = MTLSamplerAddressModeRepeat;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];

        id<MTLRenderPipelineState> gfx = makeGfxPso(@"fs_w125_grad", 1, NO);
        id<MTLRenderPipelineState> tile = makeTilePso(@"tile_w125_tex_composite", 1);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfx];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        [enc setRenderPipelineState:tile];
        [enc setTileTexture:patTex atIndex:0];
        [enc setTileSamplerState:smp atIndex:0];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w125_05_tile_texture_and_sampler", 4);
    }

    // ---- Test 6: Tile Shader 8x8 threadgroup shared-memory tile average + imageblock blend ----
    if (w125_match(filter, "w125_06_tile_threadgroup_shared_reduce")) {
        id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
        id<MTLRenderPipelineState> gfx = makeGfxPso(@"fs_w125_grad", 1, NO);
        id<MTLRenderPipelineState> tile = makeTilePso(@"tile_w125_tg_mosaic", 1);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        rp.tileWidth = 16;
        rp.tileHeight = 16;

        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:gfx];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];

        [enc setRenderPipelineState:tile];
        [enc dispatchThreadsPerTile:MTLSizeMake(16, 16, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w125_06_tile_threadgroup_shared_reduce", 4);
    }
}
