// Wave 128 (P5 #6): Zero-extension Metal 3 [[barycentric_coord]] (perspective, center_no_perspective,
// indexed 3D mesh, non-zero vertexStart) + Deferred Store Actions (MTLStoreActionUnknown + setColorStoreAction:).

static int w128_match(const char *f, const char *n) { return !f || strstr(n, f) != NULL; }

typedef struct {
    float pos[3];
    float col[3];
} W128Vert;

static void w128_mat4_mul(float out[16], const float a[16], const float b[16]) {
    float r[16];
    for (int c = 0; c < 4; ++c) {
        for (int row = 0; row < 4; ++row) {
            r[c * 4 + row] = a[0 * 4 + row] * b[c * 4 + 0] + a[1 * 4 + row] * b[c * 4 + 1] +
                             a[2 * 4 + row] * b[c * 4 + 2] + a[3 * 4 + row] * b[c * 4 + 3];
        }
    }
    memcpy(out, r, sizeof(r));
}

static void w128_make_mvp(float mvp[16], float rx, float ry, float tz) {
    float f = 1.0f / tanf(0.55f);
    float zn = 0.2f, zf = 20.0f;
    float proj[16] = {
        f, 0, 0, 0,
        0, f, 0, 0,
        0, 0, zf / (zn - zf), -1.0f,
        0, 0, (zf * zn) / (zn - zf), 0,
    };
    float cx = cosf(rx), sx = sinf(rx), cy = cosf(ry), sy = sinf(ry);
    float rotX[16] = {1, 0, 0, 0, 0, cx, sx, 0, 0, -sx, cx, 0, 0, 0, 0, 1};
    float rotY[16] = {cy, 0, -sy, 0, 0, 1, 0, 0, sy, 0, cy, 0, 0, 0, 0, 1};
    float trans[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, tz, 1};
    float rxy[16], mv[16];
    w128_mat4_mul(rxy, rotY, rotX);
    w128_mat4_mul(mv, trans, rxy);
    w128_mat4_mul(mvp, proj, mv);
}

static MTLVertexDescriptor *w128_vdesc(void) {
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat3;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat3;
    vd.attributes[1].offset = 12;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(W128Vert);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    vd.layouts[0].stepRate = 1;
    return vd;
}

static id<MTLTexture> w128_make_rt(id<MTLDevice> dev) {
    return make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget, 1, 1);
}

