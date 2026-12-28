// Wave 6 differential tests (Tests 109..148, +40 subtests -> 160 total).
// Included by tests/metal_vk_diff/runner.m.

static id<MTLComputePipelineState> make_cso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[wave6] missing compute fn %s\n", name.UTF8String); return nil; }
    NSError *e = nil;
    id<MTLComputePipelineState> cso = [dev newComputePipelineStateWithFunction:fn error:&e];
    if (!cso) fprintf(stderr, "[wave6] cso %s err: %s\n", name.UTF8String, e.localizedDescription.UTF8String);
    return cso;
}

static void write_bin(const char *dir, const char *name, const char *fmt, const void *data, size_t bytes) {
    write_raw(dir, name, data, bytes, fmt);
}

static void dump_buf_u32(const char *out_dir, const char *name, id<MTLBuffer> buf, uint32_t count) {
    write_bin(out_dir, name, "u32", buf.contents, (size_t)count * 4u);
}

static void run_wave6_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                            const char *out_dir, const char *filter) {
    NSError *err = nil;
    #define WANT6(name) (!filter || strncmp((name), filter, strlen(filter)) == 0)

    // ---- 109: Packed/normalized vertex formats (UChar4Norm, Char4Norm, UShort2Norm, Half2) ----
    if (WANT6("109_vtx_packed_formats")) {
        typedef struct __attribute__((packed)) {
            float pos[2];
            uint8_t col_u[4];
            int8_t col_s[4];
            uint16_t uv_u[2];
            uint16_t h_off[2];
        } PackedVtx;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;            vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized;  vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatChar4Normalized;   vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUShort2Normalized; vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatHalf2;             vd.attributes[4].offset = 20; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(PackedVtx);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_packed_formats", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            PackedVtx v[6] = {
                {{-0.8f,-0.8f},{255,30,60,255},{-100,80,40,127},{0,0},{0x3C00,0xBC00}},
                {{ 0.8f,-0.8f},{30,255,80,255},{100,-80,60,127},{65535,0},{0xBC00,0x3C00}},
                {{ 0.8f, 0.8f},{40,80,255,255},{60,100,-90,127},{65535,65535},{0x3800,0x3800}},
                {{-0.8f,-0.8f},{255,30,60,255},{-100,80,40,127},{0,0},{0x3C00,0xBC00}},
                {{ 0.8f, 0.8f},{40,80,255,255},{60,100,-90,127},{65535,65535},{0x3800,0x3800}},
                {{-0.8f, 0.8f},{220,220,20,255},{-60,-60,120,127},{0,65535},{0xB800,0xB800}},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.08, 1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "109_vtx_packed_formats", rt, W, H);
        }
    }

    // ---- 110: 3 vertex buffers with custom stride, offset, and per-instance stepRate=2 ----
    if (WANT6("110_vtx_multi_buffer_stride")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 4; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat2; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 24; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 8;  vd.layouts[2].stepFunction = MTLVertexStepFunctionPerVertex;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_multi_buf_stride", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float b0[6 * 6] = {
                99,-1,-1,0,0,0, 99, 1,-1,0,0,0, 99, 1, 1,0,0,0,
                99,-1,-1,0,0,0, 99, 1, 1,0,0,0, 99,-1, 1,0,0,0,
            };
            float b1[4 * 4] = {
                0.95f, 0.25f, 0.20f, 1.0f,  0.20f, 0.90f, 0.30f, 1.0f,
                0.20f, 0.55f, 0.95f, 1.0f,  0.95f, 0.85f, 0.15f, 1.0f,
            };
            float b2[6 * 2] = { 0,0, 1,0, 1,1, 0,0, 1,1, 0,1 };
            id<MTLBuffer> vb0 = [dev newBufferWithBytes:b0 length:sizeof(b0) options:MTLResourceStorageModeShared];
            id<MTLBuffer> vb1 = [dev newBufferWithBytes:b1 length:sizeof(b1) options:MTLResourceStorageModeShared];
            id<MTLBuffer> vb2 = [dev newBufferWithBytes:b2 length:sizeof(b2) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.05, 1)];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:vb0 offset:0 atIndex:0];
            [enc setVertexBuffer:vb1 offset:0 atIndex:1];
            [enc setVertexBuffer:vb2 offset:0 atIndex:2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "110_vtx_multi_buffer_stride", rt, W, H);
        }
    }

    // ---- 111: Pure integer/uint vertex attributes ----
    if (WANT6("111_vtx_int_uint_attrs")) {
        typedef struct __attribute__((packed)) {
            int16_t  pos_s[2];
            uint8_t  col_u[4];
            int32_t  i_off[2];
            uint32_t u_mul[2];
        } IntVtx;
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatShort2; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4; vd.attributes[1].offset = 4;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt2;   vd.attributes[2].offset = 8;  vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatUInt2;  vd.attributes[3].offset = 16; vd.attributes[3].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(IntVtx);
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_int_uint_attrs", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            IntVtx v[6] = {
                {{-70,-70},{240,40,40,255},{-10,-10},{1,1}},
                {{ 70,-70},{40,240,40,255},{ 10,-10},{9,1}},
                {{ 70, 70},{40,40,240,255},{ 10, 10},{9,9}},
                {{-70,-70},{240,40,40,255},{-10,-10},{1,1}},
                {{ 70, 70},{40,40,240,255},{ 10, 10},{9,9}},
                {{-70, 70},{240,220,40,255},{-10, 10},{1,9}},
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.06, 0.06, 0.1, 1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "111_vtx_int_uint_attrs", rt, W, H);
        }
    }

    // ---- 112: GPU-populated drawIndexedPrimitives indirect buffer ----
    if (WANT6("112_draw_indexed_indirect")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_fill_indexed_indirect");
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_indirect_idx", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (cso && pso && rt) {
            float pos[5 * 4] = {
                0,0,0,0, // skipped by baseVertex=1
                -0.8f,-0.8f,0,0,  0.8f,-0.8f,1,0,  0.8f,0.8f,1,1,  -0.8f,0.8f,0,1,
            };
            uint32_t idx[8] = { 99, 99, 0, 1, 2, 0, 2, 3 }; // indexStart=2
            id<MTLBuffer> vb = [dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ind = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
            memset(ind.contents, 0, 64);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cso]; [ce setBuffer:ind offset:0 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [ce endEncoding];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.08, 0.12, 1)];
            [re setRenderPipelineState:pso]; [re setVertexBuffer:vb offset:0 atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32
                          indexBuffer:ib indexBufferOffset:0 indirectBuffer:ind indirectBufferOffset:0];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "112_draw_indexed_indirect", rt, W, H);
        }
    }

    // ---- 113: TriangleStrip with primitive restart (0xFFFF) ----
    if (WANT6("113_draw_triangle_strip_fan")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float v[8 * 8] = {
                -0.85f,-0.6f,0,1, 0.9f,0.2f,0.2f,1,  -0.15f,-0.6f,0,1, 0.9f,0.8f,0.2f,1,
                -0.85f, 0.6f,0,1, 0.2f,0.9f,0.2f,1,  -0.15f, 0.6f,0,1, 0.2f,0.9f,0.9f,1,
                 0.15f,-0.6f,0,1, 0.2f,0.3f,0.9f,1,   0.85f,-0.6f,0,1, 0.9f,0.2f,0.9f,1,
                 0.15f, 0.6f,0,1, 0.9f,0.6f,0.2f,1,   0.85f, 0.6f,0,1, 0.9f,0.9f,0.9f,1,
            };
            uint16_t idx[9] = { 0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7 };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.04, 0.04, 0.04, 1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16
                           indexBuffer:ib indexBufferOffset:0];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "113_draw_triangle_strip_fan", rt, W, H);
        }
    }

    // ---- 114: LineStrip + Line primitives ----
    if (WANT6("114_draw_line_strip_points")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            // Axis-aligned lines (exact pixel centers, zero diagonal rasterization ambiguity)
            float strip[5 * 8] = {
                -0.75f,-0.75f,0,1, 1,0,0,1,   0.75f,-0.75f,0,1, 0,1,0,1,
                 0.75f, 0.75f,0,1, 0,0,1,1,  -0.75f, 0.75f,0,1, 1,1,0,1,
                -0.75f,-0.75f,0,1, 1,0,0,1,
            };
            float lines[4 * 8] = {
                -0.5f, 0.0f,0,1, 0,1,1,1,   0.5f, 0.0f,0,1, 1,0,1,1,
                 0.0f,-0.5f,0,1, 1,1,1,1,   0.0f, 0.5f,0,1, 0.5f,0.5f,1,1,
            };
            id<MTLBuffer> b1 = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.05, 0.05, 0.05, 1)];
            [enc setRenderPipelineState:pso];
            [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:5];
            [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "114_draw_line_strip_points", rt, W, H);
        }
    }

    // ---- 115: Viewport depth range (znear=0.25, zfar=0.75) + Reversed-Z (znear=1, zfar=0) ----
    if (WANT6("115_viewport_depth_range")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLDepthStencilDescriptor *dsd_lt = [MTLDepthStencilDescriptor new];
        dsd_lt.depthCompareFunction = MTLCompareFunctionLess; dsd_lt.depthWriteEnabled = YES;
        MTLDepthStencilDescriptor *dsd_gt = [MTLDepthStencilDescriptor new];
        dsd_gt.depthCompareFunction = MTLCompareFunctionGreater; dsd_gt.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss_lt = [dev newDepthStencilStateWithDescriptor:dsd_lt];
        id<MTLDepthStencilState> dss_gt = [dev newDepthStencilStateWithDescriptor:dsd_gt];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && dss_lt && dss_gt) {
            float qa[6 * 8] = {
                -0.8f,-0.8f,0.6f,1, 0.9f,0.2f,0.2f,1,  0.8f,-0.8f,0.6f,1, 0.9f,0.2f,0.2f,1,  0.8f,0.8f,0.6f,1, 0.9f,0.2f,0.2f,1,
                -0.8f,-0.8f,0.6f,1, 0.9f,0.2f,0.2f,1,  0.8f, 0.8f,0.6f,1, 0.9f,0.2f,0.2f,1, -0.8f,0.8f,0.6f,1, 0.9f,0.2f,0.2f,1,
            };
            float qb[6 * 8] = {
                -0.5f,-0.5f,0.3f,1, 0.2f,0.9f,0.3f,1,  0.5f,-0.5f,0.3f,1, 0.2f,0.9f,0.3f,1,  0.5f,0.5f,0.3f,1, 0.2f,0.9f,0.3f,1,
                -0.5f,-0.5f,0.3f,1, 0.2f,0.9f,0.3f,1,  0.5f, 0.5f,0.3f,1, 0.2f,0.9f,0.3f,1, -0.5f,0.5f,0.3f,1, 0.2f,0.9f,0.3f,1,
            };
            id<MTLBuffer> ba = [dev newBufferWithBytes:qa length:sizeof(qa) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bb = [dev newBufferWithBytes:qb length:sizeof(qb) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            // Left half: normal depth [0.25, 0.75] with Less
            MTLRenderPassDescriptor *rp1 = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1);
            rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
            rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setViewport:(MTLViewport){0, 0, W/2, H, 0.25, 0.75}];
            [e1 setRenderPipelineState:pso]; [e1 setDepthStencilState:dss_lt];
            [e1 setVertexBuffer:ba offset:0 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e1 setVertexBuffer:bb offset:0 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e1 endEncoding];
            // Right half: Reversed-Z [1.0, 0.0] with Greater (clearDepth=0.0)
            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp2.depthAttachment.texture = dt; rp2.depthAttachment.loadAction = MTLLoadActionClear;
            rp2.depthAttachment.storeAction = MTLStoreActionDontCare; rp2.depthAttachment.clearDepth = 0.0;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setViewport:(MTLViewport){W/2, 0, W/2, H, 1.0, 0.0}];
            [e2 setRenderPipelineState:pso]; [e2 setDepthStencilState:dss_gt];
            [e2 setVertexBuffer:ba offset:0 atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e2 setVertexBuffer:bb offset:0 atIndex:0]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "115_viewport_depth_range", rt, W, H);
        }
    }

    // ---- 116: Flat provoking vertex convention ----
    if (WANT6("116_provoking_vertex_flat")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_flat_provoke", @"fs_flat_provoke",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, vd);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float v[6 * 8] = {
                -0.8f,-0.8f,0,1, 0.9f,0.1f,0.1f,1,   0.8f,-0.8f,0,1, 0.1f,0.9f,0.1f,1,  -0.8f, 0.8f,0,1, 0.1f,0.1f,0.9f,1,
                 0.8f, 0.8f,0,1, 0.9f,0.9f,0.1f,1,  -0.8f, 0.8f,0,1, 0.1f,0.9f,0.9f,1,   0.8f,-0.8f,0,1, 0.9f,0.1f,0.9f,1,
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "116_provoking_vertex_flat", rt, W, H);
        }
    }

    // ---- 117: R16F / RG16F / R32F / RG32F render targets ----
    if (WANT6("117_tex_r16f_rg16f_r32f_rg32f")) {
        MTLPixelFormat fmts[4] = { MTLPixelFormatR16Float, MTLPixelFormatRG16Float, MTLPixelFormatR32Float, MTLPixelFormatRG32Float };
        id<MTLTexture> ts[4];
        id<MTLRenderPipelineState> psos[4];
        for (int i = 0; i < 4; ++i) {
            ts[i] = make_tex2d(dev, fmts[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            psos[i] = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hdr_write_w6", fmts[i], MTLPixelFormatInvalid, 1, nil);
        }
        id<MTLRenderPipelineState> pso_vis = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hdr_vis4",
                                                         MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_vis && rt && psos[0] && psos[1] && psos[2] && psos[3]) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            for (int i = 0; i < 4; ++i) {
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(ts[i], 0, 0, 0, 1)];
                [e setRenderPipelineState:psos[i]]; [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [e endEncoding];
            }
            id<MTLRenderCommandEncoder> ev = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [ev setRenderPipelineState:pso_vis];
            for (int i = 0; i < 4; ++i) [ev setFragmentTexture:ts[i] atIndex:i];
            [ev setFragmentSamplerState:smp atIndex:0];
            [ev drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [ev endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "117_tex_r16f_rg16f_r32f_rg32f", rt, W, H);
        }
    }

    // ---- 118: Snorm R8 / RG8 / RGBA8 textures ----
    if (WANT6("118_tex_snorm_r8_rg8_rgba8")) {
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatR8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRG8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t4 = make_tex2d(dev, MTLPixelFormatRGBA8Snorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        int8_t d1[16*16], d2[16*16*2], d4[16*16*4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = y * 16 + x;
            d1[i] = (int8_t)(x * 16 - 120);
            d2[i*2+0] = (int8_t)(x * 16 - 120); d2[i*2+1] = (int8_t)(y * 16 - 120);
            d4[i*4+0] = (int8_t)(x * 16 - 120); d4[i*4+1] = (int8_t)(y * 16 - 120);
            d4[i*4+2] = (int8_t)(120 - (x + y) * 8); d4[i*4+3] = 127;
        }
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d1 bytesPerRow:16];
        [t2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d2 bytesPerRow:32];
        [t4 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d4 bytesPerRow:64];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_snorm_vis3",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:t1 atIndex:0]; [enc setFragmentTexture:t2 atIndex:1]; [enc setFragmentTexture:t4 atIndex:2];
            [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "118_tex_snorm_r8_rg8_rgba8", rt, W, H);
        }
    }

    // ---- 119: RGB10A2Unorm RT + RGB10A2Uint texture read ----
    if (WANT6("119_tex_rgb10a2_unorm_uint")) {
        id<MTLTexture> t_un = make_tex2d(dev, MTLPixelFormatRGB10A2Unorm, 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t_ui = make_tex2d(dev, MTLPixelFormatRGB10A2Uint, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint32_t ui_data[16 * 16];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            uint32_t r = (uint32_t)(x * 64), g = (uint32_t)(y * 64), b = (uint32_t)((15 - x) * 64), a = (uint32_t)((x + y) & 3);
            ui_data[y * 16 + x] = (r & 0x3FFu) | ((g & 0x3FFu) << 10) | ((b & 0x3FFu) << 20) | ((a & 3u) << 30);
        }
        [t_ui replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:ui_data bytesPerRow:16*4];
        id<MTLRenderPipelineState> pso_w = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_rgb10a2_write",
                                                       MTLPixelFormatRGB10A2Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLRenderPipelineState> pso_v = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_rgb10a2_vis",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_w && pso_v && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(t_un, 0, 0, 0, 1)];
            [e1 setRenderPipelineState:pso_w]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_v];
            [e2 setFragmentTexture:t_un atIndex:0]; [e2 setFragmentTexture:t_ui atIndex:1]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "119_tex_rgb10a2_unorm_uint", rt, W, H);
        }
    }

    // ---- 120: Unorm16 R16 / RG16 / RGBA16 ----
    if (WANT6("120_tex_unorm16_r16_rg16_rgba16")) {
        id<MTLTexture> t1 = make_tex2d(dev, MTLPixelFormatR16Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t2 = make_tex2d(dev, MTLPixelFormatRG16Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> t4 = make_tex2d(dev, MTLPixelFormatRGBA16Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint16_t d1[16*16], d2[16*16*2], d4[16*16*4];
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = y * 16 + x;
            d1[i] = (uint16_t)(x * 4096);
            d2[i*2+0] = (uint16_t)(x * 4096); d2[i*2+1] = (uint16_t)(y * 4096);
            d4[i*4+0] = (uint16_t)(x * 4096); d4[i*4+1] = (uint16_t)(y * 4096);
            d4[i*4+2] = (uint16_t)((15 - x) * 4096); d4[i*4+3] = 65535u;
        }
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d1 bytesPerRow:16*2];
        [t2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d2 bytesPerRow:16*4];
        [t4 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d4 bytesPerRow:16*8];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_unorm16_vis3",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:t1 atIndex:0]; [enc setFragmentTexture:t2 atIndex:1]; [enc setFragmentTexture:t4 atIndex:2];
            [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "120_tex_unorm16_r16_rg16_rgba16", rt, W, H);
        }
    }

    // ---- 121: texture2d::gather all 4 components ----
    if (WANT6("121_tex_gather_2d")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pix[16 * 16 * 4]; fill_pattern_rgba8(pix, 16, 16, 17);
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pix bytesPerRow:16*4];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_tex_gather_w6",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:src atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "121_tex_gather_2d", rt, W, H);
        }
    }

    // ---- 122: texture2d::sample with explicit gradient2d ----
    if (WANT6("122_tex_sample_grad_2d")) {
        id<MTLTexture> mip = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 4, 1);
        uint8_t cols[4][4] = {{230,40,40,255},{40,220,50,255},{40,70,230,255},{230,210,30,255}};
        for (int lv = 0; lv < 4; ++lv) {
            int s = 32 >> lv;
            uint8_t buf[32 * 32 * 4];
            for (int i = 0; i < s * s; ++i) memcpy(buf + i * 4, cols[lv], 4);
            [mip replaceRegion:MTLRegionMake2D(0,0,s,s) mipmapLevel:lv withBytes:buf bytesPerRow:s*4];
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_grad",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:mip atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "122_tex_sample_grad_2d", rt, W, H);
        }
    }

    // ---- 123: texture2d::sample with constant texel offsets ----
    if (WANT6("123_tex_sample_offset_const")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pix[16 * 16 * 4]; fill_pattern_rgba8(pix, 16, 16, 17);
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pix bytesPerRow:16*4];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_sample_offset",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:src atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "123_tex_sample_offset_const", rt, W, H);
        }
    }

    // ---- 124: Texture dimension/mip/array/depth queries ----
    if (WANT6("124_tex_query_dims_mips")) {
        id<MTLTexture> t2d = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 48, 32, MTLTextureUsageShaderRead, 4, 1);
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:24 height:24 mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 5; ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t2da = [dev newTextureWithDescriptor:ad];
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor new];
        d3.textureType = MTLTextureType3D; d3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        d3.width = 16; d3.height = 12; d3.depth = 6; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t3d = [dev newTextureWithDescriptor:d3];
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_tex_queries");
        id<MTLBuffer> out = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 16*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setTexture:t2d atIndex:0]; [enc setTexture:t2da atIndex:1]; [enc setTexture:t3d atIndex:2];
            [enc setBuffer:out offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "124_tex_query_dims_mips", out, 10);
        }
    }

    // ---- 125: Sampler MirrorClampToEdge / MirrorRepeat / Repeat ----
    if (WANT6("125_sampler_mirror_clamp_to_edge")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pix[16 * 16 * 4]; fill_pattern_rgba8(pix, 16, 16, 17);
        [src replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:pix bytesPerRow:16*4];
        MTLSamplerAddressMode modes[3] = { MTLSamplerAddressModeMirrorClampToEdge, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeRepeat };
        id<MTLSamplerState> smps[3];
        for (int i = 0; i < 3; ++i) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            sd.sAddressMode = modes[i]; sd.tAddressMode = modes[i];
            sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
            smps[i] = [dev newSamplerStateWithDescriptor:sd];
        }
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_addr_modes3",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:src atIndex:0];
            for (int i = 0; i < 3; ++i) [enc setFragmentSamplerState:smps[i] atIndex:i];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "125_sampler_mirror_clamp_to_edge", rt, W, H);
        }
    }

    // ---- 126: Render pass loadAction=Load preserves previous pass color ----
    if (WANT6("126_rp_load_action_load_preserve")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_const_col",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            float c1[4] = {0.9f, 0.25f, 0.15f, 1.0f};
            float c2[4] = {0.15f, 0.85f, 0.45f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.1, 0.1, 0.25, 1)];
            [e1 setScissorRect:(MTLScissorRect){4, 4, 24, 56}];
            [e1 setRenderPipelineState:pso]; [e1 setFragmentBytes:c1 length:16 atIndex:0];
            [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];

            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionLoad; rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
            [e2 setScissorRect:(MTLScissorRect){36, 8, 24, 48}];
            [e2 setRenderPipelineState:pso]; [e2 setFragmentBytes:c2 length:16 atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "126_rp_load_action_load_preserve", rt, W, H);
        }
    }

    // ---- 127: Two-sided stencil with distinct front/back ref & ops ----
    if (WANT6("127_stencil_two_sided_ref")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos_col_attr"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_solid"];
        rpd.vertexDescriptor = vd;
        rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        rpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        MTLDepthStencilDescriptor *dsd1 = [MTLDepthStencilDescriptor new];
        dsd1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsd1.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsd1.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        MTLDepthStencilDescriptor *dsd2 = [MTLDepthStencilDescriptor new];
        dsd2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dsd2.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dss1 = [dev newDepthStencilStateWithDescriptor:dsd1];
        id<MTLDepthStencilState> dss2 = [dev newDepthStencilStateWithDescriptor:dsd2];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> ds = make_tex2d(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && dss1 && dss2) {
            // Left quad CCW (front), right quad CW (back)
            float q_lr[12 * 8] = {
                -0.9f,-0.8f,0,1, 0.3f,0.3f,0.3f,1,  -0.1f,-0.8f,0,1, 0.3f,0.3f,0.3f,1,  -0.1f, 0.8f,0,1, 0.3f,0.3f,0.3f,1,
                -0.9f,-0.8f,0,1, 0.3f,0.3f,0.3f,1,  -0.1f, 0.8f,0,1, 0.3f,0.3f,0.3f,1,  -0.9f, 0.8f,0,1, 0.3f,0.3f,0.3f,1,
                 0.1f,-0.8f,0,1, 0.3f,0.3f,0.3f,1,   0.9f, 0.8f,0,1, 0.3f,0.3f,0.3f,1,   0.9f,-0.8f,0,1, 0.3f,0.3f,0.3f,1,
                 0.1f,-0.8f,0,1, 0.3f,0.3f,0.3f,1,   0.1f, 0.8f,0,1, 0.3f,0.3f,0.3f,1,   0.9f, 0.8f,0,1, 0.3f,0.3f,0.3f,1,
            };
            float q_full[6 * 8] = {
                -1,-1,0,1, 0.95f,0.3f,0.1f,1,  1,-1,0,1, 0.95f,0.3f,0.1f,1,  1, 1,0,1, 0.95f,0.3f,0.1f,1,
                -1,-1,0,1, 0.95f,0.3f,0.1f,1,  1, 1,0,1, 0.95f,0.3f,0.1f,1, -1, 1,0,1, 0.95f,0.3f,0.1f,1,
            };
            float q_full_b[6 * 8] = {
                -1,-1,0,1, 0.1f,0.85f,0.95f,1,  1, 1,0,1, 0.1f,0.85f,0.95f,1,  1,-1,0,1, 0.1f,0.85f,0.95f,1,
                -1,-1,0,1, 0.1f,0.85f,0.95f,1, -1, 1,0,1, 0.1f,0.85f,0.95f,1,  1, 1,0,1, 0.1f,0.85f,0.95f,1,
            };
            id<MTLBuffer> b0 = [dev newBufferWithBytes:q_lr length:sizeof(q_lr) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b1 = [dev newBufferWithBytes:q_full length:sizeof(q_full) options:MTLResourceStorageModeShared];
            id<MTLBuffer> b2 = [dev newBufferWithBytes:q_full_b length:sizeof(q_full_b) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.05, 1);
            rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare;
            rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setCullMode:MTLCullModeNone];
            [enc setRenderPipelineState:pso];
            [enc setDepthStencilState:dss1]; [enc setStencilFrontReferenceValue:3 backReferenceValue:7];
            [enc setVertexBuffer:b0 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
            [enc setDepthStencilState:dss2]; [enc setStencilFrontReferenceValue:3 backReferenceValue:7];
            [enc setVertexBuffer:b1 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setVertexBuffer:b2 offset:0 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "127_stencil_two_sided_ref", rt, W, H);
        }
    }

    // ---- 128: Blend ops Min, Max, ReverseSubtract ----
    if (WANT6("128_blend_min_max_revsub")) {
        MTLBlendOperation ops[3] = { MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationReverseSubtract };
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.colorAttachments[0].blendingEnabled = YES;
            rpd.colorAttachments[0].rgbBlendOperation = ops[i];
            rpd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
            rpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        }
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (psos[0] && psos[1] && psos[2] && rt) {
            float src[4] = {0.7f, 0.2f, 0.8f, 1.0f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.4, 0.6, 0.5, 1.0)];
            [enc setFragmentBytes:src length:16 atIndex:0];
            for (int i = 0; i < 3; ++i) {
                [enc setScissorRect:(MTLScissorRect){(NSUInteger)(i * 21), 0, 21, H}];
                [enc setRenderPipelineState:psos[i]];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "128_blend_min_max_revsub", rt, W, H);
        }
    }

    // ---- 129: Blend factors SourceColor, OneMinusDstColor, SrcAlphaSaturated, BlendAlpha ----
    if (WANT6("129_blend_factors_all")) {
        MTLBlendFactor sfs[4] = { MTLBlendFactorSourceColor, MTLBlendFactorOneMinusDestinationColor, MTLBlendFactorSourceAlphaSaturated, MTLBlendFactorBlendAlpha };
        MTLBlendFactor dfs[4] = { MTLBlendFactorDestinationColor, MTLBlendFactorOneMinusSourceColor, MTLBlendFactorOne, MTLBlendFactorOneMinusBlendAlpha };
        id<MTLRenderPipelineState> psos[4];
        for (int i = 0; i < 4; ++i) {
            MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
            rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
            rpd.fragmentFunction = [lib newFunctionWithName:@"fs_const_col"];
            rpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            rpd.colorAttachments[0].blendingEnabled = YES;
            rpd.colorAttachments[0].sourceRGBBlendFactor = sfs[i];
            rpd.colorAttachments[0].destinationRGBBlendFactor = dfs[i];
            rpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            rpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        }
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (psos[0] && psos[1] && psos[2] && psos[3] && rt) {
            float src[4] = {0.8f, 0.4f, 0.6f, 0.75f};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0.3, 0.7, 0.5, 0.6)];
            [enc setBlendColorRed:0.2f green:0.5f blue:0.8f alpha:0.4f];
            [enc setFragmentBytes:src length:16 atIndex:0];
            for (int i = 0; i < 4; ++i) {
                [enc setScissorRect:(MTLScissorRect){(NSUInteger)(i * 16), 0, 16, H}];
                [enc setRenderPipelineState:psos[i]];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "129_blend_factors_all", rt, W, H);
        }
    }

    // ---- 130: Depth32Float store + sample as texture2d<float> ----
    if (WANT6("130_depth_store_and_readback_tex")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_pos_col_attr"];
        rpd.fragmentFunction = nil;
        rpd.vertexDescriptor = vd;
        rpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_d = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLRenderPipelineState> pso_v = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_depth_read_vis",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterNearest; sd.magFilter = MTLSamplerMinMagFilterNearest;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_d && pso_v && dss) {
            float v[6 * 8] = {
                -0.8f,-0.8f,0.1f,1, 1,1,1,1,  0.8f,-0.8f,0.9f,1, 1,1,1,1,  0.8f,0.8f,0.5f,1, 1,1,1,1,
                -0.8f,-0.8f,0.1f,1, 1,1,1,1,  0.8f, 0.8f,0.5f,1, 1,1,1,1, -0.8f,0.8f,0.8f,1, 1,1,1,1,
            };
            id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
            rp1.depthAttachment.storeAction = MTLStoreActionStore; rp1.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso_d]; [e1 setDepthStencilState:dss];
            [e1 setVertexBuffer:vb offset:0 atIndex:0]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_v]; [e2 setFragmentTexture:dt atIndex:0]; [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "130_depth_store_and_readback_tex", rt, W, H);
        }
    }

    // ---- 131: 4-target MRT with 4 different pixel formats ----
    if (WANT6("131_mrt_mixed_formats")) {
        MTLPixelFormat fmts[4] = { MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatRG16Float, MTLPixelFormatR32Float };
        id<MTLTexture> ts[4];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"vs_fullscreen"];
        rpd.fragmentFunction = [lib newFunctionWithName:@"fs_mrt4_mixed"];
        for (int i = 0; i < 4; ++i) {
            ts[i] = make_tex2d(dev, fmts[i], 32, 32, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, 1, 1);
            rpd.colorAttachments[i].pixelFormat = fmts[i];
        }
        id<MTLRenderPipelineState> pso_m = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
        id<MTLRenderPipelineState> pso_c = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_mrt4_combine",
                                                       MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso_m && pso_c && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            for (int i = 0; i < 4; ++i) {
                rp1.colorAttachments[i].texture = ts[i]; rp1.colorAttachments[i].loadAction = MTLLoadActionClear;
                rp1.colorAttachments[i].storeAction = MTLStoreActionStore;
            }
            id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
            [e1 setRenderPipelineState:pso_m]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e1 endEncoding];
            id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [e2 setRenderPipelineState:pso_c];
            for (int i = 0; i < 4; ++i) [e2 setFragmentTexture:ts[i] atIndex:i];
            [e2 setFragmentSamplerState:smp atIndex:0];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e2 endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "131_mrt_mixed_formats", rt, W, H);
        }
    }

    // ---- 132: discard_fragment must NOT write depth ----
    if (WANT6("132_frag_discard_depth_write")) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat4; vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 16; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 32;
        id<MTLRenderPipelineState> pso_disc = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_discard_checker",
                                                          MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        id<MTLRenderPipelineState> pso_back = make_pso_w4(dev, lib, @"vs_pos_col_attr", @"fs_solid",
                                                          MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, 1, vd);
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        id<MTLTexture> dt = make_tex2d(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso_disc && pso_back && dss) {
            float qf[6 * 8] = {
                -0.8f,-0.8f,0.2f,1, 1,0,0,1,  0.8f,-0.8f,0.2f,1, 1,0,0,1,  0.8f,0.8f,0.2f,1, 1,0,0,1,
                -0.8f,-0.8f,0.2f,1, 1,0,0,1,  0.8f, 0.8f,0.2f,1, 1,0,0,1, -0.8f,0.8f,0.2f,1, 1,0,0,1,
            };
            float qb[6 * 8] = {
                -0.9f,-0.9f,0.6f,1, 0.1f,0.85f,0.9f,1,  0.9f,-0.9f,0.6f,1, 0.1f,0.85f,0.9f,1,  0.9f,0.9f,0.6f,1, 0.1f,0.85f,0.9f,1,
                -0.9f,-0.9f,0.6f,1, 0.1f,0.85f,0.9f,1,  0.9f, 0.9f,0.6f,1, 0.1f,0.85f,0.9f,1, -0.9f,0.9f,0.6f,1, 0.1f,0.85f,0.9f,1,
            };
            id<MTLBuffer> bf = [dev newBufferWithBytes:qf length:sizeof(qf) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bb = [dev newBufferWithBytes:qb length:sizeof(qb) options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            MTLRenderPassDescriptor *rp = make_rpd_clear(rt, 0.05, 0.05, 0.1, 1);
            rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            [enc setDepthStencilState:dss];
            [enc setRenderPipelineState:pso_disc]; [enc setVertexBuffer:bf offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc setRenderPipelineState:pso_back]; [enc setVertexBuffer:bb offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "132_frag_discard_depth_write", rt, W, H);
        }
    }

    // ---- 133: dispatchThreads non-uniform grid (37x19, tg=8x8) ----
    if (WANT6("133_comp_dispatch_non_uniform_tg")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_non_uniform_grid");
        id<MTLBuffer> out = [dev newBufferWithLength:37*19*4 options:MTLResourceStorageModeShared];
        memset(out.contents, 0, 37*19*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:out offset:0 atIndex:0];
            [enc dispatchThreads:MTLSizeMake(37, 19, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "133_comp_dispatch_non_uniform_tg", out, 37*19);
        }
    }

    // ---- 134: atomic_exchange & CAS float atomic add ----
    if (WANT6("134_comp_atomic_exchange_cas")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_atomic_cas_float");
        float in_f[64];
        for (int i = 0; i < 64; ++i) in_f[i] = 0.25f; // exact binary float -> associative sum = 16.0f
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ba = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> be = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(ba.contents, 0, 16);
        uint32_t init_e[4] = {1, 0, 1, 0}; memcpy(be.contents, init_e, 16);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:ba offset:0 atIndex:1]; [enc setBuffer:be offset:0 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            // Only compare acc[0] (exact float sum 16.0f = 0x41800000); acc[1] is schedule-independent parity count
            dump_buf_u32(out_dir, "134_comp_atomic_exchange_cas", ba, 1);
        }
    }

    // ---- 135: Threadgroup-scope atomics ----
    if (WANT6("135_comp_atomic_tg_shared")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_tg_atomics");
        uint32_t in_u[64];
        for (uint32_t i = 0; i < 64; ++i) in_u[i] = (i * 37u + 19u) & 0x3FFu;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 16);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "135_comp_atomic_tg_shared", bo, 4);
        }
    }

    // ---- 136: Bit manipulation builtins ----
    if (WANT6("136_comp_bit_ops_all")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_bit_ops_all");
        uint32_t in_u[64];
        for (uint32_t i = 0; i < 64; ++i) in_u[i] = (i == 0) ? 0u : (i * 0x9E3779B9u ^ 0xA55A0F0Fu);
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 64*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "136_comp_bit_ops_all", bo, 64);
        }
    }

    // ---- 137: mulhi / madhi / absdiff / addsat / subsat ----
    if (WANT6("137_comp_int_mulhi_madhi")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_int_ext_arith");
        int32_t a[64], b[64];
        for (int i = 0; i < 64; ++i) {
            a[i] = (i - 32) * 1234567;
            b[i] = (31 - i) * 2345678 + 17;
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 64*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setBuffer:ba offset:0 atIndex:0]; [enc setBuffer:bb offset:0 atIndex:1]; [enc setBuffer:bo offset:0 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "137_comp_int_mulhi_madhi", bo, 64);
        }
    }

    // ---- 138: Float specials & classify ----
    if (WANT6("138_comp_float_specials_classify")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_float_specials");
        float in_f[16] = {
            0.0f, -0.0f, 1.5f, -2.75f, 3.25f, -0.125f, 42.5f, -100.25f,
            NAN, INFINITY, -INFINITY, 0.5f, -0.5f, 7.875f, -15.625f, 1.0f,
        };
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_f length:sizeof(in_f) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:16*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 16*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "138_comp_float_specials_classify", bo, 16);
        }
    }

    // ---- 139: Matrix ops (float2x2/3x3/4x4, transpose, determinant) ----
    if (WANT6("139_comp_matrix_ops")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_matrix_ops");
        float in_v[32 * 4];
        for (int i = 0; i < 32; ++i) {
            in_v[i*4+0] = (float)(i - 16) * 0.1f; in_v[i*4+1] = (float)(i & 7) * 0.2f;
            in_v[i*4+2] = -0.3f + i * 0.05f;      in_v[i*4+3] = 1.0f;
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_v length:sizeof(in_v) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*16 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*16);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            // Quantize float4 outputs to u8 to avoid 1-ULP cos/sin differences
            const float *fp = (const float *)bo.contents;
            uint8_t q[32 * 4];
            for (int i = 0; i < 32 * 4; ++i) {
                float v = fp[i] * 0.1f + 0.5f;
                if (v < 0) v = 0; if (v > 1) v = 1;
                q[i] = (uint8_t)(v * 255.0f + 0.5f);
            }
            write_bin(out_dir, "139_comp_matrix_ops", "u8", q, sizeof(q));
        }
    }

    // ---- 140: Dense & sparse switch inside loop ----
    if (WANT6("140_comp_switch_dense_sparse")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_switch_cases");
        int32_t in_k[64];
        for (int i = 0; i < 64; ++i) {
            if (i % 7 == 0) in_k[i] = -5;
            else if (i % 7 == 1) in_k[i] = 17;
            else if (i % 7 == 2) in_k[i] = 1000;
            else in_k[i] = i * 3 - 20;
        }
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_k length:sizeof(in_k) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 64*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "140_comp_switch_dense_sparse", bo, 64);
        }
    }

    // ---- 141: Packed structs with non-pow2 stride (20 bytes) ----
    if (WANT6("141_comp_nested_structs_unaligned")) {
        typedef struct __attribute__((packed)) {
            float pos[3];
            uint16_t tag[2];
            uint8_t rgba[4];
        } PackedRec20;
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_packed_struct20");
        PackedRec20 recs[32];
        for (int i = 0; i < 32; ++i) {
            recs[i].pos[0] = (float)i * 0.25f; recs[i].pos[1] = (float)(i - 16) * 0.5f; recs[i].pos[2] = 1.0f;
            recs[i].tag[0] = (uint16_t)(i * 3 + 1); recs[i].tag[1] = (uint16_t)(i * 7 + 2);
            recs[i].rgba[0] = (uint8_t)(i * 8); recs[i].rgba[1] = (uint8_t)(255 - i * 8);
            recs[i].rgba[2] = (uint8_t)(i * 4); recs[i].rgba[3] = 128;
        }
        id<MTLBuffer> buf = [dev newBufferWithBytes:recs length:sizeof(recs) options:MTLResourceStorageModeShared];
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:buf offset:0 atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            write_bin(out_dir, "141_comp_nested_structs_unaligned", "u8", buf.contents, sizeof(recs));
        }
    }

    // ---- 142: 64-bit integer arithmetic ----
    if (WANT6("142_comp_64bit_int_math")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_int64_math");
        uint64_t a[32], b[32];
        for (uint64_t i = 0; i < 32; ++i) {
            a[i] = 0x123456789ABCDEF0ULL ^ (i * 0x0101010101010101ULL);
            b[i] = 0x0FEDCBA987654321ULL + (i * 0x100000003ULL);
        }
        id<MTLBuffer> ba = [dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bb = [dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:32*8 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 32*8);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso];
            [enc setBuffer:ba offset:0 atIndex:0]; [enc setBuffer:bb offset:0 atIndex:1]; [enc setBuffer:bo offset:0 atIndex:2];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "142_comp_64bit_int_math", bo, 64);
        }
    }

    // ---- 143: Blit copyFromBuffer:toTexture: with padded stride + non-zero mip & slice ----
    if (WANT6("143_blit_buf_to_tex_mip_slice")) {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:YES];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 3; ad.mipmapLevelCount = 3;
        ad.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> dst = [dev newTextureWithDescriptor:ad];
        // Mip 1 is 16x16; use padded sourceBytesPerRow = 128 (32 texels) & sourceOffset = 64
        uint8_t staging[64 + 16 * 128];
        memset(staging, 0xCC, sizeof(staging));
        for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            uint8_t *p = staging + 64 + y * 128 + x * 4;
            p[0] = (uint8_t)(x * 16); p[1] = (uint8_t)(y * 16); p[2] = (uint8_t)(255 - x * 16); p[3] = 255;
        }
        id<MTLBuffer> sb = [dev newBufferWithBytes:staging length:sizeof(staging) options:MTLResourceStorageModeShared];
        id<MTLBuffer> rb = [dev newBufferWithLength:16*16*4 options:MTLResourceStorageModeShared];
        memset(rb.contents, 0, 16*16*4);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:sb sourceOffset:64 sourceBytesPerRow:128 sourceBytesPerImage:16*128
                sourceSize:MTLSizeMake(16, 16, 1) toTexture:dst destinationSlice:2 destinationLevel:1
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl copyFromTexture:dst sourceSlice:2 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0)
                 sourceSize:MTLSizeMake(16,16,1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:16*4 destinationBytesPerImage:16*16*4];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        write_bin(out_dir, "143_blit_buf_to_tex_mip_slice", "u8x4", rb.contents, 16*16*4);
    }

    // ---- 144: Blit copyFromTexture:toBuffer: sub-rectangle with custom offset & stride ----
    if (WANT6("144_blit_tex_to_buf_subregion")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pix[64 * 64 * 4]; fill_pattern_rgba8(pix, 64, 64, 29);
        [src replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:pix bytesPerRow:64*4];
        // Read (12, 8, 24, 20) into buffer at offset 32 with stride 128 bytes
        id<MTLBuffer> rb = [dev newBufferWithLength:32 + 20 * 128 options:MTLResourceStorageModeShared];
        memset(rb.contents, 0x55, 32 + 20 * 128);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(12, 8, 0)
                 sourceSize:MTLSizeMake(24, 20, 1) toBuffer:rb destinationOffset:32
       destinationBytesPerRow:128 destinationBytesPerImage:20*128];
        [bl endEncoding]; [cb commit]; [cb waitUntilCompleted];
        write_bin(out_dir, "144_blit_tex_to_buf_subregion", "u8", rb.contents, 32 + 20 * 128);
    }

    // ---- 145: Screen-space derivatives dfdx / dfdy / fwidth ----
    if (WANT6("145_frag_derivatives_dfdx_dfdy_fwidth")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_derivatives_w6",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "145_frag_derivatives_dfdx_dfdy_fwidth", rt, W, H);
        }
    }

    // ---- 146: Hyperbolic, exp2/log2/log10/powr/rsqrt ----
    if (WANT6("146_frag_hyperbolic_exp_log_pow")) {
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_hyperbolic_exp",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "146_frag_hyperbolic_exp_log_pow", rt, W, H);
        }
    }

    // ---- 147: CoreImage sRGB <-> Linear <-> OKLab + vignette ----
    if (WANT6("147_frag_color_space_srgb_oklab")) {
        id<MTLTexture> src = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, 32, 32, MTLTextureUsageShaderRead, 1, 1);
        uint8_t pix[32 * 32 * 4]; fill_pattern_rgba8(pix, 32, 32, 41);
        [src replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:pix bytesPerRow:32*4];
        id<MTLRenderPipelineState> pso = make_pso_w4(dev, lib, @"vs_fullscreen", @"fs_coreimage_oklab",
                                                     MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, 1, nil);
        id<MTLTexture> rt = make_tex2d(dev, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget, 1, 1);
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        if (pso && rt) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:make_rpd_clear(rt, 0, 0, 0, 1)];
            [enc setRenderPipelineState:pso]; [enc setFragmentTexture:src atIndex:0]; [enc setFragmentSamplerState:smp atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex2d_rgba8(out_dir, "147_frag_color_space_srgb_oklab", rt, W, H);
        }
    }

    // ---- 148: Blelloch parallel prefix-sum (exclusive scan) in threadgroup memory ----
    if (WANT6("148_comp_prefix_sum_blelloch")) {
        id<MTLComputePipelineState> cso = make_cso(dev, lib, @"cs_blelloch_scan");
        uint32_t in_u[64];
        for (uint32_t i = 0; i < 64; ++i) in_u[i] = (i * 5u + 3u) & 31u;
        id<MTLBuffer> bi = [dev newBufferWithBytes:in_u length:sizeof(in_u) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bo = [dev newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        memset(bo.contents, 0, 64*4);
        if (cso) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:cso]; [enc setBuffer:bi offset:0 atIndex:0]; [enc setBuffer:bo offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
            [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_buf_u32(out_dir, "148_comp_prefix_sum_blelloch", bo, 64);
        }
    }

    #undef WANT6
}
