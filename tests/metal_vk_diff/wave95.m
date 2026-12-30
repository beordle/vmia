// Wave 95: Compressed Texture Formats (BC1-BC7, ETC2/EAC, ASTC 4x4..12x12 LDR/sRGB)
// Covers: replaceRegion, mip pyramids (down to 2x2 / 1x1 tail mips), padded bytesPerRow,
// sub-region updates, BLIT copy buf<->tex & tex->tex, sRGB<->UNORM views, 2DArray, Cube, Aniso.

static inline uint16_t w95_rgb565(uint32_t r5, uint32_t g6, uint32_t b5) {
    return (uint16_t)(((r5 & 31u) << 11) | ((g6 & 63u) << 5) | (b5 & 31u));
}

// BC1 8-byte block: if punchthrough=0 ensure c0 > c1 (4-color opaque); if punchthrough=1 ensure c0 <= c1 (3-color + transparent)
static void w95_make_bc1_block(uint8_t out[8], uint16_t c0, uint16_t c1, uint32_t idx, int punchthrough) {
    if (!punchthrough && c0 <= c1) { uint16_t t = c0; c0 = c1; c1 = t; if (c0 == c1) c0 = (uint16_t)(c1 + 1u); }
    if (punchthrough && c0 > c1) { uint16_t t = c0; c0 = c1; c1 = t; }
    out[0] = (uint8_t)(c0 & 0xFFu); out[1] = (uint8_t)(c0 >> 8);
    out[2] = (uint8_t)(c1 & 0xFFu); out[3] = (uint8_t)(c1 >> 8);
    out[4] = (uint8_t)(idx & 0xFFu); out[5] = (uint8_t)((idx >> 8) & 0xFFu);
    out[6] = (uint8_t)((idx >> 16) & 0xFFu); out[7] = (uint8_t)((idx >> 24) & 0xFFu);
}

// BC2 16-byte block: 64-bit explicit 4-bit alpha + 64-bit BC1 color
static void w95_make_bc2_block(uint8_t out[16], uint64_t alpha_bits, uint16_t c0, uint16_t c1, uint32_t idx) {
    for (int i = 0; i < 8; ++i) out[i] = (uint8_t)((alpha_bits >> (i * 8)) & 0xFFu);
    w95_make_bc1_block(out + 8, c0, c1, idx, 0);
}

// BC4 / BC3-alpha 8-byte interpolated block
static void w95_make_bc4_block(uint8_t out[8], uint8_t a0, uint8_t a1, uint64_t idx48) {
    out[0] = a0; out[1] = a1;
    for (int i = 0; i < 6; ++i) out[2 + i] = (uint8_t)((idx48 >> (i * 8)) & 0xFFu);
}

// BC3 16-byte block: BC4 alpha + BC1 color
static void w95_make_bc3_block(uint8_t out[16], uint8_t a0, uint8_t a1, uint64_t aidx, uint16_t c0, uint16_t c1, uint32_t cidx) {
    w95_make_bc4_block(out, a0, a1, aidx);
    w95_make_bc1_block(out + 8, c0, c1, cidx, 0);
}

// Bit writer helper for BC6H / BC7 (LSB-first)
static void w95_put_bits(uint8_t *buf, uint32_t bitpos, uint32_t nbits, uint64_t val) {
    for (uint32_t i = 0; i < nbits; ++i) {
        if ((val >> i) & 1ull) buf[(bitpos + i) >> 3] |= (uint8_t)(1u << ((bitpos + i) & 7u));
    }
}

// BC6H Mode 3 (5-bit mode = 0b00011, 1 subset, direct 10-bit endpoints R0,G0,B0,R1,G1,B1, 63-bit 4-bit indices)
// Layout per Khronos Data Format Spec:
// bits [4:0]   = 0b00011 (mode 3)
// bits [14:5]  = rw[9:0]
// bits [24:15] = gw[9:0]
// bits [34:25] = bw[9:0]
// bits [44:35] = rx[9:0]
// bits [54:45] = gx[9:0]
// bits [64:55] = bx[9:0]
// bits [127:65]= 63-bit index block (texel 0 has 3 bits [67:65], texels 1..15 have 4 bits each)
static void w95_make_bc6h_mode3(uint8_t out[16], uint32_t r0, uint32_t g0, uint32_t b0,
                                uint32_t r1, uint32_t g1, uint32_t b1, uint64_t idx63) {
    memset(out, 0, 16);
    w95_put_bits(out, 0, 5, 0x03u);
    w95_put_bits(out, 5, 10, r0 & 0x3FFu);
    w95_put_bits(out, 15, 10, g0 & 0x3FFu);
    w95_put_bits(out, 25, 10, b0 & 0x3FFu);
    w95_put_bits(out, 35, 10, r1 & 0x3FFu);
    w95_put_bits(out, 45, 10, g1 & 0x3FFu);
    w95_put_bits(out, 55, 10, b1 & 0x3FFu);
    w95_put_bits(out, 65, 63, idx63);
}

