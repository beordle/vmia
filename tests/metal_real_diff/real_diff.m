// tests/metal_real_diff/real_diff.m
// Real-world Apple GPU Framework Differential Suite:
// Runs unmodified Apple system frameworks (CoreImage, MetalPerformanceShaders,
// SceneKit, QuartzCore/CARenderer) on real Apple Silicon vs Linux VMIA Vulkan,
// dumping RGBA8 / f32 outputs for pixel-accurate differential verification.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreImage/CoreImage.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <SceneKit/SceneKit.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static FILE *g_manifest = NULL;

static void write_raw(const char *dir, const char *name, const void *data, size_t bytes, const char *fmt) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.bin", dir, name);
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(data, 1, bytes, f);
        fclose(f);
    }
    if (g_manifest) {
        fprintf(g_manifest, "%s %s %zu\n", name, fmt, bytes);
        fflush(g_manifest);
    }
}

static void dump_tex_rgba8(const char *dir, const char *name, id<MTLTexture> tex, NSUInteger w, NSUInteger h) {
    size_t sz = w * h * 4;
    uint8_t *buf = (uint8_t *)calloc(1, sz);
    [tex getBytes:buf bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    write_raw(dir, name, buf, sz, "u8x4");
    free(buf);
}

static id<MTLTexture> make_rgba8_tex(id<MTLDevice> dev, NSUInteger w, NSUInteger h, MTLTextureUsage usage) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    td.usage = usage;
    td.storageMode = MTLStorageModeShared;
    return [dev newTextureWithDescriptor:td];
}

static void fill_test_pattern(id<MTLTexture> tex, NSUInteger w, NSUInteger h) {
    uint8_t *px = (uint8_t *)calloc(1, w * h * 4);
    for (NSUInteger y = 0; y < h; ++y) {
        for (NSUInteger x = 0; x < w; ++x) {
            NSUInteger o = (y * w + x) * 4;
            float fx = (float)x / (float)(w - 1);
            float fy = (float)y / (float)(h - 1);
            int chk = (((x / 8) + (y / 8)) & 1);
            float cx = fx - 0.5f, cy = fy - 0.5f;
            float d = sqrtf(cx * cx + cy * cy);
            if (d < 0.28f) {
                px[o + 0] = (uint8_t)(235.0f * (1.0f - d * 2.0f) + 20.0f);
                px[o + 1] = (uint8_t)(160.0f * fx + 60.0f);
                px[o + 2] = (uint8_t)(60.0f + 160.0f * fy);
                px[o + 3] = 255;
            } else {
                px[o + 0] = chk ? (uint8_t)(40 + fx * 180) : (uint8_t)(25 + fy * 80);
                px[o + 1] = chk ? (uint8_t)(60 + fy * 160) : (uint8_t)(180 - fx * 100);
                px[o + 2] = chk ? (uint8_t)(210 - fx * 120) : (uint8_t)(70 + fy * 140);
                px[o + 3] = 255;
            }
        }
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:px bytesPerRow:w * 4];
    free(px);
}