static void run_wave128_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *filter) {
    // ---- Test 1: Perspective [[barycentric_coord]] on tilted 3D triangle ----
    if (w128_match(filter, "w128_01_barycentric_persp_tri")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_persp"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_persp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert verts[3] = {
            {{-1.1f, -0.9f,  0.8f}, {1, 0, 0}},
            {{ 1.2f, -0.7f, -1.2f}, {0, 1, 0}},
            {{ 0.0f,  1.1f, -0.2f}, {0, 0, 1}},
        };
        float mvp[16];
        w128_make_mvp(mvp, 0.35f, 0.45f, -3.2f);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.10, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexBytes:mvp length:sizeof(mvp) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w128_01_barycentric_persp_tri", 4);
    }

    // ---- Test 2: [[barycentric_coord, center_no_perspective]] + perspective wireframe ----
    if (w128_match(filter, "w128_02_barycentric_nopersp_wireframe")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_persp"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_nopersp_wire"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert verts[6] = {
            {{-1.1f, -0.9f,  0.9f}, {1, 0, 0}},
            {{ 1.1f, -0.9f, -1.1f}, {0, 1, 0}},
            {{ 1.1f,  0.9f, -1.1f}, {0, 0, 1}},
            {{-1.1f, -0.9f,  0.9f}, {1, 0, 0}},
            {{ 1.1f,  0.9f, -1.1f}, {0, 0, 1}},
            {{-1.1f,  0.9f,  0.9f}, {1, 1, 0}},
        };
        float mvp[16];
        w128_make_mvp(mvp, 0.25f, 0.55f, -3.1f);
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.05, 0.08, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexBytes:mvp length:sizeof(mvp) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w128_02_barycentric_nopersp_wireframe", 4);
    }

    // ---- Test 3: Indexed 3D cube with [[barycentric_coord]] wireframe ----
    if (w128_match(filter, "w128_03_barycentric_indexed_3d_cube")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_persp"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_cube_wire"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        W128Vert cubeV[8] = {
            {{-0.8f, -0.8f,  0.8f}, {0.95f, 0.25f, 0.25f}},
            {{ 0.8f, -0.8f,  0.8f}, {0.25f, 0.90f, 0.35f}},
            {{ 0.8f,  0.8f,  0.8f}, {0.25f, 0.45f, 0.95f}},
            {{-0.8f,  0.8f,  0.8f}, {0.95f, 0.85f, 0.20f}},
            {{-0.8f, -0.8f, -0.8f}, {0.90f, 0.30f, 0.85f}},
            {{ 0.8f, -0.8f, -0.8f}, {0.20f, 0.85f, 0.90f}},
            {{ 0.8f,  0.8f, -0.8f}, {0.95f, 0.60f, 0.20f}},
            {{-0.8f,  0.8f, -0.8f}, {0.75f, 0.75f, 0.95f}},
        };
        uint16_t cubeI[36] = {
            0,1,2, 0,2,3, // front
            1,5,6, 1,6,2, // right
            5,4,7, 5,7,6, // back
            4,0,3, 4,3,7, // left
            3,2,6, 3,6,7, // top
            4,5,1, 4,1,0, // bottom
        };
        float mvp[16];
        w128_make_mvp(mvp, 0.55f, 0.65f, -3.5f);
        id<MTLBuffer> vb = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dtd.usage = MTLTextureUsageRenderTarget;
        dtd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dt = [dev newTextureWithDescriptor:dtd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.12, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.clearDepth = 1.0;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setCullMode:MTLCullModeBack];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexBytes:mvp length:sizeof(mvp) atIndex:1];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w128_03_barycentric_indexed_3d_cube", 4);
    }

    // ---- Test 4: Non-zero vertexStart=1 with [[barycentric_coord]] ----
    if (w128_match(filter, "w128_04_barycentric_vertex_start_offset")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_bary_persp"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        W128Vert verts[4] = {
            {{ 0.0f,  0.0f, 0.0f}, {0, 0, 0}}, // skipped dummy vertex 0
            {{-0.8f, -0.7f, 0.0f}, {1, 0, 0}}, // corner 0 -> red
            {{ 0.8f, -0.7f, 0.0f}, {0, 1, 0}}, // corner 1 -> green
            {{ 0.0f,  0.8f, 0.0f}, {0, 0, 1}}, // corner 2 -> blue
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w128_make_rt(dev);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.05, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:1 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w128_04_barycentric_vertex_start_offset", 4);
    }

    // ---- Test 5: Deferred storeAction (MTLStoreActionUnknown -> setColorStoreAction:MultisampleResolve) ----
    if (w128_match(filter, "w128_05_deferred_store_action_msaa_resolve")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample;
        msd.sampleCount = 4;
        msd.usage = MTLTextureUsageRenderTarget;
        msd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> resTex = w128_make_rt(dev);

        W128Vert verts[3] = {
            {{-0.75f, -0.70f, 0.0f}, {0.95f, 0.25f, 0.20f}},
            {{ 0.75f, -0.60f, 0.0f}, {0.20f, 0.90f, 0.35f}},
            {{ 0.05f,  0.80f, 0.0f}, {0.25f, 0.45f, 0.95f}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = msTex;
        rp.colorAttachments[0].resolveTexture = resTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.12, 0.18, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(resTex, out_dir, "w128_05_deferred_store_action_msaa_resolve", 4);
    }

    // ---- Test 6: Deferred storeAction (MTLStoreActionUnknown -> setColorStoreAction:Store skips resolve!) ----
    if (w128_match(filter, "w128_06_deferred_store_action_skip_resolve")) {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_w128_simple_2d"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_w128_solid"];
        rpd.vertexDescriptor = w128_vdesc();
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.rasterSampleCount = 4;
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];

        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample;
        msd.sampleCount = 4;
        msd.usage = MTLTextureUsageRenderTarget;
        msd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:msd];
        id<MTLTexture> resTex = w128_make_rt(dev);

        // Pre-fill resTex with a distinct solid color (64, 192, 128, 255)
        uint8_t pre[64 * 64 * 4];
        for (int i = 0; i < 64 * 64; ++i) {
            pre[i * 4 + 0] = 64; pre[i * 4 + 1] = 192; pre[i * 4 + 2] = 128; pre[i * 4 + 3] = 255;
        }
        [resTex replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 withBytes:pre bytesPerRow:64 * 4];

        W128Vert verts[3] = {
            {{-0.8f, -0.8f, 0.0f}, {1.0f, 0.0f, 0.0f}},
            {{ 0.8f, -0.8f, 0.0f}, {1.0f, 0.0f, 0.0f}},
            {{ 0.0f,  0.8f, 0.0f}, {1.0f, 0.0f, 0.0f}},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = msTex;
        rp.colorAttachments[0].resolveTexture = resTex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.9, 0.1, 0.1, 1.0);
        rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // Choosing Store (not MultisampleResolve) must NOT overwrite resTex!
        [enc setColorStoreAction:MTLStoreActionStore atIndex:0];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(resTex, out_dir, "w128_06_deferred_store_action_skip_resolve", 4);
    }
}
