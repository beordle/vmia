// Wave 151 (+900 tests): Complete Compute Math, Bitfield, Pack/Unpack, Atomics (Buffer/TG/Texture),
// SIMD-Group, Simdgroup Matrix 8x8, Indirect Dispatch, Non-Uniform Grid & Function Constants Matrix

static void run_wave151_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                              const char *out_dir, const char *w_filter) {
    (void)w_filter;
    char tname[96];

    // =========================================================================
    // Section A: Compute Math, Bitfield, Pack/Unpack & Matrix Ops (300 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsMath = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_math_ops"] error:nil];
        id<MTLComputePipelineState> cpsInt  = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_int_pack_ops"] error:nil];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];

        // A1: 30 math ops x 5 seeds = 150 tests (quantized to u8x4/i32 for clean cross-GPU precision)
        for (uint32_t op = 0; op < 30; ++op) {
            for (uint32_t seed = 0; seed < 5; ++seed) {
                struct { uint32_t op; uint32_t seed; } prm = {op, seed};
                memset(outBuf.contents, 0, 64 * 4);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpsMath];
                [ce setBuffer:outBuf offset:0 atIndex:0];
                [ce setBytes:&prm length:sizeof(prm) atIndex:1];
                [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w151_math_%03d", idx++);
                write_raw(out_dir, tname, outBuf.contents, 64 * 4, "u8x4");
            }
        }

        // A2: 30 int/bit/pack/matrix ops x 5 seeds = 150 tests (exact u32!)
        for (uint32_t op = 0; op < 30; ++op) {
            for (uint32_t seed = 0; seed < 5; ++seed) {
                struct { uint32_t op; uint32_t seed; } prm = {op, seed};
                memset(outBuf.contents, 0, 64 * 4);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpsInt];
                [ce setBuffer:outBuf offset:0 atIndex:0];
                [ce setBytes:&prm length:sizeof(prm) atIndex:1];
                [ce dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w151_math_%03d", idx++);
                write_raw(out_dir, tname, outBuf.contents, 64 * 4, (op >= 16 && op <= 27) ? "u8x4" : "u32");
            }
        }
    }

    // =========================================================================
    // Section B: Buffer, Threadgroup & Texture Atomics Matrix (200 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsBufU = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_buf_atom_u"] error:nil];
        id<MTLComputePipelineState> cpsBufS = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_buf_atom_s"] error:nil];
        id<MTLComputePipelineState> cpsTG   = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_tg_atom"] error:nil];
        id<MTLComputePipelineState> cpsTexU = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_tex_atom_u"] error:nil];
        id<MTLComputePipelineState> cpsTexS = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_tex_atom_s"] error:nil];
        id<MTLComputePipelineState> cpsTex3 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_tex3d_atom_u"] error:nil];
        id<MTLBuffer> abuf = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];

        // B1: 10 ops x 2 (uint/int) x 4 thread counts = 80 tests
        NSUInteger tcnts[4] = {16, 32, 64, 128};
        for (uint32_t op = 0; op < 10; ++op) {
            for (int sg = 0; sg < 2; ++sg) {
                for (int ti = 0; ti < 4; ++ti) {
                    uint32_t *p = (uint32_t *)abuf.contents;
                    for (int i = 0; i < 64; ++i) {
                        if (op == 2) p[i] = sg ? (uint32_t)1000 : 1000u; // min init
                        else if (op == 3) p[i] = sg ? (uint32_t)-1000 : 0u; // max init
                        else if (op == 4) p[i] = 0xFFFFFFFFu; // and init
                        else p[i] = sg ? (uint32_t)(10 + i) : (uint32_t)(100 + i);
                    }
                    struct { uint32_t op; uint32_t n; } prm = {op, (uint32_t)tcnts[ti]};
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    [ce setComputePipelineState:sg ? cpsBufS : cpsBufU];
                    [ce setBuffer:abuf offset:0 atIndex:0];
                    [ce setBytes:&prm length:sizeof(prm) atIndex:1];
                    [ce dispatchThreads:MTLSizeMake(tcnts[ti], 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
                    [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                    snprintf(tname, sizeof(tname), "w151_atom_%03d", idx++);
                    write_raw(out_dir, tname, abuf.contents, 16 * 4, "u32");
                }
            }
        }

        // B2: 60 threadgroup shared memory + barrier + atomic reduction tests
        NSUInteger tgSizes[4] = {8, 16, 32, 64};
        for (int ti = 0; ti < 4; ++ti) {
            for (uint32_t mode = 0; mode < 5; ++mode) {
                for (uint32_t groups = 1; groups <= 3; ++groups) {
                    memset(abuf.contents, 0, 64 * 4);
                    struct { uint32_t mode; uint32_t tgsz; } prm = {mode, (uint32_t)tgSizes[ti]};
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                    [ce setComputePipelineState:cpsTG];
                    [ce setBuffer:abuf offset:0 atIndex:0];
                    [ce setBytes:&prm length:sizeof(prm) atIndex:1];
                    [ce dispatchThreadgroups:MTLSizeMake(groups, 1, 1) threadsPerThreadgroup:MTLSizeMake(tgSizes[ti], 1, 1)];
                    [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                    snprintf(tname, sizeof(tname), "w151_atom_%03d", idx++);
                    write_raw(out_dir, tname, abuf.contents, 16 * 4, "u32");
                }
            }
        }

        // B3: 60 texture atomics tests (2D uint x 20, 2D sint x 20, 3D uint x 20)
        MTLTextureDescriptor *td2u = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:8 height:8 mipmapped:NO];
        td2u.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | (MTLTextureUsage)0x20;
        id<MTLTexture> t2u = [dev newTextureWithDescriptor:td2u];

        MTLTextureDescriptor *td2s = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:8 height:8 mipmapped:NO];
        td2s.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | (MTLTextureUsage)0x20;
        id<MTLTexture> t2s = [dev newTextureWithDescriptor:td2s];

        MTLTextureDescriptor *td3u = [MTLTextureDescriptor new];
        td3u.textureType = MTLTextureType3D; td3u.pixelFormat = MTLPixelFormatR32Uint;
        td3u.width = 4; td3u.height = 4; td3u.depth = 4;
        td3u.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | (MTLTextureUsage)0x20;
        id<MTLTexture> t3u = [dev newTextureWithDescriptor:td3u];

        for (int kind = 0; kind < 3; ++kind) {
            for (uint32_t k = 0; k < 20; ++k) {
                uint32_t op = k % 10;
                uint32_t seed = k / 10;
                uint32_t init2[64];
                for (int i = 0; i < 64; ++i) {
                    if (op == 2) init2[i] = (kind == 1) ? (uint32_t)500 : 500u;
                    else if (op == 3) init2[i] = (kind == 1) ? (uint32_t)-500 : 0u;
                    else if (op == 4) init2[i] = 0xFFu;
                    else init2[i] = (kind == 1) ? (uint32_t)(10 - (i & 7)) : (uint32_t)(50 + (i & 7));
                }
                if (kind == 0) [t2u replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:init2 bytesPerRow:32];
                else if (kind == 1) [t2s replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:init2 bytesPerRow:32];
                else [t3u replaceRegion:MTLRegionMake3D(0, 0, 0, 4, 4, 4) mipmapLevel:0 slice:0 withBytes:init2 bytesPerRow:16 bytesPerImage:64];

                memset(abuf.contents, 0, 64 * 4);
                struct { uint32_t op; uint32_t seed; } prm = {op, seed};
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                if (kind == 0) { [ce setComputePipelineState:cpsTexU]; [ce setTexture:t2u atIndex:0]; }
                else if (kind == 1) { [ce setComputePipelineState:cpsTexS]; [ce setTexture:t2s atIndex:0]; }
                else { [ce setComputePipelineState:cpsTex3]; [ce setTexture:t3u atIndex:0]; }
                [ce setBuffer:abuf offset:0 atIndex:0];
                [ce setBytes:&prm length:sizeof(prm) atIndex:1];
                if (kind < 2) [ce dispatchThreads:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
                else [ce dispatchThreads:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(2, 2, 2)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w151_atom_%03d", idx++);
                write_raw(out_dir, tname, abuf.contents, 64 * 4, "u32");
            }
        }
    }

    // =========================================================================
    // Section C: SIMD-Group & Simdgroup Matrix 8x8 Matrix (200 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsSimd = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_simd_ops"] error:nil];
        id<MTLComputePipelineState> cpsSgm[4] = {
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_sgm_nn"] error:nil],
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_sgm_tn"] error:nil],
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_sgm_nt"] error:nil],
            [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_sgm_s12"] error:nil],
        };
        id<MTLComputePipelineState> cpsSgmD = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_sgm_diag"] error:nil];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];

        // C1: 20 SIMD/Quad ops x 6 seeds = 120 tests
        for (uint32_t op = 0; op < 20; ++op) {
            for (uint32_t seed = 0; seed < 6; ++seed) {
                struct { uint32_t op; uint32_t seed; } prm = {op, seed};
                memset(outBuf.contents, 0, 64 * 4);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpsSimd];
                [ce setBuffer:outBuf offset:0 atIndex:0];
                [ce setBytes:&prm length:sizeof(prm) atIndex:1];
                [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w151_simd_%03d", idx++);
                write_raw(out_dir, tname, outBuf.contents, 32 * 4, "u32");
            }
        }

        // C2: 80 simdgroup_matrix_8x8 tests (60 MMA/transpose/stride + 20 init_diag)
        id<MTLBuffer> bufA = [dev newBufferWithLength:128 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bufB = [dev newBufferWithLength:128 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bufC = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bufD = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        for (int k = 0; k < 60; ++k) {
            float *a = (float *)bufA.contents, *b = (float *)bufB.contents, *c = (float *)bufC.contents, *d = (float *)bufD.contents;
            for (int i = 0; i < 128; ++i) {
                a[i] = (float)(((i * 3 + k) % 9) - 4) * 0.25f;
                b[i] = (float)(((i * 5 + k * 2) % 9) - 4) * 0.25f;
            }
            for (int i = 0; i < 64; ++i) { c[i] = (k % 2 == 0) ? 0.0f : (float)((i + k) % 5) * 0.5f; d[i] = 0.0f; }
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsSgm[k % 4]];
            [ce setBuffer:bufA offset:0 atIndex:0];
            [ce setBuffer:bufB offset:0 atIndex:1];
            [ce setBuffer:bufC offset:0 atIndex:2];
            [ce setBuffer:bufD offset:0 atIndex:3];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            // Quantize to u8x4 for clean diff
            uint8_t qout[64 * 4];
            for (int i = 0; i < 64; ++i) {
                int v = (int)floorf(fmaxf(0.0f, fminf(1.0f, (d[i] + 16.0f) / 32.0f)) * 255.0f + 0.5f);
                qout[i*4+0] = (uint8_t)v; qout[i*4+1] = (uint8_t)v; qout[i*4+2] = (uint8_t)v; qout[i*4+3] = 255;
            }
            snprintf(tname, sizeof(tname), "w151_simd_%03d", idx++);
            write_raw(out_dir, tname, qout, 64 * 4, "u8x4");
        }
        for (int k = 0; k < 20; ++k) {
            float diag = -2.0f + 0.25f * (float)k;
            float *c = (float *)bufC.contents;
            memset(c, 0, 64 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsSgmD];
            [ce setBuffer:bufC offset:0 atIndex:0];
            [ce setBytes:&diag length:4 atIndex:1];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            uint8_t qout[64 * 4];
            for (int i = 0; i < 64; ++i) {
                int v = (int)floorf(fmaxf(0.0f, fminf(1.0f, (c[i] + 8.0f) / 16.0f)) * 255.0f + 0.5f);
                qout[i*4+0] = (uint8_t)v; qout[i*4+1] = (uint8_t)v; qout[i*4+2] = (uint8_t)v; qout[i*4+3] = 255;
            }
            snprintf(tname, sizeof(tname), "w151_simd_%03d", idx++);
            write_raw(out_dir, tname, qout, 64 * 4, "u8x4");
        }
    }

    // =========================================================================
    // Section D: Indirect Dispatch, Non-Uniform Grids, Func Constants & Offsets (200 tests)
    // =========================================================================
    {
        int idx = 0;
        id<MTLComputePipelineState> cpsGrid = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_grid_id"] error:nil];
        id<MTLComputePipelineState> cpsOff  = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_w151_buf_off"] error:nil];
        id<MTLBuffer> outBuf = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> indBuf = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];

        // D1: 60 indirect dispatch tests (1D/2D/3D + non-zero offsets)
        for (int k = 0; k < 60; ++k) {
            NSUInteger ioff = (NSUInteger)((k % 6) * 12);
            uint32_t gx = (uint32_t)(1 + (k % 4)), gy = (uint32_t)(1 + ((k / 4) % 3)), gz = (uint32_t)(1 + ((k / 12) % 2));
            uint32_t args[3] = {gx, gy, gz};
            memcpy((uint8_t *)indBuf.contents + ioff, args, 12);
            memset(outBuf.contents, 0, 256 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsGrid];
            [ce setBuffer:outBuf offset:0 atIndex:0];
            [ce dispatchThreadgroupsWithIndirectBuffer:indBuf indirectBufferOffset:ioff threadsPerThreadgroup:MTLSizeMake(4, 2, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w151_disp_%03d", idx++);
            write_raw(out_dir, tname, outBuf.contents, 128 * 4, "u32");
        }

        // D2: 60 non-uniform grid tests (prime/odd 1D/2D/3D)
        NSUInteger gdims[15][3] = {
            {7,1,1},{13,1,1},{19,1,1},{31,1,1},{37,1,1},
            {5,7,1},{7,5,1},{9,11,1},{11,9,1},{13,7,1},
            {3,5,3},{5,3,3},{3,3,5},{7,3,2},{5,5,2},
        };
        NSUInteger tgdims[4][3] = {{4,1,1},{8,1,1},{4,4,1},{2,2,2}};
        for (int gi = 0; gi < 15; ++gi) {
            for (int ti = 0; ti < 4; ++ti) {
                memset(outBuf.contents, 0, 256 * 4);
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
                [ce setComputePipelineState:cpsGrid];
                [ce setBuffer:outBuf offset:0 atIndex:0];
                [ce dispatchThreads:MTLSizeMake(gdims[gi][0], gdims[gi][1], gdims[gi][2])
              threadsPerThreadgroup:MTLSizeMake(tgdims[ti][0], tgdims[ti][1], tgdims[ti][2])];
                [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
                snprintf(tname, sizeof(tname), "w151_disp_%03d", idx++);
                write_raw(out_dir, tname, outBuf.contents, 128 * 4, "u32");
            }
        }

        // D3: 40 function constant specialization tests
        for (int k = 0; k < 40; ++k) {
            BOOL flag = (k & 1) ? YES : NO;
            uint32_t mul = (uint32_t)(1 + (k % 7));
            int32_t bias = -15 + (k % 11) * 3;
            MTLFunctionConstantValues *fcv = [MTLFunctionConstantValues new];
            [fcv setConstantValue:&flag type:MTLDataTypeBool atIndex:1510];
            [fcv setConstantValue:&mul type:MTLDataTypeUInt atIndex:1511];
            [fcv setConstantValue:&bias type:MTLDataTypeInt atIndex:1512];
            id<MTLFunction> fn = [lib newFunctionWithName:@"cs_w151_fconst" constantValues:fcv error:nil];
            id<MTLComputePipelineState> cps = fn ? [dev newComputePipelineStateWithFunction:fn error:nil] : nil;
            if (!cps) continue;
            memset(outBuf.contents, 0, 64 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cps];
            [ce setBuffer:outBuf offset:0 atIndex:0];
            [ce dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w151_disp_%03d", idx++);
            write_raw(out_dir, tname, outBuf.contents, 32 * 4, "u32");
        }

        // D4: 40 sub-256B compute buffer offset + dynamic TG memory tests
        id<MTLBuffer> srcBuf = [dev newBufferWithLength:1024 options:MTLResourceStorageModeShared];
        uint32_t *sp = (uint32_t *)srcBuf.contents;
        for (int i = 0; i < 256; ++i) sp[i] = (uint32_t)(i * 17 + 5);
        for (int k = 0; k < 40; ++k) {
            NSUInteger soff = (NSUInteger)((k % 20) * 12);
            NSUInteger doff = (NSUInteger)((k % 10) * 16);
            memset(outBuf.contents, 0, 256 * 4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setComputePipelineState:cpsOff];
            [ce setBuffer:srcBuf offset:soff atIndex:0];
            [ce setBuffer:outBuf offset:doff atIndex:1];
            [ce setThreadgroupMemoryLength:256 atIndex:0];
            [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
            [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
            snprintf(tname, sizeof(tname), "w151_disp_%03d", idx++);
            write_raw(out_dir, tname, (uint8_t *)outBuf.contents + doff, 32 * 4, "u32");
        }
    }
}