// =========================================================================
// Suite 1: Apple CoreImage (CIContext + real system CIFilter Metallib graph)
// =========================================================================
static void run_coreimage_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 1: CoreImage ===\n");
    const NSUInteger W = 64, H = 64;
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CIContext *ctx = [CIContext contextWithMTLDevice:dev options:@{
        kCIContextWorkingColorSpace: (__bridge id)cs,
        kCIContextOutputColorSpace: (__bridge id)cs,
        kCIContextUseSoftwareRenderer: @NO,
    }];
    id<MTLTexture> srcTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(srcTex, W, H);
    CIImage *srcImg = [[CIImage alloc] initWithMTLTexture:srcTex options:@{kCIImageColorSpace: (__bridge id)cs}];
    id<MTLTexture> dstTex = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    void (^renderCI)(const char *, CIImage *) = ^(const char *name, CIImage *img) {
        if (!img) { fprintf(stderr, "[real_diff] WARN: nil CIImage for %s\n", name); return; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ctx render:img toMTLTexture:dstTex commandBuffer:cb bounds:CGRectMake(0, 0, W, H) colorSpace:cs];
        [cb commit];
        [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, name, dstTex, W, H);
    };

    // 1. Identity passthrough
    renderCI("ci_01_identity", srcImg);

    // 2. CISepiaTone
    {
        CIFilter *f = [CIFilter filterWithName:@"CISepiaTone"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:@0.85 forKey:kCIInputIntensityKey];
        renderCI("ci_02_sepia", f.outputImage);
    }
    // 3. CIGaussianBlur
    {
        CIFilter *f = [CIFilter filterWithName:@"CIGaussianBlur"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f setValue:@3.0 forKey:kCIInputRadiusKey];
        renderCI("ci_03_gaussian_blur", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 4. CIColorControls
    {
        CIFilter *f = [CIFilter filterWithName:@"CIColorControls"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:@1.4 forKey:kCIInputSaturationKey];
        [f setValue:@0.1 forKey:kCIInputBrightnessKey];
        [f setValue:@1.25 forKey:kCIInputContrastKey];
        renderCI("ci_04_color_controls", f.outputImage);
    }
    // 5. CIColorInvert
    {
        CIFilter *f = [CIFilter filterWithName:@"CIColorInvert"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        renderCI("ci_05_color_invert", f.outputImage);
    }
    // 6. CIHueAdjust
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHueAdjust"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:@1.57 forKey:kCIInputAngleKey];
        renderCI("ci_06_hue_adjust", f.outputImage);
    }
    // 7. CIGammaAdjust
    {
        CIFilter *f = [CIFilter filterWithName:@"CIGammaAdjust"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:@1.8 forKey:@"inputPower"];
        renderCI("ci_07_gamma_adjust", f.outputImage);
    }
    // 8. CIVignette
    {
        CIFilter *f = [CIFilter filterWithName:@"CIVignette"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:@1.5 forKey:kCIInputIntensityKey];
        [f setValue:@2.0 forKey:kCIInputRadiusKey];
        renderCI("ci_08_vignette", f.outputImage);
    }
    // 9. CIPixellate
    {
        CIFilter *f = [CIFilter filterWithName:@"CIPixellate"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:@8.0 forKey:kCIInputScaleKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        renderCI("ci_09_pixellate", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 10. CIConvolution3X3 (Sharpen)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIConvolution3X3"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        CGFloat w9[9] = {0, -1, 0, -1, 5, -1, 0, -1, 0};
        [f setValue:[CIVector vectorWithValues:w9 count:9] forKey:@"inputWeights"];
        [f setValue:@0.0 forKey:@"inputBias"];
        renderCI("ci_10_conv3x3_sharpen", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 11. CIBloom
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBloom"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f setValue:@4.0 forKey:kCIInputRadiusKey];
        [f setValue:@0.8 forKey:kCIInputIntensityKey];
        renderCI("ci_11_bloom", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 12. CILinearGradient + CIMultiplyBlendMode composite
    {
        CIFilter *g = [CIFilter filterWithName:@"CILinearGradient"];
        [g setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputPoint0"];
        [g setValue:[CIVector vectorWithX:64 Y:64] forKey:@"inputPoint1"];
        [g setValue:[CIColor colorWithRed:1.0 green:0.3 blue:0.2 alpha:1.0] forKey:@"inputColor0"];
        [g setValue:[CIColor colorWithRed:0.2 green:0.6 blue:1.0 alpha:1.0] forKey:@"inputColor1"];
        CIFilter *m = [CIFilter filterWithName:@"CIMultiplyBlendMode"];
        [m setValue:srcImg forKey:kCIInputImageKey];
        [m setValue:[g.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)] forKey:kCIInputBackgroundImageKey];
        renderCI("ci_12_grad_multiply", m.outputImage);
    }
    // 13. CIAffineTransform (rotation + scale)
    {
        CGAffineTransform tr = CGAffineTransformIdentity;
        tr = CGAffineTransformTranslate(tr, 32, 32);
        tr = CGAffineTransformRotate(tr, 0.45);
        tr = CGAffineTransformScale(tr, 0.85, 0.85);
        tr = CGAffineTransformTranslate(tr, -32, -32);
        CIImage *xf = [[srcImg imageByClampingToExtent] imageByApplyingTransform:tr];
        renderCI("ci_13_affine_rotate", [xf imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 14. CIUnsharpMask
    {
        CIFilter *f = [CIFilter filterWithName:@"CIUnsharpMask"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f setValue:@2.5 forKey:kCIInputRadiusKey];
        [f setValue:@0.9 forKey:kCIInputIntensityKey];
        renderCI("ci_14_unsharp_mask", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 15. Multi-pass chain: GaussianBlur -> SepiaTone -> Vignette
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIGaussianBlur"];
        [f1 setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f1 setValue:@2.0 forKey:kCIInputRadiusKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CISepiaTone"];
        [f2 setValue:[f1.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)] forKey:kCIInputImageKey];
        [f2 setValue:@0.75 forKey:kCIInputIntensityKey];
        CIFilter *f3 = [CIFilter filterWithName:@"CIVignette"];
        [f3 setValue:f2.outputImage forKey:kCIInputImageKey];
        [f3 setValue:@1.4 forKey:kCIInputIntensityKey];
        [f3 setValue:@1.8 forKey:kCIInputRadiusKey];
        renderCI("ci_15_chain_blur_sepia_vig", f3.outputImage);
    }
    // 16. Multi-pass chain: SharpenLuminance -> Bloom -> ColorControls
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CISharpenLuminance"];
        [f1 setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f1 setValue:@0.8 forKey:kCIInputSharpnessKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIBloom"];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        [f2 setValue:@3.0 forKey:kCIInputRadiusKey];
        [f2 setValue:@0.6 forKey:kCIInputIntensityKey];
        CIFilter *f3 = [CIFilter filterWithName:@"CIColorControls"];
        [f3 setValue:[f2.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)] forKey:kCIInputImageKey];
        [f3 setValue:@1.25 forKey:kCIInputSaturationKey];
        [f3 setValue:@1.15 forKey:kCIInputContrastKey];
        renderCI("ci_16_chain_sharp_bloom_cc", f3.outputImage);
    }
    // 17. Multi-pass chain: CIEdges -> ColorInvert -> ColorMonochrome
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIEdges"];
        [f1 setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f1 setValue:@2.5 forKey:kCIInputIntensityKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIColorInvert"];
        [f2 setValue:[f1.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)] forKey:kCIInputImageKey];
        CIFilter *f3 = [CIFilter filterWithName:@"CIColorMonochrome"];
        [f3 setValue:f2.outputImage forKey:kCIInputImageKey];
        [f3 setValue:[CIColor colorWithRed:0.3 green:0.7 blue:0.95 alpha:1.0] forKey:kCIInputColorKey];
        [f3 setValue:@0.85 forKey:kCIInputIntensityKey];
        renderCI("ci_17_chain_edges_inv_mono", f3.outputImage);
    }
    // 18. Color space tone curve: sRGB -> Linear -> sRGB roundtrip
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CISRGBToneCurveToLinear"];
        [f1 setValue:srcImg forKey:kCIInputImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CILinearToSRGBToneCurve"];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        renderCI("ci_18_srgb_linear_roundtrip", f2.outputImage);
    }
    // 19. CIColorMatrix (4x4 affine color transform + bias)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIColorMatrix"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:0.7 Y:0.3 Z:0.0 W:0.0] forKey:@"inputRVector"];
        [f setValue:[CIVector vectorWithX:0.1 Y:0.8 Z:0.1 W:0.0] forKey:@"inputGVector"];
        [f setValue:[CIVector vectorWithX:0.0 Y:0.2 Z:0.9 W:0.0] forKey:@"inputBVector"];
        [f setValue:[CIVector vectorWithX:0.05 Y:-0.02 Z:0.08 W:0.0] forKey:@"inputBiasVector"];
        renderCI("ci_19_color_matrix", f.outputImage);
    }
    // 20. CIColorPosterize
    {
        CIFilter *f = [CIFilter filterWithName:@"CIColorPosterize"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:@6.0 forKey:@"inputLevels"];
        renderCI("ci_20_color_posterize", f.outputImage);
    }
    // 21. CIExposureAdjust + CIVibrance
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIExposureAdjust"];
        [f1 setValue:srcImg forKey:kCIInputImageKey];
        [f1 setValue:@0.65 forKey:kCIInputEVKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIVibrance"];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        [f2 setValue:@0.75 forKey:@"inputAmount"];
        renderCI("ci_21_exposure_vibrance", f2.outputImage);
    }
    // 22. CITemperatureAndTint
    {
        CIFilter *f = [CIFilter filterWithName:@"CITemperatureAndTint"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:6500 Y:0] forKey:@"inputNeutral"];
        [f setValue:[CIVector vectorWithX:4200 Y:15] forKey:@"inputTargetNeutral"];
        renderCI("ci_22_temperature_tint", f.outputImage);
    }
    // 23. CIFalseColor
    {
        CIFilter *f = [CIFilter filterWithName:@"CIFalseColor"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:[CIColor colorWithRed:0.10 green:0.05 blue:0.35 alpha:1.0] forKey:@"inputColor0"];
        [f setValue:[CIColor colorWithRed:0.98 green:0.85 blue:0.25 alpha:1.0] forKey:@"inputColor1"];
        renderCI("ci_23_false_color", f.outputImage);
    }
    // 24. CIConvolution5X5 (Emboss / Edge-enhance)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIConvolution5X5"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        CGFloat w25[25] = {
            -1, -1,  0,  0,  0,
            -1,  0,  0,  0,  0,
             0,  0,  1,  0,  0,
             0,  0,  0,  0,  1,
             0,  0,  0,  1,  1
        };
        [f setValue:[CIVector vectorWithValues:w25 count:25] forKey:@"inputWeights"];
        [f setValue:@0.25 forKey:@"inputBias"];
        renderCI("ci_24_conv5x5_emboss", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 25. CIMorphologyMaximum (Dilate)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIMorphologyMaximum"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f setValue:@2.0 forKey:kCIInputRadiusKey];
        renderCI("ci_25_morphology_dilate", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 26. CIMorphologyMinimum (Erode)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIMorphologyMinimum"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f setValue:@2.0 forKey:kCIInputRadiusKey];
        renderCI("ci_26_morphology_erode", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 27. CITwirlDistortion
    {
        CIFilter *f = [CIFilter filterWithName:@"CITwirlDistortion"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@28.0 forKey:kCIInputRadiusKey];
        [f setValue:@2.2 forKey:kCIInputAngleKey];
        renderCI("ci_27_twirl_distortion", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 28. CIBumpDistortion
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBumpDistortion"];
        [f setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@26.0 forKey:kCIInputRadiusKey];
        [f setValue:@0.65 forKey:kCIInputScaleKey];
        renderCI("ci_28_bump_distortion", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 29. CIPerspectiveTransform
    {
        CIFilter *f = [CIFilter filterWithName:@"CIPerspectiveTransform"];
        [f setValue:srcImg forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:6 Y:60] forKey:@"inputTopLeft"];
        [f setValue:[CIVector vectorWithX:58 Y:54] forKey:@"inputTopRight"];
        [f setValue:[CIVector vectorWithX:62 Y:4] forKey:@"inputBottomRight"];
        [f setValue:[CIVector vectorWithX:2 Y:8] forKey:@"inputBottomLeft"];
        renderCI("ci_29_perspective_xform", [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 30. RadialGradient + CIOverlayBlendMode -> CIScreenBlendMode
    {
        CIFilter *rg = [CIFilter filterWithName:@"CIRadialGradient"];
        [rg setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [rg setValue:@4.0 forKey:@"inputRadius0"];
        [rg setValue:@42.0 forKey:@"inputRadius1"];
        [rg setValue:[CIColor colorWithRed:1.0 green:0.9 blue:0.4 alpha:1.0] forKey:@"inputColor0"];
        [rg setValue:[CIColor colorWithRed:0.1 green:0.2 blue:0.6 alpha:1.0] forKey:@"inputColor1"];
        CIImage *grad = [rg.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)];
        CIFilter *ov = [CIFilter filterWithName:@"CIOverlayBlendMode"];
        [ov setValue:srcImg forKey:kCIInputImageKey];
        [ov setValue:grad forKey:kCIInputBackgroundImageKey];
        CIFilter *sc = [CIFilter filterWithName:@"CIScreenBlendMode"];
        [sc setValue:ov.outputImage forKey:kCIInputImageKey];
        [sc setValue:grad forKey:kCIInputBackgroundImageKey];
        renderCI("ci_30_blend_overlay_screen", sc.outputImage);
    }
    // 31. CIDifferenceBlendMode + CISoftLightBlendMode
    {
        CIFilter *lg = [CIFilter filterWithName:@"CILinearGradient"];
        [lg setValue:[CIVector vectorWithX:0 Y:64] forKey:@"inputPoint0"];
        [lg setValue:[CIVector vectorWithX:64 Y:0] forKey:@"inputPoint1"];
        [lg setValue:[CIColor colorWithRed:0.9 green:0.2 blue:0.5 alpha:1.0] forKey:@"inputColor0"];
        [lg setValue:[CIColor colorWithRed:0.1 green:0.8 blue:0.7 alpha:1.0] forKey:@"inputColor1"];
        CIImage *grad = [lg.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)];
        CIFilter *df = [CIFilter filterWithName:@"CIDifferenceBlendMode"];
        [df setValue:srcImg forKey:kCIInputImageKey];
        [df setValue:grad forKey:kCIInputBackgroundImageKey];
        CIFilter *sl = [CIFilter filterWithName:@"CISoftLightBlendMode"];
        [sl setValue:df.outputImage forKey:kCIInputImageKey];
        [sl setValue:srcImg forKey:kCIInputBackgroundImageKey];
        renderCI("ci_31_blend_diff_softlight", sl.outputImage);
    }
    // 32. CIKaleidoscope + CIDotScreen
    {
        CIFilter *kal = [CIFilter filterWithName:@"CIKaleidoscope"];
        [kal setValue:[srcImg imageByClampingToExtent] forKey:kCIInputImageKey];
        [kal setValue:@6 forKey:@"inputCount"];
        [kal setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [kal setValue:@0.35 forKey:kCIInputAngleKey];
        CIFilter *dot = [CIFilter filterWithName:@"CIDotScreen"];
        [dot setValue:[kal.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)] forKey:kCIInputImageKey];
        [dot setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [dot setValue:@6.0 forKey:kCIInputWidthKey];
        [dot setValue:@0.65 forKey:kCIInputSharpnessKey];
        renderCI("ci_32_kaleidoscope_halftone", [dot.outputImage imageByCroppingToRect:CGRectMake(0, 0, W, H)]);
    }
    // 33. Custom CIColorKernel (runtime compiled CoreImage kernel)
    {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CIColorKernel *ck = [CIColorKernel kernelWithString:
            @"kernel vec4 vmiaTint(__sample s, float gain) {\n"
             "  vec3 c = s.rgb;\n"
             "  float lum = dot(c, vec3(0.299, 0.587, 0.114));\n"
             "  vec3 outc = mix(vec3(lum), c.bgr, gain);\n"
             "  return vec4(clamp(outc * 1.1, 0.0, 1.0), s.a);\n"
             "}\n"];
#pragma clang diagnostic pop
        if (ck) {
            CIImage *outImg = [ck applyWithExtent:CGRectMake(0, 0, W, H) arguments:@[srcImg, @0.65]];
            renderCI("ci_33_custom_color_kernel", outImg);
        }
    }
    CGColorSpaceRelease(cs);
}

// Minimal MPSCNNConvolutionDataSource for real MPSCNNConvolution differential test.
@interface VmiaTestConvDS : NSObject <MPSCNNConvolutionDataSource> {
@public
    MPSCNNConvolutionDescriptor *_desc;
    float _weights[4 * 3 * 3 * 4];
    float _bias[4];
}
@end
@implementation VmiaTestConvDS
- (instancetype)init {
    if ((self = [super init])) {
        _desc = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3
                                                                        kernelHeight:3
                                                                inputFeatureChannels:4
                                                               outputFeatureChannels:4];
        [_desc setFusedNeuronDescriptor:[MPSNNNeuronDescriptor cnnNeuronDescriptorWithType:MPSCNNNeuronTypeReLU a:0.0f]];
        for (int o = 0; o < 4; ++o) {
            _bias[o] = 0.05f * (float)(o + 1);
            for (int y = 0; y < 3; ++y) {
                for (int x = 0; x < 3; ++x) {
                    for (int i = 0; i < 4; ++i) {
                        int idx = (((o * 3 + y) * 3 + x) * 4 + i);
                        float v = (x == 1 && y == 1 && o == i) ? 0.65f
                                : ((o == i) ? 0.06f : -0.02f * (float)((o + i + x + y) & 3));
                        _weights[idx] = v;
                    }
                }
            }
        }
    }
    return self;
}
- (MPSDataType)dataType { return MPSDataTypeFloat32; }
- (MPSCNNConvolutionDescriptor *)descriptor { return _desc; }
- (void *)weights { return _weights; }
- (float *)biasTerms { return _bias; }
- (BOOL)load { return YES; }
- (void)purge {}
- (NSString *)label { return @"VmiaTestConvDS"; }
- (id)copyWithZone:(NSZone *)zone { (void)zone; return self; }
@end

// =========================================================================
// Suite 2: Apple MetalPerformanceShaders (MPS real precompiled compute kernels)
// =========================================================================
static void run_mps_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 2: MetalPerformanceShaders (MPS) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> srcTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    id<MTLTexture> dstTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    fill_test_pattern(srcTex, W, H);

    // 1. MPSImageGaussianBlur
    {
        MPSImageGaussianBlur *k = [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:2.5f];
        k.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_01_gaussian_blur", dstTex, W, H);
    }
    // 2. MPSImageSobel
    {
        MPSImageSobel *k = [[MPSImageSobel alloc] initWithDevice:dev];
        k.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_02_sobel", dstTex, W, H);
    }
    // 3. MPSImageBox
    {
        MPSImageBox *k = [[MPSImageBox alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        k.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_03_box5x5", dstTex, W, H);
    }
    // 4. MPSImageThresholdBinary
    {
        MPSImageThresholdBinary *k = [[MPSImageThresholdBinary alloc] initWithDevice:dev thresholdValue:0.45f maximumValue:1.0f linearGrayColorTransform:NULL];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_04_threshold", dstTex, W, H);
    }
    // 5. MPSImageLanczosScale (64x64 -> 32x32 -> 64x64)
    {
        id<MTLTexture> midTex = make_rgba8_tex(dev, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        MPSImageLanczosScale *k1 = [[MPSImageLanczosScale alloc] initWithDevice:dev];
        MPSImageLanczosScale *k2 = [[MPSImageLanczosScale alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k1 encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:midTex];
        [k2 encodeToCommandBuffer:cb sourceTexture:midTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_05_lanczos_scale", dstTex, W, H);
    }
    // 6. MPSMatrixMultiplication (32x32 SGEMM!)
    {
        enum { N = 32 };
        NSUInteger rowBytes = N * sizeof(float);
        id<MTLBuffer> bA = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        float *pA = (float *)bA.contents, *pB = (float *)bB.contents;
        for (NSUInteger i = 0; i < N * N; ++i) {
            pA[i] = -0.5f + 0.03125f * (float)(i & 31);
            pB[i] =  0.5f - 0.03125f * (float)((i * 3) & 31);
        }
        memset(bC.contents, 0, N * rowBytes);
        MPSMatrixDescriptor *md = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:rowBytes dataType:MPSDataTypeFloat32];
        MPSMatrix *mA = [[MPSMatrix alloc] initWithBuffer:bA descriptor:md];
        MPSMatrix *mB = [[MPSMatrix alloc] initWithBuffer:bB descriptor:md];
        MPSMatrix *mC = [[MPSMatrix alloc] initWithBuffer:bC descriptor:md];
        MPSMatrixMultiplication *mm = [[MPSMatrixMultiplication alloc] initWithDevice:dev transposeLeft:NO transposeRight:NO resultRows:N resultColumns:N interiorColumns:N alpha:1.0 beta:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [mm encodeToCommandBuffer:cb leftMatrix:mA rightMatrix:mB resultMatrix:mC];
        [cb commit]; [cb waitUntilCompleted];
        // Pack 32x32 float result into u8x4 (normalized) for diff.py
        uint8_t outPx[N * N * 4];
        const float *pC = (const float *)bC.contents;
        for (NSUInteger i = 0; i < N * N; ++i) {
            float v = pC[i] * 0.25f + 0.5f;
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            uint8_t q = (uint8_t)(v * 255.0f + 0.5f);
            outPx[i*4+0] = q; outPx[i*4+1] = q; outPx[i*4+2] = q; outPx[i*4+3] = 255;
        }
        write_raw(out_dir, "mps_06_sgemm_32x32", outPx, sizeof(outPx), "u8x4");
    }
    // 7. MPSMatrixSoftMax (32x32)
    {
        enum { N = 32 };
        NSUInteger rowBytes = N * sizeof(float);
        id<MTLBuffer> bIn  = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        float *pi = (float *)bIn.contents;
        for (NSUInteger r = 0; r < N; ++r)
            for (NSUInteger c = 0; c < N; ++c)
                pi[r * N + c] = sinf((float)(r * 7 + c * 3) * 0.2f) * 2.0f;
        MPSMatrixDescriptor *md = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:rowBytes dataType:MPSDataTypeFloat32];
        MPSMatrix *mIn  = [[MPSMatrix alloc] initWithBuffer:bIn descriptor:md];
        MPSMatrix *mOut = [[MPSMatrix alloc] initWithBuffer:bOut descriptor:md];
        MPSMatrixSoftMax *sm = [[MPSMatrixSoftMax alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [sm encodeToCommandBuffer:cb inputMatrix:mIn resultMatrix:mOut];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t outPx[N * N * 4];
        const float *po = (const float *)bOut.contents;
        for (NSUInteger i = 0; i < N * N; ++i) {
            float v = po[i] * 8.0f;
            if (v > 1.0f) v = 1.0f;
            uint8_t q = (uint8_t)(v * 255.0f + 0.5f);
            outPx[i*4+0] = q; outPx[i*4+1] = q; outPx[i*4+2] = q; outPx[i*4+3] = 255;
        }
        write_raw(out_dir, "mps_07_softmax_32x32", outPx, sizeof(outPx), "u8x4");
    }
    // Helper: MPSImage 4-channel float16 CNN input/output
    MPSImageDescriptor *cnnDesc = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatUnorm8
                                                                                 width:W height:H featureChannels:4];
    cnnDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    MPSImage *cnnSrc = [[MPSImage alloc] initWithTexture:srcTex featureChannels:4];
    MPSImage *cnnDst = [[MPSImage alloc] initWithDevice:dev imageDescriptor:cnnDesc];

    // 8. MPSCNNConvolution (3x3, 4->4 channels + fused ReLU)
    {
        VmiaTestConvDS *ds = [VmiaTestConvDS new];
        MPSCNNConvolution *conv = [[MPSCNNConvolution alloc] initWithDevice:dev weights:ds];
        conv.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [conv encodeToCommandBuffer:cb sourceImage:cnnSrc destinationImage:cnnDst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_08_cnn_conv3x3_relu", cnnDst.texture, W, H);
    }
    // 9. MPSCNNPoolingMax (2x2 stride 2 -> 32x32)
    {
        MPSImageDescriptor *halfDesc = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatUnorm8
                                                                                      width:32 height:32 featureChannels:4];
        halfDesc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MPSImage *halfDst = [[MPSImage alloc] initWithDevice:dev imageDescriptor:halfDesc];
        MPSCNNPoolingMax *pool = [[MPSCNNPoolingMax alloc] initWithDevice:dev kernelWidth:2 kernelHeight:2 strideInPixelsX:2 strideInPixelsY:2];
        pool.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [pool encodeToCommandBuffer:cb sourceImage:cnnSrc destinationImage:halfDst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_09_cnn_pool_max2x2", halfDst.texture, 32, 32);
    }
    // 10. MPSCNNPoolingAverage (3x3 stride 1)
    {
        MPSCNNPoolingAverage *pool = [[MPSCNNPoolingAverage alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 strideInPixelsX:1 strideInPixelsY:1];
        pool.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [pool encodeToCommandBuffer:cb sourceImage:cnnSrc destinationImage:cnnDst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_10_cnn_pool_avg3x3", cnnDst.texture, W, H);
    }
    // 11. MPSCNNNeuronSigmoid
    {
        MPSNNNeuronDescriptor *nd = [MPSNNNeuronDescriptor cnnNeuronDescriptorWithType:MPSCNNNeuronTypeSigmoid];
        MPSCNNNeuron *act = [[MPSCNNNeuron alloc] initWithDevice:dev neuronDescriptor:nd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [act encodeToCommandBuffer:cb sourceImage:cnnSrc destinationImage:cnnDst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_11_cnn_neuron_sigmoid", cnnDst.texture, W, H);
    }
    // 12. MPSCNNNeuronTanH
    {
        MPSNNNeuronDescriptor *nd = [MPSNNNeuronDescriptor cnnNeuronDescriptorWithType:MPSCNNNeuronTypeTanH a:1.0f b:1.0f];
        MPSCNNNeuron *act = [[MPSCNNNeuron alloc] initWithDevice:dev neuronDescriptor:nd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [act encodeToCommandBuffer:cb sourceImage:cnnSrc destinationImage:cnnDst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_12_cnn_neuron_tanh", cnnDst.texture, W, H);
    }
    // 13. MPSCNNCrossChannelNormalization
    {
        MPSCNNCrossChannelNormalization *norm = [[MPSCNNCrossChannelNormalization alloc] initWithDevice:dev kernelSize:3];
        norm.alpha = 0.5f; norm.beta = 0.75f; norm.delta = 1.0f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [norm encodeToCommandBuffer:cb sourceImage:cnnSrc destinationImage:cnnDst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_13_cnn_cross_norm", cnnDst.texture, W, H);
    }
    // 14. MPSImageHistogram (256-bin RGBA histogram)
    {
        MPSImageHistogramInfo info = {
            .numberOfHistogramEntries = 256,
            .histogramForAlpha = YES,
            .minPixelValue = {0.0f, 0.0f, 0.0f, 0.0f},
            .maxPixelValue = {1.0f, 1.0f, 1.0f, 1.0f},
        };
        MPSImageHistogram *hist = [[MPSImageHistogram alloc] initWithDevice:dev histogramInfo:&info];
        size_t hBytes = [hist histogramSizeForSourceFormat:srcTex.pixelFormat];
        id<MTLBuffer> hBuf = [dev newBufferWithLength:hBytes options:MTLResourceStorageModeShared];
        memset(hBuf.contents, 0, hBytes);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [hist encodeToCommandBuffer:cb sourceTexture:srcTex histogram:hBuf histogramOffset:0];
        [cb commit]; [cb waitUntilCompleted];
        // Pack 256 RGBA histogram bins into 256x4 u8x4 (clamped count)
        uint8_t outPx[256 * 4];
        const uint32_t *bins = (const uint32_t *)hBuf.contents;
        for (int i = 0; i < 256; ++i) {
            for (int c = 0; c < 4; ++c) {
                uint32_t v = bins[c * 256 + i];
                outPx[i * 4 + c] = (uint8_t)(v > 255u ? 255u : v);
            }
        }
        write_raw(out_dir, "mps_14_histogram_256", outPx, sizeof(outPx), "u8x4");
    }
    // 15. MPSImageDilate (3x3)
    {
        float probe[9] = {0.1f, 0.0f, 0.1f, 0.0f, 0.0f, 0.0f, 0.1f, 0.0f, 0.1f};
        MPSImageDilate *k = [[MPSImageDilate alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 values:probe];
        k.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_15_dilate_3x3", dstTex, W, H);
    }
    // 16. MPSImageErode (3x3)
    {
        float probe[9] = {0.1f, 0.0f, 0.1f, 0.0f, 0.0f, 0.0f, 0.1f, 0.0f, 0.1f};
        MPSImageErode *k = [[MPSImageErode alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 values:probe];
        k.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_16_erode_3x3", dstTex, W, H);
    }
    // 17. MPSImageMedian (3x3)
    {
        MPSImageMedian *k = [[MPSImageMedian alloc] initWithDevice:dev kernelDiameter:3];
        k.edgeMode = MPSImageEdgeModeClamp;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_17_median_3x3", dstTex, W, H);
    }
    // 18. MPSImageBilinearScale (64->40->64)
    {
        id<MTLTexture> midTex = make_rgba8_tex(dev, 40, 40, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        MPSImageBilinearScale *k1 = [[MPSImageBilinearScale alloc] initWithDevice:dev];
        MPSImageBilinearScale *k2 = [[MPSImageBilinearScale alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k1 encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:midTex];
        [k2 encodeToCommandBuffer:cb sourceTexture:midTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_18_bilinear_scale", dstTex, W, H);
    }
    // 19. MPSImageLaplacian
    {
        MPSImageLaplacian *k = [[MPSImageLaplacian alloc] initWithDevice:dev];
        k.edgeMode = MPSImageEdgeModeClamp;
        k.bias = 0.5f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_19_laplacian", dstTex, W, H);
    }
    // 20. MPSImageThresholdToZero
    {
        MPSImageThresholdToZero *k = [[MPSImageThresholdToZero alloc] initWithDevice:dev thresholdValue:0.42f linearGrayColorTransform:NULL];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [k encodeToCommandBuffer:cb sourceTexture:srcTex destinationTexture:dstTex];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "mps_20_threshold_to_zero", dstTex, W, H);
    }
    // 21. MPSImageGuidedFilter (edge-preserving guided filter: R8Unorm source + RGBA8Unorm guidance)
    {
        MTLTextureDescriptor *r8d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:W height:H mipmapped:NO];
        r8d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        r8d.storageMode = MTLStorageModeShared;
        id<MTLTexture> gSrc = [dev newTextureWithDescriptor:r8d];
        id<MTLTexture> gDst = [dev newTextureWithDescriptor:r8d];
        uint8_t srcGray[W * H];
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x)
                srcGray[y * W + x] = (uint8_t)(((x * 3 + y * 5) & 255) ^ ((x > 20 && x < 44 && y > 16 && y < 48) ? 180 : 0));
        [gSrc replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:srcGray bytesPerRow:W];

        MTLTextureDescriptor *cd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        cd.storageMode = MTLStorageModeShared;
        id<MTLTexture> coefTex = [dev newTextureWithDescriptor:cd];

        MPSImageGuidedFilter *gf = [[MPSImageGuidedFilter alloc] initWithDevice:dev kernelDiameter:5];
        gf.epsilon = 0.02f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [gf encodeRegressionToCommandBuffer:cb sourceTexture:gSrc guidanceTexture:srcTex weightsTexture:nil destinationCoefficientsTexture:coefTex];
        [gf encodeReconstructionToCommandBuffer:cb guidanceTexture:srcTex coefficientsTexture:coefTex destinationTexture:gDst];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t dstGray[W * H];
        [gDst getBytes:dstGray bytesPerRow:W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        uint8_t outPx[W * H * 4];
        for (NSUInteger i = 0; i < W * H; ++i) {
            outPx[i*4+0] = dstGray[i]; outPx[i*4+1] = dstGray[i]; outPx[i*4+2] = dstGray[i]; outPx[i*4+3] = 255;
        }
        write_raw(out_dir, "mps_21_guided_filter", outPx, sizeof(outPx), "u8x4");
    }
    // 22. MPSMatrixVectorMultiplication (64x64 * 64)
    {
        enum { N = 64 };
        NSUInteger rowBytes = N * sizeof(float);
        id<MTLBuffer> bM = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bX = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bY = [dev newBufferWithLength:N * sizeof(float) options:MTLResourceStorageModeShared];
        float *pM = (float *)bM.contents, *pX = (float *)bX.contents;
        for (NSUInteger r = 0; r < N; ++r) {
            pX[r] = cosf((float)r * 0.17f);
            for (NSUInteger c = 0; c < N; ++c)
                pM[r * N + c] = sinf((float)(r * 5 + c * 3) * 0.11f) * 0.1f;
        }
        memset(bY.contents, 0, N * sizeof(float));
        MPSMatrixDescriptor *md = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:rowBytes dataType:MPSDataTypeFloat32];
        MPSVectorDescriptor *vd = [MPSVectorDescriptor vectorDescriptorWithLength:N dataType:MPSDataTypeFloat32];
        MPSMatrix *mM = [[MPSMatrix alloc] initWithBuffer:bM descriptor:md];
        MPSVector *vX = [[MPSVector alloc] initWithBuffer:bX descriptor:vd];
        MPSVector *vY = [[MPSVector alloc] initWithBuffer:bY descriptor:vd];
        MPSMatrixVectorMultiplication *mv = [[MPSMatrixVectorMultiplication alloc] initWithDevice:dev transpose:NO rows:N columns:N alpha:1.0 beta:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [mv encodeToCommandBuffer:cb inputMatrix:mM inputVector:vX resultVector:vY];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t outPx[N * 4];
        const float *pY = (const float *)bY.contents;
        for (NSUInteger i = 0; i < N; ++i) {
            float v = pY[i] * 0.25f + 0.5f;
            if (v < 0.0f) v = 0.0f; if (v > 1.0f) v = 1.0f;
            uint8_t q = (uint8_t)(v * 255.0f + 0.5f);
            outPx[i*4+0] = q; outPx[i*4+1] = q; outPx[i*4+2] = q; outPx[i*4+3] = 255;
        }
        write_raw(out_dir, "mps_22_matvec_64", outPx, sizeof(outPx), "u8x4");
    }
    // 23. MPSMatrixDecompositionLU + MPSMatrixSolveLU (16x16 linear system Ax = b)
    {
        enum { N = 16 };
        NSUInteger rowBytes = N * sizeof(float);
        id<MTLBuffer> bA = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bLU = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bPiv = [dev newBufferWithLength:N * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bX = [dev newBufferWithLength:N * rowBytes options:MTLResourceStorageModeShared];
        float *pA = (float *)bA.contents, *pB = (float *)bB.contents;
        for (NSUInteger r = 0; r < N; ++r) {
            for (NSUInteger c = 0; c < N; ++c) {
                // Diagonally dominant matrix so LU is well-conditioned
                pA[r * N + c] = (r == c) ? 4.0f : (0.15f * sinf((float)(r * 7 + c * 3)));
                pB[r * N + c] = cosf((float)(r * 3 + c * 5) * 0.25f);
            }
        }
        MPSMatrixDescriptor *md = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:rowBytes dataType:MPSDataTypeFloat32];
        MPSMatrixDescriptor *pd = [MPSMatrixDescriptor matrixDescriptorWithRows:1 columns:N rowBytes:N * sizeof(uint32_t) dataType:MPSDataTypeUInt32];
        MPSMatrix *mA = [[MPSMatrix alloc] initWithBuffer:bA descriptor:md];
        MPSMatrix *mLU = [[MPSMatrix alloc] initWithBuffer:bLU descriptor:md];
        MPSMatrix *mPiv = [[MPSMatrix alloc] initWithBuffer:bPiv descriptor:pd];
        MPSMatrix *mB = [[MPSMatrix alloc] initWithBuffer:bB descriptor:md];
        MPSMatrix *mX = [[MPSMatrix alloc] initWithBuffer:bX descriptor:md];
        MPSMatrixDecompositionLU *lu = [[MPSMatrixDecompositionLU alloc] initWithDevice:dev rows:N columns:N];
        MPSMatrixSolveLU *solve = [[MPSMatrixSolveLU alloc] initWithDevice:dev transpose:NO order:N numberOfRightHandSides:N];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [lu encodeToCommandBuffer:cb sourceMatrix:mA resultMatrix:mLU pivotIndices:mPiv status:nil];
        [solve encodeToCommandBuffer:cb sourceMatrix:mLU rightHandSideMatrix:mB pivotIndices:mPiv solutionMatrix:mX];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t outPx[N * N * 4];
        const float *pX = (const float *)bX.contents;
        for (NSUInteger i = 0; i < N * N; ++i) {
            float v = pX[i] * 1.5f + 0.5f;
            if (v < 0.0f) v = 0.0f; if (v > 1.0f) v = 1.0f;
            uint8_t q = (uint8_t)(v * 255.0f + 0.5f);
            outPx[i*4+0] = q; outPx[i*4+1] = q; outPx[i*4+2] = q; outPx[i*4+3] = 255;
        }
        write_raw(out_dir, "mps_23_lu_decomp_solve_16x16", outPx, sizeof(outPx), "u8x4");
    }
}

// =========================================================================
// Suite 3: Apple SceneKit (SCNRenderer real 3D PBR/Phong engine)
// =========================================================================
static void run_scenekit_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 3: SceneKit (SCNRenderer) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
    dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dt = [dev newTextureWithDescriptor:dd];

    SCNRenderer *renderer = [SCNRenderer rendererWithDevice:dev options:nil];

    // Scene 1: Blinn/Phong lit Sphere + Box + Torus + Omni & Ambient Lights
    {
        SCNScene *scene = [SCNScene scene];
        scene.background.contents = [NSColor colorWithSRGBRed:0.08 green:0.12 blue:0.20 alpha:1.0];

        SCNNode *camNode = [SCNNode node];
        camNode.camera = [SCNCamera camera];
        camNode.camera.fieldOfView = 45.0;
        camNode.position = SCNVector3Make(0, 1.4, 4.2);
        [camNode lookAt:SCNVector3Make(0, 0, 0)];
        [scene.rootNode addChildNode:camNode];

        SCNNode *l1 = [SCNNode node];
        l1.light = [SCNLight light];
        l1.light.type = SCNLightTypeOmni;
        l1.light.color = [NSColor colorWithSRGBRed:1.0 green:0.95 blue:0.88 alpha:1.0];
        l1.position = SCNVector3Make(3.0, 4.0, 3.0);
        [scene.rootNode addChildNode:l1];

        SCNNode *l2 = [SCNNode node];
        l2.light = [SCNLight light];
        l2.light.type = SCNLightTypeAmbient;
        l2.light.color = [NSColor colorWithSRGBRed:0.18 green:0.20 blue:0.26 alpha:1.0];
        [scene.rootNode addChildNode:l2];

        SCNSphere *sph = [SCNSphere sphereWithRadius:0.85];
        sph.firstMaterial.lightingModelName = SCNLightingModelBlinn;
        sph.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.88 green:0.25 blue:0.20 alpha:1.0];
        sph.firstMaterial.specular.contents = [NSColor whiteColor];
        SCNNode *sn = [SCNNode nodeWithGeometry:sph];
        sn.position = SCNVector3Make(-0.75, 0, 0);
        [scene.rootNode addChildNode:sn];

        SCNBox *box = [SCNBox boxWithWidth:1.1 height:1.1 length:1.1 chamferRadius:0.08];
        box.firstMaterial.lightingModelName = SCNLightingModelBlinn;
        box.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.20 green:0.75 blue:0.42 alpha:1.0];
        SCNNode *bn = [SCNNode nodeWithGeometry:box];
        bn.position = SCNVector3Make(0.85, -0.1, -0.2);
        bn.eulerAngles = SCNVector3Make(0.35, 0.55, 0.15);
        [scene.rootNode addChildNode:bn];

        renderer.scene = scene;
        renderer.pointOfView = camNode;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.12, 0.20, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;
        [renderer renderAtTime:0.0 viewport:CGRectMake(0, 0, W, H) commandBuffer:cb passDescriptor:rp];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "scn_01_blinn_sphere_box", rt, W, H);
    }

    // Scene 2: PBR Metallic/Roughness Torus + Directional Light
    {
        SCNScene *scene = [SCNScene scene];
        scene.background.contents = [NSColor colorWithSRGBRed:0.06 green:0.08 blue:0.12 alpha:1.0];

        SCNNode *camNode = [SCNNode node];
        camNode.camera = [SCNCamera camera];
        camNode.position = SCNVector3Make(0, 1.6, 3.6);
        [camNode lookAt:SCNVector3Make(0, 0, 0)];
        [scene.rootNode addChildNode:camNode];

        SCNNode *dl = [SCNNode node];
        dl.light = [SCNLight light];
        dl.light.type = SCNLightTypeDirectional;
        dl.light.intensity = 1500.0;
        dl.eulerAngles = SCNVector3Make(-0.7, 0.5, 0);
        [scene.rootNode addChildNode:dl];

        SCNTorus *tor = [SCNTorus torusWithRingRadius:0.95 pipeRadius:0.35];
        tor.firstMaterial.lightingModelName = SCNLightingModelPhysicallyBased;
        tor.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.95 green:0.72 blue:0.25 alpha:1.0];
        tor.firstMaterial.metalness.contents = @0.85;
        tor.firstMaterial.roughness.contents = @0.25;
        SCNNode *tn = [SCNNode nodeWithGeometry:tor];
        tn.eulerAngles = SCNVector3Make(0.45, 0.3, 0);
        [scene.rootNode addChildNode:tn];

        renderer.scene = scene;
        renderer.pointOfView = camNode;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = rt;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.12, 1.0);
        rp.depthAttachment.texture = dt;
        rp.depthAttachment.loadAction = MTLLoadActionClear;
        rp.depthAttachment.storeAction = MTLStoreActionDontCare;
        rp.depthAttachment.clearDepth = 1.0;
        [renderer renderAtTime:0.0 viewport:CGRectMake(0, 0, W, H) commandBuffer:cb passDescriptor:rp];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "scn_02_pbr_gold_torus", rt, W, H);
    }
}

// =========================================================================
// Suite 4: Apple QuartzCore (CARenderer real CALayer/Gradient/Shadow/Shape tree)
// =========================================================================
static void run_coreanimation_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    (void)queue;
    fprintf(stderr, "[real_diff] === Suite 4: QuartzCore (CARenderer) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    CARenderer *car = [CARenderer rendererWithMTLTexture:rt options:@{kCARendererMetalCommandQueue: queue}];
    car.bounds = CGRectMake(0, 0, W, H);

    // Layer tree 1: Gradient background + rounded card + drop shadow + rotated sublayer
    {
        CAGradientLayer *root = [CAGradientLayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:0.12 green:0.20 blue:0.45 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.45 green:0.18 blue:0.35 alpha:1.0].CGColor,
        ];
        root.startPoint = CGPointMake(0, 0);
        root.endPoint = CGPointMake(1, 1);

        CALayer *card = [CALayer layer];
        card.frame = CGRectMake(12, 12, 40, 40);
        card.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.85 blue:0.30 alpha:0.9].CGColor;
        card.cornerRadius = 10.0;
        card.borderWidth = 2.0;
        card.borderColor = [NSColor whiteColor].CGColor;
        card.shadowColor = [NSColor blackColor].CGColor;
        card.shadowOpacity = 0.7f;
        card.shadowRadius = 4.0;
        card.shadowOffset = CGSizeMake(2, -2);
        [root addSublayer:card];

        CAShapeLayer *tri = [CAShapeLayer layer];
        tri.frame = CGRectMake(0, 0, 40, 40);
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathMoveToPoint(path, NULL, 20, 8);
        CGPathAddLineToPoint(path, NULL, 32, 32);
        CGPathAddLineToPoint(path, NULL, 8, 32);
        CGPathCloseSubpath(path);
        tri.path = path;
        CGPathRelease(path);
        tri.fillColor = [NSColor colorWithSRGBRed:0.15 green:0.55 blue:0.90 alpha:1.0].CGColor;
        [card addSublayer:tri];

        car.layer = root;
        [CATransaction flush];
        [car beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        [car addUpdateRect:car.bounds];
        [car render];
        [car endFrame];
        id<MTLCommandBuffer> syncCb = [queue commandBuffer];
        [syncCb commit];
        [syncCb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "ca_01_grad_card_shadow_shape", rt, W, H);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "Usage: %s <out_dir> [ci|mps|scn|ca|all]\n", argv[0]);
            return 2;
        }
        const char *out_dir = argv[1];
        const char *which = (argc >= 3) ? argv[2] : "all";
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "No MTLDevice!\n"); return 1; }
        fprintf(stderr, "[real_diff] device=%s\n", dev.name.UTF8String);
        id<MTLCommandQueue> queue = [dev newCommandQueue];

        char mpath[512];
        snprintf(mpath, sizeof(mpath), "%s/manifest.txt", out_dir);
        g_manifest = fopen(mpath, "w");

        if (strcmp(which, "all") == 0 || strcmp(which, "ci") == 0)  run_coreimage_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "mps") == 0) run_mps_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "scn") == 0) run_scenekit_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "ca") == 0)  run_coreanimation_suite(dev, queue, out_dir);

        if (g_manifest) fclose(g_manifest);
        fprintf(stderr, "[real_diff] DONE -> %s\n", out_dir);
    }
    return 0;
}
