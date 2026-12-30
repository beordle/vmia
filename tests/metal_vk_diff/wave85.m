// Wave 85 (+100 tests; Compute Linear Algebra, Quaternions, Splines & Signal Processing)

static id<MTLTexture> make_rt_w85(id<MTLDevice> dev, uint32_t w, uint32_t h, MTLPixelFormat fmt) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}
static MTLRenderPassDescriptor *make_rpd_w85(id<MTLTexture> tex, MTLClearColor cc) {
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = tex;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = cc;
    return rpd;
}
static id<MTLComputePipelineState> make_cps_w85(id<MTLDevice> dev, id<MTLLibrary> lib, NSString *name) {
    id<MTLFunction> fn = [lib newFunctionWithName:name];
    if (!fn) { fprintf(stderr, "[w85] missing fn %s\n", name.UTF8String); return nil; }
    NSError *err = nil;
    id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:fn error:&err];
    if (!cps) fprintf(stderr, "[w85] cps %s err: %s\n", name.UTF8String, err.localizedDescription.UTF8String);
    return cps;
}

static void run_wave85_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    void (^run_comp_u32)(const char *, uint32_t, uint32_t, uint32_t, const char *) =
        ^(const char *fn, uint32_t n_threads, uint32_t tg_x, uint32_t out_u32s, const char *name) {
        id<MTLComputePipelineState> cps = make_cps_w85(dev, lib, [NSString stringWithUTF8String:fn]);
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
        id<MTLTexture> rt = make_rt_w85(dev, 64, 64, MTLPixelFormatRGBA8Unorm);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:make_rpd_w85(rt, MTLClearColorMake(0,0,0,1))];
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
    run_comp_u32("cs_t4489_w85", 64, 16, 64, "4489_comp_la_mat2x2_det_inv_00");
    run_comp_u32("cs_t4490_w85", 64, 16, 64, "4490_comp_la_mat3x3_mul_01");
    run_comp_u32("cs_t4491_w85", 64, 16, 64, "4491_comp_la_mat4x4_mul_02");
    run_comp_u32("cs_t4492_w85", 64, 16, 64, "4492_comp_la_quat_mul_rot_03");
    run_comp_u32("cs_t4493_w85", 64, 16, 64, "4493_comp_la_quat_slerp_04");
    run_comp_u32("cs_t4494_w85", 64, 16, 64, "4494_comp_la_dft8_mag_05");
    run_comp_u32("cs_t4495_w85", 64, 16, 64, "4495_comp_la_fir_conv_5tap_06");
    run_comp_u32("cs_t4496_w85", 64, 16, 64, "4496_comp_la_gram_schmidt_3d_07");
    run_comp_u32("cs_t4497_w85", 64, 16, 64, "4497_comp_la_cubic_bezier_08");
    run_comp_u32("cs_t4498_w85", 64, 16, 64, "4498_comp_la_catmull_rom_09");
    run_comp_u32("cs_t4499_w85", 64, 16, 64, "4499_comp_la_complex_arith_10");
    run_comp_u32("cs_t4500_w85", 64, 16, 64, "4500_comp_la_homography_2d_11");
    run_comp_u32("cs_t4501_w85", 64, 16, 64, "4501_comp_la_mat2x2_det_inv_12");
    run_comp_u32("cs_t4502_w85", 64, 16, 64, "4502_comp_la_mat3x3_mul_13");
    run_comp_u32("cs_t4503_w85", 64, 16, 64, "4503_comp_la_mat4x4_mul_14");
    run_comp_u32("cs_t4504_w85", 64, 16, 64, "4504_comp_la_quat_mul_rot_15");
    run_comp_u32("cs_t4505_w85", 64, 16, 64, "4505_comp_la_quat_slerp_16");
    run_comp_u32("cs_t4506_w85", 64, 16, 64, "4506_comp_la_dft8_mag_17");
    run_comp_u32("cs_t4507_w85", 64, 16, 64, "4507_comp_la_fir_conv_5tap_18");
    run_comp_u32("cs_t4508_w85", 64, 16, 64, "4508_comp_la_gram_schmidt_3d_19");
    run_comp_u32("cs_t4509_w85", 64, 16, 64, "4509_comp_la_cubic_bezier_20");
    run_comp_u32("cs_t4510_w85", 64, 16, 64, "4510_comp_la_catmull_rom_21");
    run_comp_u32("cs_t4511_w85", 64, 16, 64, "4511_comp_la_complex_arith_22");
    run_comp_u32("cs_t4512_w85", 64, 16, 64, "4512_comp_la_homography_2d_23");
    run_comp_u32("cs_t4513_w85", 64, 16, 64, "4513_comp_la_mat2x2_det_inv_24");
    run_comp_u32("cs_t4514_w85", 64, 16, 64, "4514_comp_la_mat3x3_mul_25");
    run_comp_u32("cs_t4515_w85", 64, 16, 64, "4515_comp_la_mat4x4_mul_26");
    run_comp_u32("cs_t4516_w85", 64, 16, 64, "4516_comp_la_quat_mul_rot_27");
    run_comp_u32("cs_t4517_w85", 64, 16, 64, "4517_comp_la_quat_slerp_28");
    run_comp_u32("cs_t4518_w85", 64, 16, 64, "4518_comp_la_dft8_mag_29");
    run_comp_u32("cs_t4519_w85", 64, 16, 64, "4519_comp_la_fir_conv_5tap_30");
    run_comp_u32("cs_t4520_w85", 64, 16, 64, "4520_comp_la_gram_schmidt_3d_31");
    run_comp_u32("cs_t4521_w85", 64, 16, 64, "4521_comp_la_cubic_bezier_32");
    run_comp_u32("cs_t4522_w85", 64, 16, 64, "4522_comp_la_catmull_rom_33");
    run_comp_u32("cs_t4523_w85", 64, 16, 64, "4523_comp_la_complex_arith_34");
    run_comp_u32("cs_t4524_w85", 64, 16, 64, "4524_comp_la_homography_2d_35");
    run_comp_u32("cs_t4525_w85", 64, 16, 64, "4525_comp_la_mat2x2_det_inv_36");
    run_comp_u32("cs_t4526_w85", 64, 16, 64, "4526_comp_la_mat3x3_mul_37");
    run_comp_u32("cs_t4527_w85", 64, 16, 64, "4527_comp_la_mat4x4_mul_38");
    run_comp_u32("cs_t4528_w85", 64, 16, 64, "4528_comp_la_quat_mul_rot_39");
    run_comp_u32("cs_t4529_w85", 64, 16, 64, "4529_comp_la_quat_slerp_40");
    run_comp_u32("cs_t4530_w85", 64, 16, 64, "4530_comp_la_dft8_mag_41");
    run_comp_u32("cs_t4531_w85", 64, 16, 64, "4531_comp_la_fir_conv_5tap_42");
    run_comp_u32("cs_t4532_w85", 64, 16, 64, "4532_comp_la_gram_schmidt_3d_43");
    run_comp_u32("cs_t4533_w85", 64, 16, 64, "4533_comp_la_cubic_bezier_44");
    run_comp_u32("cs_t4534_w85", 64, 16, 64, "4534_comp_la_catmull_rom_45");
    run_comp_u32("cs_t4535_w85", 64, 16, 64, "4535_comp_la_complex_arith_46");
    run_comp_u32("cs_t4536_w85", 64, 16, 64, "4536_comp_la_homography_2d_47");
    run_comp_u32("cs_t4537_w85", 64, 16, 64, "4537_comp_la_mat2x2_det_inv_48");
    run_comp_u32("cs_t4538_w85", 64, 16, 64, "4538_comp_la_mat3x3_mul_49");
    run_comp_u32("cs_t4539_w85", 64, 16, 64, "4539_comp_la_mat4x4_mul_50");
    run_comp_u32("cs_t4540_w85", 64, 16, 64, "4540_comp_la_quat_mul_rot_51");
    run_comp_u32("cs_t4541_w85", 64, 16, 64, "4541_comp_la_quat_slerp_52");
    run_comp_u32("cs_t4542_w85", 64, 16, 64, "4542_comp_la_dft8_mag_53");
    run_comp_u32("cs_t4543_w85", 64, 16, 64, "4543_comp_la_fir_conv_5tap_54");
    run_comp_u32("cs_t4544_w85", 64, 16, 64, "4544_comp_la_gram_schmidt_3d_55");
    run_comp_u32("cs_t4545_w85", 64, 16, 64, "4545_comp_la_cubic_bezier_56");
    run_comp_u32("cs_t4546_w85", 64, 16, 64, "4546_comp_la_catmull_rom_57");
    run_comp_u32("cs_t4547_w85", 64, 16, 64, "4547_comp_la_complex_arith_58");
    run_comp_u32("cs_t4548_w85", 64, 16, 64, "4548_comp_la_homography_2d_59");
    run_comp_u32("cs_t4549_w85", 64, 16, 64, "4549_comp_la_mat2x2_det_inv_60");
    run_comp_u32("cs_t4550_w85", 64, 16, 64, "4550_comp_la_mat3x3_mul_61");
    run_comp_u32("cs_t4551_w85", 64, 16, 64, "4551_comp_la_mat4x4_mul_62");
    run_comp_u32("cs_t4552_w85", 64, 16, 64, "4552_comp_la_quat_mul_rot_63");
    run_comp_u32("cs_t4553_w85", 64, 16, 64, "4553_comp_la_quat_slerp_64");
    run_comp_u32("cs_t4554_w85", 64, 16, 64, "4554_comp_la_dft8_mag_65");
    run_comp_u32("cs_t4555_w85", 64, 16, 64, "4555_comp_la_fir_conv_5tap_66");
    run_comp_u32("cs_t4556_w85", 64, 16, 64, "4556_comp_la_gram_schmidt_3d_67");
    run_comp_u32("cs_t4557_w85", 64, 16, 64, "4557_comp_la_cubic_bezier_68");
    run_comp_u32("cs_t4558_w85", 64, 16, 64, "4558_comp_la_catmull_rom_69");
    run_comp_u32("cs_t4559_w85", 64, 16, 64, "4559_comp_la_complex_arith_70");
    run_comp_u32("cs_t4560_w85", 64, 16, 64, "4560_comp_la_homography_2d_71");
    run_comp_u32("cs_t4561_w85", 64, 16, 64, "4561_comp_la_mat2x2_det_inv_72");
    run_comp_u32("cs_t4562_w85", 64, 16, 64, "4562_comp_la_mat3x3_mul_73");
    run_comp_u32("cs_t4563_w85", 64, 16, 64, "4563_comp_la_mat4x4_mul_74");
    run_comp_u32("cs_t4564_w85", 64, 16, 64, "4564_comp_la_quat_mul_rot_75");
    run_comp_u32("cs_t4565_w85", 64, 16, 64, "4565_comp_la_quat_slerp_76");
    run_comp_u32("cs_t4566_w85", 64, 16, 64, "4566_comp_la_dft8_mag_77");
    run_comp_u32("cs_t4567_w85", 64, 16, 64, "4567_comp_la_fir_conv_5tap_78");
    run_comp_u32("cs_t4568_w85", 64, 16, 64, "4568_comp_la_gram_schmidt_3d_79");
    run_comp_u32("cs_t4569_w85", 64, 16, 64, "4569_comp_la_cubic_bezier_80");
    run_comp_u32("cs_t4570_w85", 64, 16, 64, "4570_comp_la_catmull_rom_81");
    run_comp_u32("cs_t4571_w85", 64, 16, 64, "4571_comp_la_complex_arith_82");
    run_comp_u32("cs_t4572_w85", 64, 16, 64, "4572_comp_la_homography_2d_83");
    run_comp_u32("cs_t4573_w85", 64, 16, 64, "4573_comp_la_mat2x2_det_inv_84");
    run_comp_u32("cs_t4574_w85", 64, 16, 64, "4574_comp_la_mat3x3_mul_85");
    run_comp_u32("cs_t4575_w85", 64, 16, 64, "4575_comp_la_mat4x4_mul_86");
    run_comp_u32("cs_t4576_w85", 64, 16, 64, "4576_comp_la_quat_mul_rot_87");
    run_comp_u32("cs_t4577_w85", 64, 16, 64, "4577_comp_la_quat_slerp_88");
    run_comp_u32("cs_t4578_w85", 64, 16, 64, "4578_comp_la_dft8_mag_89");
    run_comp_u32("cs_t4579_w85", 64, 16, 64, "4579_comp_la_fir_conv_5tap_90");
    run_comp_u32("cs_t4580_w85", 64, 16, 64, "4580_comp_la_gram_schmidt_3d_91");
    run_comp_u32("cs_t4581_w85", 64, 16, 64, "4581_comp_la_cubic_bezier_92");
    run_comp_u32("cs_t4582_w85", 64, 16, 64, "4582_comp_la_catmull_rom_93");
    run_comp_u32("cs_t4583_w85", 64, 16, 64, "4583_comp_la_complex_arith_94");
    run_comp_u32("cs_t4584_w85", 64, 16, 64, "4584_comp_la_homography_2d_95");
    run_comp_u32("cs_t4585_w85", 64, 16, 64, "4585_comp_la_mat2x2_det_inv_96");
    run_comp_u32("cs_t4586_w85", 64, 16, 64, "4586_comp_la_mat3x3_mul_97");
    run_comp_u32("cs_t4587_w85", 64, 16, 64, "4587_comp_la_mat4x4_mul_98");
    run_comp_u32("cs_t4588_w85", 64, 16, 64, "4588_comp_la_quat_mul_rot_99");
    }
}