// BC7 Mode 6 (bits [6:0] = 0b1000000 = 0x40, 1 subset, 7-bit RGBA endpoints, 2 p-bits, 63-bit 4-bit indices)
// Layout: [6:0]=mode6, [13:7]=R0, [20:14]=R1, [27:21]=G0, [34:28]=G1, [41:35]=B0, [48:42]=B1,
//         [55:49]=A0, [62:56]=A1, [63]=P0, [64]=P1, [127:65]=63-bit indices (3b for t0, 4b for t1..15)
static void w95_make_bc7_mode6(uint8_t out[16],
                               uint8_t r0, uint8_t g0, uint8_t b0, uint8_t a0,
                               uint8_t r1, uint8_t g1, uint8_t b1, uint8_t a1,
                               uint64_t idx63) {
    memset(out, 0, 16);
    w95_put_bits(out, 0, 7, 0x40u);
    w95_put_bits(out, 7, 7, r0 >> 1);  w95_put_bits(out, 14, 7, r1 >> 1);
    w95_put_bits(out, 21, 7, g0 >> 1); w95_put_bits(out, 28, 7, g1 >> 1);
    w95_put_bits(out, 35, 7, b0 >> 1); w95_put_bits(out, 42, 7, b1 >> 1);
    w95_put_bits(out, 49, 7, a0 >> 1); w95_put_bits(out, 56, 7, a1 >> 1);
    w95_put_bits(out, 63, 1, r0 & 1u); w95_put_bits(out, 64, 1, r1 & 1u);
    w95_put_bits(out, 65, 63, idx63);
}

// ETC2 RGB8 / RGB8A1 8-byte block (big-endian bit order; differential mode diff=1, dR=dG=dB=0, no overflow)
static void w95_make_etc2_rgb_block(uint8_t out[8], uint8_t r5, uint8_t g5, uint8_t b5,
                                    uint8_t tbl0, uint8_t tbl1, uint8_t flip, uint8_t diff_or_opaque,
                                    uint16_t msb_bits, uint16_t lsb_bits) {
    out[0] = (uint8_t)(((r5 & 31u) << 3) | 0u);
    out[1] = (uint8_t)(((g5 & 31u) << 3) | 0u);
    out[2] = (uint8_t)(((b5 & 31u) << 3) | 0u);
    out[3] = (uint8_t)(((tbl0 & 7u) << 5) | ((tbl1 & 7u) << 2) | ((diff_or_opaque & 1u) << 1) | (flip & 1u));
    out[4] = (uint8_t)(msb_bits >> 8);
    out[5] = (uint8_t)(msb_bits & 0xFFu);
    out[6] = (uint8_t)(lsb_bits >> 8);
    out[7] = (uint8_t)(lsb_bits & 0xFFu);
}

// EAC 8-byte single-channel block (big-endian): base8, mult4, tbl4, 48-bit 3-bit indices
static void w95_make_eac_block(uint8_t out[8], uint8_t base, uint8_t mult, uint8_t tbl, uint64_t idx48) {
    out[0] = base;
    out[1] = (uint8_t)(((mult & 0xFu) << 4) | (tbl & 0xFu));
    out[2] = (uint8_t)((idx48 >> 40) & 0xFFu);
    out[3] = (uint8_t)((idx48 >> 32) & 0xFFu);
    out[4] = (uint8_t)((idx48 >> 24) & 0xFFu);
    out[5] = (uint8_t)((idx48 >> 16) & 0xFFu);
    out[6] = (uint8_t)((idx48 >> 8) & 0xFFu);
    out[7] = (uint8_t)(idx48 & 0xFFu);
}

// ASTC 16-byte Void-Extent constant-color block (valid for ALL 14 footprints 4x4..12x12, LDR & sRGB)
static void w95_make_astc_void_extent(uint8_t out[16], uint16_t r16, uint16_t g16, uint16_t b16, uint16_t a16) {
    out[0] = 0xFCu;
    out[1] = 0xFDu;
    out[2] = 0xFFu; out[3] = 0xFFu; out[4] = 0xFFu; out[5] = 0xFFu; out[6] = 0xFFu; out[7] = 0xFFu;
    out[8]  = (uint8_t)(r16 & 0xFFu); out[9]  = (uint8_t)(r16 >> 8);
    out[10] = (uint8_t)(g16 & 0xFFu); out[11] = (uint8_t)(g16 >> 8);
    out[12] = (uint8_t)(b16 & 0xFFu); out[13] = (uint8_t)(b16 >> 8);
    out[14] = (uint8_t)(a16 & 0xFFu); out[15] = (uint8_t)(a16 >> 8);
}

