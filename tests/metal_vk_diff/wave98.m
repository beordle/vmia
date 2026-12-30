// Wave 98: Real 3D Engine Mastery Suite (+12 tests)
// Covers: Single-Pass 3-Cascade Shadow Map (CSM) into depth2d_array,
// Omnidirectional Point Light CubeMap Shadow, Render-to-3D-Texture Slices (depthPlane 0..7),
// CubeMap Array Multi-Probe IBL, 2-Stage GPU-Driven Compute->IndirectCompute->IndirectDraw,
// Weighted Blended OIT (2-MRT), Dual-Source Blending (RGB Transmittance),
// Parallax Occlusion Mapping (POM), 4x MSAA Per-Sample Shading ([[sample_id]]+[[sample_mask]]),
// CubeMap & 3D Texture GPU generateMipmaps, Screen-Space Reflections (SSR),
// and Dynamic Buffer Offsets + Exponential Height/Distance Fog.

static id<MTLTexture> w98_mk_rt(id<MTLDevice> dev, uint32_t w, uint32_t h) {
    return w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, w, h, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
}

static id<MTLRenderPipelineState> w98_mk_pso(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *vs, NSString *fs) {
    return make_pso(dev, lib, vs, fs, MTLPixelFormatRGBA8Unorm, nil, nil);
}

static W96MVPHost w98_mk_mvp(W96Mat4 vp, W96Mat4 model, float r, float g, float b, float a) {
    W96MVPHost u;
    memset(&u, 0, sizeof(u));
    u.mvp = w96_mat_mul(vp, model);
    u.model = model;
    u.color[0] = r; u.color[1] = g; u.color[2] = b; u.color[3] = a;
    u.cam_pos[0] = 2.8f; u.cam_pos[1] = 2.3f; u.cam_pos[2] = 3.6f; u.cam_pos[3] = 1.0f;
    return u;
}

static void w98_make_sphere(W96VertHost *verts, uint16_t *idx, int *out_nv, int *out_ni,
                            int stacks, int slices, float rad) {
    int nv = 0, ni = 0;
    for (int i = 0; i <= stacks; ++i) {
        float v = (float)i / (float)stacks;
        float phi = v * 3.14159265f;
        float sp = sinf(phi), cp = cosf(phi);
        for (int j = 0; j <= slices; ++j) {
            float u = (float)j / (float)slices;
            float theta = u * 6.2831853f;
            float st = sinf(theta), ct = cosf(theta);
            float nx = sp * ct, ny = cp, nz = sp * st;
            W96VertHost vt;
            memset(&vt, 0, sizeof(vt));
            vt.pos[0] = nx * rad; vt.pos[1] = ny * rad; vt.pos[2] = nz * rad;
            vt.nrm[0] = nx; vt.nrm[1] = ny; vt.nrm[2] = nz;
            vt.uv[0] = u; vt.uv[1] = v;
            vt.tan[0] = -st; vt.tan[1] = 0; vt.tan[2] = ct; vt.tan[3] = 1;
            verts[nv++] = vt;
        }
    }
    int stride = slices + 1;
    for (int i = 0; i < stacks; ++i) {
        for (int j = 0; j < slices; ++j) {
            uint16_t a = (uint16_t)(i * stride + j);
            uint16_t b = (uint16_t)(a + stride);
            idx[ni++] = a; idx[ni++] = b; idx[ni++] = (uint16_t)(a + 1);
            idx[ni++] = (uint16_t)(a + 1); idx[ni++] = b; idx[ni++] = (uint16_t)(b + 1);
        }
    }
    *out_nv = nv; *out_ni = ni;
}

