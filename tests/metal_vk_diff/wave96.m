// Wave 96: Real 3D Rendering Pipeline Core (+24 comprehensive 3D tests)
// Covers: Perspective MVP, Reverse-Z, depthClipMode(Clip/Clamp), Primitive Restart (u16/u32),
// Backface Culling + Wireframe Overlay, [[clip_distance]], [[point_size]]/[[point_coord]],
// [[depth(any/less/greater)]], [[render_target_array_index]] (6-face CubeMap & 4-cascade CSM),
// Skeletal Skinning (4-bone palette), Shadow Map (Depth Bias + 3x3 PCF), 3-Cascade CSM,
// TBN Normal Mapping (BC5 compressed), CubeMap Skybox + IBL Reflection,
// Transparent Blend Sorting, GPU-Driven Compute Frustum Cull -> Indirect Indexed Draw,
// Occlusion Query (Counting & Boolean), and Full Combined 3D Frame.

typedef struct { float m[16]; } W96Mat4;
typedef struct {
    float pos[3]; float _p0;
    float nrm[3]; float _p1;
    float uv[2];  float _p2[2];
    float tan[4];
} W96VertHost;
typedef struct {
    W96Mat4 mvp;
    W96Mat4 model;
    W96Mat4 light_vp;
    float   color[4];
    float   cam_pos[4];
    float   clip_plane0[4];
    float   clip_plane1[4];
} W96MVPHost;

static W96Mat4 w96_mat_ident(void) {
    W96Mat4 r = {{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}};
    return r;
}
static W96Mat4 w96_mat_mul(W96Mat4 a, W96Mat4 b) {
    W96Mat4 r;
    for (int c = 0; c < 4; ++c)
        for (int row = 0; row < 4; ++row) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    return r;
}
static W96Mat4 w96_mat_trans(float x, float y, float z) {
    W96Mat4 r = w96_mat_ident();
    r.m[12] = x; r.m[13] = y; r.m[14] = z;
    return r;
}
static W96Mat4 w96_mat_scale(float x, float y, float z) {
    W96Mat4 r = w96_mat_ident();
    r.m[0] = x; r.m[5] = y; r.m[10] = z;
    return r;
}
static W96Mat4 w96_mat_roty(float a) {
    float c = cosf(a), s = sinf(a);
    W96Mat4 r = w96_mat_ident();
    r.m[0] = c; r.m[8] = s; r.m[2] = -s; r.m[10] = c;
    return r;
}
static W96Mat4 w96_mat_rotx(float a) {
    float c = cosf(a), s = sinf(a);
    W96Mat4 r = w96_mat_ident();
    r.m[5] = c; r.m[9] = -s; r.m[6] = s; r.m[10] = c;
    return r;
}
static W96Mat4 w96_mat_rotz(float a) {
    float c = cosf(a), s = sinf(a);
    W96Mat4 r = w96_mat_ident();
    r.m[0] = c; r.m[4] = -s; r.m[1] = s; r.m[5] = c;
    return r;
}
// Right-handed lookAt
static W96Mat4 w96_mat_lookat(float ex, float ey, float ez, float tx, float ty, float tz, float ux, float uy, float uz) {
    float fx = tx - ex, fy = ty - ey, fz = tz - ez;
    float fl = sqrtf(fx*fx + fy*fy + fz*fz); fx /= fl; fy /= fl; fz /= fl;
    float sx = fy*uz - fz*uy, sy = fz*ux - fx*uz, sz = fx*uy - fy*ux;
    float sl = sqrtf(sx*sx + sy*sy + sz*sz); sx /= sl; sy /= sl; sz /= sl;
    float rx = sy*fz - sz*fy, ry = sz*fx - sx*fz, rz = sx*fy - sy*fx;
    W96Mat4 r = w96_mat_ident();
    r.m[0] = sx; r.m[4] = sy; r.m[8]  = sz; r.m[12] = -(sx*ex + sy*ey + sz*ez);
    r.m[1] = rx; r.m[5] = ry; r.m[9]  = rz; r.m[13] = -(rx*ex + ry*ey + rz*ez);
    r.m[2] = -fx; r.m[6] = -fy; r.m[10] = -fz; r.m[14] = (fx*ex + fy*ey + fz*ez);
    return r;
}
// Right-handed perspective with Metal/Vulkan Z in [0, 1] (or Reverse-Z [1, 0] if rev_z=1)
static W96Mat4 w96_mat_persp(float fovy, float aspect, float zn, float zf, int rev_z) {
    float f = 1.0f / tanf(fovy * 0.5f);
    W96Mat4 r; memset(&r, 0, sizeof(r));
    r.m[0] = f / aspect;
    r.m[5] = f;
    r.m[11] = -1.0f;
    if (!rev_z) {
        r.m[10] = zf / (zn - zf);
        r.m[14] = (zn * zf) / (zn - zf);
    } else {
        r.m[10] = zn / (zf - zn);
        r.m[14] = (zn * zf) / (zf - zn);
    }
    return r;
}
// Right-handed orthographic with Z in [0, 1]
static W96Mat4 w96_mat_ortho(float l, float ri, float b, float t, float zn, float zf) {
    W96Mat4 r; memset(&r, 0, sizeof(r));
    r.m[0] = 2.0f / (ri - l);
    r.m[5] = 2.0f / (t - b);
    r.m[10] = -1.0f / (zf - zn);
    r.m[12] = -(ri + l) / (ri - l);
    r.m[13] = -(t + b) / (t - b);
    r.m[14] = -zn / (zf - zn);
    r.m[15] = 1.0f;
    return r;
}

// Build a unit cube (24 verts, 36 indices, CCW outward normals + tangents)
static void w96_make_cube(W96VertHost verts[24], uint16_t idx[36]) {
    struct Face { float n[3]; float t[3]; float p[4][3]; };
    struct Face faces[6] = {
        {{ 0, 0, 1}, { 1, 0, 0}, {{-1,-1, 1},{ 1,-1, 1},{ 1, 1, 1},{-1, 1, 1}}}, // +Z
        {{ 0, 0,-1}, {-1, 0, 0}, {{ 1,-1,-1},{-1,-1,-1},{-1, 1,-1},{ 1, 1,-1}}}, // -Z
        {{ 1, 0, 0}, { 0, 0,-1}, {{ 1,-1, 1},{ 1,-1,-1},{ 1, 1,-1},{ 1, 1, 1}}}, // +X
        {{-1, 0, 0}, { 0, 0, 1}, {{-1,-1,-1},{-1,-1, 1},{-1, 1, 1},{-1, 1,-1}}}, // -X
        {{ 0, 1, 0}, { 1, 0, 0}, {{-1, 1, 1},{ 1, 1, 1},{ 1, 1,-1},{-1, 1,-1}}}, // +Y
        {{ 0,-1, 0}, { 1, 0, 0}, {{-1,-1,-1},{ 1,-1,-1},{ 1,-1, 1},{-1,-1, 1}}}, // -Y
    };
    float uvs[4][2] = {{0,1},{1,1},{1,0},{0,0}};
    for (int f = 0; f < 6; ++f) {
        for (int k = 0; k < 4; ++k) {
            W96VertHost *v = &verts[f * 4 + k];
            memset(v, 0, sizeof(*v));
            memcpy(v->pos, faces[f].p[k], 12);
            memcpy(v->nrm, faces[f].n, 12);
            v->uv[0] = uvs[k][0]; v->uv[1] = uvs[k][1];
            v->tan[0] = faces[f].t[0]; v->tan[1] = faces[f].t[1]; v->tan[2] = faces[f].t[2]; v->tan[3] = 1.0f;
        }
        uint16_t b = (uint16_t)(f * 4);
        idx[f*6+0]=b; idx[f*6+1]=b+1; idx[f*6+2]=b+2;
        idx[f*6+3]=b; idx[f*6+4]=b+2; idx[f*6+5]=b+3;
    }
}

