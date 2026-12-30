// Wave 75 (+100 tests; Compute Integer, Bit-Manipulation, Packing & Hash Kernels)

static id<MTLTexture> make_rt_w75(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w75(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w75(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w75] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w75] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave75_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w75(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w75(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w75(rt, MTLClearColorMake(0,0,0,1))];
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
    run_comp_u32("cs_t3489_w75", 64, 16, 64, "3489_comp_popcount_u32");
    run_comp_u32("cs_t3490_w75", 64, 16, 64, "3490_comp_clz_u32");
    run_comp_u32("cs_t3491_w75", 64, 16, 64, "3491_comp_ctz_u32");
    run_comp_u32("cs_t3492_w75", 64, 16, 64, "3492_comp_reverse_bits_u32");
    run_comp_u32("cs_t3493_w75", 64, 16, 64, "3493_comp_extract_bits_u32");
    run_comp_u32("cs_t3494_w75", 64, 16, 64, "3494_comp_extract_bits_i32");
    run_comp_u32("cs_t3495_w75", 64, 16, 64, "3495_comp_insert_bits_u32");
    run_comp_u32("cs_t3496_w75", 64, 16, 64, "3496_comp_rotate_u32");
    run_comp_u32("cs_t3497_w75", 64, 16, 64, "3497_comp_mulhi_u32");
    run_comp_u32("cs_t3498_w75", 64, 16, 64, "3498_comp_mulhi_i32");
    run_comp_u32("cs_t3499_w75", 64, 16, 64, "3499_comp_mad24_u32");
    run_comp_u32("cs_t3500_w75", 64, 16, 64, "3500_comp_mad24_i32");
    run_comp_u32("cs_t3501_w75", 64, 16, 64, "3501_comp_hadd_u32");
    run_comp_u32("cs_t3502_w75", 64, 16, 64, "3502_comp_rhadd_u32");
    run_comp_u32("cs_t3503_w75", 64, 16, 64, "3503_comp_hadd_i32");
    run_comp_u32("cs_t3504_w75", 64, 16, 64, "3504_comp_addsat_u32");
    run_comp_u32("cs_t3505_w75", 64, 16, 64, "3505_comp_subsat_u32");
    run_comp_u32("cs_t3506_w75", 64, 16, 64, "3506_comp_addsat_i32");
    run_comp_u32("cs_t3507_w75", 64, 16, 64, "3507_comp_subsat_i32");
    run_comp_u32("cs_t3508_w75", 64, 16, 64, "3508_comp_abssat_i32");
    run_comp_u32("cs_t3509_w75", 64, 16, 64, "3509_comp_pack_unorm4x8");
    run_comp_u32("cs_t3510_w75", 64, 16, 64, "3510_comp_unpack_unorm4x8");
    run_comp_u32("cs_t3511_w75", 64, 16, 64, "3511_comp_pack_snorm4x8");
    run_comp_u32("cs_t3512_w75", 64, 16, 64, "3512_comp_pack_unorm2x16");
    run_comp_u32("cs_t3513_w75", 64, 16, 64, "3513_comp_pack_snorm2x16");
    run_comp_u32("cs_t3514_w75", 64, 16, 64, "3514_comp_u64_add_carry_00");
    run_comp_u32("cs_t3515_w75", 64, 16, 64, "3515_comp_u64_sub_borrow_01");
    run_comp_u32("cs_t3516_w75", 64, 16, 64, "3516_comp_u64_mul_full_02");
    run_comp_u32("cs_t3517_w75", 64, 16, 64, "3517_comp_u64_shl_shr_03");
    run_comp_u32("cs_t3518_w75", 64, 16, 64, "3518_comp_i64_ashr_04");
    run_comp_u32("cs_t3519_w75", 64, 16, 64, "3519_comp_u64_div_rem_05");
    run_comp_u32("cs_t3520_w75", 64, 16, 64, "3520_comp_i64_div_rem_06");
    run_comp_u32("cs_t3521_w75", 64, 16, 64, "3521_comp_u64_cmp_minmax_07");
    run_comp_u32("cs_t3522_w75", 64, 16, 64, "3522_comp_i64_cmp_minmax_08");
    run_comp_u32("cs_t3523_w75", 64, 16, 64, "3523_comp_u64_bitlogic_09");
    run_comp_u32("cs_t3524_w75", 64, 16, 64, "3524_comp_u64_add_carry_10");
    run_comp_u32("cs_t3525_w75", 64, 16, 64, "3525_comp_u64_sub_borrow_11");
    run_comp_u32("cs_t3526_w75", 64, 16, 64, "3526_comp_u64_mul_full_12");
    run_comp_u32("cs_t3527_w75", 64, 16, 64, "3527_comp_u64_shl_shr_13");
    run_comp_u32("cs_t3528_w75", 64, 16, 64, "3528_comp_i64_ashr_14");
    run_comp_u32("cs_t3529_w75", 64, 16, 64, "3529_comp_u64_div_rem_15");
    run_comp_u32("cs_t3530_w75", 64, 16, 64, "3530_comp_i64_div_rem_16");
    run_comp_u32("cs_t3531_w75", 64, 16, 64, "3531_comp_u64_cmp_minmax_17");
    run_comp_u32("cs_t3532_w75", 64, 16, 64, "3532_comp_i64_cmp_minmax_18");
    run_comp_u32("cs_t3533_w75", 64, 16, 64, "3533_comp_u64_bitlogic_19");
    run_comp_u32("cs_t3534_w75", 64, 16, 64, "3534_comp_u64_add_carry_20");
    run_comp_u32("cs_t3535_w75", 64, 16, 64, "3535_comp_u64_sub_borrow_21");
    run_comp_u32("cs_t3536_w75", 64, 16, 64, "3536_comp_u64_mul_full_22");
    run_comp_u32("cs_t3537_w75", 64, 16, 64, "3537_comp_u64_shl_shr_23");
    run_comp_u32("cs_t3538_w75", 64, 16, 64, "3538_comp_i64_ashr_24");
    run_comp_u32("cs_t3539_w75", 64, 16, 64, "3539_comp_murmur3_fmix32_00");
    run_comp_u32("cs_t3540_w75", 64, 16, 64, "3540_comp_fnv1a_loop_01");
    run_comp_u32("cs_t3541_w75", 64, 16, 64, "3541_comp_xorshift32_4step_02");
    run_comp_u32("cs_t3542_w75", 64, 16, 64, "3542_comp_pcg32_step_03");
    run_comp_u32("cs_t3543_w75", 64, 16, 64, "3543_comp_tea_cipher_4rnd_04");
    run_comp_u32("cs_t3544_w75", 64, 16, 64, "3544_comp_chacha_quarter_round_05");
    run_comp_u32("cs_t3545_w75", 64, 16, 64, "3545_comp_crc32_bitloop_06");
    run_comp_u32("cs_t3546_w75", 64, 16, 64, "3546_comp_jenkins_oaat_07");
    run_comp_u32("cs_t3547_w75", 64, 16, 64, "3547_comp_wang_hash_08");
    run_comp_u32("cs_t3548_w75", 64, 16, 64, "3548_comp_morton_2d_encode_09");
    run_comp_u32("cs_t3549_w75", 64, 16, 64, "3549_comp_murmur3_fmix32_10");
    run_comp_u32("cs_t3550_w75", 64, 16, 64, "3550_comp_fnv1a_loop_11");
    run_comp_u32("cs_t3551_w75", 64, 16, 64, "3551_comp_xorshift32_4step_12");
    run_comp_u32("cs_t3552_w75", 64, 16, 64, "3552_comp_pcg32_step_13");
    run_comp_u32("cs_t3553_w75", 64, 16, 64, "3553_comp_tea_cipher_4rnd_14");
    run_comp_u32("cs_t3554_w75", 64, 16, 64, "3554_comp_chacha_quarter_round_15");
    run_comp_u32("cs_t3555_w75", 64, 16, 64, "3555_comp_crc32_bitloop_16");
    run_comp_u32("cs_t3556_w75", 64, 16, 64, "3556_comp_jenkins_oaat_17");
    run_comp_u32("cs_t3557_w75", 64, 16, 64, "3557_comp_wang_hash_18");
    run_comp_u32("cs_t3558_w75", 64, 16, 64, "3558_comp_morton_2d_encode_19");
    run_comp_u32("cs_t3559_w75", 64, 16, 64, "3559_comp_murmur3_fmix32_20");
    run_comp_u32("cs_t3560_w75", 64, 16, 64, "3560_comp_fnv1a_loop_21");
    run_comp_u32("cs_t3561_w75", 64, 16, 64, "3561_comp_xorshift32_4step_22");
    run_comp_u32("cs_t3562_w75", 64, 16, 64, "3562_comp_pcg32_step_23");
    run_comp_u32("cs_t3563_w75", 64, 16, 64, "3563_comp_tea_cipher_4rnd_24");
    run_comp_u32("cs_t3564_w75", 64, 16, 64, "3564_comp_ushort4_arith_00");
    run_comp_u32("cs_t3565_w75", 64, 16, 64, "3565_comp_short4_signed_01");
    run_comp_u32("cs_t3566_w75", 64, 16, 64, "3566_comp_uchar4_pack_02");
    run_comp_u32("cs_t3567_w75", 64, 16, 64, "3567_comp_char4_signed_03");
    run_comp_u32("cs_t3568_w75", 64, 64, 64, "3568_comp_tg_hillis_steele_scan_04");
    run_comp_u32("cs_t3569_w75", 64, 64, 64, "3569_comp_tg_reverse_shuffle_05");
    run_comp_u32("cs_t3570_w75", 64, 64, 64, "3570_comp_tg_bitonic_step_06");
    run_comp_u32("cs_t3571_w75", 64, 16, 64, "3571_comp_int4_div_mod_07");
    run_comp_u32("cs_t3572_w75", 64, 16, 64, "3572_comp_uint4_shifts_08");
    run_comp_u32("cs_t3573_w75", 64, 16, 64, "3573_comp_int_vec_select_09");
    run_comp_u32("cs_t3574_w75", 64, 16, 64, "3574_comp_ushort4_arith_10");
    run_comp_u32("cs_t3575_w75", 64, 16, 64, "3575_comp_short4_signed_11");
    run_comp_u32("cs_t3576_w75", 64, 16, 64, "3576_comp_uchar4_pack_12");
    run_comp_u32("cs_t3577_w75", 64, 16, 64, "3577_comp_char4_signed_13");
    run_comp_u32("cs_t3578_w75", 64, 64, 64, "3578_comp_tg_hillis_steele_scan_14");
    run_comp_u32("cs_t3579_w75", 64, 64, 64, "3579_comp_tg_reverse_shuffle_15");
    run_comp_u32("cs_t3580_w75", 64, 64, 64, "3580_comp_tg_bitonic_step_16");
    run_comp_u32("cs_t3581_w75", 64, 16, 64, "3581_comp_int4_div_mod_17");
    run_comp_u32("cs_t3582_w75", 64, 16, 64, "3582_comp_uint4_shifts_18");
    run_comp_u32("cs_t3583_w75", 64, 16, 64, "3583_comp_int_vec_select_19");
    run_comp_u32("cs_t3584_w75", 64, 16, 64, "3584_comp_ushort4_arith_20");
    run_comp_u32("cs_t3585_w75", 64, 16, 64, "3585_comp_short4_signed_21");
    run_comp_u32("cs_t3586_w75", 64, 16, 64, "3586_comp_uchar4_pack_22");
    run_comp_u32("cs_t3587_w75", 64, 16, 64, "3587_comp_char4_signed_23");
    run_comp_u32("cs_t3588_w75", 64, 64, 64, "3588_comp_tg_hillis_steele_scan_24");
    }
}