static void run_wave98_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    W96VertHost sphV[256]; uint16_t sphI[1024]; int sphNv = 0, sphNi = 0;
    w98_make_sphere(sphV, sphI, &sphNv, &sphNi, 10, 14, 0.72f);
    id<MTLBuffer> vbSph = [dev newBufferWithBytes:sphV length:(size_t)sphNv * sizeof(W96VertHost) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibSph = [dev newBufferWithBytes:sphI length:(size_t)sphNi * sizeof(uint16_t) options:MTLResourceStorageModeShared];

    W96Mat4 view = w96_mat_lookat(2.8f, 2.3f, 3.6f, 0, 0.1f, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.92f, 1.0f, 0.2f, 30.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    id<MTLDepthStencilState> dss_less    = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.mipFilter = MTLSamplerMipFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd_lin.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd_lin.rAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_rep = [MTLSamplerDescriptor new];
    sd_rep.minFilter = MTLSamplerMinMagFilterLinear; sd_rep.magFilter = MTLSamplerMinMagFilterLinear;
    sd_rep.sAddressMode = MTLSamplerAddressModeRepeat; sd_rep.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_rep = [dev newSamplerStateWithDescriptor:sd_rep];

    MTLSamplerDescriptor *sd_cmp = [MTLSamplerDescriptor new];
    sd_cmp.minFilter = MTLSamplerMinMagFilterLinear; sd_cmp.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cmp.compareFunction = MTLCompareFunctionLessEqual;
    sd_cmp.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cmp.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cmp = [dev newSamplerStateWithDescriptor:sd_cmp];

    id<MTLRenderPipelineState> pso_lit = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    // ---- 01: Single-Pass 3-Cascade Shadow Map (CSM) into depth2d_array ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        cd.textureType = MTLTextureType2DArray; cd.arrayLength = 3;
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        cd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> csmTex = [dev newTextureWithDescriptor:cd];

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w98_csm_depth"];
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        id<MTLRenderPipelineState> pso_csm = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLRenderPipelineState> pso_lit_csm = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w98_csm_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        W96Mat4 lv = w96_mat_lookat(3.5f, 5.0f, 3.0f, 0, 0, 0, 0, 1, 0);
        W96Mat4 lp0 = w96_mat_mul(w96_mat_ortho(-2.2f, 2.2f, -2.2f, 2.2f, 0.5f, 16.0f), lv);
        W96Mat4 lp1 = w96_mat_mul(w96_mat_ortho(-4.0f, 4.0f, -4.0f, 4.0f, 0.5f, 16.0f), lv);
        W96Mat4 lp2 = w96_mat_mul(w96_mat_ortho(-6.5f, 6.5f, -6.5f, 6.5f, 0.5f, 16.0f), lv);

        W96Mat4 mFloor = w96_mat_mul(w96_mat_trans(0, -0.75f, 0), w96_mat_scale(5.0f, 0.12f, 5.0f));
        W96Mat4 mPillar0 = w96_mat_mul(w96_mat_trans(-0.7f, 0.2f, 0.6f), w96_mat_scale(0.55f, 1.3f, 0.55f));
        W96Mat4 mPillar1 = w96_mat_mul(w96_mat_trans(0.9f, 0.1f, -1.0f), w96_mat_scale(0.65f, 1.1f, 0.65f));

        struct { W96Mat4 lvp[3]; W96Mat4 model; } cu0 = {{lp0, lp1, lp2}, mPillar0};
        struct { W96Mat4 lvp[3]; W96Mat4 model; } cu1 = {{lp0, lp1, lp2}, mPillar1};
        struct { W96Mat4 lvp[3]; float ldir[4]; float cam[4]; float sp[4]; } clu = {
            {lp0, lp1, lp2}, {3.5f, 5.0f, 3.0f, 0}, {2.8f, 2.3f, 3.6f, 0}, {4.2f, 5.8f, 20.0f, 0}
        };

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.depthAttachment.texture = csmTex; rp0.depthAttachment.loadAction = MTLLoadActionClear;
        rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        rp0.renderTargetArrayLength = 3;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_csm]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e0 setVertexBytes:&cu0 length:sizeof(cu0) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:3];
        [e0 setVertexBytes:&cu1 length:sizeof(cu1) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:3];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.14, 0.22, 1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_lit_csm]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setFragmentBytes:&clu length:sizeof(clu) atIndex:0];
        [e1 setFragmentTexture:csmTex atIndex:0]; [e1 setFragmentSamplerState:smp_cmp atIndex:0];
        W96MVPHost uf = w98_mk_mvp(vp, mFloor, 0.72f, 0.72f, 0.76f, 1);
        W96MVPHost u0 = w98_mk_mvp(vp, mPillar0, 0.88f, 0.42f, 0.30f, 1);
        W96MVPHost u1 = w98_mk_mvp(vp, mPillar1, 0.32f, 0.70f, 0.90f, 1);
        [e1 setVertexBytes:&uf length:sizeof(uf) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&u0 length:sizeof(u0) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_01_csm_layered_depth_array", rt, W, H);
    }

    // ---- 02: Omnidirectional Point Light CubeMap Shadow ----
    {
        MTLTextureDescriptor *qd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatR32Float size:32 mipmapped:NO];
        qd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; qd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> distCube = [dev newTextureWithDescriptor:qd];
        MTLTextureDescriptor *dd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:32 mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depthCube = [dev newTextureWithDescriptor:dd];

        MTLRenderPipelineDescriptor *od = [MTLRenderPipelineDescriptor new];
        od.vertexFunction = [lib newFunctionWithName:@"vs_w98_omni_depth"];
        od.fragmentFunction = [lib newFunctionWithName:@"fs_w98_omni_depth"];
        od.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        od.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        od.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        id<MTLRenderPipelineState> pso_omni_d = [dev newRenderPipelineStateWithDescriptor:od error:nil];
        id<MTLRenderPipelineState> pso_omni_l = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w98_omni_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        float lpos[4] = {0.0f, 0.85f, 0.0f, 1.0f};
        W96Mat4 cproj = w96_mat_persp(1.5707963f, 1.0f, 0.1f, 12.0f, 0);
        float tgt[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
        float upv[6][3] = {{0,-1,0},{0,-1,0},{0,0,1},{0,0,-1},{0,-1,0},{0,-1,0}};
        struct { W96Mat4 fvp[6]; W96Mat4 model; float lp[4]; } ou;
        for (int f = 0; f < 6; ++f) {
            W96Mat4 fv = w96_mat_lookat(lpos[0], lpos[1], lpos[2],
                                        lpos[0] + tgt[f][0], lpos[1] + tgt[f][1], lpos[2] + tgt[f][2],
                                        upv[f][0], upv[f][1], upv[f][2]);
            ou.fvp[f] = w96_mat_mul(cproj, fv);
        }
        memcpy(ou.lp, lpos, sizeof(lpos));

        W96Mat4 mFloor = w96_mat_mul(w96_mat_trans(0, -0.75f, 0), w96_mat_scale(4.5f, 0.12f, 4.5f));
        W96Mat4 mBlk0 = w96_mat_mul(w96_mat_trans(-0.9f, 0.0f, 0.2f), w96_mat_scale(0.55f, 0.75f, 0.55f));
        W96Mat4 mBlk1 = w96_mat_mul(w96_mat_trans(0.85f, 0.05f, -0.35f), w96_mat_scale(0.55f, 0.85f, 0.55f));

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = distCube; rp0.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp0.colorAttachments[0].storeAction = MTLStoreActionStore; rp0.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0, 0, 1);
        rp0.depthAttachment.texture = depthCube; rp0.depthAttachment.loadAction = MTLLoadActionClear;
        rp0.depthAttachment.storeAction = MTLStoreActionDontCare; rp0.depthAttachment.clearDepth = 1.0;
        rp0.renderTargetArrayLength = 6;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_omni_d]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e0 setFragmentBytes:lpos length:sizeof(lpos) atIndex:0];
        ou.model = mBlk0; [e0 setVertexBytes:&ou length:sizeof(ou) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:6];
        ou.model = mBlk1; [e0 setVertexBytes:&ou length:sizeof(ou) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:6];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionClear;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare; rp1.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_omni_l]; [e1 setDepthStencilState:dss_less];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        [e1 setFragmentBytes:lpos length:sizeof(lpos) atIndex:0];
        [e1 setFragmentTexture:distCube atIndex:0]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        W96MVPHost uf = w98_mk_mvp(vp, mFloor, 0.78f, 0.76f, 0.72f, 1);
        W96MVPHost u0 = w98_mk_mvp(vp, mBlk0, 0.92f, 0.38f, 0.28f, 1);
        W96MVPHost u1 = w98_mk_mvp(vp, mBlk1, 0.30f, 0.80f, 0.50f, 1);
        [e1 setVertexBytes:&uf length:sizeof(uf) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&u0 length:sizeof(u0) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 setVertexBytes:&u1 length:sizeof(u1) atIndex:1];
        [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_02_point_light_cubemap_shadow", rt, W, H);
    }

    // ---- 03: Render-to-3D-Texture Slices (depthPlane 0..7) ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.height = 16; td.depth = 8;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> volTex = [dev newTextureWithDescriptor:td];

        id<MTLRenderPipelineState> pso_sl = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w98_3d_slice");
        id<MTLRenderPipelineState> pso_vw = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w98_3d_sample_slices");
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int s = 0; s < 8; ++s) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = volTex;
            rp.colorAttachments[0].depthPlane = (NSUInteger)s;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            [e setRenderPipelineState:pso_sl];
            float p[4] = {(float)s, 0, 0, 0};
            [e setFragmentBytes:p length:sizeof(p) atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [e endEncoding];
        }
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_vw];
        [e1 setFragmentTexture:volTex atIndex:0]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_03_render_to_3d_tex_slices", rt, W, H);
    }

    // ---- 04: CubeMap Array Multi-Probe IBL ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor new];
        cd.textureType = MTLTextureTypeCubeArray; cd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        cd.width = 16; cd.height = 16; cd.arrayLength = 2;
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cubeArr = [dev newTextureWithDescriptor:cd];
        uint8_t px[16 * 16 * 4];
        const uint8_t probeCols[12][3] = {
            {240, 120, 60}, {80, 120, 220}, {250, 230, 160}, {70, 55, 45}, {220, 80, 130}, {60, 180, 190},
            {40, 240, 180}, {210, 50, 230}, {160, 220, 255}, {30, 40, 60}, {255, 220, 50}, {50, 110, 255},
        };
        for (int sl = 0; sl < 12; ++sl) {
            for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
                int chk = ((x / 4 + y / 4) & 1) ? 255 : 170;
                int idx = (y * 16 + x) * 4;
                px[idx + 0] = (uint8_t)((probeCols[sl][0] * chk) / 255);
                px[idx + 1] = (uint8_t)((probeCols[sl][1] * chk) / 255);
                px[idx + 2] = (uint8_t)((probeCols[sl][2] * chk) / 255);
                px[idx + 3] = 255;
            }
            [cubeArr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:(NSUInteger)sl withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        id<MTLRenderPipelineState> pso_ca = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w98_cubemap_array_ibl", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ca]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbSph offset:0 atIndex:0];
        [e setFragmentTexture:cubeArr atIndex:0]; [e setFragmentSamplerState:smp_lin atIndex:0];
        W96Mat4 mL = w96_mat_trans(-0.95f, 0.0f, 0.0f);
        W96Mat4 mR = w96_mat_trans(0.95f, 0.0f, 0.0f);
        W96MVPHost uL = w98_mk_mvp(vp, mL, 0.9f, 0.85f, 0.8f, 1);
        W96MVPHost uR = w98_mk_mvp(vp, mR, 0.8f, 0.9f, 0.95f, 1);
        float cp0[4] = {2.8f, 2.3f, 3.6f, 0.0f};
        float cp1[4] = {2.8f, 2.3f, 3.6f, 1.0f};
        [e setVertexBytes:&uL length:sizeof(uL) atIndex:1];
        [e setFragmentBytes:cp0 length:sizeof(cp0) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e setVertexBytes:&uR length:sizeof(uR) atIndex:1];
        [e setFragmentBytes:cp1 length:sizeof(cp1) atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:(NSUInteger)sphNi indexType:MTLIndexTypeUInt16 indexBuffer:ibSph indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_04_cubemap_array_ibl", rt, W, H);
    }

    // ---- 05: 2-Stage GPU-Driven Compute -> Indirect Compute -> Indirect Draw ----
    {
        W96VertHost triCube[36];
        for (int i = 0; i < 36; ++i) triCube[i] = cubeV[cubeI[i]];
        id<MTLBuffer> vbTriCube = [dev newBufferWithBytes:triCube length:sizeof(triCube) options:MTLResourceStorageModeShared];

        struct { float pos_scale[4]; float color[4]; } cands[8] = {
            {{-1.3f,  0.6f,  0.0f, 0.42f}, {0.95f, 0.30f, 0.25f, 1}},
            {{ 0.0f,  0.6f,  0.0f, 0.00f}, {0.00f, 0.00f, 0.00f, 1}},
            {{ 1.3f,  0.6f,  0.0f, 0.42f}, {0.25f, 0.85f, 0.35f, 1}},
            {{-0.7f, -0.5f,  0.4f, 0.45f}, {0.25f, 0.55f, 0.95f, 1}},
            {{ 0.0f,  0.0f, -1.0f, 0.00f}, {0.00f, 0.00f, 0.00f, 1}},
            {{ 0.7f, -0.5f,  0.4f, 0.45f}, {0.95f, 0.80f, 0.20f, 1}},
            {{ 0.0f,  0.1f, -0.8f, 0.50f}, {0.85f, 0.35f, 0.90f, 1}},
            {{ 2.0f,  2.0f,  2.0f, 0.00f}, {0.00f, 0.00f, 0.00f, 1}},
        };
        id<MTLBuffer> bCands = [dev newBufferWithBytes:cands length:sizeof(cands) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bVisIdx = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOutInst = [dev newBufferWithLength:sizeof(cands) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDispArgs = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bDrawArgs = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        memset(bDispArgs.contents, 0, 16); memset(bDrawArgs.contents, 0, 16);

        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w98_stage1_count"] error:nil];
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w98_stage2_build"] error:nil];
        id<MTLRenderPipelineState> pso_ind = w96_make_pso(dev, lib, @"vs_w98_ind_cubes", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps1];
        [ce setBuffer:bCands offset:0 atIndex:0]; [ce setBuffer:bVisIdx offset:0 atIndex:1];
        [ce setBuffer:bDispArgs offset:0 atIndex:2]; [ce setBuffer:bDrawArgs offset:0 atIndex:3];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce setComputePipelineState:cps2];
        [ce setBuffer:bCands offset:0 atIndex:0]; [ce setBuffer:bVisIdx offset:0 atIndex:1];
        [ce setBuffer:bOutInst offset:0 atIndex:2]; [ce setBuffer:bDrawArgs offset:0 atIndex:3];
        [ce dispatchThreadgroupsWithIndirectBuffer:bDispArgs indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce endEncoding];

        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ind]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbTriCube offset:0 atIndex:0];
        [e setVertexBuffer:bOutInst offset:0 atIndex:1];
        [e setVertexBytes:&vp length:sizeof(vp) atIndex:2];
        W96MVPHost uLit = w98_mk_mvp(vp, w96_mat_ident(), 1, 1, 1, 1);
        [e setFragmentBytes:&uLit length:sizeof(uLit) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:bDrawArgs indirectBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_05_compute_indirect_dispatch_to_draw", rt, W, H);
    }

    // ---- 06: Weighted Blended Order-Independent Transparency (OIT) ----
    {
        id<MTLTexture> bgTex = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLTexture> accTex = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> revTex = w96_make_tex(dev, MTLPixelFormatR16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

        MTLRenderPipelineDescriptor *od = [MTLRenderPipelineDescriptor new];
        od.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        od.fragmentFunction = [lib newFunctionWithName:@"fs_w98_oit_accum"];
        od.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        od.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        od.colorAttachments[0].blendingEnabled = YES;
        od.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        od.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        od.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        od.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        od.colorAttachments[1].pixelFormat = MTLPixelFormatR16Float;
        od.colorAttachments[1].blendingEnabled = YES;
        od.colorAttachments[1].sourceRGBBlendFactor = MTLBlendFactorZero;
        od.colorAttachments[1].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceColor;
        od.colorAttachments[1].sourceAlphaBlendFactor = MTLBlendFactorZero;
        od.colorAttachments[1].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso_oit = [dev newRenderPipelineStateWithDescriptor:od error:nil];
        id<MTLRenderPipelineState> pso_cmp = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w98_oit_composite");

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = bgTex; rp0.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp0.colorAttachments[0].storeAction = MTLStoreActionStore; rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.12, 0.18, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear;
        rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_lit]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mOp = w96_mat_mul(w96_mat_trans(0, 0, -0.8f), w96_mat_scale(0.85f, 0.85f, 0.85f));
        W96MVPHost uOp = w98_mk_mvp(vp, mOp, 0.85f, 0.85f, 0.90f, 1);
        [e0 setVertexBytes:&uOp length:sizeof(uOp) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = accTex; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore; rp1.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp1.colorAttachments[1].texture = revTex; rp1.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[1].storeAction = MTLStoreActionStore; rp1.colorAttachments[1].clearColor = MTLClearColorMake(1, 1, 1, 1);
        rp1.depthAttachment.texture = dt; rp1.depthAttachment.loadAction = MTLLoadActionLoad;
        rp1.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_oit]; [e1 setDepthStencilState:dss_less_ro];
        [e1 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mG0 = w96_mat_mul(w96_mat_trans(-0.35f, 0.1f,  0.9f), w96_mat_scale(1.1f, 1.1f, 0.06f));
        W96Mat4 mG1 = w96_mat_mul(w96_mat_trans( 0.05f, 0.0f,  0.2f), w96_mat_scale(1.1f, 1.1f, 0.06f));
        W96Mat4 mG2 = w96_mat_mul(w96_mat_trans( 0.35f,-0.1f, -0.3f), w96_mat_scale(1.1f, 1.1f, 0.06f));
        W96MVPHost uG[3] = {
            w98_mk_mvp(vp, mG0, 0.95f, 0.20f, 0.25f, 0.45f),
            w98_mk_mvp(vp, mG1, 0.20f, 0.90f, 0.35f, 0.45f),
            w98_mk_mvp(vp, mG2, 0.25f, 0.45f, 0.95f, 0.45f),
        };
        for (int i = 0; i < 3; ++i) {
            [e1 setVertexBytes:&uG[i] length:sizeof(uG[i]) atIndex:1];
            [e1 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e1 endEncoding];

        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = rt; rp2.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso_cmp];
        [e2 setFragmentTexture:bgTex atIndex:0]; [e2 setFragmentTexture:accTex atIndex:1]; [e2 setFragmentTexture:revTex atIndex:2];
        [e2 setFragmentSamplerState:smp_lin atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_06_weighted_blended_oit", rt, W, H);
    }

    // ---- 07: 3D Deferred Projected Decal (Depth Reconstruction + World-Space Projection) ----
    {
        id<MTLRenderPipelineState> pso_dec = make_pso(dev, lib, @"vs_fullscreen", @"fs_w98_projected_decal", MTLPixelFormatRGBA8Unorm, nil, ^(MTLRenderPipelineDescriptor *d) {
            d.colorAttachments[0].blendingEnabled = YES;
            d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        });

        // Compute inverse of vp via Gauss-Jordan (4x4 column-major)
        float aug[4][8];
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) {
            aug[r][c] = vp.m[c * 4 + r];
            aug[r][c + 4] = (r == c) ? 1.0f : 0.0f;
        }
        for (int col = 0; col < 4; ++col) {
            int piv = col;
            for (int r = col + 1; r < 4; ++r) if (fabsf(aug[r][col]) > fabsf(aug[piv][col])) piv = r;
            if (piv != col) for (int j = 0; j < 8; ++j) { float tmp = aug[col][j]; aug[col][j] = aug[piv][j]; aug[piv][j] = tmp; }
            float inv = 1.0f / aug[col][col];
            for (int j = 0; j < 8; ++j) aug[col][j] *= inv;
            for (int r = 0; r < 4; ++r) if (r != col) {
                float f = aug[r][col];
                for (int j = 0; j < 8; ++j) aug[r][j] -= f * aug[col][j];
            }
        }
        struct { W96Mat4 inv_vp; float center_rad[4]; float col[4]; } du;
        for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) du.inv_vp.m[c * 4 + r] = aug[r][c + 4];
        du.center_rad[0] = 0.0f; du.center_rad[1] = -0.35f; du.center_rad[2] = 0.1f; du.center_rad[3] = 1.35f;
        du.col[0] = 0.95f; du.col[1] = 0.18f; du.col[2] = 0.25f; du.col[3] = 1.0f;

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = rt; rp0.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp0.colorAttachments[0].storeAction = MTLStoreActionStore; rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.13, 0.20, 1);
        rp0.depthAttachment.texture = dt; rp0.depthAttachment.loadAction = MTLLoadActionClear;
        rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_lit]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.75f, 0), w96_mat_scale(4.2f, 0.12f, 4.2f));
        W96Mat4 mBx = w96_mat_mul(w96_mat_trans(0.2f, -0.25f, 0.0f), w96_mat_scale(0.9f, 0.9f, 0.9f));
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.65f, 0.68f, 0.72f, 1);
        W96MVPHost uBx = w98_mk_mvp(vp, mBx, 0.35f, 0.62f, 0.85f, 1);
        [e0 setVertexBytes:&uFl length:sizeof(uFl) atIndex:1]; [e0 setFragmentBytes:&uFl length:sizeof(uFl) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uBx length:sizeof(uBx) atIndex:1]; [e0 setFragmentBytes:&uBx length:sizeof(uBx) atIndex:0];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_dec];
        [e1 setFragmentBytes:&du length:sizeof(du) atIndex:0];
        [e1 setFragmentTexture:dt atIndex:0]; [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_07_projected_3d_decal", rt, W, H);
    }

    // ---- 08: Parallax Occlusion Mapping (POM) + TBN Normal Mapping ----
    {
        MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        hd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> hnTex = [dev newTextureWithDescriptor:hd];
        uint8_t hn[32 * 32 * 4];
        float hfield[32][32];
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            int row = y / 8;
            int bx = (x + (row & 1) * 8) % 16;
            int by = y % 8;
            hfield[y][x] = (bx < 2 || by < 2) ? 0.15f : 0.88f;
        }
        for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
            float dx = hfield[y][(x + 1) & 31] - hfield[y][(x + 31) & 31];
            float dy = hfield[(y + 1) & 31][x] - hfield[(y + 31) & 31][x];
            float nx = -dx * 2.5f, ny = -dy * 2.5f, nz = 1.0f;
            float il = 1.0f / sqrtf(nx * nx + ny * ny + nz * nz);
            int i = (y * 32 + x) * 4;
            hn[i + 0] = (uint8_t)(fminf(fmaxf((nx * il * 0.5f + 0.5f) * 255.0f, 0), 255));
            hn[i + 1] = (uint8_t)(fminf(fmaxf((ny * il * 0.5f + 0.5f) * 255.0f, 0), 255));
            hn[i + 2] = (uint8_t)(fminf(fmaxf((nz * il * 0.5f + 0.5f) * 255.0f, 0), 255));
            hn[i + 3] = (uint8_t)(hfield[y][x] * 255.0f);
        }
        [hnTex replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:hn bytesPerRow:32 * 4];

        id<MTLRenderPipelineState> pso_pom = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w98_pom", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.14, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_pom]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mW = w96_mat_mul(w96_mat_roty(0.45f), w96_mat_scale(1.6f, 1.6f, 1.6f));
        W96MVPHost uW = w98_mk_mvp(vp, mW, 1, 1, 1, 1);
        float cam[4] = {2.8f, 2.3f, 3.6f, 0};
        [e setVertexBytes:&uW length:sizeof(uW) atIndex:1];
        [e setFragmentBytes:cam length:sizeof(cam) atIndex:0];
        [e setFragmentTexture:hnTex atIndex:0]; [e setFragmentSamplerState:smp_rep atIndex:0];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_08_parallax_occlusion_mapping", rt, W, H);
    }

    // ---- 09: 4x MSAA Per-Sample Shading ([[sample_id]] + [[sample_mask]]) ----
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msColor = [dev newTextureWithDescriptor:md];
        MTLTextureDescriptor *mdd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        mdd.textureType = MTLTextureType2DMultisample; mdd.sampleCount = 4;
        mdd.usage = MTLTextureUsageRenderTarget; mdd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msDepth = [dev newTextureWithDescriptor:mdd];

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_w98_msaa_sample_id"];
        pd.rasterSampleCount = 4;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso_ms = [dev newRenderPipelineStateWithDescriptor:pd error:nil];

        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = msColor; rp.colorAttachments[0].resolveTexture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.12, 0.18, 1);
        rp.depthAttachment.texture = msDepth; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_ms]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mC = w96_mat_mul(w96_mat_roty(0.55f), w96_mat_scale(1.5f, 1.5f, 1.5f));
        W96MVPHost uC = w98_mk_mvp(vp, mC, 0.85f, 0.85f, 0.90f, 1);
        [e setVertexBytes:&uC length:sizeof(uC) atIndex:1];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_09_msaa_per_sample_shading", rt, W, H);
    }

    // ---- 10: CubeMap & 3D Texture GPU generateMipmapsForTexture: ----
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:YES];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> envCube = [dev newTextureWithDescriptor:cd];
        uint8_t cpx[32 * 32 * 4];
        const uint8_t fc[6][3] = {{255,80,80},{80,255,80},{80,140,255},{255,220,60},{240,80,240},{60,235,235}};
        for (int f = 0; f < 6; ++f) {
            for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
                int chk = ((x / 4 + y / 4) & 1) ? 255 : 60;
                int i = (y * 32 + x) * 4;
                cpx[i + 0] = (uint8_t)((fc[f][0] * chk) / 255);
                cpx[i + 1] = (uint8_t)((fc[f][1] * chk) / 255);
                cpx[i + 2] = (uint8_t)((fc[f][2] * chk) / 255);
                cpx[i + 3] = 255;
            }
            [envCube replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 slice:(NSUInteger)f withBytes:cpx bytesPerRow:32 * 4 bytesPerImage:32 * 32 * 4];
        }

        MTLTextureDescriptor *vd = [MTLTextureDescriptor new];
        vd.textureType = MTLTextureType3D; vd.pixelFormat = MTLPixelFormatRGBA8Unorm;
        vd.width = 16; vd.height = 16; vd.depth = 16; vd.mipmapLevelCount = 5;
        vd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> volMip = [dev newTextureWithDescriptor:vd];
        uint8_t vpx[16 * 16 * 16 * 4];
        for (int z = 0; z < 16; ++z) for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
            int i = ((z * 16 + y) * 16 + x) * 4;
            int chk = ((x / 2 + y / 2 + z / 2) & 1);
            vpx[i + 0] = chk ? (uint8_t)(x * 16) : 30;
            vpx[i + 1] = chk ? (uint8_t)(y * 16) : 180;
            vpx[i + 2] = chk ? (uint8_t)(z * 16) : 240;
            vpx[i + 3] = 255;
        }
        [volMip replaceRegion:MTLRegionMake3D(0, 0, 0, 16, 16, 16) mipmapLevel:0 slice:0 withBytes:vpx bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];

        id<MTLRenderPipelineState> pso_mv = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w98_mip_view");
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl generateMipmapsForTexture:envCube];
        [bl generateMipmapsForTexture:volMip];
        [bl endEncoding];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_mv];
        [e setFragmentTexture:envCube atIndex:0]; [e setFragmentTexture:volMip atIndex:1];
        [e setFragmentSamplerState:smp_lin atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_10_cubemap_and_3d_gen_mipmaps", rt, W, H);
    }

    // ---- 11: Screen-Space Reflections (SSR) ----
    {
        id<MTLTexture> cTex = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> nTex = w96_make_tex(dev, MTLPixelFormatRGBA16Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dTex = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

        MTLRenderPipelineDescriptor *gd = [MTLRenderPipelineDescriptor new];
        gd.vertexFunction = [lib newFunctionWithName:@"vs_w96_mesh3d"];
        gd.fragmentFunction = [lib newFunctionWithName:@"fs_w98_ssr_gbuf"];
        gd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        gd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
        gd.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        id<MTLRenderPipelineState> pso_g = [dev newRenderPipelineStateWithDescriptor:gd error:nil];

        id<MTLRenderPipelineState> pso_ssr = w98_mk_pso(dev, lib, @"vs_fullscreen", @"fs_w98_ssr");
        id<MTLTexture> rt = w98_mk_rt(dev, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp0 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp0.colorAttachments[0].texture = cTex; rp0.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp0.colorAttachments[0].storeAction = MTLStoreActionStore; rp0.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1);
        rp0.colorAttachments[1].texture = nTex; rp0.colorAttachments[1].loadAction = MTLLoadActionClear;
        rp0.colorAttachments[1].storeAction = MTLStoreActionStore; rp0.colorAttachments[1].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp0.depthAttachment.texture = dTex; rp0.depthAttachment.loadAction = MTLLoadActionClear;
        rp0.depthAttachment.storeAction = MTLStoreActionStore; rp0.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e0 = [cb renderCommandEncoderWithDescriptor:rp0];
        [e0 setRenderPipelineState:pso_g]; [e0 setDepthStencilState:dss_less];
        [e0 setVertexBuffer:vbCube offset:0 atIndex:0];
        W96Mat4 mFl = w96_mat_mul(w96_mat_trans(0, -0.75f, 0), w96_mat_scale(4.5f, 0.12f, 4.5f));
        W96Mat4 mPl = w96_mat_mul(w96_mat_trans(0.0f, 0.35f, -0.35f), w96_mat_scale(0.85f, 1.45f, 0.85f));
        W96MVPHost uFl = w98_mk_mvp(vp, mFl, 0.22f, 0.25f, 0.32f, 1.0f);
        W96MVPHost uPl = w98_mk_mvp(vp, mPl, 0.98f, 0.42f, 0.22f, 0.0f);
        [e0 setVertexBytes:&uFl length:sizeof(uFl) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 setVertexBytes:&uPl length:sizeof(uPl) atIndex:1];
        [e0 drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [e0 endEncoding];

        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = rt; rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso_ssr];
        [e1 setFragmentTexture:cTex atIndex:0]; [e1 setFragmentTexture:nTex atIndex:1]; [e1 setFragmentTexture:dTex atIndex:2];
        [e1 setFragmentSamplerState:smp_lin atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_11_screen_space_reflections_ssr", rt, W, H);
    }

    // ---- 12: Dynamic Buffer Offsets + Exponential Height/Distance Fog ----
    {
        id<MTLBuffer> vRing = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> fRing = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        struct { float tint[4]; float cam[4]; float fog[4]; } mats[4] = {
            {{0.75f, 0.80f, 0.72f, 1}, {2.8f, 2.3f, 3.6f, 0}, {0.62f, 0.70f, 0.82f, 1}},
            {{0.95f, 0.35f, 0.25f, 1}, {2.8f, 2.3f, 3.6f, 0}, {0.62f, 0.70f, 0.82f, 1}},
            {{0.25f, 0.80f, 0.45f, 1}, {2.8f, 2.3f, 3.6f, 0}, {0.62f, 0.70f, 0.82f, 1}},
            {{0.30f, 0.50f, 0.95f, 1}, {2.8f, 2.3f, 3.6f, 0}, {0.62f, 0.70f, 0.82f, 1}},
        };
        W96Mat4 mods[4] = {
            w96_mat_mul(w96_mat_trans(0, -0.75f, -2.0f), w96_mat_scale(10.0f, 0.12f, 10.0f)),
            w96_mat_mul(w96_mat_trans(-1.0f, 0.0f, 0.8f), w96_mat_scale(0.65f, 0.95f, 0.65f)),
            w96_mat_mul(w96_mat_trans( 0.6f, 0.1f,-1.4f), w96_mat_scale(0.75f, 1.25f, 0.75f)),
            w96_mat_mul(w96_mat_trans(-0.5f, 0.2f,-4.2f), w96_mat_scale(1.10f, 1.75f, 1.10f)),
        };
        for (int i = 0; i < 4; ++i) {
            W96MVPHost du = w98_mk_mvp(vp, mods[i], 1, 1, 1, 1);
            memcpy((uint8_t *)vRing.contents + i * 256, &du, sizeof(du));
            memcpy((uint8_t *)fRing.contents + i * 256, &mats[i], sizeof(mats[i]));
        }
        id<MTLRenderPipelineState> pso_fog = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w98_fog_lit", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
        id<MTLTexture> rt = w98_mk_rt(dev, W, H), dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore; rp.colorAttachments[0].clearColor = MTLClearColorMake(0.62, 0.70, 0.82, 1);
        rp.depthAttachment.texture = dt; rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare; rp.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        [e setRenderPipelineState:pso_fog]; [e setDepthStencilState:dss_less];
        [e setVertexBuffer:vbCube offset:0 atIndex:0];
        [e setVertexBuffer:vRing offset:0 atIndex:1];
        [e setFragmentBuffer:fRing offset:0 atIndex:0];
        for (int i = 0; i < 4; ++i) {
            [e setVertexBufferOffset:(NSUInteger)(i * 256) atIndex:1];
            [e setFragmentBufferOffset:(NSUInteger)(i * 256) atIndex:0];
            [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        }
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex2d_rgba8(out_dir, "w98_12_dynamic_offsets_and_fog", rt, W, H);
    }

    } // @autoreleasepool
}