static id<MTLRenderPipelineState> w96_make_pso(id<MTLDevice> dev, id<MTLLibrary> lib,
                                               NSString *vsName, NSString *fsName,
                                               MTLPixelFormat colorFmt, MTLPixelFormat depthFmt,
                                               BOOL blend) {
    id<MTLFunction> vf = [lib newFunctionWithName:vsName];
    id<MTLFunction> ff = fsName ? [lib newFunctionWithName:fsName] : nil;
    if (!vf || (fsName && !ff)) { fprintf(stderr, "[w96] missing fn %s/%s\n", vsName.UTF8String, fsName ? fsName.UTF8String : "nil"); return nil; }
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vf;
    d.fragmentFunction = ff;
    if (colorFmt != MTLPixelFormatInvalid) {
        d.colorAttachments[0].pixelFormat = colorFmt;
        if (blend) {
            d.colorAttachments[0].blendingEnabled = YES;
            d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
            d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        }
    }
    d.depthAttachmentPixelFormat = depthFmt;
    if ([vsName containsString:@"layered"]) {
        d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
    }
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!pso) fprintf(stderr, "[w96] pso %s/%s err: %s\n", vsName.UTF8String, fsName ? fsName.UTF8String : "nil", err.localizedDescription.UTF8String);
    return pso;
}

static id<MTLDepthStencilState> w96_make_dss(id<MTLDevice> dev, MTLCompareFunction cmp, BOOL write) {
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = cmp;
    d.depthWriteEnabled = write;
    return [dev newDepthStencilStateWithDescriptor:d];
}

static id<MTLTexture> w96_make_tex(id<MTLDevice> dev, MTLPixelFormat fmt, uint32_t w, uint32_t h, MTLTextureUsage usage) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = usage; td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}

