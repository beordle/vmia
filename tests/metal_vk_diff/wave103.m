// Wave 103: Multi-Viewport ([[viewport_array_index]]), CubeMap Array, 1D/1DArray LUTs & Advanced PBR 3D (+12 tests)
// Covers: Single-pass Stereo VR Multi-Viewport, 4-View CAD Multi-Viewport + Multi-Scissor,
// CubeMap Array Multi-Probe IBL, 1D Texture LUT Color Grading, 1D Array Texture Palette,
// Anisotropic Brushed Metal, Subsurface Scattering (SSS), Dual-Lobe Clearcoat Car Paint,
// Thin-Film Iridescence, Volumetric Raymarched Cloud, 2-Pass MRT Depth Sobel Outline,
// and 3D Planar Mirror Reflection (Stencil Mask + Y-Mirror + Front-Face Winding Flip).

static void run_wave103_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.78f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.6f, 2.0f, 3.3f, 0, 0.0f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_lin.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    id<MTLRenderPipelineState> pso_lit   = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_mvp   = w96_make_pso(dev, lib, @"vs_w103_multivp", @"fs_w103_multivp", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: Single-Pass Stereo VR Multi-Viewport (setViewports:count:2 + [[viewport_array_index]]) ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        W96Mat4 projS = w96_mat_persp(0.95f, 0.5f, 0.2f, 30.0f, 0);
        W96Mat4 vL = w96_mat_lookat(-0.55f, 1.3f, 3.2f, 0, 0, 0, 0, 1, 0);
        W96Mat4 vR = w96_mat_lookat( 0.55f, 1.3f, 3.2f, 0, 0, 0, 0, 1, 0);
        W96Mat4 m  = w96_mat_mul(w96_mat_roty(0.45f), w96_mat_scale(1.25f, 1.25f, 1.25f));
        W96MVPHost eyes[2] = {
            w98_mk_mvp(w96_mat_mul(projS, vL), m, 0.92f, 0.65f, 0.35f, 1.0f),
            w98_mk_mvp(w96_mat_mul(projS, vR), m, 0.92f, 0.65f, 0.35f, 1.0f),
        };
        id<MTLBuffer> bEyes = [dev newBufferWithBytes:eyes length:sizeof(eyes) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.07, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_mvp]; [e setDepthStencilState:dss_less];
        MTLViewport vps[2] = {
            {0.0, 0.0, 32.0, 64.0, 0.0, 1.0},
            {32.0, 0.0, 32.0, 64.0, 0.0, 1.0},
        };
        [e setViewports:vps count:2];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setVertexBuffer:bEyes offset:0 atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:2];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_01_stereo_vr_multiviewport", rt, W, H);
    }

    // ---- 02: 4-View CAD Multi-Viewport + Multi-Scissor (setViewports:count:4 + setScissorRects:count:4) ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        W96Mat4 m = w96_mat_scale(1.35f, 1.35f, 1.35f);
        W96Mat4 cams[4] = {
            w96_mat_lookat(2.6f, 2.2f, 2.6f, 0, 0, 0, 0, 1, 0),
            w96_mat_lookat(0.0f, 3.4f, 0.01f, 0, 0, 0, 0, 0, -1),
            w96_mat_lookat(0.0f, 0.0f, 3.4f, 0, 0, 0, 0, 1, 0),
            w96_mat_lookat(3.4f, 0.2f, 0.0f, 0, 0, 0, 0, 1, 0),
        };
        W96MVPHost quad[4];
        for (int i = 0; i < 4; ++i) quad[i] = w98_mk_mvp(w96_mat_mul(proj, cams[i]), m, 0.85f, 0.78f, 0.72f, 1.0f);
        id<MTLBuffer> bQuad = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.11, 0.15, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_mvp]; [e setDepthStencilState:dss_less];
        MTLViewport vps[4] = {
            { 0.0,  0.0, 32.0, 32.0, 0.0, 1.0},
            {32.0,  0.0, 32.0, 32.0, 0.0, 1.0},
            { 0.0, 32.0, 32.0, 32.0, 0.0, 1.0},
            {32.0, 32.0, 32.0, 32.0, 0.0, 1.0},
        };
        MTLScissorRect scs[4] = {
            { 2,  2, 28, 28},
            {34,  2, 28, 28},
            { 2, 34, 28, 28},
            {34, 34, 28, 28},
        };
        [e setViewports:vps count:4];
        [e setScissorRects:scs count:4];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setVertexBuffer:bQuad offset:0 atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:4];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_02_quad_cad_multiviewport_scissor", rt, W, H);
    }

    // ---- 03: CubeMap Array Multi-Probe IBL (texturecube_array<float>) ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor new];
        cd.textureType = MTLTextureTypeCubeArray;
        cd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        cd.width = 16; cd.height = 16; cd.arrayLength = 2; cd.mipmapLevelCount = 1;
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> probes = [dev newTextureWithDescriptor:cd];
        uint8_t px[16*16*4];
        // Probe 0: warm sunset studio; Probe 1: cool cyber neon
        const uint8_t pcol[2][6][3] = {
            {{255,140,70},{210,95,55},{255,235,170},{70,50,45},{245,175,90},{180,85,65}},
            {{40,220,255},{190,60,255},{90,255,200},{20,30,60},{60,120,255},{255,70,180}},
        };
        for (int pr = 0; pr < 2; ++pr) {
            for (int f = 0; f < 6; ++f) {
                for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                    float g = 0.65f + 0.35f * (float)(x + y) / 30.0f;
                    int i = (y*16 + x)*4;
                    px[i+0] = (uint8_t)(pcol[pr][f][0] * g);
                    px[i+1] = (uint8_t)(pcol[pr][f][1] * g);
                    px[i+2] = (uint8_t)(pcol[pr][f][2] * g);
                    px[i+3] = 255;
                }
                [probes replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 slice:(NSUInteger)(pr*6 + f)
                            withBytes:px bytesPerRow:16*4 bytesPerImage:16*16*4];
            }
        }
        id<MTLRenderPipelineState> pso_ca = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w103_cubearray_ibl", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ca]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:probes atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        float xs[2] = {-1.05f, 1.05f};
        for (int i = 0; i < 2; ++i) {
            W96Mat4 m = w96_mat_mul(w96_mat_trans(xs[i], 0, 0), w96_mat_scale(1.15f, 1.15f, 1.15f));
            W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
            float cp[4] = {2.6f, 2.0f, 3.3f, (float)i};
            [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cp length:sizeof(cp) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_03_cubemap_array_multi_probe_ibl", rt, W, H);
    }

    // ---- 04: 1D Texture LUT Color Grading (texture1d<float>) ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 64; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut = [dev newTextureWithDescriptor:td];
        uint8_t row[64*4];
        for (int x = 0; x < 64; ++x) {
            float t = (float)x / 63.0f;
            row[x*4+0] = (uint8_t)(fminf(fmaxf(0.26f + 0.74f * powf(t, 1.8f), 0), 1) * 255.0f);
            row[x*4+1] = (uint8_t)(fminf(fmaxf(0.05f + 0.90f * t, 0), 1) * 255.0f);
            row[x*4+2] = (uint8_t)(fminf(fmaxf(0.35f + 0.55f * sinf(t * 3.14159f) - 0.25f * t, 0), 1) * 255.0f);
            row[x*4+3] = 255;
        }
        [lut replaceRegion:MTLRegionMake1D(0, 64) mipmapLevel:0 withBytes:row bytesPerRow:64*4];

        id<MTLRenderPipelineState> pso_1d = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w103_tex1d_lut", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_1d]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:lut atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        [e setVertexBytes:&u length:sizeof(u) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_04_texture1d_lut_color_grading", rt, W, H);
    }

    // ---- 05: 1D Array Texture Multi-Ramp Palette (texture1d_array<float>) ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType1DArray; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 32; td.arrayLength = 4; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> ramps = [dev newTextureWithDescriptor:td];
        const uint8_t cols[4][3] = {{240,70,50},{60,210,90},{60,130,245},{245,200,55}};
        for (int sl = 0; sl < 4; ++sl) {
            uint8_t row[32*4];
            for (int x = 0; x < 32; ++x) {
                float t = 0.25f + 0.75f * ((float)x / 31.0f);
                row[x*4+0] = (uint8_t)(cols[sl][0] * t);
                row[x*4+1] = (uint8_t)(cols[sl][1] * t);
                row[x*4+2] = (uint8_t)(cols[sl][2] * t);
                row[x*4+3] = 255;
            }
            [ramps replaceRegion:MTLRegionMake1D(0, 32) mipmapLevel:0 slice:(NSUInteger)sl withBytes:row bytesPerRow:32*4 bytesPerImage:32*4];
        }
        id<MTLRenderPipelineState> pso_1da = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w103_tex1d_array", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.15, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_1da]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setFragmentTexture:ramps atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        float pos[4][2] = {{-0.9f,0.75f},{0.9f,0.75f},{-0.9f,-0.75f},{0.9f,-0.75f}};
        for (int i = 0; i < 4; ++i) {
            W96Mat4 m = w96_mat_mul(w96_mat_trans(pos[i][0], pos[i][1], 0), w96_mat_mul(w96_mat_roty(0.4f + i * 0.3f), w96_mat_scale(0.85f, 0.85f, 0.85f)));
            W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
            float pr[4] = {(float)i, 0, 0, 0};
            [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:pr length:sizeof(pr) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_05_texture1d_array_palette_3d", rt, W, H);
    }

    // ---- 06: Anisotropic Brushed Metal (Ward/GGX) ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w103_aniso_metal", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.12, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        float xs[2] = {-1.05f, 1.05f};
        for (int i = 0; i < 2; ++i) {
            W96Mat4 m = w96_mat_mul(w96_mat_trans(xs[i], 0, 0), w96_mat_scale(1.15f, 1.15f, 1.15f));
            W96MVPHost u = w98_mk_mvp(vp, m, 0.72f, 0.68f, 0.62f, 1.0f);
            float ca[4] = {2.6f, 2.0f, 3.3f, i == 0 ? 1.0f : -1.0f};
            [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:ca length:sizeof(ca) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_06_anisotropic_brushed_metal_3d", rt, W, H);
    }

    // ---- 07: Subsurface Scattering (SSS) Jade Sphere ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w103_sss", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.09, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 0.16f, 0.62f, 0.42f, 1.0f);
        float cam[4] = {2.6f, 2.0f, 3.3f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_07_subsurface_scattering_3d", rt, W, H);
    }

    // ---- 08: Dual-Lobe Clearcoat PBR Car Paint ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w103_clearcoat", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.13, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float cam[4] = {2.6f, 2.0f, 3.3f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_08_clearcoat_car_paint_3d", rt, W, H);
    }

    // ---- 09: Thin-Film Interference / Iridescence ----
    {
        id<MTLRenderPipelineState> pso = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w103_iridescence", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.11, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        W96Mat4 m = w96_mat_scale(1.55f, 1.55f, 1.55f);
        W96MVPHost u = w98_mk_mvp(vp, m, 1,1,1,1);
        float cam[4] = {2.6f, 2.0f, 3.3f, 0};
        [e setVertexBytes:&u length:sizeof(u) atIndex:1]; [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_09_iridescent_thin_film_3d", rt, W, H);
    }

    // ---- 10: Volumetric Raymarched Cloud/Fog Sphere (16-step Beer-Lambert) ----
    {
        id<MTLRenderPipelineState> pso = make_pso(dev, lib, @"vs_fullscreen", @"fs_w103_volumetric_cloud", MTLPixelFormatRGBA8Unorm, nil, nil);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_10_volumetric_raymarch_cloud_3d", rt, W, H);
    }

    // ---- 11: 2-Pass MRT Color+Depth -> 3x3 Sobel Outline Composite ----
    {
        id<MTLTexture> gCol = w98_mk_rt(dev, W, H);
        id<MTLTexture> gDep = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt   = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> rt   = w98_mk_rt(dev, W, H);

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w103_mrt_depth"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_mrt = [dev newRenderPipelineStateWithDescriptor:pd error:nil];
        id<MTLRenderPipelineState> pso_sob = make_pso(dev, lib, @"vs_fullscreen", @"fs_w103_sobel_outline", MTLPixelFormatRGBA8Unorm, nil, nil);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = gCol; rp0.colorAttachments[0].loadAction = MTLLoadActionClear; rp0.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.86, 0.88, 0.92, 1);
        rp0.colorAttachments[1].texture = gDep; rp0.colorAttachments[1].loadAction = MTLLoadActionClear; rp0.colorAttachments[1].storeAction = MTLStoreActionStore;
        rp0.colorAttachments[1].clearColor = MTLClearColorMake(1.0, 0.5, 0.5, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear; rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_mrt]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 m1 = w96_mat_mul(w96_mat_trans(-0.55f, -0.15f, 0.35f), w96_mat_roty(0.55f));
        W96Mat4 m2 = w96_mat_mul(w96_mat_trans( 0.65f,  0.15f, -0.45f), w96_mat_roty(-0.35f));
        W96MVPHost u1 = w98_mk_mvp(vp, m1, 0.92f, 0.42f, 0.34f, 1), u2 = w98_mk_mvp(vp, m2, 0.32f, 0.68f, 0.90f, 1);
        [e0 setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear; rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_sob];
        [e1 setFragmentTexture:gCol atIndex:0]; [e1 setFragmentTexture:gDep atIndex:1];
        [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_11_screenspace_outline_sobel_3d", rt, W, H);
    }

    // ---- 12: 3D Planar Mirror Reflection (Stencil Mask + Y-Mirrored Geometry + Winding Flip + Blend) ----
    {
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLTexture> ds = w96_make_tex(dev, MTLPixelFormatDepth32Float_Stencil8, W, H, MTLTextureUsageRenderTarget);

        MTLRenderPipelineDescriptor *pdO = [MTLRenderPipelineDescriptor new];
        pdO.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pdO.fragmentFunction = [lib newFunctionWithName:@"fs_w96_lit3d"];
        pdO.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdO.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pdO.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso_o = [dev newRenderPipelineStateWithDescriptor:pdO error:nil];

        pdO.colorAttachments[0].blendingEnabled = YES;
        pdO.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pdO.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pdO.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pdO.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso_b = [dev newRenderPipelineStateWithDescriptor:pdO error:nil];

        MTLDepthStencilDescriptor *ddMask = [MTLDepthStencilDescriptor new];
        ddMask.depthCompareFunction = MTLCompareFunctionLessEqual; ddMask.depthWriteEnabled = NO;
        ddMask.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        ddMask.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        ddMask.backFaceStencil = ddMask.frontFaceStencil;
        id<MTLDepthStencilState> dss_mask = [dev newDepthStencilStateWithDescriptor:ddMask];

        MTLDepthStencilDescriptor *ddRefl = [MTLDepthStencilDescriptor new];
        ddRefl.depthCompareFunction = MTLCompareFunctionLessEqual; ddRefl.depthWriteEnabled = YES;
        ddRefl.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        ddRefl.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationKeep;
        ddRefl.backFaceStencil = ddRefl.frontFaceStencil;
        id<MTLDepthStencilState> dss_refl = [dev newDepthStencilStateWithDescriptor:ddRefl];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = ds; rp.depthAttachment.loadAction = MTLLoadActionClear; rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        rp.stencilAttachment.texture = ds; rp.stencilAttachment.loadAction = MTLLoadActionClear; rp.stencilAttachment.storeAction = MTLStoreActionDontCare; rp.stencilAttachment.clearStencil = 0;

        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setCullMode:MTLCullModeBack]; [e setFrontFacingWinding:MTLWindingCounterClockwise];

        // 1. Draw real cube above mirror plane (y = -0.35)
        [e setRenderPipelineState:pso_o]; [e setDepthStencilState:dss_less];
        W96Mat4 mCube = w96_mat_mul(w96_mat_trans(0, 0.45f, 0), w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(0.9f, 0.9f, 0.9f)));
        W96MVPHost uCube = w98_mk_mvp(vp, mCube, 0.95f, 0.45f, 0.25f, 1.0f);
        [e setVertexBytes:&uCube length:sizeof(uCube) atIndex:1]; [e setFragmentBytes:&uCube length:sizeof(uCube) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        // 2. Write stencil=1 on mirror floor quad
        [e setRenderPipelineState:pso_b]; [e setDepthStencilState:dss_mask]; [e setStencilReferenceValue:1];
        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.35f, 0), w96_mat_scale(3.6f, 0.02f, 3.6f));
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.18f, 0.24f, 0.34f, 0.45f);
        [e setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];

        // 3. Draw Y-mirrored reflection inside stencil==1 with flipped winding (CW)
        [e setRenderPipelineState:pso_b]; [e setDepthStencilState:dss_refl]; [e setStencilReferenceValue:1];
        [e setFrontFacingWinding:MTLWindingClockwise];
        W96Mat4 mMir = w96_mat_mul(w96_mat_trans(0, -0.70f, 0), w96_mat_mul(w96_mat_scale(1.0f, -1.0f, 1.0f), mCube));
        W96MVPHost uMir = w98_mk_mvp(vp, mMir, 0.85f, 0.45f, 0.32f, 0.65f);
        [e setVertexBytes:&uMir length:sizeof(uMir) atIndex:1]; [e setFragmentBytes:&uMir length:sizeof(uMir) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w103_12_planar_mirror_reflection_3d", rt, W, H);
    }
    }
}