static void w95_fill_compressed(MTLPixelFormat fmt, uint8_t *dst, uint32_t w, uint32_t h,
                                uint32_t bw, uint32_t bh, uint32_t bbytes, uint32_t bpr, uint32_t seed) {
    uint32_t bx = (w + bw - 1u) / bw;
    uint32_t by = (h + bh - 1u) / bh;
    for (uint32_t y = 0; y < by; ++y) {
        for (uint32_t x = 0; x < bx; ++x) {
            uint8_t *blk = dst + (size_t)y * bpr + (size_t)x * bbytes;
            uint32_t k = x * 7u + y * 13u + seed * 29u;
            uint16_t c0 = w95_rgb565((k * 3u + 8u) & 31u, (k * 5u + 16u) & 63u, (k * 7u + 4u) & 31u);
            uint16_t c1 = w95_rgb565(((k * 11u + 2u) & 31u), ((k * 3u + 6u) & 63u), ((k * 9u + 20u) & 31u));
            uint32_t cidx = 0xE4B19C36u ^ (k * 0x01010101u);
            uint64_t aidx48 = (0x0123456789ABull ^ ((uint64_t)k * 0x001020304050ull)) & 0xFFFFFFFFFFFFull;
            switch (fmt) {
            case MTLPixelFormatBC1_RGBA:
            case MTLPixelFormatBC1_RGBA_sRGB:
                w95_make_bc1_block(blk, c0, c1, cidx, ((x + y + seed) & 1u) ? 1 : 0);
                break;
            case MTLPixelFormatBC2_RGBA:
            case MTLPixelFormatBC2_RGBA_sRGB:
                w95_make_bc2_block(blk, 0xFEDCBA9876543210ull ^ ((uint64_t)k * 0x1111111111111111ull), c0, c1, cidx);
                break;
            case MTLPixelFormatBC3_RGBA:
            case MTLPixelFormatBC3_RGBA_sRGB: {
                uint8_t a0 = (uint8_t)(200u + (k & 55u));
                uint8_t a1 = (uint8_t)(20u + ((k * 3u) & 63u));
                if ((x + y) & 1u) { uint8_t t = a0; a0 = a1; a1 = t; } // exercise both 8-alpha and 6-alpha modes
                w95_make_bc3_block(blk, a0, a1, aidx48, c0, c1, cidx);
                break;
            }
            case MTLPixelFormatBC4_RUnorm:
                w95_make_bc4_block(blk, (uint8_t)(220u - (k & 63u)), (uint8_t)(30u + (k & 63u)), aidx48);
                break;
            case MTLPixelFormatBC4_RSnorm:
                w95_make_bc4_block(blk, (uint8_t)(int8_t)(90 - (int)(k & 31u)), (uint8_t)(int8_t)(-80 + (int)(k & 31u)), aidx48);
                break;
            case MTLPixelFormatBC5_RGUnorm:
                w95_make_bc4_block(blk, (uint8_t)(240u - (k & 63u)), (uint8_t)(20u + (k & 63u)), aidx48);
                w95_make_bc4_block(blk + 8, (uint8_t)(40u + ((k * 5u) & 127u)), (uint8_t)(200u - ((k * 3u) & 63u)), aidx48 ^ 0x555555555555ull);
                break;
            case MTLPixelFormatBC5_RGSnorm:
                w95_make_bc4_block(blk, (uint8_t)(int8_t)(100 - (int)(k & 63u)), (uint8_t)(int8_t)(-90 + (int)(k & 63u)), aidx48);
                w95_make_bc4_block(blk + 8, (uint8_t)(int8_t)(-100 + (int)((k * 3u) & 63u)), (uint8_t)(int8_t)(85 - (int)(k & 31u)), aidx48 ^ 0xAAAAAAAAAAAAull);
                break;
            case MTLPixelFormatBC6H_RGBUfloat: {
                // Unsigned 10-bit endpoints (values around 0.25..4.0 in BC6H ufloat space)
                uint32_t r0 = 200u + ((k * 23u) & 511u), g0 = 150u + ((k * 31u) & 511u), b0 = 100u + ((k * 17u) & 511u);
                uint32_t r1 = 300u + ((k * 19u) & 511u), g1 = 250u + ((k * 13u) & 511u), b1 = 350u + ((k * 29u) & 511u);
                w95_make_bc6h_mode3(blk, r0, g0, b0, r1, g1, b1, 0x0F1E2D3C4B5A6978ull);
                break;
            }
            case MTLPixelFormatBC6H_RGBFloat: {
                // Signed 10-bit 2's complement endpoints (mix positive & negative HDR values)
                int32_t sr0 = (int32_t)((k & 1u) ? (180 + (k & 127u)) : -(180 + (k & 127u)));
                int32_t sg0 = (int32_t)((k & 2u) ? (140 + (k & 127u)) : -(140 + (k & 127u)));
                int32_t sb0 = (int32_t)(220 - (int32_t)(k & 127u));
                int32_t sr1 = -sr0 / 2, sg1 = -sg0 / 2, sb1 = (int32_t)(-(120 + (k & 63u)));
                w95_make_bc6h_mode3(blk, (uint32_t)sr0, (uint32_t)sg0, (uint32_t)sb0,
                                    (uint32_t)sr1, (uint32_t)sg1, (uint32_t)sb1, 0x123456789ABCDEF0ull);
                break;
            }
            case MTLPixelFormatBC7_RGBAUnorm:
            case MTLPixelFormatBC7_RGBAUnorm_sRGB:
                w95_make_bc7_mode6(blk,
                    (uint8_t)(40u + ((k * 17u) & 191u)), (uint8_t)(30u + ((k * 29u) & 191u)),
                    (uint8_t)(50u + ((k * 43u) & 191u)), (uint8_t)(160u + ((k * 13u) & 95u)),
                    (uint8_t)(220u - ((k * 11u) & 127u)), (uint8_t)(210u - ((k * 23u) & 127u)),
                    (uint8_t)(200u - ((k * 37u) & 127u)), (uint8_t)(240u - ((k * 7u) & 63u)),
                    0x0123456789ABCDEFull ^ ((uint64_t)k << 12));
                break;
            case MTLPixelFormatETC2_RGB8:
            case MTLPixelFormatETC2_RGB8_sRGB:
                w95_make_etc2_rgb_block(blk, (uint8_t)((k * 3u + 6u) & 31u), (uint8_t)((k * 5u + 10u) & 31u),
                                        (uint8_t)((k * 7u + 14u) & 31u), (uint8_t)(k & 7u), (uint8_t)((k + 3u) & 7u),
                                        (uint8_t)((x + y) & 1u), 1u, (uint16_t)(0xA55Au ^ (k * 0x131u)), (uint16_t)(0x3C69u ^ (k * 0x257u)));
                break;
            case MTLPixelFormatETC2_RGB8A1:
            case MTLPixelFormatETC2_RGB8A1_sRGB:
                // Exercise both opaque=1 and punchthrough opaque=0
                w95_make_etc2_rgb_block(blk, (uint8_t)((k * 5u + 4u) & 31u), (uint8_t)((k * 7u + 8u) & 31u),
                                        (uint8_t)((k * 9u + 12u) & 31u), (uint8_t)((k + 1u) & 7u), (uint8_t)((k + 4u) & 7u),
                                        (uint8_t)(x & 1u), (uint8_t)((x + y + seed) & 1u),
                                        (uint16_t)(0xF00Fu ^ (k * 0x111u)), (uint16_t)(0x55AAu ^ (k * 0x333u)));
                break;
            case MTLPixelFormatEAC_RGBA8:
            case MTLPixelFormatEAC_RGBA8_sRGB:
                w95_make_eac_block(blk, (uint8_t)(128u + ((k * 13u) & 95u)), (uint8_t)(2u + (k & 7u)), (uint8_t)(k & 15u), aidx48);
                w95_make_etc2_rgb_block(blk + 8, (uint8_t)((k * 3u + 5u) & 31u), (uint8_t)((k * 7u + 9u) & 31u),
                                        (uint8_t)((k * 11u + 3u) & 31u), (uint8_t)(k & 7u), (uint8_t)((k + 2u) & 7u),
                                        (uint8_t)(y & 1u), 1u, (uint16_t)(0xC33Cu ^ k), (uint16_t)(0x6996u ^ (k * 7u)));
                break;
            case MTLPixelFormatEAC_R11Unorm:
                w95_make_eac_block(blk, (uint8_t)(80u + ((k * 19u) & 127u)), (uint8_t)(3u + (k & 7u)), (uint8_t)(k & 15u), aidx48);
                break;
            case MTLPixelFormatEAC_R11Snorm:
                // Signed base in [-127..127] (avoid -128 per spec)
                w95_make_eac_block(blk, (uint8_t)(int8_t)(-60 + (int)((k * 17u) % 121u)), (uint8_t)(2u + (k & 7u)), (uint8_t)(k & 15u), aidx48);
                break;
            case MTLPixelFormatEAC_RG11Unorm:
                w95_make_eac_block(blk, (uint8_t)(60u + ((k * 17u) & 127u)), (uint8_t)(2u + (k & 7u)), (uint8_t)(k & 15u), aidx48);
                w95_make_eac_block(blk + 8, (uint8_t)(190u - ((k * 13u) & 127u)), (uint8_t)(4u + (k & 7u)), (uint8_t)((k + 5u) & 15u), aidx48 ^ 0x333333333333ull);
                break;
            case MTLPixelFormatEAC_RG11Snorm:
                w95_make_eac_block(blk, (uint8_t)(int8_t)(-70 + (int)((k * 13u) % 141u)), (uint8_t)(3u + (k & 7u)), (uint8_t)(k & 15u), aidx48);
                w95_make_eac_block(blk + 8, (uint8_t)(int8_t)(70 - (int)((k * 19u) % 141u)), (uint8_t)(2u + (k & 7u)), (uint8_t)((k + 7u) & 15u), aidx48 ^ 0x666666666666ull);
                break;
            default: {
                // ASTC LDR & sRGB (all 14 block footprints) via valid void-extent blocks
                uint16_t r16 = (uint16_t)(((x * 65535u) / (bx > 1 ? bx - 1u : 1u) + seed * 4096u) & 0xFFFFu);
                uint16_t g16 = (uint16_t)(((y * 65535u) / (by > 1 ? by - 1u : 1u) + seed * 8192u) & 0xFFFFu);
                uint16_t b16 = (uint16_t)((((x + y) * 32767u) / (bx + by > 1 ? bx + by - 1u : 1u) + seed * 12288u) & 0xFFFFu);
                uint16_t a16 = (uint16_t)(0x8000u + ((k * 4321u) & 0x7FFFu));
                w95_make_astc_void_extent(blk, r16, g16, b16, a16);
                break;
            }
            }
        }
    }
}