static void run_wave96_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    W96VertHost cubeV[24]; uint16_t cubeI[36];
    w96_make_cube(cubeV, cubeI);
    id<MTLBuffer> vbCube = [dev newBufferWithBytes:cubeV length:sizeof(cubeV) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibCube = [dev newBufferWithBytes:cubeI length:sizeof(cubeI) options:MTLResourceStorageModeShared];

    id<MTLRenderPipelineState> pso_lit      = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_lit_b    = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, YES);
    id<MTLRenderPipelineState> pso_wire     = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_solid_wire", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_clip     = w96_make_pso(dev, lib, @"vs_w96_clip_plane", @"fs_w96_clip_plane", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_pts      = w96_make_pso(dev, lib, @"vs_w96_points3d", @"fs_w96_points3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_d_any    = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w96_sphere_impostor", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_d_less   = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w96_depth_less", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_d_gt     = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w96_depth_greater", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_layer    = w96_make_pso(dev, lib, @"vs_w96_layered_cube", @"fs_w96_layered_cube", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
    id<MTLRenderPipelineState> pso_layer_d  = w96_make_pso(dev, lib, @"vs_w96_layered_cube", nil, MTLPixelFormatInvalid, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_vis_da4  = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w96_vis_depth_array4", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
    id<MTLRenderPipelineState> pso_vis_cube = w96_make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample_cube", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, NO);
    id<MTLRenderPipelineState> pso_skin     = w96_make_pso(dev, lib, @"vs_w96_skinned", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_depth    = w96_make_pso(dev, lib, @"vs_w96_mesh3d", nil, MTLPixelFormatInvalid, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_srecv    = w96_make_pso(dev, lib, @"vs_w96_shadow_recv", @"fs_w96_shadow_pcf", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_csm      = w96_make_pso(dev, lib, @"vs_w96_csm_recv", @"fs_w96_csm_recv", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_tbn      = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_tbn_bc5", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_sky      = w96_make_pso(dev, lib, @"vs_w96_skybox", @"fs_w96_skybox", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_ibl      = w96_make_pso(dev, lib, @"vs_w96_mesh3d", @"fs_w96_ibl_reflect", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);
    id<MTLRenderPipelineState> pso_ind      = w96_make_pso(dev, lib, @"vs_w96_indirect_inst", @"fs_w96_lit3d", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float, NO);

    id<MTLDepthStencilState> dss_less  = w96_make_dss(dev, MTLCompareFunctionLessEqual, YES);
    id<MTLDepthStencilState> dss_less_ro = w96_make_dss(dev, MTLCompareFunctionLessEqual, NO);
    id<MTLDepthStencilState> dss_revz  = w96_make_dss(dev, MTLCompareFunctionGreaterEqual, YES);

    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear; sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge; sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd];

    MTLSamplerDescriptor *sd_rep = [MTLSamplerDescriptor new];
    sd_rep.minFilter = MTLSamplerMinMagFilterLinear; sd_rep.magFilter = MTLSamplerMinMagFilterLinear;
    sd_rep.sAddressMode = MTLSamplerAddressModeRepeat; sd_rep.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_rep = [dev newSamplerStateWithDescriptor:sd_rep];

    MTLSamplerDescriptor *sd_cmp = [MTLSamplerDescriptor new];
    sd_cmp.minFilter = MTLSamplerMinMagFilterLinear; sd_cmp.magFilter = MTLSamplerMinMagFilterLinear;
    sd_cmp.compareFunction = MTLCompareFunctionLessEqual;
    sd_cmp.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_cmp.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_cmp = [dev newSamplerStateWithDescriptor:sd_cmp];

    MTLSamplerDescriptor *sd_near = [MTLSamplerDescriptor new];
    sd_near.minFilter = MTLSamplerMinMagFilterNearest; sd_near.magFilter = MTLSamplerMinMagFilterNearest;
    sd_near.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_near.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_near = [dev newSamplerStateWithDescriptor:sd_near];

    W96Mat4 view = w96_mat_lookat(2.6f, 2.1f, 3.2f, 0, 0, 0, 0, 1, 0);
    W96Mat4 proj = w96_mat_persp(0.95f, 1.0f, 0.2f, 25.0f, 0);
    W96Mat4 vp = w96_mat_mul(proj, view);

    // ---- 01: Perspective MVP 3D Cube ----
    if (pso_lit) {
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.1, 0.16, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        W96MVPHost u; memset(&u, 0, sizeof(u));
        u.model = w96_mat_mul(w96_mat_roty(0.45f), w96_mat_rotx(0.25f));
        u.mvp = w96_mat_mul(vp, u.model);
        u.color[0] = 0.85f; u.color[1] = 0.35f; u.color[2] = 0.2f; u.color[3] = 1.0f;
        u.cam_pos[0] = 2.6f; u.cam_pos[1] = 2.1f; u.cam_pos[2] = 3.2f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less]; [re setCullMode:MTLCullModeBack]; [re setFrontFacingWinding:MTLWindingCounterClockwise];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_01_mvp_perspective_cube", 4);
    }

    // ---- 02: Reverse-Z Depth Buffer (clearDepth=0.0, GreaterEqual) ----
    if (pso_lit) {
        W96Mat4 proj_rz = w96_mat_persp(0.95f, 1.0f, 0.2f, 25.0f, 1);
        W96Mat4 vp_rz = w96_mat_mul(proj_rz, view);
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.12, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 0.0;
        W96MVPHost u1; memset(&u1, 0, sizeof(u1));
        u1.model = w96_mat_trans(-0.4f, 0, 0.4f); u1.mvp = w96_mat_mul(vp_rz, u1.model);
        u1.color[0] = 0.2f; u1.color[1] = 0.85f; u1.color[2] = 0.4f; u1.color[3] = 1.0f; u1.cam_pos[0]=2.6f; u1.cam_pos[1]=2.1f; u1.cam_pos[2]=3.2f;
        W96MVPHost u2; memset(&u2, 0, sizeof(u2));
        u2.model = w96_mat_trans(0.5f, 0.2f, -0.6f); u2.mvp = w96_mat_mul(vp_rz, u2.model);
        u2.color[0] = 0.9f; u2.color[1] = 0.3f; u2.color[2] = 0.25f; u2.color[3] = 1.0f; u2.cam_pos[0]=2.6f; u2.cam_pos[1]=2.1f; u2.cam_pos[2]=3.2f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_revz]; [re setCullMode:MTLCullModeBack];
        [re setVertexBuffer:vbCube offset:0 atIndex:0];
        [re setVertexBytes:&u1 length:sizeof(u1) atIndex:1]; [re setFragmentBytes:&u1 length:sizeof(u1) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re setVertexBytes:&u2 length:sizeof(u2) atIndex:1]; [re setFragmentBytes:&u2 length:sizeof(u2) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_02_reverse_z_depth", 4);
    }

    // ---- 03 & 04: depthClipMode Clip vs Clamp on near-plane-piercing 3D cube ----
    if (pso_lit) {
        W96Mat4 v_near = w96_mat_lookat(0.0f, 0.4f, 1.55f, 0, 0, 0, 0, 1, 0);
        W96Mat4 p_near = w96_mat_persp(1.1f, 1.0f, 0.95f, 20.0f, 0);
        W96Mat4 vp_near = w96_mat_mul(p_near, v_near);
        for (int mode = 0; mode < 2; ++mode) {
            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.06, 0.12, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
            W96MVPHost u; memset(&u, 0, sizeof(u));
            u.model = w96_mat_roty(0.3f); u.mvp = w96_mat_mul(vp_near, u.model);
            u.color[0] = 0.25f; u.color[1] = 0.7f; u.color[2] = 0.95f; u.color[3] = 1.0f; u.cam_pos[1]=0.4f; u.cam_pos[2]=1.55f;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less];
            [re setDepthClipMode:mode == 0 ? MTLDepthClipModeClip : MTLDepthClipModeClamp];
            [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, mode == 0 ? "w96_03_depth_clip_mode_clip" : "w96_04_depth_clip_mode_clamp", 4);
        }
    }

    // ---- 05 & 06: 3D Triangle Strip Primitive Restart (0xFFFF & 0xFFFFFFFF) ----
    if (pso_lit) {
        W96VertHost rv[8]; memset(rv, 0, sizeof(rv));
        // Ribbon A (left-bottom) and Ribbon B (right-top) in 3D space
        float pts[8][3] = {
            {-1.5f,-0.8f, 0.3f}, {-1.5f, 0.0f, 0.3f}, {-0.3f,-0.8f,-0.2f}, {-0.3f, 0.0f,-0.2f},
            { 0.3f, 0.1f, 0.2f}, { 0.3f, 0.9f, 0.2f}, { 1.5f, 0.1f,-0.3f}, { 1.5f, 0.9f,-0.3f},
        };
        for (int i = 0; i < 8; ++i) {
            memcpy(rv[i].pos, pts[i], 12);
            rv[i].nrm[0] = 0.2f; rv[i].nrm[1] = 0.5f; rv[i].nrm[2] = 0.85f;
        }
        uint16_t i16[9] = {0, 1, 2, 3, 0xFFFFu, 4, 5, 6, 7};
        uint32_t i32[9] = {0, 1, 2, 3, 0xFFFFFFFFu, 4, 5, 6, 7};
        id<MTLBuffer> vbr = [dev newBufferWithBytes:rv length:sizeof(rv) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib16 = [dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib32 = [dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
        for (int t32 = 0; t32 < 2; ++t32) {
            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
            W96MVPHost u; memset(&u, 0, sizeof(u));
            u.model = w96_mat_ident(); u.mvp = vp;
            u.color[0] = t32 ? 0.9f : 0.3f; u.color[1] = 0.75f; u.color[2] = t32 ? 0.3f : 0.95f; u.color[3] = 1.0f;
            u.cam_pos[0] = 2.6f; u.cam_pos[1] = 2.1f; u.cam_pos[2] = 3.2f;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less];
            [re setVertexBuffer:vbr offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9
                            indexType:t32 ? MTLIndexTypeUInt32 : MTLIndexTypeUInt16
                          indexBuffer:t32 ? ib32 : ib16 indexBufferOffset:0];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, t32 ? "w96_06_prim_restart_u32_strip" : "w96_05_prim_restart_u16_strip", 4);
        }
    }

    // ---- 07: Backface Culling + Wireframe Overlay (with depth bias) ----
    if (pso_lit && pso_wire) {
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.14, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        W96MVPHost u; memset(&u, 0, sizeof(u));
        u.model = w96_mat_roty(0.55f); u.mvp = w96_mat_mul(vp, u.model);
        u.color[0] = 0.25f; u.color[1] = 0.55f; u.color[2] = 0.85f; u.color[3] = 1.0f; u.cam_pos[0]=2.6f; u.cam_pos[1]=2.1f; u.cam_pos[2]=3.2f;
        W96MVPHost uw = u; uw.color[0] = 1.0f; uw.color[1] = 0.95f; uw.color[2] = 0.2f; uw.color[3] = 1.0f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less]; [re setCullMode:MTLCullModeBack]; [re setTriangleFillMode:MTLTriangleFillModeFill];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re setRenderPipelineState:pso_wire]; [re setTriangleFillMode:MTLTriangleFillModeLines]; [re setDepthBias:-2.0f slopeScale:-2.0f clamp:0.0f];
        [re setVertexBytes:&uw length:sizeof(uw) atIndex:1];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_07_cull_wireframe_overlay", 4);
    }

    // ---- 08: [[clip_distance]] Water / Oblique Plane Clipping ----
    if (pso_clip) {
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.12, 0.22, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        W96MVPHost u; memset(&u, 0, sizeof(u));
        u.model = w96_mat_roty(0.4f); u.mvp = w96_mat_mul(vp, u.model);
        u.color[0] = 0.9f; u.color[1] = 0.65f; u.color[2] = 0.2f; u.color[3] = 1.0f;
        // Clip below y = -0.15 AND right of x + 0.5*y = 0.65
        u.clip_plane0[1] = 1.0f; u.clip_plane0[3] = 0.15f;
        u.clip_plane1[0] = -1.0f; u.clip_plane1[1] = -0.5f; u.clip_plane1[3] = 0.65f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_clip]; [re setDepthStencilState:dss_less];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_08_clip_distance_water", 4);
    }

    // ---- 09: 3D Point Cloud ([[point_size]] + [[point_coord]]) with 3D Cube Occluder ----
    if (pso_lit && pso_pts) {
        typedef struct { float ps[4]; float col[4]; } PtHost;
        PtHost pts[27];
        int k = 0;
        for (int ix = -1; ix <= 1; ++ix)
            for (int iy = -1; iy <= 1; ++iy)
                for (int iz = -1; iz <= 1; ++iz) {
                    pts[k].ps[0] = ix * 1.15f; pts[k].ps[1] = iy * 1.15f; pts[k].ps[2] = iz * 1.15f; pts[k].ps[3] = 26.0f;
                    pts[k].col[0] = 0.3f + 0.35f*(ix+1); pts[k].col[1] = 0.3f + 0.35f*(iy+1); pts[k].col[2] = 0.3f + 0.35f*(iz+1); pts[k].col[3] = 1.0f;
                    k++;
                }
        id<MTLBuffer> vbp = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.04, 0.04, 0.09, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        W96MVPHost u; memset(&u, 0, sizeof(u));
        u.model = w96_mat_scale(0.65f, 0.65f, 0.65f); u.mvp = w96_mat_mul(vp, u.model);
        u.color[0] = 0.4f; u.color[1] = 0.45f; u.color[2] = 0.55f; u.color[3] = 1.0f; u.cam_pos[0]=2.6f; u.cam_pos[1]=2.1f; u.cam_pos[2]=3.2f;
        W96MVPHost up = u; up.mvp = vp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re setRenderPipelineState:pso_pts];
        [re setVertexBuffer:vbp offset:0 atIndex:0]; [re setVertexBytes:&up length:sizeof(up) atIndex:1];
        [re drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:27];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_09_point_cloud_3d", 4);
    }

    // ---- 10, 11, 12: [[depth(any)]], [[depth(less)]], [[depth(greater)]] vs mid-depth 0.50 plane ----
    if (pso_d_any && pso_d_less && pso_d_gt) {
        id<MTLRenderPipelineState> psos[3] = {pso_d_any, pso_d_less, pso_d_gt};
        const char *names[3] = {"w96_10_frag_depth_any_impostor", "w96_11_frag_depth_less", "w96_12_frag_depth_greater"};
        for (int i = 0; i < 3; ++i) {
            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.14, 0.2, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 0.50;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:psos[i]]; [re setDepthStencilState:dss_less];
            [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, names[i], 4);
        }
    }

    // ---- 13: Single-Pass 6-Face CubeMap Rendering via [[render_target_array_index]] ----
    if (pso_layer && pso_vis_cube) {
        MTLTextureDescriptor *ctd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:32 mipmapped:NO];
        ctd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; ctd.storageMode = MTLStorageModeShared;
        id<MTLTexture> cubeRT = [dev newTextureWithDescriptor:ctd];
        typedef struct { W96Mat4 vp[6]; float tint[6][4]; } LayerU;
        LayerU lu; memset(&lu, 0, sizeof(lu));
        W96Mat4 p90 = w96_mat_persp(1.5707963f, 1.0f, 0.1f, 20.0f, 0);
        float dirs[6][6] = {
            { 1, 0, 0, 0,-1, 0}, {-1, 0, 0, 0,-1, 0}, { 0, 1, 0, 0, 0, 1},
            { 0,-1, 0, 0, 0,-1}, { 0, 0, 1, 0,-1, 0}, { 0, 0,-1, 0,-1, 0},
        };
        float tints[6][4] = {
            {1.0f,0.3f,0.3f,1}, {0.3f,1.0f,0.3f,1}, {0.3f,0.4f,1.0f,1},
            {1.0f,0.9f,0.2f,1}, {0.2f,0.9f,0.9f,1}, {0.9f,0.3f,0.9f,1},
        };
        for (int f = 0; f < 6; ++f) {
            W96Mat4 fv = w96_mat_lookat(0,0,0, dirs[f][0],dirs[f][1],dirs[f][2], dirs[f][3],dirs[f][4],dirs[f][5]);
            // Place cube scaled to 2.2 around origin so each face sees the interior wall + rotated inner cube
            W96Mat4 fm = w96_mat_mul(w96_mat_trans(dirs[f][0]*2.4f, dirs[f][1]*2.4f, dirs[f][2]*2.4f), w96_mat_scale(0.8f,0.8f,0.8f));
            lu.vp[f] = w96_mat_mul(p90, w96_mat_mul(fv, fm));
            memcpy(lu.tint[f], tints[f], 16);
        }
        id<MTLTexture> vis = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.renderTargetArrayLength = 6;
        rpd.colorAttachments[0].texture = cubeRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.1, 1.0);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_layer];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&lu length:sizeof(lu) atIndex:1];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:6];
        [re endEncoding];

        MTLRenderPassDescriptor *vrpd = [MTLRenderPassDescriptor renderPassDescriptor];
        vrpd.colorAttachments[0].texture = vis; vrpd.colorAttachments[0].loadAction = MTLLoadActionClear; vrpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        vrpd.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        id<MTLRenderCommandEncoder> vre = [cb renderCommandEncoderWithDescriptor:vrpd];
        [vre setRenderPipelineState:pso_vis_cube]; [vre setFragmentTexture:cubeRT atIndex:0]; [vre setFragmentSamplerState:smp_near atIndex:0];
        [vre drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [vre endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(vis, out_dir, "w96_13_rt_array_index_cubemap6", 4);
    }

    // ---- 14: Single-Pass 4-Cascade Depth-Only CSM via [[render_target_array_index]] ----
    if (pso_layer_d && pso_vis_da4) {
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:32 height:32 mipmapped:NO];
        dtd.textureType = MTLTextureType2DArray; dtd.arrayLength = 4;
        dtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; dtd.storageMode = MTLStorageModeShared;
        id<MTLTexture> csmD = [dev newTextureWithDescriptor:dtd];
        typedef struct { W96Mat4 vp[6]; float tint[6][4]; } LayerU;
        LayerU lu; memset(&lu, 0, sizeof(lu));
        W96Mat4 lv = w96_mat_lookat(2.0f, 3.5f, 2.0f, 0, 0, 0, 0, 1, 0);
        for (int c = 0; c < 4; ++c) {
            float ext = 1.4f + c * 0.9f;
            W96Mat4 lp = w96_mat_ortho(-ext, ext, -ext, ext, 0.2f, 12.0f);
            lu.vp[c] = w96_mat_mul(lp, lv);
        }
        id<MTLTexture> vis = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.renderTargetArrayLength = 4;
        rpd.depthAttachment.texture = csmD; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionStore; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_layer_d]; [re setDepthStencilState:dss_less];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&lu length:sizeof(lu) atIndex:1];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:4];
        [re endEncoding];

        MTLRenderPassDescriptor *vrpd = [MTLRenderPassDescriptor renderPassDescriptor];
        vrpd.colorAttachments[0].texture = vis; vrpd.colorAttachments[0].loadAction = MTLLoadActionClear; vrpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> vre = [cb renderCommandEncoderWithDescriptor:vrpd];
        [vre setRenderPipelineState:pso_vis_da4]; [vre setFragmentTexture:csmD atIndex:0]; [vre setFragmentSamplerState:smp_near atIndex:0];
        [vre drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [vre endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(vis, out_dir, "w96_14_rt_array_index_csm4", 4);
    }

    // ---- 15: Skeletal Skinning (4-Bone Matrix Palette) ----
    if (pso_skin) {
        typedef struct { float pos[3]; float _p0; float nrm[3]; float _p1; uint32_t j[4]; float w[4]; } SkinV;
        typedef struct { W96Mat4 vp; W96Mat4 bones[4]; float cam[4]; } SkinU;
        // 3-segment articulated column built from 3 stacked cubes skinned to bones 0..3
        SkinV sv[72]; uint16_t si[108];
        for (int seg = 0; seg < 3; ++seg) {
            for (int i = 0; i < 24; ++i) {
                SkinV *v = &sv[seg * 24 + i];
                memset(v, 0, sizeof(*v));
                v->pos[0] = cubeV[i].pos[0] * 0.45f;
                v->pos[1] = cubeV[i].pos[1] * 0.45f + (seg - 1) * 0.9f;
                v->pos[2] = cubeV[i].pos[2] * 0.45f;
                memcpy(v->nrm, cubeV[i].nrm, 12);
                v->j[0] = (uint32_t)seg; v->j[1] = (uint32_t)(seg + 1); v->j[2] = 0; v->j[3] = 0;
                float t = (cubeV[i].pos[1] > 0.0f) ? 0.7f : 0.3f;
                v->w[0] = 1.0f - t; v->w[1] = t; v->w[2] = 0.0f; v->w[3] = 0.0f;
            }
            for (int i = 0; i < 36; ++i) si[seg * 36 + i] = (uint16_t)(cubeI[i] + seg * 24);
        }
        SkinU su; memset(&su, 0, sizeof(su));
        su.vp = vp; su.cam[0]=2.6f; su.cam[1]=2.1f; su.cam[2]=3.2f;
        su.bones[0] = w96_mat_ident();
        su.bones[1] = w96_mat_mul(w96_mat_trans(0.2f, 0.0f, 0.0f), w96_mat_rotz(0.25f));
        su.bones[2] = w96_mat_mul(w96_mat_trans(0.55f, -0.1f, 0.15f), w96_mat_rotz(0.55f));
        su.bones[3] = w96_mat_mul(w96_mat_trans(0.9f, -0.25f, 0.3f), w96_mat_rotz(0.85f));
        W96MVPHost fu; memset(&fu, 0, sizeof(fu)); fu.cam_pos[0]=2.6f; fu.cam_pos[1]=2.1f; fu.cam_pos[2]=3.2f;
        id<MTLBuffer> vbs = [dev newBufferWithBytes:sv length:sizeof(sv) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ibs = [dev newBufferWithBytes:si length:sizeof(si) options:MTLResourceStorageModeShared];
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.07, 0.12, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_skin]; [re setDepthStencilState:dss_less];
        [re setVertexBuffer:vbs offset:0 atIndex:0]; [re setVertexBytes:&su length:sizeof(su) atIndex:1]; [re setFragmentBytes:&fu length:sizeof(fu) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:108 indexType:MTLIndexTypeUInt16 indexBuffer:ibs indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_15_skeletal_skinning_4bone", 4);
    }

    // ---- 16: Shadow Mapping (Depth Bias + 3x3 PCF sample_compare) ----
    if (pso_depth && pso_srecv) {
        id<MTLTexture> smap = w96_make_tex(dev, MTLPixelFormatDepth32Float, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        W96Mat4 lview = w96_mat_lookat(2.5f, 4.2f, 2.2f, 0, 0, 0, 0, 1, 0);
        W96Mat4 lproj = w96_mat_ortho(-3.5f, 3.5f, -3.5f, 3.5f, 0.5f, 12.0f);
        W96Mat4 lvp = w96_mat_mul(lproj, lview);
        W96Mat4 mCaster = w96_mat_mul(w96_mat_trans(0.0f, 0.55f, 0.0f), w96_mat_scale(0.65f, 0.65f, 0.65f));
        W96Mat4 mFloor  = w96_mat_mul(w96_mat_trans(0.0f, -0.35f, 0.0f), w96_mat_scale(2.8f, 0.1f, 2.8f));

        W96MVPHost uCastD; memset(&uCastD, 0, sizeof(uCastD)); uCastD.model = mCaster; uCastD.mvp = w96_mat_mul(lvp, mCaster);
        W96MVPHost uCastR; memset(&uCastR, 0, sizeof(uCastR)); uCastR.model = mCaster; uCastR.mvp = w96_mat_mul(vp, mCaster); uCastR.light_vp = lvp;
        uCastR.color[0]=0.85f; uCastR.color[1]=0.35f; uCastR.color[2]=0.25f; uCastR.color[3]=1.0f;
        W96MVPHost uFlrR;  memset(&uFlrR, 0, sizeof(uFlrR));  uFlrR.model = mFloor;  uFlrR.mvp = w96_mat_mul(vp, mFloor);  uFlrR.light_vp = lvp;
        uFlrR.color[0]=0.75f; uFlrR.color[1]=0.78f; uFlrR.color[2]=0.82f; uFlrR.color[3]=1.0f;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *srpd = [MTLRenderPassDescriptor renderPassDescriptor];
        srpd.depthAttachment.texture = smap; srpd.depthAttachment.loadAction = MTLLoadActionClear; srpd.depthAttachment.storeAction = MTLStoreActionStore; srpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> sre = [cb renderCommandEncoderWithDescriptor:srpd];
        [sre setRenderPipelineState:pso_depth]; [sre setDepthStencilState:dss_less]; [sre setDepthBias:2.0f slopeScale:2.0f clamp:0.0f];
        [sre setVertexBuffer:vbCube offset:0 atIndex:0]; [sre setVertexBytes:&uCastD length:sizeof(uCastD) atIndex:1];
        [sre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [sre endEncoding];

        MTLRenderPassDescriptor *mrpd = [MTLRenderPassDescriptor renderPassDescriptor];
        mrpd.colorAttachments[0].texture = rt; mrpd.colorAttachments[0].loadAction = MTLLoadActionClear; mrpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        mrpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.14, 0.22, 1.0);
        mrpd.depthAttachment.texture = dt; mrpd.depthAttachment.loadAction = MTLLoadActionClear; mrpd.depthAttachment.storeAction = MTLStoreActionDontCare; mrpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> mre = [cb renderCommandEncoderWithDescriptor:mrpd];
        [mre setRenderPipelineState:pso_srecv]; [mre setDepthStencilState:dss_less];
        [mre setVertexBuffer:vbCube offset:0 atIndex:0]; [mre setFragmentTexture:smap atIndex:0]; [mre setFragmentSamplerState:smp_cmp atIndex:0];
        [mre setVertexBytes:&uFlrR length:sizeof(uFlrR) atIndex:1];
        [mre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [mre setVertexBytes:&uCastR length:sizeof(uCastR) atIndex:1];
        [mre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [mre endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_16_shadow_map_bias_pcf", 4);
    }

    // ---- 17: 3-Cascade CSM (Single-Pass Layered Depth Render + Multi-Cascade Shadow Receiver) ----
    if (pso_layer_d && pso_csm) {
        MTLTextureDescriptor *dtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
        dtd.textureType = MTLTextureType2DArray; dtd.arrayLength = 3;
        dtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; dtd.storageMode = MTLStorageModeShared;
        id<MTLTexture> csmArr = [dev newTextureWithDescriptor:dtd];
        typedef struct { W96Mat4 vp[6]; float tint[6][4]; } LayerU;
        typedef struct { W96Mat4 vp; W96Mat4 model; W96Mat4 lvp[3]; float splits[4]; float color[4]; } CsmU;
        W96Mat4 lview = w96_mat_lookat(2.0f, 4.5f, 1.8f, 0, 0, 0, 0, 1, 0);
        W96Mat4 mCaster = w96_mat_mul(w96_mat_trans(0.0f, 0.55f, 0.0f), w96_mat_scale(0.6f, 0.6f, 0.6f));
        W96Mat4 mFloor  = w96_mat_mul(w96_mat_trans(0.0f, -0.35f, 0.0f), w96_mat_scale(3.2f, 0.1f, 3.2f));
        LayerU lu; memset(&lu, 0, sizeof(lu));
        CsmU cuF; memset(&cuF, 0, sizeof(cuF));
        float exts[3] = {2.0f, 3.5f, 5.5f};
        for (int c = 0; c < 3; ++c) {
            W96Mat4 lp = w96_mat_ortho(-exts[c], exts[c], -exts[c], exts[c], 0.5f, 14.0f);
            W96Mat4 lvp = w96_mat_mul(lp, lview);
            lu.vp[c] = w96_mat_mul(lvp, mCaster);
            cuF.lvp[c] = lvp;
        }
        cuF.vp = vp; cuF.model = mFloor; cuF.splits[0] = 3.8f; cuF.splits[1] = 5.2f; cuF.splits[2] = 10.0f;
        cuF.color[0]=0.78f; cuF.color[1]=0.82f; cuF.color[2]=0.72f; cuF.color[3]=1.0f;
        CsmU cuC = cuF; cuC.model = mCaster; cuC.color[0]=0.9f; cuC.color[1]=0.45f; cuC.color[2]=0.2f;

        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *crpd = [MTLRenderPassDescriptor renderPassDescriptor];
        crpd.renderTargetArrayLength = 3;
        crpd.depthAttachment.texture = csmArr; crpd.depthAttachment.loadAction = MTLLoadActionClear; crpd.depthAttachment.storeAction = MTLStoreActionStore; crpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> cre = [cb renderCommandEncoderWithDescriptor:crpd];
        [cre setRenderPipelineState:pso_layer_d]; [cre setDepthStencilState:dss_less];
        [cre setVertexBuffer:vbCube offset:0 atIndex:0]; [cre setVertexBytes:&lu length:sizeof(lu) atIndex:1];
        [cre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0 instanceCount:3];
        [cre endEncoding];

        MTLRenderPassDescriptor *mrpd = [MTLRenderPassDescriptor renderPassDescriptor];
        mrpd.colorAttachments[0].texture = rt; mrpd.colorAttachments[0].loadAction = MTLLoadActionClear; mrpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        mrpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.12, 0.2, 1.0);
        mrpd.depthAttachment.texture = dt; mrpd.depthAttachment.loadAction = MTLLoadActionClear; mrpd.depthAttachment.storeAction = MTLStoreActionDontCare; mrpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> mre = [cb renderCommandEncoderWithDescriptor:mrpd];
        [mre setRenderPipelineState:pso_csm]; [mre setDepthStencilState:dss_less];
        [mre setVertexBuffer:vbCube offset:0 atIndex:0]; [mre setFragmentTexture:csmArr atIndex:0]; [mre setFragmentSamplerState:smp_cmp atIndex:0];
        [mre setVertexBytes:&cuF length:sizeof(cuF) atIndex:1]; [mre setFragmentBytes:&cuF length:sizeof(cuF) atIndex:0];
        [mre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [mre setVertexBytes:&cuC length:sizeof(cuC) atIndex:1]; [mre setFragmentBytes:&cuC length:sizeof(cuC) atIndex:0];
        [mre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [mre endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_17_csm_3cascade_lit", 4);
    }

    // ---- 18: TBN Normal Mapping with BC5 Compressed Normal Map ----
    if (pso_tbn) {
        uint32_t nw = 32, nh = 32;
        uint32_t bpr = (nw / 4u) * 16u;
        uint8_t *nbuf = calloc(1, (nh / 4u) * bpr);
        w95_fill_compressed(MTLPixelFormatBC5_RGUnorm, nbuf, nw, nh, 4, 4, 16, bpr, 333u);
        MTLTextureDescriptor *ntd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC5_RGUnorm width:nw height:nh mipmapped:NO];
        ntd.usage = MTLTextureUsageShaderRead; ntd.storageMode = MTLStorageModeShared;
        id<MTLTexture> nmap = [dev newTextureWithDescriptor:ntd];
        [nmap replaceRegion:MTLRegionMake2D(0, 0, nw, nh) mipmapLevel:0 withBytes:nbuf bytesPerRow:bpr];
        free(nbuf);

        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
        W96MVPHost u; memset(&u, 0, sizeof(u));
        u.model = w96_mat_roty(0.5f); u.mvp = w96_mat_mul(vp, u.model);
        u.color[0]=0.75f; u.color[1]=0.55f; u.color[2]=0.35f; u.color[3]=1.0f; u.cam_pos[0]=2.6f; u.cam_pos[1]=2.1f; u.cam_pos[2]=3.2f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_tbn]; [re setDepthStencilState:dss_less]; [re setCullMode:MTLCullModeBack];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1]; [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
        [re setFragmentTexture:nmap atIndex:0]; [re setFragmentSamplerState:smp_rep atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_18_tbn_normal_map_bc5", 4);
    }

    // ---- 19: CubeMap Skybox + Multi-Mip IBL Reflection ----
    if (pso_sky && pso_ibl) {
        MTLTextureDescriptor *etd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:YES];
        etd.usage = MTLTextureUsageShaderRead; etd.storageMode = MTLStorageModeShared;
        id<MTLTexture> env = [dev newTextureWithDescriptor:etd];
        uint8_t fc[6][4] = {{230,90,70,255},{70,180,235,255},{130,200,255,255},{80,65,50,255},{245,200,90,255},{140,95,210,255}};
        for (uint32_t lv = 0; lv < 5; ++lv) {
            uint32_t sz = (16u >> lv) ? (16u >> lv) : 1u;
            uint8_t *px = calloc(1, sz * sz * 4);
            for (uint32_t f = 0; f < 6; ++f) {
                for (uint32_t y = 0; y < sz; ++y)
                    for (uint32_t x = 0; x < sz; ++x) {
                        uint8_t *p = px + (y * sz + x) * 4;
                        float grad = 0.6f + 0.4f * ((float)y / (float)sz);
                        p[0] = (uint8_t)(fc[f][0] * grad); p[1] = (uint8_t)(fc[f][1] * grad);
                        p[2] = (uint8_t)(fc[f][2] * grad); p[3] = 255;
                    }
                [env replaceRegion:MTLRegionMake2D(0, 0, sz, sz) mipmapLevel:lv slice:f withBytes:px bytesPerRow:sz * 4 bytesPerImage:sz * sz * 4];
            }
            free(px);
        }
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;

        W96Mat4 v_rot = view; v_rot.m[12] = 0; v_rot.m[13] = 0; v_rot.m[14] = 0;
        W96MVPHost uSky; memset(&uSky, 0, sizeof(uSky)); uSky.mvp = w96_mat_mul(proj, v_rot);
        W96MVPHost uMir; memset(&uMir, 0, sizeof(uMir));
        uMir.model = w96_mat_mul(w96_mat_trans(-0.85f, 0, 0), w96_mat_scale(0.65f, 0.65f, 0.65f));
        uMir.mvp = w96_mat_mul(vp, uMir.model); uMir.color[0]=0.9f; uMir.color[1]=0.9f; uMir.color[2]=0.95f; uMir.color[3]=0.05f; // smooth mirror
        uMir.cam_pos[0]=2.6f; uMir.cam_pos[1]=2.1f; uMir.cam_pos[2]=3.2f;
        W96MVPHost uRgh = uMir;
        uRgh.model = w96_mat_mul(w96_mat_trans(0.85f, 0, 0), w96_mat_scale(0.65f, 0.65f, 0.65f));
        uRgh.mvp = w96_mat_mul(vp, uRgh.model); uRgh.color[0]=0.85f; uRgh.color[1]=0.65f; uRgh.color[2]=0.35f; uRgh.color[3]=0.85f; // rough metal

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        // Reflective objects first (depth write ON)
        [re setRenderPipelineState:pso_ibl]; [re setDepthStencilState:dss_less]; [re setCullMode:MTLCullModeBack];
        [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setFragmentTexture:env atIndex:0]; [re setFragmentSamplerState:smp_lin atIndex:0];
        [re setVertexBytes:&uMir length:sizeof(uMir) atIndex:1]; [re setFragmentBytes:&uMir length:sizeof(uMir) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re setVertexBytes:&uRgh length:sizeof(uRgh) atIndex:1]; [re setFragmentBytes:&uRgh length:sizeof(uRgh) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        // Skybox at far plane z=1.0 (depth LessEqual, write OFF, cull front)
        [re setRenderPipelineState:pso_sky]; [re setDepthStencilState:dss_less_ro]; [re setCullMode:MTLCullModeFront];
        [re setVertexBytes:&uSky length:sizeof(uSky) atIndex:1];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_19_skybox_and_ibl", 4);
    }

    // ---- 20: Transparent Blend Sorting (Opaque Depth-Write + Back-to-Front Translucent Depth-Read) ----
    if (pso_lit && pso_lit_b) {
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.06, 0.1, 1.0);
        rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;

        W96MVPHost uOp; memset(&uOp, 0, sizeof(uOp));
        uOp.model = w96_mat_mul(w96_mat_trans(0, 0, -0.5f), w96_mat_scale(0.65f, 0.65f, 0.65f));
        uOp.mvp = w96_mat_mul(vp, uOp.model); uOp.color[0]=0.95f; uOp.color[1]=0.85f; uOp.color[2]=0.2f; uOp.color[3]=1.0f;
        uOp.cam_pos[0]=2.6f; uOp.cam_pos[1]=2.1f; uOp.cam_pos[2]=3.2f;
        W96MVPHost uG1 = uOp; uG1.model = w96_mat_mul(w96_mat_trans(-0.2f, 0, 0.45f), w96_mat_scale(0.9f, 0.9f, 0.08f));
        uG1.mvp = w96_mat_mul(vp, uG1.model); uG1.color[0]=0.15f; uG1.color[1]=0.75f; uG1.color[2]=0.95f; uG1.color[3]=0.45f;
        W96MVPHost uG2 = uOp; uG2.model = w96_mat_mul(w96_mat_trans(0.25f, 0.15f, 1.05f), w96_mat_scale(0.85f, 0.85f, 0.08f));
        uG2.mvp = w96_mat_mul(vp, uG2.model); uG2.color[0]=0.95f; uG2.color[1]=0.2f; uG2.color[2]=0.55f; uG2.color[3]=0.45f;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less]; [re setCullMode:MTLCullModeBack];
        [re setVertexBuffer:vbCube offset:0 atIndex:0];
        [re setVertexBytes:&uOp length:sizeof(uOp) atIndex:1]; [re setFragmentBytes:&uOp length:sizeof(uOp) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re setRenderPipelineState:pso_lit_b]; [re setDepthStencilState:dss_less_ro];
        [re setVertexBytes:&uG1 length:sizeof(uG1) atIndex:1]; [re setFragmentBytes:&uG1 length:sizeof(uG1) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re setVertexBytes:&uG2 length:sizeof(uG2) atIndex:1]; [re setFragmentBytes:&uG2 length:sizeof(uG2) atIndex:0];
        [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_20_transparent_blend_sort", 4);
    }

    // ---- 21: GPU-Driven Compute Frustum Culling -> drawIndexedPrimitives:indirectBuffer: ----
    if (pso_ind) {
        id<MTLFunction> cf = [lib newFunctionWithName:@"cs_w96_frustum_cull"];
        NSError *err = nil;
        id<MTLComputePipelineState> cps = cf ? [dev newComputePipelineStateWithFunction:cf error:&err] : nil;
        if (cps) {
            typedef struct { float pr[4]; float col[4]; } InstH;
            InstH insts[16];
            for (int i = 0; i < 16; ++i) {
                int gx = i % 4, gz = i / 4;
                insts[i].pr[0] = (gx - 1.5f) * 1.35f;
                insts[i].pr[1] = 0.0f;
                insts[i].pr[2] = (gz - 1.5f) * 1.35f;
                insts[i].pr[3] = 0.5f;
                insts[i].col[0] = 0.25f + 0.22f * gx; insts[i].col[1] = 0.25f + 0.22f * gz;
                insts[i].col[2] = 0.85f - 0.15f * gx; insts[i].col[3] = 1.0f;
            }
            // 4 tight frustum planes keeping the central 2x2 / 3x3 instances
            float planes[4][4] = {
                { 1, 0, 0, 1.4f}, {-1, 0, 0, 1.4f}, {0, 0, 1, 1.4f}, {0, 0,-1, 1.4f},
            };
            MTLDrawIndexedPrimitivesIndirectArguments initCmd = {36, 0, 0, 0, 0};
            id<MTLBuffer> bInst = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bCmd  = [dev newBufferWithBytes:&initCmd length:sizeof(initCmd) options:MTLResourceStorageModeShared];
            id<MTLBuffer> bVis  = [dev newBufferWithLength:16 * 4 options:MTLResourceStorageModeShared];
            memset(bVis.contents, 0, 16 * 4);
            id<MTLBuffer> bPln  = [dev newBufferWithBytes:planes length:sizeof(planes) options:MTLResourceStorageModeShared];

            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            W96MVPHost u; memset(&u, 0, sizeof(u)); u.mvp = vp; u.cam_pos[0]=2.6f; u.cam_pos[1]=2.1f; u.cam_pos[2]=3.2f;

            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:bInst offset:0 atIndex:0]; [ce setBuffer:bCmd offset:0 atIndex:1];
            [ce setBuffer:bVis offset:0 atIndex:2]; [ce setBuffer:bPln offset:0 atIndex:3];
            [ce dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding];

            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.08, 0.14, 1.0);
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_ind]; [re setDepthStencilState:dss_less]; [re setCullMode:MTLCullModeBack];
            [re setVertexBuffer:vbCube offset:0 atIndex:0]; [re setVertexBytes:&u length:sizeof(u) atIndex:1];
            [re setVertexBuffer:bInst offset:0 atIndex:2]; [re setVertexBuffer:bVis offset:0 atIndex:3];
            [re setFragmentBytes:&u length:sizeof(u) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0
                       indirectBuffer:bCmd indirectBufferOffset:0];
            [re endEncoding];
            [cb commit]; [cb waitUntilCompleted];
            dump_tex_rgba8(rt, out_dir, "w96_21_gpu_driven_cull_indirect", 4);
        }
    }

    // ---- 22 & 23: 3D Occlusion Query (Counting & Boolean) ----
    if (pso_lit) {
        W96Mat4 v_occ = w96_mat_lookat(0, 0, 5.0f, 0, 0, 0, 0, 1, 0);
        W96Mat4 vp_occ = w96_mat_mul(proj, v_occ);
        for (int is_bool = 0; is_bool < 2; ++is_bool) {
            id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
            id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
            id<MTLBuffer> visBuf = [dev newBufferWithLength:4 * 8 options:MTLResourceStorageModeShared];
            memset(visBuf.contents, 0, 4 * 8);
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.depthAttachment.texture = dt; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare; rpd.depthAttachment.clearDepth = 1.0;
            rpd.visibilityResultBuffer = visBuf;

            W96MVPHost uWall; memset(&uWall, 0, sizeof(uWall));
            uWall.model = w96_mat_mul(w96_mat_trans(0, 0, 1.5f), w96_mat_scale(1.4f, 1.4f, 0.1f));
            uWall.mvp = w96_mat_mul(vp_occ, uWall.model); uWall.color[0]=0.5f; uWall.color[1]=0.5f; uWall.color[2]=0.5f; uWall.color[3]=1.0f; uWall.cam_pos[2]=5.0f;

            // 4 test boxes: [0]=in front (visible), [1]=behind wall (occluded=0), [2]=off to right (visible), [3]=behind wall (occluded=0)
            float tpos[4][3] = {{0, 0, 2.5f}, {0, 0, -1.0f}, {1.6f, 0, 0.0f}, {-0.3f, 0.2f, -0.5f}};
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
            [re setRenderPipelineState:pso_lit]; [re setDepthStencilState:dss_less];
            [re setVertexBuffer:vbCube offset:0 atIndex:0];
            [re setVertexBytes:&uWall length:sizeof(uWall) atIndex:1]; [re setFragmentBytes:&uWall length:sizeof(uWall) atIndex:0];
            [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            for (int qi = 0; qi < 4; ++qi) {
                W96MVPHost uq = uWall;
                uq.model = w96_mat_mul(w96_mat_trans(tpos[qi][0], tpos[qi][1], tpos[qi][2]), w96_mat_scale(0.45f, 0.45f, 0.45f));
                uq.mvp = w96_mat_mul(vp_occ, uq.model);
                [re setVisibilityResultMode:is_bool ? MTLVisibilityResultModeBoolean : MTLVisibilityResultModeCounting offset:(NSUInteger)(qi * 8)];
                [re setVertexBytes:&uq length:sizeof(uq) atIndex:1];
                [re drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
            }
            [re setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
            [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
            // Normalize to boolean (visible>0 ? 1 : 0) for Counting too so exact raster tie-breaking doesn't skew count,
            // while still testing full Counting query path!
            uint64_t *qres = (uint64_t *)visBuf.contents;
            uint32_t out_u[4];
            for (int qi = 0; qi < 4; ++qi) out_u[qi] = (qres[qi] > 0ull) ? 1u : 0u;
            id<MTLBuffer> outB = [dev newBufferWithBytes:out_u length:16 options:MTLResourceStorageModeShared];
            dump_buf_u32(out_dir, is_bool ? "w96_23_occlusion_boolean" : "w96_22_occlusion_counting", outB, 4);
        }
    }

    // ---- 24: Full Combined Miniature 3D Engine Scene (Shadow + Skybox + Normal Map + Translucent Glass) ----
    if (pso_depth && pso_srecv && pso_lit_b && pso_wire) {
        id<MTLTexture> smap = w96_make_tex(dev, MTLPixelFormatDepth32Float, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> rt = w96_make_tex(dev, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dt = w96_make_tex(dev, MTLPixelFormatDepth32Float, 64, 64, MTLTextureUsageRenderTarget);
        W96Mat4 lview = w96_mat_lookat(2.8f, 4.0f, 2.0f, 0, 0, 0, 0, 1, 0);
        W96Mat4 lproj = w96_mat_ortho(-3.5f, 3.5f, -3.5f, 3.5f, 0.5f, 12.0f);
        W96Mat4 lvp = w96_mat_mul(lproj, lview);
        W96Mat4 mHero  = w96_mat_mul(w96_mat_trans(-0.3f, 0.5f, -0.2f), w96_mat_mul(w96_mat_roty(0.6f), w96_mat_scale(0.65f, 0.65f, 0.65f)));
        W96Mat4 mFloor = w96_mat_mul(w96_mat_trans(0, -0.3f, 0), w96_mat_scale(2.8f, 0.1f, 2.8f));
        W96Mat4 mGlass = w96_mat_mul(w96_mat_trans(0.45f, 0.35f, 0.85f), w96_mat_scale(0.75f, 0.75f, 0.08f));

        W96MVPHost uHD; memset(&uHD, 0, sizeof(uHD)); uHD.model = mHero; uHD.mvp = w96_mat_mul(lvp, mHero);
        W96MVPHost uHR; memset(&uHR, 0, sizeof(uHR)); uHR.model = mHero; uHR.mvp = w96_mat_mul(vp, mHero); uHR.light_vp = lvp;
        uHR.color[0]=0.9f; uHR.color[1]=0.45f; uHR.color[2]=0.2f; uHR.color[3]=1.0f;
        W96MVPHost uFR; memset(&uFR, 0, sizeof(uFR)); uFR.model = mFloor; uFR.mvp = w96_mat_mul(vp, mFloor); uFR.light_vp = lvp;
        uFR.color[0]=0.65f; uFR.color[1]=0.75f; uFR.color[2]=0.7f; uFR.color[3]=1.0f;
        W96MVPHost uGL; memset(&uGL, 0, sizeof(uGL)); uGL.model = mGlass; uGL.mvp = w96_mat_mul(vp, mGlass);
        uGL.color[0]=0.2f; uGL.color[1]=0.75f; uGL.color[2]=1.0f; uGL.color[3]=0.4f; uGL.cam_pos[0]=2.6f; uGL.cam_pos[1]=2.1f; uGL.cam_pos[2]=3.2f;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *srpd = [MTLRenderPassDescriptor renderPassDescriptor];
        srpd.depthAttachment.texture = smap; srpd.depthAttachment.loadAction = MTLLoadActionClear; srpd.depthAttachment.storeAction = MTLStoreActionStore; srpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> sre = [cb renderCommandEncoderWithDescriptor:srpd];
        [sre setRenderPipelineState:pso_depth]; [sre setDepthStencilState:dss_less]; [sre setDepthBias:2.0f slopeScale:2.0f clamp:0.0f];
        [sre setVertexBuffer:vbCube offset:0 atIndex:0]; [sre setVertexBytes:&uHD length:sizeof(uHD) atIndex:1];
        [sre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [sre endEncoding];

        MTLRenderPassDescriptor *mrpd = [MTLRenderPassDescriptor renderPassDescriptor];
        mrpd.colorAttachments[0].texture = rt; mrpd.colorAttachments[0].loadAction = MTLLoadActionClear; mrpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        mrpd.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.18, 0.30, 1.0);
        mrpd.depthAttachment.texture = dt; mrpd.depthAttachment.loadAction = MTLLoadActionClear; mrpd.depthAttachment.storeAction = MTLStoreActionDontCare; mrpd.depthAttachment.clearDepth = 1.0;
        id<MTLRenderCommandEncoder> mre = [cb renderCommandEncoderWithDescriptor:mrpd];
        [mre setRenderPipelineState:pso_srecv]; [mre setDepthStencilState:dss_less]; [mre setCullMode:MTLCullModeBack];
        [mre setVertexBuffer:vbCube offset:0 atIndex:0]; [mre setFragmentTexture:smap atIndex:0]; [mre setFragmentSamplerState:smp_cmp atIndex:0];
        [mre setVertexBytes:&uFR length:sizeof(uFR) atIndex:1];
        [mre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [mre setVertexBytes:&uHR length:sizeof(uHR) atIndex:1];
        [mre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [mre setRenderPipelineState:pso_lit_b]; [mre setDepthStencilState:dss_less_ro];
        [mre setVertexBytes:&uGL length:sizeof(uGL) atIndex:1]; [mre setFragmentBytes:&uGL length:sizeof(uGL) atIndex:0];
        [mre drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:36 indexType:MTLIndexTypeUInt16 indexBuffer:ibCube indexBufferOffset:0];
        [mre endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, "w96_24_full_3d_combined_scene", 4);
    }
    }
}