static void run_wave95_tests(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLLibrary> lib,
                             const char *out_dir, const char *w_filter) {
    (void)w_filter;
    @autoreleasepool {
    id<MTLRenderPipelineState> pso_2d     = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample2d", MTLPixelFormatRGBA8Unorm, nil, nil);
    id<MTLRenderPipelineState> pso_snorm  = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample2d_snorm", MTLPixelFormatRGBA8Unorm, nil, nil);
    id<MTLRenderPipelineState> pso_hdr    = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample2d_hdr", MTLPixelFormatRGBA8Unorm, nil, nil);
    id<MTLRenderPipelineState> pso_mip    = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample2d_mip_grid", MTLPixelFormatRGBA8Unorm, nil, nil);
    id<MTLRenderPipelineState> pso_grad   = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample2d_grad", MTLPixelFormatRGBA8Unorm, nil, nil);
    id<MTLRenderPipelineState> pso_arr    = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample2d_array", MTLPixelFormatRGBA8Unorm, nil, nil);
    id<MTLRenderPipelineState> pso_cube   = make_pso(dev, lib, @"vs_fullscreen", @"fs_w95_sample_cube", MTLPixelFormatRGBA8Unorm, nil, nil);
    if (!pso_2d || !pso_snorm || !pso_hdr || !pso_mip || !pso_grad || !pso_arr || !pso_cube) {
        fprintf(stderr, "[w95] missing wave95 shader pipeline\n");
        return;
    }

    MTLSamplerDescriptor *sd_near = [MTLSamplerDescriptor new];
    sd_near.minFilter = MTLSamplerMinMagFilterNearest; sd_near.magFilter = MTLSamplerMinMagFilterNearest;
    sd_near.mipFilter = MTLSamplerMipFilterNearest;
    sd_near.sAddressMode = MTLSamplerAddressModeClampToEdge; sd_near.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> smp_near = [dev newSamplerStateWithDescriptor:sd_near];

    MTLSamplerDescriptor *sd_lin = [MTLSamplerDescriptor new];
    sd_lin.minFilter = MTLSamplerMinMagFilterLinear; sd_lin.magFilter = MTLSamplerMinMagFilterLinear;
    sd_lin.mipFilter = MTLSamplerMipFilterLinear;
    sd_lin.sAddressMode = MTLSamplerAddressModeRepeat; sd_lin.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_lin = [dev newSamplerStateWithDescriptor:sd_lin];

    MTLSamplerDescriptor *sd_aniso = [MTLSamplerDescriptor new];
    sd_aniso.minFilter = MTLSamplerMinMagFilterLinear; sd_aniso.magFilter = MTLSamplerMinMagFilterLinear;
    sd_aniso.mipFilter = MTLSamplerMipFilterLinear; sd_aniso.maxAnisotropy = 8;
    sd_aniso.sAddressMode = MTLSamplerAddressModeRepeat; sd_aniso.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> smp_aniso = [dev newSamplerStateWithDescriptor:sd_aniso];

    void (^render_and_dump)(id<MTLRenderPipelineState>, id<MTLTexture>, id<MTLSamplerState>, const char *) =
        ^(id<MTLRenderPipelineState> pso, id<MTLTexture> tex, id<MTLSamplerState> smp, const char *name) {
        MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
        rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        rtd.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt = [dev newTextureWithDescriptor:rtd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso];
        [re setFragmentTexture:tex atIndex:0];
        [re setFragmentSamplerState:smp atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(rt, out_dir, name, 4);
    };

    // ---- Part 1: All 14 BC1-BC7 formats (nearest + linear sampling) ----
    struct FmtCase {
        const char *tag;
        MTLPixelFormat fmt;
        uint32_t bw, bh, bb;
        int mode; // 0=unorm/srgb, 1=snorm, 2=hdr
    };
    struct FmtCase bc_cases[] = {
        {"w95_01_bc1_rgba",        MTLPixelFormatBC1_RGBA,             4, 4,  8, 0},
        {"w95_02_bc1_rgba_srgb",   MTLPixelFormatBC1_RGBA_sRGB,        4, 4,  8, 0},
        {"w95_03_bc2_rgba",        MTLPixelFormatBC2_RGBA,             4, 4, 16, 0},
        {"w95_04_bc2_rgba_srgb",   MTLPixelFormatBC2_RGBA_sRGB,        4, 4, 16, 0},
        {"w95_05_bc3_rgba",        MTLPixelFormatBC3_RGBA,             4, 4, 16, 0},
        {"w95_06_bc3_rgba_srgb",   MTLPixelFormatBC3_RGBA_sRGB,        4, 4, 16, 0},
        {"w95_07_bc4_runorm",      MTLPixelFormatBC4_RUnorm,           4, 4,  8, 0},
        {"w95_08_bc4_rsnorm",      MTLPixelFormatBC4_RSnorm,           4, 4,  8, 1},
        {"w95_09_bc5_rgunorm",     MTLPixelFormatBC5_RGUnorm,          4, 4, 16, 0},
        {"w95_10_bc5_rgsnorm",     MTLPixelFormatBC5_RGSnorm,          4, 4, 16, 1},
        {"w95_11_bc6h_rgbufloat",  MTLPixelFormatBC6H_RGBUfloat,       4, 4, 16, 2},
        {"w95_12_bc6h_rgbfloat",   MTLPixelFormatBC6H_RGBFloat,        4, 4, 16, 2},
        {"w95_13_bc7_rgbaunorm",   MTLPixelFormatBC7_RGBAUnorm,        4, 4, 16, 0},
        {"w95_14_bc7_rgba_srgb",   MTLPixelFormatBC7_RGBAUnorm_sRGB,   4, 4, 16, 0},
    };
    for (size_t i = 0; i < sizeof(bc_cases) / sizeof(bc_cases[0]); ++i) {
        struct FmtCase c = bc_cases[i];
        uint32_t w = 32, h = 32;
        uint32_t bpr = ((w + c.bw - 1u) / c.bw) * c.bb;
        uint32_t sz = ((h + c.bh - 1u) / c.bh) * bpr;
        uint8_t *buf = calloc(1, sz);
        w95_fill_compressed(c.fmt, buf, w, h, c.bw, c.bh, c.bb, bpr, (uint32_t)(i + 1));
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf bytesPerRow:bpr];
        free(buf);
        id<MTLRenderPipelineState> pso = (c.mode == 1) ? pso_snorm : (c.mode == 2 ? pso_hdr : pso_2d);
        id<MTLSamplerState> smp = (c.fmt == MTLPixelFormatBC1_RGBA_sRGB || c.fmt == MTLPixelFormatBC3_RGBA_sRGB)
                                      ? smp_near : ((i & 1u) ? smp_lin : smp_near);
        render_and_dump(pso, tex, smp, c.tag);
    }

    // ---- Part 2: All 10 ETC2 / EAC formats ----
    struct FmtCase etc_cases[] = {
        {"w95_15_eac_r11_unorm",    MTLPixelFormatEAC_R11Unorm,        4, 4,  8, 0},
        {"w95_16_eac_r11_snorm",    MTLPixelFormatEAC_R11Snorm,        4, 4,  8, 1},
        {"w95_17_eac_rg11_unorm",   MTLPixelFormatEAC_RG11Unorm,       4, 4, 16, 0},
        {"w95_18_eac_rg11_snorm",   MTLPixelFormatEAC_RG11Snorm,       4, 4, 16, 1},
        {"w95_19_eac_rgba8",        MTLPixelFormatEAC_RGBA8,           4, 4, 16, 0},
        {"w95_20_eac_rgba8_srgb",   MTLPixelFormatEAC_RGBA8_sRGB,      4, 4, 16, 0},
        {"w95_21_etc2_rgb8",        MTLPixelFormatETC2_RGB8,           4, 4,  8, 0},
        {"w95_22_etc2_rgb8_srgb",   MTLPixelFormatETC2_RGB8_sRGB,      4, 4,  8, 0},
        {"w95_23_etc2_rgb8a1",      MTLPixelFormatETC2_RGB8A1,         4, 4,  8, 0},
        {"w95_24_etc2_rgb8a1_srgb", MTLPixelFormatETC2_RGB8A1_sRGB,    4, 4,  8, 0},
    };
    for (size_t i = 0; i < sizeof(etc_cases) / sizeof(etc_cases[0]); ++i) {
        struct FmtCase c = etc_cases[i];
        uint32_t w = 32, h = 32;
        uint32_t bpr = ((w + c.bw - 1u) / c.bw) * c.bb;
        uint32_t sz = ((h + c.bh - 1u) / c.bh) * bpr;
        uint8_t *buf = calloc(1, sz);
        w95_fill_compressed(c.fmt, buf, w, h, c.bw, c.bh, c.bb, bpr, (uint32_t)(i + 21));
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf bytesPerRow:bpr];
        free(buf);
        id<MTLRenderPipelineState> pso = (c.mode == 1) ? pso_snorm : pso_2d;
        render_and_dump(pso, tex, (i & 1u) ? smp_lin : smp_near, c.tag);
    }

    // ---- Part 3: ASTC LDR & sRGB across all 14 block footprints (4x4..12x12) ----
    struct FmtCase astc_cases[] = {
        {"w95_25_astc_4x4_ldr",    MTLPixelFormatASTC_4x4_LDR,    4,  4, 16, 0},
        {"w95_26_astc_4x4_srgb",   MTLPixelFormatASTC_4x4_sRGB,   4,  4, 16, 0},
        {"w95_27_astc_5x4_ldr",    MTLPixelFormatASTC_5x4_LDR,    5,  4, 16, 0},
        {"w95_28_astc_5x5_ldr",    MTLPixelFormatASTC_5x5_LDR,    5,  5, 16, 0},
        {"w95_29_astc_6x5_ldr",    MTLPixelFormatASTC_6x5_LDR,    6,  5, 16, 0},
        {"w95_30_astc_6x6_ldr",    MTLPixelFormatASTC_6x6_LDR,    6,  6, 16, 0},
        {"w95_31_astc_6x6_srgb",   MTLPixelFormatASTC_6x6_sRGB,   6,  6, 16, 0},
        {"w95_32_astc_8x5_ldr",    MTLPixelFormatASTC_8x5_LDR,    8,  5, 16, 0},
        {"w95_33_astc_8x6_ldr",    MTLPixelFormatASTC_8x6_LDR,    8,  6, 16, 0},
        {"w95_34_astc_8x8_ldr",    MTLPixelFormatASTC_8x8_LDR,    8,  8, 16, 0},
        {"w95_35_astc_8x8_srgb",   MTLPixelFormatASTC_8x8_sRGB,   8,  8, 16, 0},
        {"w95_36_astc_10x5_ldr",   MTLPixelFormatASTC_10x5_LDR,  10,  5, 16, 0},
        {"w95_37_astc_10x6_ldr",   MTLPixelFormatASTC_10x6_LDR,  10,  6, 16, 0},
        {"w95_38_astc_10x8_ldr",   MTLPixelFormatASTC_10x8_LDR,  10,  8, 16, 0},
        {"w95_39_astc_10x10_ldr",  MTLPixelFormatASTC_10x10_LDR, 10, 10, 16, 0},
        {"w95_40_astc_12x10_ldr",  MTLPixelFormatASTC_12x10_LDR, 12, 10, 16, 0},
        {"w95_41_astc_12x12_ldr",  MTLPixelFormatASTC_12x12_LDR, 12, 12, 16, 0},
        {"w95_42_astc_12x12_srgb", MTLPixelFormatASTC_12x12_sRGB,12, 12, 16, 0},
    };
    for (size_t i = 0; i < sizeof(astc_cases) / sizeof(astc_cases[0]); ++i) {
        struct FmtCase c = astc_cases[i];
        uint32_t w = 48, h = 48; // exercises both exact multiples and non-multiples (e.g. 48/5, 48/10)!
        uint32_t bpr = ((w + c.bw - 1u) / c.bw) * c.bb;
        uint32_t sz = ((h + c.bh - 1u) / c.bh) * bpr;
        uint8_t *buf = calloc(1, sz);
        w95_fill_compressed(c.fmt, buf, w, h, c.bw, c.bh, c.bb, bpr, (uint32_t)(i + 41));
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf bytesPerRow:bpr];
        free(buf);
        render_and_dump(pso_2d, tex, smp_near, c.tag);
    }

    // ---- Part 4: Full Mipmap Pyramids (32x32 -> 16 -> 8 -> 4 -> 2 -> 1 tail mips!) ----
    struct FmtCase mip_cases[] = {
        {"w95_43_mip_bc1_rgba",    MTLPixelFormatBC1_RGBA,       4, 4,  8, 0},
        {"w95_44_mip_bc3_rgba",    MTLPixelFormatBC3_RGBA,       4, 4, 16, 0},
        {"w95_45_mip_bc7_unorm",   MTLPixelFormatBC7_RGBAUnorm,  4, 4, 16, 0},
        {"w95_46_mip_etc2_rgb8",   MTLPixelFormatETC2_RGB8,      4, 4,  8, 0},
        {"w95_47_mip_astc_4x4",    MTLPixelFormatASTC_4x4_LDR,   4, 4, 16, 0},
        {"w95_48_mip_astc_8x8",    MTLPixelFormatASTC_8x8_LDR,   8, 8, 16, 0},
    };
    for (size_t i = 0; i < sizeof(mip_cases) / sizeof(mip_cases[0]); ++i) {
        struct FmtCase c = mip_cases[i];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt width:32 height:32 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (uint32_t lv = 0; lv < 6; ++lv) {
            uint32_t mw = (32u >> lv) ? (32u >> lv) : 1u;
            uint32_t mh = (32u >> lv) ? (32u >> lv) : 1u;
            uint32_t bpr = ((mw + c.bw - 1u) / c.bw) * c.bb;
            uint32_t sz = ((mh + c.bh - 1u) / c.bh) * bpr;
            uint8_t *buf = calloc(1, sz);
            w95_fill_compressed(c.fmt, buf, mw, mh, c.bw, c.bh, c.bb, bpr, (uint32_t)(i * 10 + lv + 1));
            [tex replaceRegion:MTLRegionMake2D(0, 0, mw, mh) mipmapLevel:lv withBytes:buf bytesPerRow:bpr];
            free(buf);
        }
        render_and_dump(pso_mip, tex, smp_near, c.tag);
    }

    // ---- Part 5: Padded bytesPerRow + Subregion replaceRegion & BLIT_COPY_BUF_TO_TEX ----
    struct FmtCase blit_cases[] = {
        {"w95_49_blit_b2t_bc1_padded",   MTLPixelFormatBC1_RGBA,       4, 4,  8, 0},
        {"w95_50_blit_b2t_bc7_padded",   MTLPixelFormatBC7_RGBAUnorm,  4, 4, 16, 0},
        {"w95_51_blit_b2t_etc2_padded",  MTLPixelFormatETC2_RGB8,      4, 4,  8, 0},
        {"w95_52_blit_b2t_astc4_padded", MTLPixelFormatASTC_4x4_LDR,   4, 4, 16, 0},
    };
    for (size_t i = 0; i < sizeof(blit_cases) / sizeof(blit_cases[0]); ++i) {
        struct FmtCase c = blit_cases[i];
        uint32_t w = 32, h = 32;
        uint32_t padded_bpr = 256u; // padded well past tight row!
        uint32_t by = (h + c.bh - 1u) / c.bh;
        uint32_t buf_sz = 64u + by * padded_bpr; // non-zero buffer offset 64!
        id<MTLBuffer> sb = [dev newBufferWithLength:buf_sz options:MTLResourceStorageModeShared];
        memset(sb.contents, 0xA5, buf_sz);
        w95_fill_compressed(c.fmt, (uint8_t *)sb.contents + 64u, w, h, c.bw, c.bh, c.bb, padded_bpr, (uint32_t)(i + 71));

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromBuffer:sb sourceOffset:64 sourceBytesPerRow:padded_bpr sourceBytesPerImage:by * padded_bpr
                sourceSize:MTLSizeMake(w, h, 1) toTexture:tex destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [be endEncoding];
        [cb commit]; [cb waitUntilCompleted];

        // Subregion replaceRegion at block-aligned (8, 8, 16x16) with padded bpr = 128
        uint32_t sub_bpr = 128u;
        uint32_t sub_by = (16u + c.bh - 1u) / c.bh;
        uint8_t *sub = calloc(1, sub_by * sub_bpr);
        w95_fill_compressed(c.fmt, sub, 16, 16, c.bw, c.bh, c.bb, sub_bpr, (uint32_t)(i + 91));
        [tex replaceRegion:MTLRegionMake2D(8, 8, 16, 16) mipmapLevel:0 withBytes:sub bytesPerRow:sub_bpr];
        free(sub);

        render_and_dump(pso_2d, tex, smp_near, c.tag);
    }

    // ---- Part 6: BLIT_COPY_TEX_TO_TEX & BLIT_COPY_TEX_TO_BUF raw byte roundtrip ----
    struct FmtCase copy_cases[] = {
        {"w95_53_t2t_bc1",      MTLPixelFormatBC1_RGBA,       4, 4,  8, 0},
        {"w95_54_t2t_bc7",      MTLPixelFormatBC7_RGBAUnorm,  4, 4, 16, 0},
        {"w95_55_t2t_astc4x4",  MTLPixelFormatASTC_4x4_LDR,   4, 4, 16, 0},
        {"w95_56_t2t_etc2",     MTLPixelFormatETC2_RGB8,      4, 4,  8, 0},
    };
    for (size_t i = 0; i < sizeof(copy_cases) / sizeof(copy_cases[0]); ++i) {
        struct FmtCase c = copy_cases[i];
        uint32_t w = 32, h = 32;
        uint32_t bpr = ((w + c.bw - 1u) / c.bw) * c.bb;
        uint32_t by = (h + c.bh - 1u) / c.bh;
        uint8_t *buf = calloc(1, by * bpr);
        w95_fill_compressed(c.fmt, buf, w, h, c.bw, c.bh, c.bb, bpr, (uint32_t)(i + 111));
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> src = [dev newTextureWithDescriptor:td];
        id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
        [src replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf bytesPerRow:bpr];

        uint32_t out_bpr = 256u;
        id<MTLBuffer> rb = [dev newBufferWithLength:by * out_bpr options:MTLResourceStorageModeShared];
        memset(rb.contents, 0, by * out_bpr);

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
        [be copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(w,h,1)
                  toTexture:dst destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [be copyFromTexture:dst sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(w,h,1)
                   toBuffer:rb destinationOffset:0 destinationBytesPerRow:out_bpr destinationBytesPerImage:by * out_bpr];
        [be endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        render_and_dump(pso_2d, dst, smp_near, c.tag);

        // Verify tex->buf roundtrip matches original compressed bytes bit-for-bit!
        char rname[64];
        snprintf(rname, sizeof(rname), "w95_%zu_t2b_raw", 57 + i);
        uint32_t u32_cnt = (by * out_bpr) / 4u;
        dump_buf_u32(out_dir, rname, rb, u32_cnt);
        free(buf);
    }

    // ---- Part 7: sRGB <-> UNORM Texture Views on Compressed Formats ----
    struct ViewCase {
        const char *tag;
        MTLPixelFormat base_fmt;
        MTLPixelFormat view_fmt;
        uint32_t bw, bh, bb;
    };
    struct ViewCase view_cases[] = {
        {"w95_61_view_bc1_to_srgb",   MTLPixelFormatBC1_RGBA,           MTLPixelFormatBC1_RGBA_sRGB,       4, 4,  8},
        {"w95_62_view_bc7_to_srgb",   MTLPixelFormatBC7_RGBAUnorm,      MTLPixelFormatBC7_RGBAUnorm_sRGB,  4, 4, 16},
        {"w95_63_view_etc2_to_srgb",  MTLPixelFormatETC2_RGB8,          MTLPixelFormatETC2_RGB8_sRGB,      4, 4,  8},
        {"w95_64_view_astc4_to_srgb", MTLPixelFormatASTC_4x4_LDR,       MTLPixelFormatASTC_4x4_sRGB,       4, 4, 16},
    };
    for (size_t i = 0; i < sizeof(view_cases) / sizeof(view_cases[0]); ++i) {
        struct ViewCase vc = view_cases[i];
        uint32_t w = 32, h = 32;
        uint32_t bpr = ((w + vc.bw - 1u) / vc.bw) * vc.bb;
        uint32_t sz = ((h + vc.bh - 1u) / vc.bh) * bpr;
        uint8_t *buf = calloc(1, sz);
        w95_fill_compressed(vc.base_fmt, buf, w, h, vc.bw, vc.bh, vc.bb, bpr, (uint32_t)(i + 131));
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:vc.base_fmt width:w height:h mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> base = [dev newTextureWithDescriptor:td];
        [base replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf bytesPerRow:bpr];
        free(buf);
        id<MTLTexture> view = [base newTextureViewWithPixelFormat:vc.view_fmt];
        render_and_dump(pso_2d, view, smp_near, vc.tag);
    }

    // ---- Part 8: Compressed 2DArray (4 slices) & Cube (6 faces) ----
    {
        struct FmtCase arr_cases[] = {
            {"w95_65_arr_bc3",     MTLPixelFormatBC3_RGBA,      4, 4, 16, 0},
            {"w95_66_arr_astc4x4", MTLPixelFormatASTC_4x4_LDR,  4, 4, 16, 0},
        };
        for (size_t i = 0; i < 2; ++i) {
            struct FmtCase c = arr_cases[i];
            uint32_t w = 16, h = 16;
            uint32_t bpr = ((w + c.bw - 1u) / c.bw) * c.bb;
            uint32_t sz = ((h + c.bh - 1u) / c.bh) * bpr;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.fmt width:w height:h mipmapped:NO];
            td.textureType = MTLTextureType2DArray; td.arrayLength = 4;
            td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t *buf = calloc(1, sz);
            for (uint32_t sl = 0; sl < 4; ++sl) {
                w95_fill_compressed(c.fmt, buf, w, h, c.bw, c.bh, c.bb, bpr, (uint32_t)(i * 20 + sl + 151));
                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 slice:sl withBytes:buf bytesPerRow:bpr bytesPerImage:sz];
            }
            free(buf);
            render_and_dump(pso_arr, tex, smp_near, c.tag);
        }

        struct FmtCase cube_cases[] = {
            {"w95_67_cube_bc1", MTLPixelFormatBC1_RGBA,      4, 4,  8, 0},
            {"w95_68_cube_bc7", MTLPixelFormatBC7_RGBAUnorm, 4, 4, 16, 0},
        };
        for (size_t i = 0; i < 2; ++i) {
            struct FmtCase c = cube_cases[i];
            uint32_t w = 16, h = 16;
            uint32_t bpr = ((w + c.bw - 1u) / c.bw) * c.bb;
            uint32_t sz = ((h + c.bh - 1u) / c.bh) * bpr;
            MTLTextureDescriptor *td = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:c.fmt size:w mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
            uint8_t *buf = calloc(1, sz);
            for (uint32_t f = 0; f < 6; ++f) {
                w95_fill_compressed(c.fmt, buf, w, h, c.bw, c.bh, c.bb, bpr, (uint32_t)(i * 30 + f + 171));
                [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 slice:f withBytes:buf bytesPerRow:bpr bytesPerImage:sz];
            }
            free(buf);
            render_and_dump(pso_cube, tex, smp_near, c.tag);
        }
    }

    // ---- Part 9: Anisotropic + Gradient Sampling on Mipmapped BC7 ----
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm width:32 height:32 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        for (uint32_t lv = 0; lv < 6; ++lv) {
            uint32_t mw = (32u >> lv) ? (32u >> lv) : 1u;
            uint32_t bpr = ((mw + 3u) / 4u) * 16u;
            uint32_t sz = ((mw + 3u) / 4u) * bpr;
            uint8_t *buf = calloc(1, sz);
            w95_fill_compressed(MTLPixelFormatBC7_RGBAUnorm, buf, mw, mw, 4, 4, 16, bpr, 200u + lv);
            [tex replaceRegion:MTLRegionMake2D(0, 0, mw, mw) mipmapLevel:lv withBytes:buf bytesPerRow:bpr];
            free(buf);
        }
        render_and_dump(pso_grad, tex, smp_aniso, "w95_69_bc7_aniso_grad");
    }
    }
}
