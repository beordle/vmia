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
#import <SpriteKit/SpriteKit.h>
#import <AppKit/AppKit.h>
#import <CoreVideo/CoreVideo.h>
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
static CGImageRef make_checker_cgimage(int w, int h) {
    uint8_t *px = (uint8_t *)malloc((size_t)(w * h * 4));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int chk = ((x >> 3) ^ (y >> 3)) & 1;
            uint8_t *p = px + (y * w + x) * 4;
            p[0] = chk ? 235 : 40;
            p[1] = chk ? 185 : 90;
            p[2] = chk ? 55  : 215;
            p[3] = 255;
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)(w * 4), cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(px);
    return img;
}

static CGImageRef make_normal_cgimage(int w, int h) {
    uint8_t *px = (uint8_t *)malloc((size_t)(w * h * 4));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float nx = 0.55f * sinf((float)x * 0.45f) * cosf((float)y * 0.45f);
            float ny = 0.55f * cosf((float)x * 0.45f) * sinf((float)y * 0.45f);
            float nz = sqrtf(fmaxf(0.01f, 1.0f - nx * nx - ny * ny));
            uint8_t *p = px + (y * w + x) * 4;
            p[0] = (uint8_t)((nx * 0.5f + 0.5f) * 255.0f);
            p[1] = (uint8_t)((ny * 0.5f + 0.5f) * 255.0f);
            p[2] = (uint8_t)((nz * 0.5f + 0.5f) * 255.0f);
            p[3] = 255;
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)(w * 4), cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(px);
    return img;
}

static CGImageRef make_sky_cgimage(int w, int h) {
    uint8_t *px = (uint8_t *)malloc((size_t)(w * h * 4));
    for (int y = 0; y < h; ++y) {
        float v = (float)y / (float)(h - 1);
        for (int x = 0; x < w; ++x) {
            float u = (float)x / (float)(w - 1);
            float sun = expf(-((u - 0.3f)*(u - 0.3f) + (v - 0.25f)*(v - 0.25f)) * 45.0f);
            float r = (v < 0.5f ? (0.25f + 0.45f * (1.0f - v * 2.0f)) : 0.22f) + sun * 0.9f;
            float g = (v < 0.5f ? (0.45f + 0.35f * (1.0f - v * 2.0f)) : 0.18f) + sun * 0.8f;
            float b = (v < 0.5f ? 0.92f : 0.16f) + sun * 0.5f;
            uint8_t *p = px + (y * w + x) * 4;
            p[0] = (uint8_t)(fminf(1.0f, r) * 255.0f);
            p[1] = (uint8_t)(fminf(1.0f, g) * 255.0f);
            p[2] = (uint8_t)(fminf(1.0f, b) * 255.0f);
            p[3] = 255;
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)(w * 4), cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(px);
    return img;
}

static void render_scn_case(SCNRenderer *renderer, id<MTLCommandQueue> queue,
                            id<MTLTexture> rt, id<MTLTexture> dt,
                            SCNScene *scene, SCNNode *cam, MTLClearColor cc,
                            const char *out_dir, const char *name) {
    renderer.scene = scene;
    renderer.pointOfView = cam;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = rt;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    rp.colorAttachments[0].clearColor = cc;
    rp.depthAttachment.texture = dt;
    rp.depthAttachment.loadAction = MTLLoadActionClear;
    rp.depthAttachment.storeAction = MTLStoreActionDontCare;
    rp.depthAttachment.clearDepth = 1.0;
    [renderer renderAtTime:0.0 viewport:CGRectMake(0, 0, 64, 64) commandBuffer:cb passDescriptor:rp];
    [cb commit]; [cb waitUntilCompleted];
    dump_tex_rgba8(out_dir, name, rt, 64, 64);
}

static void render_ca_case(CARenderer *car, id<MTLCommandQueue> queue, id<MTLTexture> rt,
                           CALayer *root, const char *out_dir, const char *name) {
    car.layer = root;
    [CATransaction flush];
    [car beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
    [car addUpdateRect:car.bounds];
    [car render];
    [car endFrame];
    id<MTLCommandBuffer> syncCb = [queue commandBuffer];
    [syncCb commit];
    [syncCb waitUntilCompleted];
    dump_tex_rgba8(out_dir, name, rt, 64, 64);
}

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

    CGImageRef checkerImg = make_checker_cgimage(64, 64);
    CGImageRef normalImg = make_normal_cgimage(64, 64);
    CGImageRef skyImg = make_sky_cgimage(64, 32);

    // 3. Phong high shininess
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.0, 3.8); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeOmni; l.position = SCNVector3Make(2.5, 3.5, 3.0); [sc.rootNode addChildNode:l];
        SCNSphere *s = [SCNSphere sphereWithRadius:0.85];
        s.firstMaterial.lightingModelName = SCNLightingModelPhong;
        s.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.18 green:0.42 blue:0.88 alpha:1.0];
        s.firstMaterial.specular.contents = [NSColor whiteColor];
        s.firstMaterial.shininess = 40.0;
        SCNNode *sn = [SCNNode nodeWithGeometry:s]; sn.position = SCNVector3Make(-0.6, 0, 0); [sc.rootNode addChildNode:sn];
        SCNCylinder *c = [SCNCylinder cylinderWithRadius:0.45 height:1.4];
        c.firstMaterial.lightingModelName = SCNLightingModelPhong;
        c.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.85 green:0.35 blue:0.55 alpha:1.0];
        c.firstMaterial.specular.contents = [NSColor whiteColor];
        c.firstMaterial.shininess = 12.0;
        SCNNode *cn = [SCNNode nodeWithGeometry:c]; cn.position = SCNVector3Make(0.8, 0, -0.2); cn.eulerAngles = SCNVector3Make(0.2, 0.4, 0.3); [sc.rootNode addChildNode:cn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.05,0.07,0.12,1), out_dir, "scn_03_phong_shininess");
    }
    // 4. Lambert + Constant emissive
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.2, 3.8); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeDirectional; l.eulerAngles = SCNVector3Make(-0.8, 0.4, 0); [sc.rootNode addChildNode:l];
        SCNBox *b = [SCNBox boxWithWidth:1.1 height:1.1 length:1.1 chamferRadius:0.0];
        b.firstMaterial.lightingModelName = SCNLightingModelLambert;
        b.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.78 green:0.52 blue:0.22 alpha:1.0];
        SCNNode *bn = [SCNNode nodeWithGeometry:b]; bn.position = SCNVector3Make(-0.7, 0, 0); bn.eulerAngles = SCNVector3Make(0.3, 0.6, 0.1); [sc.rootNode addChildNode:bn];
        SCNSphere *s = [SCNSphere sphereWithRadius:0.65];
        s.firstMaterial.lightingModelName = SCNLightingModelConstant;
        s.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.20 green:0.92 blue:0.85 alpha:1.0];
        SCNNode *sn = [SCNNode nodeWithGeometry:s]; sn.position = SCNVector3Make(0.85, 0.1, 0.1); [sc.rootNode addChildNode:sn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.08,0.06,0.10,1), out_dir, "scn_04_lambert_constant");
    }
    // 5. PBR roughness ramp (3 spheres)
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 0.8, 4.2); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeDirectional; l.light.intensity = 1600; l.eulerAngles = SCNVector3Make(-0.6, 0.5, 0); [sc.rootNode addChildNode:l];
        float roughs[3] = {0.1f, 0.5f, 0.9f};
        for (int i = 0; i < 3; ++i) {
            SCNSphere *s = [SCNSphere sphereWithRadius:0.52];
            s.firstMaterial.lightingModelName = SCNLightingModelPhysicallyBased;
            s.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.85 green:0.28 blue:0.24 alpha:1.0];
            s.firstMaterial.metalness.contents = @0.6;
            s.firstMaterial.roughness.contents = @(roughs[i]);
            SCNNode *sn = [SCNNode nodeWithGeometry:s]; sn.position = SCNVector3Make((i - 1) * 1.15f, 0, 0); [sc.rootNode addChildNode:sn];
        }
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.04,0.06,0.09,1), out_dir, "scn_05_pbr_roughness_ramp");
    }
    // 6. Textured diffuse checkerboard
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.2, 3.6); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeOmni; l.position = SCNVector3Make(2.0, 3.0, 3.5); [sc.rootNode addChildNode:l];
        SCNNode *la = [SCNNode node]; la.light = [SCNLight light]; la.light.type = SCNLightTypeAmbient; la.light.color = [NSColor colorWithSRGBRed:0.25 green:0.25 blue:0.25 alpha:1]; [sc.rootNode addChildNode:la];
        SCNBox *b = [SCNBox boxWithWidth:1.35 height:1.35 length:1.35 chamferRadius:0.06];
        b.firstMaterial.lightingModelName = SCNLightingModelBlinn;
        b.firstMaterial.diffuse.contents = (__bridge id)checkerImg;
        SCNNode *bn = [SCNNode nodeWithGeometry:b]; bn.eulerAngles = SCNVector3Make(0.4, 0.65, 0.1); [sc.rootNode addChildNode:bn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.07,0.09,0.14,1), out_dir, "scn_06_diffuse_texture_map");
    }
    // 7. Normal map bump lighting
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 0.4, 3.0); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeOmni; l.position = SCNVector3Make(2.8, 2.2, 2.5); [sc.rootNode addChildNode:l];
        SCNSphere *s = [SCNSphere sphereWithRadius:1.0];
        s.firstMaterial.lightingModelName = SCNLightingModelBlinn;
        s.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.45 green:0.65 blue:0.85 alpha:1.0];
        s.firstMaterial.specular.contents = [NSColor whiteColor];
        s.firstMaterial.normal.contents = (__bridge id)normalImg;
        s.firstMaterial.normal.intensity = 1.0;
        [sc.rootNode addChildNode:[SCNNode nodeWithGeometry:s]];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.05,0.07,0.11,1), out_dir, "scn_07_normal_map_bump");
    }
    // 8. PBR textured diffuse + normal + roughness
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.4, 3.4); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeDirectional; l.light.intensity = 1500; l.eulerAngles = SCNVector3Make(-0.7, 0.5, 0); [sc.rootNode addChildNode:l];
        SCNTorus *t = [SCNTorus torusWithRingRadius:0.9 pipeRadius:0.36];
        t.firstMaterial.lightingModelName = SCNLightingModelPhysicallyBased;
        t.firstMaterial.diffuse.contents = (__bridge id)checkerImg;
        t.firstMaterial.normal.contents = (__bridge id)normalImg;
        t.firstMaterial.metalness.contents = @0.5;
        t.firstMaterial.roughness.contents = @0.3;
        SCNNode *tn = [SCNNode nodeWithGeometry:t]; tn.eulerAngles = SCNVector3Make(0.5, 0.3, 0); [sc.rootNode addChildNode:tn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.06,0.08,0.12,1), out_dir, "scn_08_pbr_textured_normal");
    }
    // 9. Multi-light RGB omni + floor
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.8, 3.8); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        NSArray *cols = @[[NSColor colorWithSRGBRed:1 green:0.15 blue:0.15 alpha:1],
                          [NSColor colorWithSRGBRed:0.15 green:1 blue:0.15 alpha:1],
                          [NSColor colorWithSRGBRed:0.2 green:0.35 blue:1 alpha:1]];
        float lx[3] = {-2.5f, 0.0f, 2.5f}, lz[3] = {1.5f, 2.8f, 1.5f};
        for (int i = 0; i < 3; ++i) {
            SCNNode *ln = [SCNNode node]; ln.light = [SCNLight light]; ln.light.type = SCNLightTypeOmni;
            ln.light.color = cols[i]; ln.position = SCNVector3Make(lx[i], 2.2f, lz[i]); [sc.rootNode addChildNode:ln];
        }
        SCNSphere *s = [SCNSphere sphereWithRadius:0.85];
        s.firstMaterial.lightingModelName = SCNLightingModelBlinn;
        s.firstMaterial.diffuse.contents = [NSColor whiteColor];
        SCNNode *sn = [SCNNode nodeWithGeometry:s]; sn.position = SCNVector3Make(0, 0.2, 0); [sc.rootNode addChildNode:sn];
        SCNPlane *fl = [SCNPlane planeWithWidth:6 height:6];
        fl.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.75 green:0.75 blue:0.75 alpha:1];
        SCNNode *fn = [SCNNode nodeWithGeometry:fl]; fn.eulerAngles = SCNVector3Make(-M_PI_2, 0, 0); fn.position = SCNVector3Make(0, -0.7, 0); [sc.rootNode addChildNode:fn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.04,0.04,0.06,1), out_dir, "scn_09_multi_light_rgb");
    }
    // 10. Spot light with real-time shadow map
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 2.4, 3.8); [cam lookAt:SCNVector3Make(0, -0.2, 0)]; [sc.rootNode addChildNode:cam];
        SCNNode *sl = [SCNNode node]; sl.light = [SCNLight light]; sl.light.type = SCNLightTypeSpot;
        sl.light.castsShadow = YES; sl.light.shadowRadius = 2.0; sl.light.shadowMapSize = CGSizeMake(256, 256);
        sl.light.spotInnerAngle = 25; sl.light.spotOuterAngle = 60;
        sl.position = SCNVector3Make(2.0, 3.8, 2.0); [sl lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:sl];
        SCNNode *la = [SCNNode node]; la.light = [SCNLight light]; la.light.type = SCNLightTypeAmbient; la.light.color = [NSColor colorWithSRGBRed:0.22 green:0.24 blue:0.28 alpha:1]; [sc.rootNode addChildNode:la];
        SCNBox *b = [SCNBox boxWithWidth:0.9 height:0.9 length:0.9 chamferRadius:0.04];
        b.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.9 green:0.35 blue:0.2 alpha:1];
        SCNNode *bn = [SCNNode nodeWithGeometry:b]; bn.position = SCNVector3Make(0.2, 0.0, 0.2); bn.eulerAngles = SCNVector3Make(0, 0.4, 0); [sc.rootNode addChildNode:bn];
        SCNPlane *fl = [SCNPlane planeWithWidth:6 height:6];
        fl.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.82 green:0.82 blue:0.80 alpha:1];
        SCNNode *fn = [SCNNode nodeWithGeometry:fl]; fn.eulerAngles = SCNVector3Make(-M_PI_2, 0, 0); fn.position = SCNVector3Make(0, -0.5, 0); [sc.rootNode addChildNode:fn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.06,0.08,0.12,1), out_dir, "scn_10_spot_light_shadow");
    }
    // 11. Alpha transparency blending
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 0.5, 3.6); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeOmni; l.position = SCNVector3Make(2.0, 3.0, 3.5); [sc.rootNode addChildNode:l];
        SCNNode *la = [SCNNode node]; la.light = [SCNLight light]; la.light.type = SCNLightTypeAmbient; la.light.color = [NSColor colorWithSRGBRed:0.25 green:0.25 blue:0.25 alpha:1]; [sc.rootNode addChildNode:la];
        SCNBox *b = [SCNBox boxWithWidth:1.1 height:1.1 length:1.1 chamferRadius:0.05];
        b.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.15 green:0.82 blue:0.35 alpha:1];
        SCNNode *bn = [SCNNode nodeWithGeometry:b]; bn.position = SCNVector3Make(0.25, 0, -0.6); bn.eulerAngles = SCNVector3Make(0.2, 0.5, 0); [sc.rootNode addChildNode:bn];
        SCNSphere *s = [SCNSphere sphereWithRadius:0.85];
        s.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.25 green:0.55 blue:0.95 alpha:1];
        s.firstMaterial.transparency = 0.45;
        SCNNode *sn = [SCNNode nodeWithGeometry:s]; sn.position = SCNVector3Make(-0.2, 0, 0.55); [sc.rootNode addChildNode:sn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.10,0.08,0.14,1), out_dir, "scn_11_alpha_transparency");
    }
    // 12. Scene distance fog
    {
        SCNScene *sc = [SCNScene scene];
        sc.fogStartDistance = 2.0; sc.fogEndDistance = 6.5;
        sc.fogColor = [NSColor colorWithSRGBRed:0.65 green:0.72 blue:0.82 alpha:1.0];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 0.6, 3.2); [cam lookAt:SCNVector3Make(0, 0, -2)]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeDirectional; l.eulerAngles = SCNVector3Make(-0.6, 0.3, 0); [sc.rootNode addChildNode:l];
        for (int i = 0; i < 3; ++i) {
            SCNBox *b = [SCNBox boxWithWidth:0.8 height:0.8 length:0.8 chamferRadius:0.05];
            b.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.85 green:0.25 blue:0.20 alpha:1];
            SCNNode *bn = [SCNNode nodeWithGeometry:b]; bn.position = SCNVector3Make((i - 1) * 0.85f, 0, -i * 1.4f); bn.eulerAngles = SCNVector3Make(0.2, 0.5, 0); [sc.rootNode addChildNode:bn];
        }
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.65,0.72,0.82,1), out_dir, "scn_12_fog_depth_fade");
    }
    // 13. Diverse primitives (cone, capsule, pyramid, tube)
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.4, 4.4); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeOmni; l.position = SCNVector3Make(2.5, 3.5, 3.5); [sc.rootNode addChildNode:l];
        SCNNode *la = [SCNNode node]; la.light = [SCNLight light]; la.light.type = SCNLightTypeAmbient; la.light.color = [NSColor colorWithSRGBRed:0.2 green:0.2 blue:0.25 alpha:1]; [sc.rootNode addChildNode:la];
        SCNCone *g1 = [SCNCone coneWithTopRadius:0.05 bottomRadius:0.45 height:1.0]; g1.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.9 green:0.3 blue:0.2 alpha:1];
        SCNCapsule *g2 = [SCNCapsule capsuleWithCapRadius:0.28 height:1.1]; g2.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.2 green:0.8 blue:0.4 alpha:1];
        SCNPyramid *g3 = [SCNPyramid pyramidWithWidth:0.75 height:0.9 length:0.75]; g3.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.3 green:0.5 blue:0.95 alpha:1];
        SCNTube *g4 = [SCNTube tubeWithInnerRadius:0.22 outerRadius:0.42 height:0.8]; g4.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.95 green:0.8 blue:0.2 alpha:1];
        SCNNode *n1=[SCNNode nodeWithGeometry:g1], *n2=[SCNNode nodeWithGeometry:g2], *n3=[SCNNode nodeWithGeometry:g3], *n4=[SCNNode nodeWithGeometry:g4];
        n1.position=SCNVector3Make(-0.85, 0.45, 0); n2.position=SCNVector3Make(0.85, 0.45, 0);
        n3.position=SCNVector3Make(-0.85,-0.55, 0); n4.position=SCNVector3Make(0.85,-0.55, 0); n4.eulerAngles=SCNVector3Make(0.6,0.3,0);
        [sc.rootNode addChildNode:n1]; [sc.rootNode addChildNode:n2]; [sc.rootNode addChildNode:n3]; [sc.rootNode addChildNode:n4];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.06,0.08,0.12,1), out_dir, "scn_13_diverse_primitives");
    }
    // 14. Custom procedural SCNGeometry mesh (octahedron)
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.0, 3.2); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeOmni; l.position = SCNVector3Make(2.5, 3.0, 2.5); [sc.rootNode addChildNode:l];
        SCNNode *la = [SCNNode node]; la.light = [SCNLight light]; la.light.type = SCNLightTypeAmbient; la.light.color = [NSColor colorWithSRGBRed:0.2 green:0.2 blue:0.25 alpha:1]; [sc.rootNode addChildNode:la];
        SCNVector3 verts[6] = {{0,1.1f,0},{1,0,0},{0,0,1},{-1,0,0},{0,0,-1},{0,-1.1f,0}};
        uint16_t idx[24] = {0,2,1, 0,3,2, 0,4,3, 0,1,4, 5,1,2, 5,2,3, 5,3,4, 5,4,1};
        SCNGeometrySource *vs = [SCNGeometrySource geometrySourceWithVertices:verts count:6];
        SCNGeometrySource *ns = [SCNGeometrySource geometrySourceWithNormals:verts count:6];
        SCNGeometryElement *el = [SCNGeometryElement geometryElementWithData:[NSData dataWithBytes:idx length:sizeof(idx)]
                                                               primitiveType:SCNGeometryPrimitiveTypeTriangles primitiveCount:8 bytesPerIndex:2];
        SCNGeometry *geo = [SCNGeometry geometryWithSources:@[vs, ns] elements:@[el]];
        geo.firstMaterial.lightingModelName = SCNLightingModelBlinn;
        geo.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.75 green:0.35 blue:0.92 alpha:1];
        SCNNode *gn = [SCNNode nodeWithGeometry:geo]; gn.eulerAngles = SCNVector3Make(0.25, 0.55, 0.1); [sc.rootNode addChildNode:gn];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.06,0.06,0.12,1), out_dir, "scn_14_custom_geometry_mesh");
    }
    // 15. IBL lightingEnvironment (mipmapped 16x16 MTLTextureTypeCube) + reflective PBR chrome sphere
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB size:16 mipmapped:YES];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:cd];
        uint8_t cpx[16 * 16 * 4];
        for (int f = 0; f < 6; ++f) {
            for (int y = 0; y < 16; ++y) {
                for (int x = 0; x < 16; ++x) {
                    uint8_t *p = cpx + (y * 16 + x) * 4;
                    float v = (float)y / 15.0f;
                    p[0] = (uint8_t)((f == 0 || f == 2 ? 240 : 60) * (1.0f - 0.5f * v));
                    p[1] = (uint8_t)((f == 1 || f == 2 ? 220 : 120) * (1.0f - 0.4f * v));
                    p[2] = (uint8_t)((f == 4 || f == 5 ? 245 : 90) * (1.0f - 0.3f * v));
                    p[3] = 255;
                }
            }
            [cube replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f
                      withBytes:cpx bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        id<MTLCommandBuffer> bcb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [bcb blitCommandEncoder];
        [blit generateMipmapsForTexture:cube];
        [blit endEncoding];
        [bcb commit]; [bcb waitUntilCompleted];

        SCNScene *sc = [SCNScene scene];
        sc.background.contents = cube;
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 0.3, 3.0); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeDirectional; l.eulerAngles = SCNVector3Make(-0.6, 0.5, 0); [sc.rootNode addChildNode:l];
        SCNSphere *s = [SCNSphere sphereWithRadius:0.95];
        s.firstMaterial.lightingModelName = SCNLightingModelBlinn;
        s.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.25 green:0.28 blue:0.35 alpha:1];
        s.firstMaterial.reflective.contents = cube;
        s.firstMaterial.reflective.intensity = 1.0;
        s.firstMaterial.shininess = 60.0;
        [sc.rootNode addChildNode:[SCNNode nodeWithGeometry:s]];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.08,0.12,0.22,1), out_dir, "scn_15_ibl_env_reflection");
    }
    // 16. Node hierarchy + doubleSided + emission
    {
        SCNScene *sc = [SCNScene scene];
        SCNNode *cam = [SCNNode node]; cam.camera = [SCNCamera camera]; cam.position = SCNVector3Make(0, 1.4, 4.0); [cam lookAt:SCNVector3Zero]; [sc.rootNode addChildNode:cam];
        SCNNode *l = [SCNNode node]; l.light = [SCNLight light]; l.light.type = SCNLightTypeOmni; l.position = SCNVector3Make(2.0, 3.0, 3.0); [sc.rootNode addChildNode:l];
        SCNNode *pivot = [SCNNode node]; pivot.eulerAngles = SCNVector3Make(0.2, 0.5, 0.3); [sc.rootNode addChildNode:pivot];
        SCNPlane *pl = [SCNPlane planeWithWidth:1.8 height:1.2];
        pl.firstMaterial.doubleSided = YES;
        pl.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.25 green:0.65 blue:0.92 alpha:1];
        SCNNode *pn = [SCNNode nodeWithGeometry:pl]; [pivot addChildNode:pn];
        SCNSphere *em = [SCNSphere sphereWithRadius:0.42];
        em.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:0.2 green:0.2 blue:0.2 alpha:1];
        em.firstMaterial.emission.contents = [NSColor colorWithSRGBRed:0.95 green:0.45 blue:0.10 alpha:1];
        SCNNode *en = [SCNNode nodeWithGeometry:em]; en.position = SCNVector3Make(0.5, 0.3, 0.5); [pivot addChildNode:en];
        render_scn_case(renderer, queue, rt, dt, sc, cam, MTLClearColorMake(0.05,0.08,0.12,1), out_dir, "scn_16_hierarchy_doublesided");
    }

    CGImageRelease(checkerImg);
    CGImageRelease(normalImg);
    CGImageRelease(skyImg);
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

    CGImageRef checkerImg = make_checker_cgimage(64, 64);

    // 2. Multi colored shadows
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.92 green:0.94 blue:0.96 alpha:1].CGColor;
        CALayer *a = [CALayer layer]; a.frame = CGRectMake(8, 22, 22, 22); a.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.3 blue:0.25 alpha:1].CGColor;
        a.cornerRadius = 6; a.shadowColor = [NSColor colorWithSRGBRed:0.8 green:0.1 blue:0.1 alpha:1].CGColor; a.shadowOpacity = 0.8f; a.shadowRadius = 5; a.shadowOffset = CGSizeMake(3, -3);
        CALayer *b = [CALayer layer]; b.frame = CGRectMake(34, 16, 22, 28); b.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.5 blue:0.95 alpha:1].CGColor;
        b.cornerRadius = 4; b.shadowColor = [NSColor colorWithSRGBRed:0.1 green:0.2 blue:0.8 alpha:1].CGColor; b.shadowOpacity = 0.75f; b.shadowRadius = 3; b.shadowOffset = CGSizeMake(-2, -4);
        [root addSublayer:a]; [root addSublayer:b];
        render_ca_case(car, queue, rt, root, out_dir, "ca_02_multi_shadow_colors");
    }
    // 3. masksToBounds + cornerRadius clipping
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.12 blue:0.18 alpha:1].CGColor;
        CALayer *box = [CALayer layer]; box.frame = CGRectMake(8, 8, 48, 48); box.cornerRadius = 16; box.masksToBounds = YES; box.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.3 blue:0.5 alpha:1].CGColor;
        CALayer *c1 = [CALayer layer]; c1.frame = CGRectMake(-8, -8, 36, 36); c1.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.4 blue:0.2 alpha:1].CGColor;
        CALayer *c2 = [CALayer layer]; c2.frame = CGRectMake(20, 20, 36, 36); c2.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.85 blue:0.45 alpha:1].CGColor;
        [box addSublayer:c1]; [box addSublayer:c2]; [root addSublayer:box];
        render_ca_case(car, queue, rt, root, out_dir, "ca_03_masks_to_bounds_corner");
    }
    // 4. layer.mask circular CAShapeLayer
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.10 blue:0.18 alpha:1].CGColor;
        CAGradientLayer *g = [CAGradientLayer layer]; g.frame = CGRectMake(4, 4, 56, 56);
        g.colors = @[(__bridge id)[NSColor colorWithSRGBRed:1 green:0.6 blue:0.1 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.1 green:0.8 blue:0.9 alpha:1].CGColor];
        CAShapeLayer *mask = [CAShapeLayer layer]; mask.frame = g.bounds;
        CGPathRef cp = CGPathCreateWithEllipseInRect(CGRectMake(4, 4, 48, 48), NULL);
        mask.path = cp; CGPathRelease(cp);
        g.mask = mask; [root addSublayer:g];
        render_ca_case(car, queue, rt, root, out_dir, "ca_04_layer_mask_circle");
    }
    // 5. CAShapeLayer Bezier + dashed stroke
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.12 blue:0.16 alpha:1].CGColor;
        CAShapeLayer *sh = [CAShapeLayer layer]; sh.frame = root.bounds;
        CGMutablePathRef p = CGPathCreateMutable();
        CGPathMoveToPoint(p, NULL, 6, 12);
        CGPathAddCurveToPoint(p, NULL, 20, 58, 44, 6, 58, 52);
        sh.path = p; CGPathRelease(p);
        sh.fillColor = nil; sh.strokeColor = [NSColor colorWithSRGBRed:0.98 green:0.82 blue:0.22 alpha:1].CGColor;
        sh.lineWidth = 4.0; sh.lineCap = kCALineCapRound; sh.lineDashPattern = @[@8, @5];
        [root addSublayer:sh];
        render_ca_case(car, queue, rt, root, out_dir, "ca_05_shape_bezier_dash");
    }
    // 6. CAShapeLayer even-odd fill rule (donut)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.15 green:0.18 blue:0.25 alpha:1].CGColor;
        CAShapeLayer *sh = [CAShapeLayer layer]; sh.frame = root.bounds;
        CGMutablePathRef p = CGPathCreateMutable();
        CGPathAddEllipseInRect(p, NULL, CGRectMake(6, 6, 52, 52));
        CGPathAddEllipseInRect(p, NULL, CGRectMake(18, 18, 28, 28));
        sh.path = p; CGPathRelease(p);
        sh.fillRule = kCAFillRuleEvenOdd;
        sh.fillColor = [NSColor colorWithSRGBRed:0.92 green:0.32 blue:0.52 alpha:1].CGColor;
        [root addSublayer:sh];
        render_ca_case(car, queue, rt, root, out_dir, "ca_06_shape_evenodd_fill");
    }
    // 7. CATransform3D perspective rotation
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.10 blue:0.15 alpha:1].CGColor;
        CALayer *card = [CALayer layer]; card.frame = CGRectMake(12, 12, 40, 40);
        card.backgroundColor = [NSColor colorWithSRGBRed:0.25 green:0.75 blue:0.95 alpha:1].CGColor;
        card.borderColor = [NSColor whiteColor].CGColor; card.borderWidth = 3; card.cornerRadius = 6;
        CATransform3D t = CATransform3DIdentity;
        t.m34 = -1.0 / 120.0;
        t = CATransform3DRotate(t, 0.55, 0, 1, 0);
        t = CATransform3DRotate(t, 0.35, 1, 0, 0);
        card.transform = t;
        [root addSublayer:card];
        render_ca_case(car, queue, rt, root, out_dir, "ca_07_transform3d_persp");
    }
    // 8. Radial CAGradientLayer
    {
        CAGradientLayer *g = [CAGradientLayer layer]; g.frame = CGRectMake(0,0,W,H);
        g.type = kCAGradientLayerRadial;
        g.colors = @[(__bridge id)[NSColor colorWithSRGBRed:1 green:0.95 blue:0.3 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.9 green:0.25 blue:0.35 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.1 green:0.15 blue:0.45 alpha:1].CGColor];
        g.locations = @[@0.0, @0.55, @1.0];
        g.startPoint = CGPointMake(0.4, 0.4); g.endPoint = CGPointMake(1.0, 1.0);
        render_ca_case(car, queue, rt, g, out_dir, "ca_08_gradient_radial");
    }
    // 9. Conic CAGradientLayer
    {
        CAGradientLayer *g = [CAGradientLayer layer]; g.frame = CGRectMake(0,0,W,H);
        g.type = kCAGradientLayerConic;
        g.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.2 blue:0.2 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.2 green:0.9 blue:0.3 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.2 green:0.35 blue:0.95 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.2 blue:0.2 alpha:1].CGColor];
        g.startPoint = CGPointMake(0.5, 0.5); g.endPoint = CGPointMake(1.0, 0.5);
        render_ca_case(car, queue, rt, g, out_dir, "ca_09_gradient_conic");
    }
    // 10. Alpha blending & group opacity
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.15 blue:0.20 alpha:1].CGColor;
        CALayer *grp = [CALayer layer]; grp.frame = CGRectMake(0,0,W,H); grp.opacity = 0.65f; grp.allowsGroupOpacity = YES;
        CALayer *a = [CALayer layer]; a.frame = CGRectMake(8, 8, 34, 34); a.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.25 blue:0.2 alpha:1].CGColor;
        CALayer *b = [CALayer layer]; b.frame = CGRectMake(22, 22, 34, 34); b.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.85 blue:0.95 alpha:1].CGColor;
        [grp addSublayer:a]; [grp addSublayer:b]; [root addSublayer:grp];
        render_ca_case(car, queue, rt, root, out_dir, "ca_10_alpha_group_opacity");
    }
    // 11. CATextLayer (CoreText)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.16 blue:0.28 alpha:1].CGColor;
        CATextLayer *tl = [CATextLayer layer]; tl.frame = CGRectMake(4, 16, 56, 32);
        tl.string = @"GPU"; tl.fontSize = 22; tl.alignmentMode = kCAAlignmentCenter;
        tl.foregroundColor = [NSColor colorWithSRGBRed:0.98 green:0.90 blue:0.35 alpha:1].CGColor;
        tl.contentsScale = 1.0;
        [root addSublayer:tl];
        render_ca_case(car, queue, rt, root, out_dir, "ca_11_text_layer_coretext");
    }
    // 12. CALayer.filters (CIFilter CIGaussianBlur)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.10 blue:0.15 alpha:1].CGColor;
        CALayer *sq = [CALayer layer]; sq.frame = CGRectMake(14, 14, 36, 36);
        sq.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.45 blue:0.15 alpha:1].CGColor;
        CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"];
        [blur setValue:@3.0 forKey:kCIInputRadiusKey];
        sq.filters = @[blur];
        [root addSublayer:sq];
        render_ca_case(car, queue, rt, root, out_dir, "ca_12_cifilter_blur_layer");
    }
    // 13. CALayer.backgroundFilters (CIFilter CIColorInvert)
    {
        CAGradientLayer *root = [CAGradientLayer layer]; root.frame = CGRectMake(0,0,W,H);
        root.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.65 blue:0.90 alpha:1].CGColor,
                        (__bridge id)[NSColor colorWithSRGBRed:0.90 green:0.30 blue:0.25 alpha:1].CGColor];
        CALayer *panel = [CALayer layer]; panel.frame = CGRectMake(12, 12, 40, 40); panel.cornerRadius = 8; panel.masksToBounds = YES;
        panel.backgroundColor = [NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:0.12].CGColor;
        CIFilter *inv = [CIFilter filterWithName:@"CIColorInvert"];
        panel.backgroundFilters = @[inv];
        [root addSublayer:panel];
        render_ca_case(car, queue, rt, root, out_dir, "ca_13_cifilter_bg_invert");
    }
    // 14. CAReplicatorLayer ring
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.10 blue:0.16 alpha:1].CGColor;
        CAReplicatorLayer *rep = [CAReplicatorLayer layer]; rep.frame = root.bounds;
        rep.instanceCount = 8;
        rep.instanceTransform = CATransform3DMakeRotation(M_PI / 4.0, 0, 0, 1);
        rep.instanceRedOffset = -0.08f; rep.instanceGreenOffset = 0.06f; rep.instanceBlueOffset = 0.05f;
        CALayer *dot = [CALayer layer]; dot.frame = CGRectMake(28, 6, 8, 12); dot.cornerRadius = 4;
        dot.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.35 blue:0.35 alpha:1].CGColor;
        [rep addSublayer:dot]; [root addSublayer:rep];
        render_ca_case(car, queue, rt, root, out_dir, "ca_14_replicator_ring");
    }
    // 15. Continuous squircle + asymmetric maskedCorners
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.14 green:0.14 blue:0.18 alpha:1].CGColor;
        CALayer *c = [CALayer layer]; c.frame = CGRectMake(10, 10, 44, 44);
        c.backgroundColor = [NSColor colorWithSRGBRed:0.30 green:0.82 blue:0.62 alpha:1].CGColor;
        c.cornerRadius = 18; c.cornerCurve = kCACornerCurveContinuous;
        c.maskedCorners = kCALayerMinXMinYCorner | kCALayerMaxXMaxYCorner;
        c.borderWidth = 3; c.borderColor = [NSColor colorWithSRGBRed:0.95 green:0.95 blue:0.98 alpha:1].CGColor;
        [root addSublayer:c];
        render_ca_case(car, queue, rt, root, out_dir, "ca_15_squircle_masked_corners");
    }
    // 16. Nested compositing + CGImage contents + rotation
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0,0,W,H); root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.12 blue:0.18 alpha:1].CGColor;
        CALayer *imgL = [CALayer layer]; imgL.frame = CGRectMake(10, 10, 44, 44);
        imgL.contents = (__bridge id)checkerImg; imgL.cornerRadius = 8; imgL.masksToBounds = YES;
        imgL.transform = CATransform3DMakeRotation(0.35, 0, 0, 1);
        CALayer *badge = [CALayer layer]; badge.frame = CGRectMake(26, 26, 16, 16); badge.cornerRadius = 8;
        badge.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.25 blue:0.35 alpha:0.9].CGColor;
        [imgL addSublayer:badge]; [root addSublayer:imgL];
        render_ca_case(car, queue, rt, root, out_dir, "ca_16_nested_contents_rot");
    }

    CGImageRelease(checkerImg);
}

// ---------------------------------------------------------------------------
// Suite 5: 2D App Common Workloads (40 cases: app2d_01 .. app2d_40)
//   QuartzCore blend modes, backdrop frosted glass, shadowPath, 9-slice,
//   contentsRect atlas, Display P3 wide gamut, grayscale/alpha-only,
//   CAShapeLayer stroke/join, shouldRasterize, nested rotated clip, rich text,
//   plus CoreImage 2D scaling (Lanczos/Bicubic), blurs, tone adjust, halftones,
//   distortions, QR code, 3D LUT (CIColorCube), and custom CIKernel chains.
// ---------------------------------------------------------------------------
static CGImageRef make_p3_gradient_cgimage(int w, int h) {
    uint8_t *px = (uint8_t *)malloc((size_t)(w * h * 4));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t *p = px + (y * w + x) * 4;
            p[0] = (uint8_t)((x * 255) / (w - 1));
            p[1] = (uint8_t)((y * 255) / (h - 1));
            p[2] = (uint8_t)(255 - ((x + y) * 127) / (w + h - 2));
            p[3] = 255;
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    CGContextRef ctx = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)(w * 4), cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(px);
    return img;
}

static CGImageRef make_9slice_cgimage(int w, int h) {
    uint8_t *px = (uint8_t *)malloc((size_t)(w * h * 4));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            uint8_t *p = px + (y * w + x) * 4;
            int border = (x < 6 || x >= w - 6 || y < 6 || y >= h - 6);
            int corner = ((x < 6 || x >= w - 6) && (y < 6 || y >= h - 6));
            p[0] = corner ? 245 : (border ? 60 : 40);
            p[1] = corner ? 90  : (border ? 190 : 110);
            p[2] = corner ? 50  : (border ? 240 : 210);
            p[3] = 255;
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)(w * 4), cs,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(px);
    return img;
}

static CGImageRef make_gray_cgimage(int w, int h) {
    uint8_t *px = (uint8_t *)malloc((size_t)(w * h));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int dx = x - w / 2, dy = y - h / 2;
            float r = sqrtf((float)(dx * dx + dy * dy)) / (float)(w / 2);
            float v = 0.5f + 0.5f * cosf(r * 12.0f);
            px[y * w + x] = (uint8_t)(v * 255.0f);
        }
    }
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceGray();
    CGContextRef ctx = CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)w, cs, kCGImageAlphaNone);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CGContextRelease(ctx);
    CGColorSpaceRelease(cs);
    free(px);
    return img;
}

static CALayer *make_blend_scene_ca(const char *filterName) {
    const int W = 64, H = 64;
    CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
    CAGradientLayer *bg = [CAGradientLayer layer]; bg.frame = root.bounds;
    bg.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.35 blue:0.85 alpha:1].CGColor,
                  (__bridge id)[NSColor colorWithSRGBRed:0.92 green:0.55 blue:0.18 alpha:1].CGColor,
                  (__bridge id)[NSColor colorWithSRGBRed:0.20 green:0.82 blue:0.48 alpha:1].CGColor];
    bg.startPoint = CGPointMake(0, 0); bg.endPoint = CGPointMake(1, 1);
    [root addSublayer:bg];

    CAGradientLayer *top = [CAGradientLayer layer]; top.frame = CGRectMake(8, 8, 48, 48);
    top.cornerRadius = 10; top.masksToBounds = YES;
    top.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.20 blue:0.35 alpha:0.9].CGColor,
                   (__bridge id)[NSColor colorWithSRGBRed:0.25 green:0.85 blue:0.95 alpha:0.9].CGColor];
    top.startPoint = CGPointMake(1, 0); top.endPoint = CGPointMake(0, 1);
    CIFilter *bf = [CIFilter filterWithName:[NSString stringWithUTF8String:filterName]];
    if (bf) top.compositingFilter = bf;
    [root addSublayer:top];
    return root;
}

static void run_2d_app_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5: 2D App Common Workloads (40 cases) ===\n");
    const int W = 64, H = 64;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:W height:H mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> rt = [dev newTextureWithDescriptor:td];
    CARenderer *car = [CARenderer rendererWithMTLTexture:rt options:@{kCARendererMetalCommandQueue: queue}];
    car.bounds = CGRectMake(0, 0, W, H);

    CGImageRef checkerImg = make_checker_cgimage(64, 64);
    CGImageRef p3Img = make_p3_gradient_cgimage(48, 48);
    CGImageRef sliceImg = make_9slice_cgimage(24, 24);
    CGImageRef grayImg = make_gray_cgimage(48, 48);

    // --- Part A: QuartzCore 2D App Cases (app2d_01 .. app2d_22) ---
    render_ca_case(car, queue, rt, make_blend_scene_ca("CIMultiplyBlendMode"),   out_dir, "app2d_01_ca_blend_multiply");
    render_ca_case(car, queue, rt, make_blend_scene_ca("CIScreenBlendMode"),     out_dir, "app2d_02_ca_blend_screen");
    render_ca_case(car, queue, rt, make_blend_scene_ca("CIOverlayBlendMode"),    out_dir, "app2d_03_ca_blend_overlay");
    render_ca_case(car, queue, rt, make_blend_scene_ca("CIDifferenceBlendMode"), out_dir, "app2d_04_ca_blend_difference");
    render_ca_case(car, queue, rt, make_blend_scene_ca("CIColorDodgeBlendMode"), out_dir, "app2d_05_ca_blend_color_dodge");
    render_ca_case(car, queue, rt, make_blend_scene_ca("CIColorBurnBlendMode"),  out_dir, "app2d_06_ca_blend_color_burn");
    render_ca_case(car, queue, rt, make_blend_scene_ca("CISoftLightBlendMode"),  out_dir, "app2d_07_ca_blend_soft_light");
    render_ca_case(car, queue, rt, make_blend_scene_ca("CIHardLightBlendMode"),  out_dir, "app2d_08_ca_blend_hard_light");

    // 9. HSL blend modes (Hue / Saturation / Luminosity)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *bg = [CAGradientLayer layer]; bg.frame = root.bounds;
        bg.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.85 green:0.25 blue:0.20 alpha:1].CGColor,
                      (__bridge id)[NSColor colorWithSRGBRed:0.20 green:0.55 blue:0.90 alpha:1].CGColor];
        [root addSublayer:bg];
        const char *modes[3] = {"CIHueBlendMode", "CISaturationBlendMode", "CILuminosityBlendMode"};
        for (int i = 0; i < 3; ++i) {
            CALayer *l = [CALayer layer]; l.frame = CGRectMake(4 + i * 19, 10, 18, 44); l.cornerRadius = 4;
            l.backgroundColor = [NSColor colorWithSRGBRed:(i==0?0.2:0.9) green:(i==1?0.9:0.4) blue:(i==2?0.95:0.2) alpha:1].CGColor;
            l.compositingFilter = [CIFilter filterWithName:[NSString stringWithUTF8String:modes[i]]];
            [root addSublayer:l];
        }
        render_ca_case(car, queue, rt, root, out_dir, "app2d_09_ca_blend_hsl");
    }
    // 10. Backdrop frosted glass (NSVisualEffectView-style blur + saturation + rounded clip)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        CALayer *bg = [CALayer layer]; bg.frame = root.bounds; bg.contents = (__bridge id)checkerImg;
        [root addSublayer:bg];
        CALayer *glass = [CALayer layer]; glass.frame = CGRectMake(10, 10, 44, 44);
        glass.cornerRadius = 12; glass.masksToBounds = YES;
        glass.backgroundColor = [NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:0.22].CGColor;
        glass.borderWidth = 1.5; glass.borderColor = [NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:0.55].CGColor;
        CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"]; [blur setValue:@3.5 forKey:kCIInputRadiusKey];
        CIFilter *sat = [CIFilter filterWithName:@"CIColorControls"]; [sat setValue:@1.6 forKey:kCIInputSaturationKey]; [sat setValue:@0.08 forKey:kCIInputBrightnessKey];
        glass.backgroundFilters = @[blur, sat];
        [root addSublayer:glass];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_10_ca_backdrop_frosted_glass");
    }
    // 11. Non-rectangular star shadowPath
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.93 green:0.94 blue:0.97 alpha:1].CGColor;
        CAShapeLayer *star = [CAShapeLayer layer]; star.frame = CGRectMake(10, 10, 44, 44);
        CGMutablePathRef sp = CGPathCreateMutable();
        for (int i = 0; i < 10; ++i) {
            double ang = i * M_PI / 5.0 - M_PI / 2.0;
            double r = (i & 1) ? 9.0 : 20.0;
            CGFloat px = (CGFloat)(22.0 + r * cos(ang)), py = (CGFloat)(22.0 + r * sin(ang));
            if (i == 0) CGPathMoveToPoint(sp, NULL, px, py); else CGPathAddLineToPoint(sp, NULL, px, py);
        }
        CGPathCloseSubpath(sp);
        star.path = sp; star.fillColor = [NSColor colorWithSRGBRed:0.95 green:0.65 blue:0.15 alpha:1].CGColor;
        star.shadowPath = sp; star.shadowColor = [NSColor colorWithSRGBRed:0.15 green:0.10 blue:0.35 alpha:1].CGColor;
        star.shadowOpacity = 0.85f; star.shadowRadius = 4.0; star.shadowOffset = CGSizeMake(3, -3);
        [root addSublayer:star];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_11_ca_shadow_path_star");
        CGPathRelease(sp);
    }
    // 12. 9-slice contentsCenter button stretch
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.14 blue:0.18 alpha:1].CGColor;
        CALayer *btn = [CALayer layer]; btn.frame = CGRectMake(4, 14, 56, 36);
        btn.contents = (__bridge id)sliceImg;
        btn.contentsCenter = CGRectMake(0.25, 0.25, 0.5, 0.5);
        [root addSublayer:btn];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_12_ca_contents_center_9slice");
    }
    // 13. contentsRect sprite atlas crop + kCAFilterNearest
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.10 blue:0.12 alpha:1].CGColor;
        for (int i = 0; i < 4; ++i) {
            CALayer *sp = [CALayer layer];
            sp.frame = CGRectMake(4 + (i & 1) * 30, 4 + (i >> 1) * 30, 26, 26);
            sp.contents = (__bridge id)checkerImg;
            sp.contentsRect = CGRectMake((i & 1) * 0.25, (i >> 1) * 0.25, 0.375, 0.375);
            sp.magnificationFilter = kCAFilterNearest;
            sp.minificationFilter = kCAFilterNearest;
            [root addSublayer:sp];
        }
        render_ca_case(car, queue, rt, root, out_dir, "app2d_13_ca_contents_rect_atlas");
    }
    // 14. Display P3 wide-gamut CGImage composited with sRGB layer
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.15 green:0.15 blue:0.18 alpha:1].CGColor;
        CALayer *p3L = [CALayer layer]; p3L.frame = CGRectMake(8, 8, 48, 48); p3L.cornerRadius = 8; p3L.masksToBounds = YES;
        p3L.contents = (__bridge id)p3Img;
        [root addSublayer:p3L];
        CALayer *ov = [CALayer layer]; ov.frame = CGRectMake(20, 20, 24, 24); ov.cornerRadius = 12;
        ov.backgroundColor = [NSColor colorWithDisplayP3Red:1.0 green:0.15 blue:0.25 alpha:0.65].CGColor;
        [root addSublayer:ov];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_14_ca_p3_wide_gamut");
    }
    // 15. 8-bit grayscale CGImage + opacity
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.18 green:0.26 blue:0.42 alpha:1].CGColor;
        CALayer *g = [CALayer layer]; g.frame = CGRectMake(8, 8, 48, 48); g.cornerRadius = 10; g.masksToBounds = YES;
        g.contents = (__bridge id)grayImg; g.opacity = 0.85f;
        [root addSublayer:g];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_15_ca_grayscale_contents");
    }
    // 16. CAShapeLayer circular progress ring (strokeStart/strokeEnd + Round cap)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.10 blue:0.15 alpha:1].CGColor;
        CGMutablePathRef arc = CGPathCreateMutable();
        CGPathAddEllipseInRect(arc, NULL, CGRectMake(10, 10, 44, 44));
        CAShapeLayer *track = [CAShapeLayer layer]; track.frame = root.bounds; track.path = arc;
        track.fillColor = nil; track.strokeColor = [NSColor colorWithSRGBRed:0.25 green:0.28 blue:0.35 alpha:1].CGColor; track.lineWidth = 6.0;
        CAShapeLayer *prog = [CAShapeLayer layer]; prog.frame = root.bounds; prog.path = arc;
        prog.fillColor = nil; prog.strokeColor = [NSColor colorWithSRGBRed:0.20 green:0.82 blue:0.95 alpha:1].CGColor;
        prog.lineWidth = 6.0; prog.lineCap = kCALineCapRound; prog.strokeStart = 0.12; prog.strokeEnd = 0.78;
        [root addSublayer:track]; [root addSublayer:prog];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_16_ca_shape_progress_ring");
        CGPathRelease(arc);
    }
    // 17. CAShapeLayer bevel vs miter joins + thin 0.75px stroke
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.11 blue:0.16 alpha:1].CGColor;
        CGMutablePathRef z1 = CGPathCreateMutable();
        CGPathMoveToPoint(z1, NULL, 6, 12); CGPathAddLineToPoint(z1, NULL, 26, 42); CGPathAddLineToPoint(z1, NULL, 34, 12); CGPathAddLineToPoint(z1, NULL, 58, 42);
        CAShapeLayer *s1 = [CAShapeLayer layer]; s1.frame = root.bounds; s1.path = z1; s1.fillColor = nil;
        s1.strokeColor = [NSColor colorWithSRGBRed:0.98 green:0.42 blue:0.22 alpha:1].CGColor;
        s1.lineWidth = 5.0; s1.lineJoin = kCALineJoinBevel; s1.lineCap = kCALineCapSquare;
        CGMutablePathRef z2 = CGPathCreateMutable();
        CGPathMoveToPoint(z2, NULL, 6, 52); CGPathAddLineToPoint(z2, NULL, 32, 34); CGPathAddLineToPoint(z2, NULL, 58, 56);
        CAShapeLayer *s2 = [CAShapeLayer layer]; s2.frame = root.bounds; s2.path = z2; s2.fillColor = nil;
        s2.strokeColor = [NSColor colorWithSRGBRed:0.35 green:0.95 blue:0.65 alpha:1].CGColor;
        s2.lineWidth = 1.0; s2.lineJoin = kCALineJoinMiter; s2.miterLimit = 2.0;
        [root addSublayer:s1]; [root addSublayer:s2];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_17_ca_shape_bevel_miter");
        CGPathRelease(z1); CGPathRelease(z2);
    }
    // 18. shouldRasterize = YES + rotation + opacity
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.14 blue:0.22 alpha:1].CGColor;
        CALayer *card = [CALayer layer]; card.frame = CGRectMake(12, 12, 40, 40);
        card.backgroundColor = [NSColor colorWithSRGBRed:0.90 green:0.32 blue:0.42 alpha:1].CGColor;
        card.cornerRadius = 8; card.shouldRasterize = YES; card.rasterizationScale = 2.0;
        card.opacity = 0.85f; card.transform = CATransform3DMakeRotation(0.3, 0, 0, 1);
        CALayer *inner = [CALayer layer]; inner.frame = CGRectMake(8, 8, 24, 24); inner.cornerRadius = 12;
        inner.backgroundColor = [NSColor colorWithSRGBRed:0.98 green:0.85 blue:0.25 alpha:1].CGColor;
        [card addSublayer:inner]; [root addSublayer:card];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_18_ca_should_rasterize");
    }
    // 19. Nested double rotated rounded masksToBounds clipping
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.12 blue:0.16 alpha:1].CGColor;
        CALayer *outer = [CALayer layer]; outer.frame = CGRectMake(8, 8, 48, 48);
        outer.cornerRadius = 12; outer.masksToBounds = YES;
        outer.backgroundColor = [NSColor colorWithSRGBRed:0.22 green:0.36 blue:0.68 alpha:1].CGColor;
        outer.transform = CATransform3DMakeRotation(0.28, 0, 0, 1);
        CALayer *mid = [CALayer layer]; mid.frame = CGRectMake(6, 6, 36, 36);
        mid.cornerRadius = 10; mid.masksToBounds = YES;
        mid.backgroundColor = [NSColor colorWithSRGBRed:0.92 green:0.45 blue:0.22 alpha:1].CGColor;
        mid.transform = CATransform3DMakeRotation(-0.55, 0, 0, 1);
        CALayer *dot = [CALayer layer]; dot.frame = CGRectMake(-4, -4, 28, 28);
        dot.backgroundColor = [NSColor colorWithSRGBRed:0.30 green:0.92 blue:0.58 alpha:1].CGColor;
        [mid addSublayer:dot]; [outer addSublayer:mid]; [root addSublayer:outer];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_19_ca_nested_rot_clip");
    }
    // 20. CATextLayer rich NSAttributedString (multi-color + underline + bold + shadow)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.09 green:0.10 blue:0.15 alpha:1].CGColor;
        CATextLayer *tl = [CATextLayer layer]; tl.frame = CGRectMake(2, 8, 60, 48);
        tl.wrapped = YES; tl.contentsScale = 2.0;
        NSMutableAttributedString *as = [[NSMutableAttributedString alloc] initWithString:@"Hi\n2D"];
        [as addAttributes:@{NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:1 green:0.8 blue:0.2 alpha:1],
                            NSFontAttributeName: [NSFont boldSystemFontOfSize:18],
                            NSUnderlineStyleAttributeName: @(NSUnderlineStyleSingle)} range:NSMakeRange(0, 2)];
        [as addAttributes:@{NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.3 green:0.85 blue:1 alpha:1],
                            NSFontAttributeName: [NSFont systemFontOfSize:16]} range:NSMakeRange(3, 2)];
        tl.string = as;
        tl.shadowColor = [NSColor blackColor].CGColor; tl.shadowOpacity = 0.9f; tl.shadowRadius = 2; tl.shadowOffset = CGSizeMake(1, -1);
        [root addSublayer:tl];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_20_ca_text_attributed_rich");
    }
    // 21. UI Card: rounded + border + inner shadow + gradient header + badge
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.88 green:0.90 blue:0.94 alpha:1].CGColor;
        CALayer *card = [CALayer layer]; card.frame = CGRectMake(6, 6, 52, 52);
        card.cornerRadius = 10; card.masksToBounds = YES;
        card.backgroundColor = [NSColor whiteColor].CGColor;
        card.borderWidth = 2; card.borderColor = [NSColor colorWithSRGBRed:0.25 green:0.50 blue:0.92 alpha:1].CGColor;
        CAGradientLayer *hdr = [CAGradientLayer layer]; hdr.frame = CGRectMake(0, 34, 52, 18);
        hdr.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.20 green:0.48 blue:0.95 alpha:1].CGColor,
                       (__bridge id)[NSColor colorWithSRGBRed:0.45 green:0.25 blue:0.90 alpha:1].CGColor];
        hdr.startPoint = CGPointMake(0, 0.5); hdr.endPoint = CGPointMake(1, 0.5);
        [card addSublayer:hdr];
        CALayer *pill = [CALayer layer]; pill.frame = CGRectMake(8, 10, 36, 14); pill.cornerRadius = 7;
        pill.backgroundColor = [NSColor colorWithSRGBRed:0.18 green:0.78 blue:0.48 alpha:1].CGColor;
        [card addSublayer:pill];
        [root addSublayer:card];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_21_ca_ui_card_composite");
    }
    // 22. Multi-CIFilter chain on CALayer.filters (GaussianBlur + ColorMatrix)
    {
        CALayer *root = [CALayer layer]; root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.12 blue:0.16 alpha:1].CGColor;
        CALayer *box = [CALayer layer]; box.frame = CGRectMake(12, 12, 40, 40); box.cornerRadius = 8;
        box.contents = (__bridge id)checkerImg;
        CIFilter *bl = [CIFilter filterWithName:@"CIGaussianBlur"]; [bl setValue:@2.0 forKey:kCIInputRadiusKey];
        CIFilter *cm = [CIFilter filterWithName:@"CIColorMatrix"];
        [cm setValue:[CIVector vectorWithX:0.2 Y:0.8 Z:0.1 W:0] forKey:@"inputRVector"];
        [cm setValue:[CIVector vectorWithX:0.1 Y:0.2 Z:0.9 W:0] forKey:@"inputGVector"];
        [cm setValue:[CIVector vectorWithX:0.9 Y:0.1 Z:0.2 W:0] forKey:@"inputBVector"];
        box.filters = @[bl, cm];
        [root addSublayer:box];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_22_ca_multi_cifilter_chain");
    }

    // --- Part B: CoreImage 2D App Cases (app2d_23 .. app2d_40) ---
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev options:@{kCIContextWorkingColorSpace: (__bridge id)srgb}];
    uint8_t *srcPx = (uint8_t *)malloc((size_t)(W * H * 4));
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint8_t *p = srcPx + (y * W + x) * 4;
            int dx = x - 32, dy = y - 32;
            int inCirc = (dx * dx + dy * dy < 18 * 18);
            p[0] = (uint8_t)(inCirc ? 230 : (x * 4));
            p[1] = (uint8_t)(inCirc ? 95  : (y * 4));
            p[2] = (uint8_t)(inCirc ? 45  : (255 - ((x + y) * 2)));
            p[3] = 255;
        }
    }
    NSData *srcData = [NSData dataWithBytesNoCopy:srcPx length:(size_t)(W * H * 4) freeWhenDone:YES];
    CIImage *srcA = [CIImage imageWithBitmapData:srcData bytesPerRow:(size_t)(W * 4) size:CGSizeMake(W, H) format:kCIFormatRGBA8 colorSpace:srgb];
    CIImage *srcB = [CIImage imageWithCGImage:checkerImg];
    CGRect full = CGRectMake(0, 0, W, H);

    void (^renderCI)(CIImage *, const char *) = ^(CIImage *img, const char *name) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[img imageByCroppingToRect:full] toMTLTexture:rt commandBuffer:cb bounds:full colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, name, rt, W, H);
    };

    // 23. CIColorDodgeBlendMode + CIColorBurnBlendMode
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIColorDodgeBlendMode" withInputParameters:@{kCIInputImageKey: srcB, kCIInputBackgroundImageKey: srcA}];
        CIFilter *f2 = [CIFilter filterWithName:@"CIColorBurnBlendMode" withInputParameters:@{kCIInputImageKey: srcA, kCIInputBackgroundImageKey: f1.outputImage}];
        renderCI(f2.outputImage, "app2d_23_ci_color_dodge_burn");
    }
    // 24. CIHueBlendMode + CILuminosityBlendMode
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIHueBlendMode" withInputParameters:@{kCIInputImageKey: srcB, kCIInputBackgroundImageKey: srcA}];
        CIFilter *f2 = [CIFilter filterWithName:@"CILuminosityBlendMode" withInputParameters:@{kCIInputImageKey: srcA, kCIInputBackgroundImageKey: f1.outputImage}];
        renderCI(f2.outputImage, "app2d_24_ci_hsl_blend_modes");
    }
    // 25. CILanczosScaleTransform
    {
        CIFilter *f = [CIFilter filterWithName:@"CILanczosScaleTransform" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], kCIInputScaleKey: @0.75, kCIInputAspectRatioKey: @1.15}];
        renderCI([f.outputImage imageByClampingToExtent], "app2d_25_ci_lanczos_scale");
    }
    // 26. CIBicubicScaleTransform
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBicubicScaleTransform" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], kCIInputScaleKey: @1.35, kCIInputAspectRatioKey: @0.9, @"inputB": @0.0, @"inputC": @0.5}];
        renderCI([f.outputImage imageByClampingToExtent], "app2d_26_ci_bicubic_scale");
    }
    // 27. CIDiscBlur
    {
        CIFilter *f = [CIFilter filterWithName:@"CIDiscBlur" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], kCIInputRadiusKey: @4.0}];
        renderCI(f.outputImage, "app2d_27_ci_disc_blur");
    }
    // 28. CIMotionBlur
    {
        CIFilter *f = [CIFilter filterWithName:@"CIMotionBlur" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], kCIInputRadiusKey: @6.0, kCIInputAngleKey: @0.6}];
        renderCI(f.outputImage, "app2d_28_ci_motion_blur");
    }
    // 29. CIZoomBlur
    {
        CIFilter *f = [CIFilter filterWithName:@"CIZoomBlur" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], @"inputAmount": @10.0}];
        renderCI(f.outputImage, "app2d_29_ci_zoom_blur");
    }
    // 30. CIMaskedVariableBlur
    {
        CIImage *maskImg = [CIImage imageWithCGImage:grayImg];
        CIFilter *f = [CIFilter filterWithName:@"CIMaskedVariableBlur" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], @"inputMask": [maskImg imageByClampingToExtent], kCIInputRadiusKey: @5.0}];
        renderCI(f.outputImage, "app2d_30_ci_masked_variable_blur");
    }
    // 31. CIHighlightShadowAdjust
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHighlightShadowAdjust" withInputParameters:@{
            kCIInputImageKey: srcA, @"inputHighlightAmount": @0.65, @"inputShadowAmount": @0.45, kCIInputRadiusKey: @3.0}];
        renderCI(f.outputImage, "app2d_31_ci_highlight_shadow");
    }
    // 32. CIVibrance + CITemperatureAndTint
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIVibrance" withInputParameters:@{kCIInputImageKey: srcA, @"inputAmount": @0.8}];
        CIFilter *f2 = [CIFilter filterWithName:@"CITemperatureAndTint" withInputParameters:@{
            kCIInputImageKey: f1.outputImage, @"inputNeutral": [CIVector vectorWithX:6500 Y:0], @"inputTargetNeutral": [CIVector vectorWithX:4800 Y:15]}];
        renderCI(f2.outputImage, "app2d_32_ci_vibrance_temp_tint");
    }
    // 33. CICMYKHalftone
    {
        CIFilter *f = [CIFilter filterWithName:@"CICMYKHalftone" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputWidthKey: @6.0, kCIInputAngleKey: @0.3, kCIInputSharpnessKey: @0.7}];
        renderCI(f.outputImage, "app2d_33_ci_cmyk_halftone");
    }
    // 34. CIHexagonalPixellate
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHexagonalPixellate" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputScaleKey: @8.0}];
        renderCI(f.outputImage, "app2d_34_ci_hex_pixellate");
    }
    // 35. CITwirlDistortion + CIBumpDistortion
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CITwirlDistortion" withInputParameters:@{
            kCIInputImageKey: [srcA imageByClampingToExtent], kCIInputCenterKey: [CIVector vectorWithX:26 Y:32], kCIInputRadiusKey: @26.0, kCIInputAngleKey: @1.8}];
        CIFilter *f2 = [CIFilter filterWithName:@"CIBumpDistortion" withInputParameters:@{
            kCIInputImageKey: [f1.outputImage imageByClampingToExtent], kCIInputCenterKey: [CIVector vectorWithX:40 Y:32], kCIInputRadiusKey: @22.0, kCIInputScaleKey: @0.5}];
        renderCI(f2.outputImage, "app2d_35_ci_twirl_bump_distort");
    }
    // 36. CIPerspectiveCorrection
    {
        CIFilter *f = [CIFilter filterWithName:@"CIPerspectiveCorrection" withInputParameters:@{
            kCIInputImageKey: [srcB imageByClampingToExtent],
            @"inputTopLeft": [CIVector vectorWithX:8 Y:56], @"inputTopRight": [CIVector vectorWithX:54 Y:58],
            @"inputBottomLeft": [CIVector vectorWithX:4 Y:6], @"inputBottomRight": [CIVector vectorWithX:60 Y:10]}];
        renderCI([f.outputImage imageByClampingToExtent], "app2d_36_ci_perspective_correct");
    }
    // 37. CIEdges + CIComicEffect
    {
        CIFilter *f = [CIFilter filterWithName:@"CIComicEffect" withInputParameters:@{kCIInputImageKey: [srcA imageByClampingToExtent]}];
        renderCI(f.outputImage, "app2d_37_ci_comic_effect");
    }
    // 38. CIQRCodeGenerator + nearest-neighbor scale
    {
        CIFilter *qr = [CIFilter filterWithName:@"CIQRCodeGenerator"];
        [qr setValue:[@"VMIA-2D-DIFF" dataUsingEncoding:NSUTF8StringEncoding] forKey:@"inputMessage"];
        [qr setValue:@"M" forKey:@"inputCorrectionLevel"];
        CIImage *qimg = [qr.outputImage imageBySamplingNearest];
        qimg = [qimg imageByApplyingTransform:CGAffineTransformMakeScale(2.0, 2.0)];
        renderCI([qimg imageByClampingToExtent], "app2d_38_ci_qrcode_gen");
    }
    // 39. Display P3 CIImage + 3D LUT (CIColorCube 8x8x8)
    {
        const int dim = 8;
        float *cubeData = (float *)malloc((size_t)(dim * dim * dim * 4) * sizeof(float));
        for (int b = 0; b < dim; ++b) {
            for (int g = 0; g < dim; ++g) {
                for (int r = 0; r < dim; ++r) {
                    int idx = ((b * dim + g) * dim + r) * 4;
                    float rf = (float)r / (dim - 1), gf = (float)g / (dim - 1), bf = (float)b / (dim - 1);
                    // Teal-orange filmic 3D LUT
                    cubeData[idx + 0] = fminf(1.0f, rf * 0.85f + gf * 0.25f);
                    cubeData[idx + 1] = fminf(1.0f, gf * 0.90f + bf * 0.15f);
                    cubeData[idx + 2] = fminf(1.0f, bf * 0.75f + rf * 0.20f + 0.05f);
                    cubeData[idx + 3] = 1.0f;
                }
            }
        }
        NSData *cd = [NSData dataWithBytesNoCopy:cubeData length:(size_t)(dim * dim * dim * 4) * sizeof(float) freeWhenDone:YES];
        CIImage *p3CI = [CIImage imageWithCGImage:p3Img];
        CIFilter *lut = [CIFilter filterWithName:@"CIColorCube" withInputParameters:@{
            kCIInputImageKey: [p3CI imageByClampingToExtent], @"inputCubeDimension": @(dim), @"inputCubeData": cd}];
        renderCI(lut.outputImage, "app2d_39_ci_p3_color_cube_lut");
    }
    // 40. Custom CIWarpKernel + CIColorKernel chain
    {
        #pragma clang diagnostic push
        #pragma clang diagnostic ignored "-Wdeprecated-declarations"
        CIWarpKernel *wk = [CIWarpKernel kernelWithString:
            @"kernel vec2 waveWarp(float amp, float freq) { vec2 d = destCoord(); return vec2(d.x + sin(d.y * freq) * amp, d.y + cos(d.x * freq) * amp); }"];
        CIColorKernel *ck = [CIColorKernel kernelWithString:
            @"kernel vec4 tintShift(__sample s, float k) { return vec4(clamp(s.r * (1.0 + k), 0.0, 1.0), s.g * 0.9, clamp(s.b + 0.15 * k, 0.0, 1.0), s.a); }"];
        #pragma clang diagnostic pop
        CIImage *wout = [wk applyWithExtent:full roiCallback:^CGRect(int idx, CGRect r) { (void)idx; return CGRectInset(r, -6, -6); }
                                 inputImage:[srcA imageByClampingToExtent] arguments:@[@3.5, @0.2]];
        CIImage *cout = [ck applyWithExtent:full arguments:@[wout, @0.35]];
        renderCI(cout, "app2d_40_ci_custom_warp_color_kernel");
    }

    CGColorSpaceRelease(srgb);
    CGImageRelease(checkerImg);
    CGImageRelease(p3Img);
    CGImageRelease(sliceImg);
    CGImageRelease(grayImg);
}

// Helper: convert IEEE-754 binary16 (uint16_t) to float
static float f16_to_f32_rd(uint16_t h) {
    uint32_t s = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t bits;
    if (e == 0u) {
        if (m == 0u) bits = s;
        else {
            float v = (float)m * (1.0f / 16777216.0f);
            return s ? -v : v;
        }
    } else if (e == 31u) {
        bits = s | 0x7F800000u | (m << 13);
    } else {
        bits = s | ((e + 112u) << 23) | (m << 13);
    }
    float out;
    memcpy(&out, &bits, 4);
    return out;
}

static uint16_t f32_to_f16_rd(float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    uint32_t s = (bits >> 16) & 0x8000u;
    int32_t e = (int32_t)((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = (bits >> 13) & 0x3FFu;
    if (e <= 0) return (uint16_t)s;
    if (e >= 31) return (uint16_t)(s | 0x7C00u);
    return (uint16_t)(s | ((uint32_t)e << 10) | m);
}

static void run_2d_app_wave2_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5b: 2D App Wave 2 (36 cases: app2d_41..76) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    CARenderer *car = [CARenderer rendererWithMTLTexture:rt options:@{kCARendererMetalCommandQueue: queue}];
    car.bounds = CGRectMake(0, 0, W, H);
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);

    // Build a 256x256 high-frequency checkerboard CGImage for trilinear mipmap testing
    CGImageRef hiResImg = NULL;
    {
        const int TW = 256, TH = 256;
        uint8_t *px = (uint8_t *)calloc(1, (size_t)(TW * TH * 4));
        for (int y = 0; y < TH; ++y) {
            for (int x = 0; x < TW; ++x) {
                uint8_t *p = px + (y * TW + x) * 4;
                int chk = ((x / 4) ^ (y / 4)) & 1;
                p[0] = chk ? 240 : 30;
                p[1] = (uint8_t)((x + y) / 2);
                p[2] = chk ? 60 : 220;
                p[3] = 255;
            }
        }
        CGContextRef cg = CGBitmapContextCreate(px, TW, TH, 8, TW * 4, srgb, kCGImageAlphaPremultipliedLast);
        hiResImg = CGBitmapContextCreateImage(cg);
        CGContextRelease(cg);
        free(px);
    }

    // Build a 16-bit half-float RGBA16F CGImage
    CGImageRef hdrImg = NULL;
    {
        CGColorSpaceRef extSrgb = CGColorSpaceCreateWithName(kCGColorSpaceExtendedSRGB);
        uint16_t *px = (uint16_t *)calloc(1, (size_t)(W * H * 4 * sizeof(uint16_t)));
        for (NSUInteger y = 0; y < H; ++y) {
            for (NSUInteger x = 0; x < W; ++x) {
                uint16_t *p = px + (y * W + x) * 4;
                float r = (float)x / 63.0f;
                float g = (float)y / 63.0f;
                float b = 1.0f - 0.5f * (r + g);
                p[0] = f32_to_f16_rd(r);
                p[1] = f32_to_f16_rd(g);
                p[2] = f32_to_f16_rd(b);
                p[3] = f32_to_f16_rd(1.0f);
            }
        }
        CGBitmapInfo bi = (CGBitmapInfo)(kCGBitmapFloatComponents | kCGBitmapByteOrder16Host | kCGImageAlphaPremultipliedLast);
        CGContextRef cg = CGBitmapContextCreate(px, W, H, 16, W * 8, extSrgb, bi);
        hdrImg = CGBitmapContextCreateImage(cg);
        CGContextRelease(cg);
        CGColorSpaceRelease(extSrgb);
        free(px);
    }

    // --- QuartzCore Wave 2 (app2d_41 .. app2d_50) ---

    // 41. CAGradientLayer conic (angular atan2 gradient)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *g = [CAGradientLayer layer];
        g.frame = CGRectMake(0, 0, W, H);
        g.type = kCAGradientLayerConic;
        g.startPoint = CGPointMake(0.5, 0.5);
        g.endPoint = CGPointMake(1.0, 0.5);
        g.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.2 blue:0.2 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.85 blue:0.1 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.1 green:0.8 blue:0.35 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.45 blue:0.95 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.2 blue:0.2 alpha:1.0].CGColor,
        ];
        [root addSublayer:g];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_41_ca_gradient_conic");
    }

    // 42. CAGradientLayer radial off-center + 5 color stops
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *g = [CAGradientLayer layer];
        g.frame = CGRectMake(0, 0, W, H);
        g.type = kCAGradientLayerRadial;
        g.startPoint = CGPointMake(0.3, 0.35);
        g.endPoint = CGPointMake(0.95, 0.9);
        g.locations = @[@0.0, @0.22, @0.5, @0.78, @1.0];
        g.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:1.0 green:1.0 blue:0.9 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.55 blue:0.15 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.75 green:0.15 blue:0.45 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.2 green:0.15 blue:0.65 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.05 green:0.05 blue:0.15 alpha:1.0].CGColor,
        ];
        [root addSublayer:g];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_42_ca_gradient_radial_offcenter");
    }

    // 43. CALayer continuous squircle cornerCurve + maskedCorners
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.14 blue:0.18 alpha:1.0].CGColor;
        CALayer *card = [CALayer layer];
        card.frame = CGRectMake(6, 6, 52, 52);
        card.backgroundColor = [NSColor colorWithSRGBRed:0.22 green:0.62 blue:0.95 alpha:1.0].CGColor;
        card.cornerRadius = 18.0;
        card.cornerCurve = kCACornerCurveContinuous;
        card.maskedCorners = kCALayerMinXMinYCorner | kCALayerMaxXMaxYCorner;
        card.borderWidth = 2.5;
        card.borderColor = [NSColor colorWithSRGBRed:0.95 green:0.85 blue:0.3 alpha:1.0].CGColor;
        card.masksToBounds = YES;
        CALayer *inner = [CALayer layer];
        inner.frame = CGRectMake(0, 26, 52, 26);
        inner.backgroundColor = [NSColor colorWithSRGBRed:0.85 green:0.28 blue:0.42 alpha:1.0].CGColor;
        [card addSublayer:inner];
        [root addSublayer:card];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_43_ca_corner_curve_continuous");
    }

    // 44. CALayer compositingFilter: Darken, Lighten, Exclusion, PinLight
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *bg = [CAGradientLayer layer];
        bg.frame = CGRectMake(0, 0, W, H);
        bg.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.35 blue:0.85 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.95 green:0.65 blue:0.2 alpha:1.0].CGColor,
        ];
        [root addSublayer:bg];
        NSArray *modes = @[@"CIDarkenBlendMode", @"CILightenBlendMode", @"CIExclusionBlendMode", @"CIPinLightBlendMode"];
        for (int i = 0; i < 4; ++i) {
            CALayer *q = [CALayer layer];
            q.frame = CGRectMake((i & 1) * 32 + 2, (i >> 1) * 32 + 2, 28, 28);
            q.backgroundColor = [NSColor colorWithSRGBRed:0.85 green:0.25 blue:0.55 alpha:0.9].CGColor;
            q.compositingFilter = [CIFilter filterWithName:modes[i]];
            [root addSublayer:q];
        }
        render_ca_case(car, queue, rt, root, out_dir, "app2d_44_ca_compositing_darken_lighten_excl");
    }

    // 45. CALayer compositingFilter: CIDifferenceBlendMode + CIColorBlendMode + CISaturationBlendMode + CILuminosityBlendMode on image
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.contents = (__bridge id)hiResImg;
        NSArray *modes = @[@"CIDifferenceBlendMode", @"CIColorBlendMode", @"CISaturationBlendMode", @"CILuminosityBlendMode"];
        for (int i = 0; i < 4; ++i) {
            CALayer *q = [CALayer layer];
            q.frame = CGRectMake((i & 1) * 32, (i >> 1) * 32, 32, 32);
            q.backgroundColor = [NSColor colorWithSRGBRed:0.9 green:0.45 blue:0.15 alpha:1.0].CGColor;
            q.compositingFilter = [CIFilter filterWithName:modes[i]];
            [root addSublayer:q];
        }
        render_ca_case(car, queue, rt, root, out_dir, "app2d_45_ca_compositing_on_image");
    }

    // 46. Trilinear mipmap downscale (256x256 -> 64x64 with kCAFilterTrilinear)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        CALayer *imgL = [CALayer layer];
        imgL.frame = CGRectMake(4, 4, 56, 56);
        imgL.contents = (__bridge id)hiResImg;
        imgL.minificationFilter = kCAFilterTrilinear;
        [root addSublayer:imgL];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_46_ca_trilinear_mipmap_downscale");
    }

    // 47. Transparent interior + thick border + cornerRadius + drop shadow
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.92 green:0.93 blue:0.96 alpha:1.0].CGColor;
        CALayer *ring = [CALayer layer];
        ring.frame = CGRectMake(12, 12, 40, 40);
        ring.backgroundColor = [NSColor clearColor].CGColor;
        ring.borderWidth = 5.0;
        ring.borderColor = [NSColor colorWithSRGBRed:0.18 green:0.48 blue:0.88 alpha:1.0].CGColor;
        ring.cornerRadius = 12.0;
        ring.shadowColor = [NSColor blackColor].CGColor;
        ring.shadowOpacity = 0.75f;
        ring.shadowRadius = 4.0;
        ring.shadowOffset = CGSizeMake(2, -3);
        [root addSublayer:ring];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_47_ca_border_shadow_transparent");
    }

    // 48. CAGradientLayer used as CALayer.mask (alpha feather fade-out)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.16 alpha:1.0].CGColor;
        CALayer *content = [CALayer layer];
        content.frame = CGRectMake(4, 4, 56, 56);
        content.contents = (__bridge id)hiResImg;
        CAGradientLayer *maskG = [CAGradientLayer layer];
        maskG.frame = CGRectMake(0, 0, 56, 56);
        maskG.startPoint = CGPointMake(0.0, 0.0);
        maskG.endPoint = CGPointMake(1.0, 1.0);
        maskG.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:0.6].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:1 green:1 blue:1 alpha:0.0].CGColor,
        ];
        content.mask = maskG;
        [root addSublayer:content];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_48_ca_gradient_alpha_mask");
    }

    // 49. 3D card flip: sublayerTransform m34 + doubleSided = NO + zPosition sorting
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.15 green:0.16 blue:0.2 alpha:1.0].CGColor;
        CATransform3D persp = CATransform3DIdentity;
        persp.m34 = -1.0 / 160.0;
        root.sublayerTransform = persp;

        CALayer *front = [CALayer layer];
        front.frame = CGRectMake(10, 12, 44, 40);
        front.backgroundColor = [NSColor colorWithSRGBRed:0.9 green:0.35 blue:0.25 alpha:1.0].CGColor;
        front.cornerRadius = 6.0;
        front.doubleSided = NO;
        front.zPosition = 20.0;
        front.transform = CATransform3DMakeRotation(0.55, 0.0, 1.0, 0.0);

        CALayer *backHidden = [CALayer layer];
        backHidden.frame = CGRectMake(14, 14, 36, 36);
        backHidden.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.95 blue:0.2 alpha:1.0].CGColor;
        backHidden.doubleSided = NO;
        backHidden.zPosition = 30.0;
        backHidden.transform = CATransform3DMakeRotation((CGFloat)M_PI, 0.0, 1.0, 0.0); // back-facing -> culled!

        CALayer *mid = [CALayer layer];
        mid.frame = CGRectMake(18, 18, 36, 34);
        mid.backgroundColor = [NSColor colorWithSRGBRed:0.25 green:0.55 blue:0.95 alpha:1.0].CGColor;
        mid.cornerRadius = 5.0;
        mid.zPosition = -20.0;
        mid.transform = CATransform3DMakeRotation(-0.35, 1.0, 0.0, 0.0);

        [root addSublayer:front];
        [root addSublayer:backHidden];
        [root addSublayer:mid];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_49_ca_3d_card_flip_double_sided");
    }

    // 50. 16-bit half-float HDR CGImage on CALayer.contents
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.contents = (__bridge id)hdrImg;
        render_ca_case(car, queue, rt, root, out_dir, "app2d_50_ca_16bit_float_hdr_cgimage");
    }

    // --- CoreImage Wave 2 (app2d_51 .. app2d_68) ---
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev options:@{kCIContextWorkingColorSpace: (__bridge id)srgb}];
    uint8_t *srcPx = (uint8_t *)malloc((size_t)(W * H * 4));
    for (NSUInteger y = 0; y < H; ++y) {
        for (NSUInteger x = 0; x < W; ++x) {
            uint8_t *p = srcPx + (y * W + x) * 4;
            int dx = (int)x - 32, dy = (int)y - 32;
            int inCirc = (dx * dx + dy * dy < 17 * 17);
            int inBox = (x >= 8 && x < 24 && y >= 8 && y < 24);
            p[0] = (uint8_t)(inCirc ? 235 : (inBox ? 40 : (x * 4)));
            p[1] = (uint8_t)(inCirc ? 105 : (inBox ? 220 : (y * 4)));
            p[2] = (uint8_t)(inCirc ? 55  : (inBox ? 245 : (255 - (x + y) * 2)));
            p[3] = 255;
        }
    }
    NSData *srcData = [NSData dataWithBytesNoCopy:srcPx length:(size_t)(W * H * 4) freeWhenDone:YES];
    CIImage *srcA = [CIImage imageWithBitmapData:srcData bytesPerRow:(size_t)(W * 4) size:CGSizeMake(W, H) format:kCIFormatRGBA8 colorSpace:srgb];
    CIImage *srcClamped = [srcA imageByClampingToExtent];
    CGRect full = CGRectMake(0, 0, W, H);

    void (^renderCI)(CIImage *, const char *) = ^(CIImage *img, const char *name) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[img imageByCroppingToRect:full] toMTLTexture:rt commandBuffer:cb bounds:full colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, name, rt, W, H);
    };

    // 51. CIBokehBlur
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBokehBlur" withInputParameters:@{
            kCIInputImageKey: srcClamped, kCIInputRadiusKey: @5.0, @"inputRingAmount": @0.4, @"inputRingSize": @0.2, @"inputSoftness": @1.0}];
        renderCI(f.outputImage, "app2d_51_ci_bokeh_blur");
    }
    // 52. CIMorphologyGradient
    {
        CIFilter *f = [CIFilter filterWithName:@"CIMorphologyGradient" withInputParameters:@{
            kCIInputImageKey: srcClamped, kCIInputRadiusKey: @2.5}];
        renderCI(f.outputImage, "app2d_52_ci_morphology_gradient");
    }
    // 53. CIKaleidoscope
    {
        CIFilter *f = [CIFilter filterWithName:@"CIKaleidoscope" withInputParameters:@{
            kCIInputImageKey: srcClamped, @"inputCount": @6, kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputAngleKey: @0.3}];
        renderCI(f.outputImage, "app2d_53_ci_kaleidoscope");
    }
    // 54. CIVortexDistortion
    {
        CIFilter *f = [CIFilter filterWithName:@"CIVortexDistortion" withInputParameters:@{
            kCIInputImageKey: srcClamped, kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputRadiusKey: @28.0, kCIInputAngleKey: @4.5}];
        renderCI(f.outputImage, "app2d_54_ci_vortex_distortion");
    }
    // 55. CIHoleDistortion
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHoleDistortion" withInputParameters:@{
            kCIInputImageKey: srcClamped, kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputRadiusKey: @14.0}];
        renderCI(f.outputImage, "app2d_55_ci_hole_distortion");
    }
    // 56. CISunbeamsGenerator
    {
        CIFilter *f = [CIFilter filterWithName:@"CISunbeamsGenerator" withInputParameters:@{
            kCIInputCenterKey: [CIVector vectorWithX:32 Y:32],
            kCIInputColorKey: [CIColor colorWithRed:1.0 green:0.75 blue:0.25 alpha:1.0],
            @"inputSunRadius": @10.0, @"inputMaxStriationRadius": @2.2, @"inputStriationStrength": @0.6, @"inputStriationContrast": @1.4, @"inputTime": @0.2}];
        renderCI(f.outputImage, "app2d_56_ci_sunbeams_generator");
    }
    // 57. CICheckerboardGenerator + CIStripesGenerator + CIExclusionBlendMode
    {
        CIFilter *chk = [CIFilter filterWithName:@"CICheckerboardGenerator" withInputParameters:@{
            kCIInputCenterKey: [CIVector vectorWithX:0 Y:0],
            @"inputColor0": [CIColor colorWithRed:0.9 green:0.25 blue:0.2],
            @"inputColor1": [CIColor colorWithRed:0.15 green:0.2 blue:0.55],
            kCIInputWidthKey: @8.0, kCIInputSharpnessKey: @0.9}];
        CIFilter *str = [CIFilter filterWithName:@"CIStripesGenerator" withInputParameters:@{
            kCIInputCenterKey: [CIVector vectorWithX:0 Y:0],
            @"inputColor0": [CIColor colorWithRed:0.1 green:0.85 blue:0.45],
            @"inputColor1": [CIColor colorWithRed:0.95 green:0.9 blue:0.2],
            kCIInputWidthKey: @10.0, kCIInputSharpnessKey: @0.85}];
        CIFilter *ex = [CIFilter filterWithName:@"CIExclusionBlendMode" withInputParameters:@{
            kCIInputImageKey: str.outputImage, kCIInputBackgroundImageKey: chk.outputImage}];
        renderCI(ex.outputImage, "app2d_57_ci_checker_stripes_blend");
    }
    // 58. CIAreaAverage + CIAreaMaximum + CIAreaMinimum (multi-pass GPU reductions!)
    {
        CIVector *ext = [CIVector vectorWithCGRect:full];
        CIImage *avg = [[CIFilter filterWithName:@"CIAreaAverage" withInputParameters:@{kCIInputImageKey: srcA, kCIInputExtentKey: ext}].outputImage imageByClampingToExtent];
        CIImage *mx  = [[CIFilter filterWithName:@"CIAreaMaximum" withInputParameters:@{kCIInputImageKey: srcA, kCIInputExtentKey: ext}].outputImage imageByClampingToExtent];
        CIImage *mn  = [[CIFilter filterWithName:@"CIAreaMinimum" withInputParameters:@{kCIInputImageKey: srcA, kCIInputExtentKey: ext}].outputImage imageByClampingToExtent];
        CIImage *comp = [[avg imageByCroppingToRect:CGRectMake(0, 0, 32, 64)]
            imageByCompositingOverImage:[[mx imageByCroppingToRect:CGRectMake(32, 0, 32, 32)]
                imageByCompositingOverImage:[mn imageByCroppingToRect:CGRectMake(32, 32, 32, 32)]]];
        renderCI(comp, "app2d_58_ci_area_avg_min_max");
    }
    // 59. CIAreaHistogram + CIHistogramDisplayFilter (GPU histogram!)
    {
        CIVector *ext = [CIVector vectorWithCGRect:full];
        CIFilter *hist = [CIFilter filterWithName:@"CIAreaHistogram" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputExtentKey: ext, @"inputCount": @64, @"inputScale": @8.0}];
        CIFilter *disp = [CIFilter filterWithName:@"CIHistogramDisplayFilter" withInputParameters:@{
            kCIInputImageKey: hist.outputImage, @"inputHeight": @64.0, @"inputHighLimit": @1.0, @"inputLowLimit": @0.0}];
        renderCI(disp.outputImage, "app2d_59_ci_area_histogram_display");
    }
    // 60. CIDisplacementDistortion (2-texture dependent fetch!)
    {
        CIFilter *grad = [CIFilter filterWithName:@"CIRadialGradient" withInputParameters:@{
            kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], @"inputRadius0": @4.0, @"inputRadius1": @30.0,
            @"inputColor0": [CIColor colorWithRed:1.0 green:0.0 blue:0.5], @"inputColor1": [CIColor colorWithRed:0.0 green:1.0 blue:0.5]}];
        CIFilter *f = [CIFilter filterWithName:@"CIDisplacementDistortion" withInputParameters:@{
            kCIInputImageKey: srcClamped, @"inputDisplacementImage": grad.outputImage, kCIInputScaleKey: @14.0}];
        renderCI(f.outputImage, "app2d_60_ci_displacement_distortion");
    }
    // 61. CIBlendWithAlphaMask (3-texture simultaneous sample!)
    {
        CIFilter *maskF = [CIFilter filterWithName:@"CIRadialGradient" withInputParameters:@{
            kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], @"inputRadius0": @10.0, @"inputRadius1": @28.0,
            @"inputColor0": [CIColor colorWithRed:1 green:1 blue:1 alpha:1], @"inputColor1": [CIColor colorWithRed:0 green:0 blue:0 alpha:0]}];
        CIFilter *bgF = [CIFilter filterWithName:@"CICheckerboardGenerator" withInputParameters:@{
            kCIInputWidthKey: @8.0, @"inputColor0": [CIColor colorWithRed:0.1 green:0.7 blue:0.8], @"inputColor1": [CIColor colorWithRed:0.2 green:0.15 blue:0.35]}];
        CIFilter *f = [CIFilter filterWithName:@"CIBlendWithAlphaMask" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputBackgroundImageKey: bgF.outputImage, kCIInputMaskImageKey: maskF.outputImage}];
        renderCI(f.outputImage, "app2d_61_ci_blend_with_alpha_mask");
    }
    // 62. CIColorCurves (1D LUT curve interpolation!)
    {
        // 5-entry RGB tone curve (15 floats)
        float curve[15] = {
            0.0f, 0.05f, 0.1f,
            0.2f, 0.35f, 0.3f,
            0.55f, 0.5f, 0.6f,
            0.85f, 0.75f, 0.8f,
            1.0f, 0.95f, 1.0f,
        };
        NSData *cd = [NSData dataWithBytes:curve length:sizeof(curve)];
        CIFilter *f = [CIFilter filterWithName:@"CIColorCurves" withInputParameters:@{
            kCIInputImageKey: srcA,
            @"inputCurvesDomain": [CIVector vectorWithX:0.0 Y:1.0],
            @"inputCurvesData": cd,
            @"inputColorSpace": (__bridge id)srgb}];
        renderCI(f.outputImage, "app2d_62_ci_color_curves");
    }
    // 63. CIColorCrossPolynomial + CIFalseColor
    {
        CIFilter *cp = [CIFilter filterWithName:@"CIColorCrossPolynomial" withInputParameters:@{
            kCIInputImageKey: srcA,
            @"inputRedCoefficients":   [CIVector vectorWithValues:(const CGFloat[]){0.8, 0.2, 0.0, 0.1, -0.1, 0.0, 0.0, 0.0, 0.0, 0.05} count:10],
            @"inputGreenCoefficients": [CIVector vectorWithValues:(const CGFloat[]){0.0, 0.9, 0.15, 0.0, 0.1, -0.05, 0.0, 0.0, 0.0, 0.0} count:10],
            @"inputBlueCoefficients":  [CIVector vectorWithValues:(const CGFloat[]){0.1, 0.0, 0.85, 0.0, 0.0, 0.15, 0.0, 0.0, 0.0, 0.02} count:10]}];
        CIFilter *fc = [CIFilter filterWithName:@"CIFalseColor" withInputParameters:@{
            kCIInputImageKey: cp.outputImage,
            @"inputColor0": [CIColor colorWithRed:0.08 green:0.12 blue:0.35],
            @"inputColor1": [CIColor colorWithRed:0.98 green:0.88 blue:0.42]}];
        renderCI(fc.outputImage, "app2d_63_ci_cross_polynomial");
    }
    // 64. CIGaborGradients
    {
        CIFilter *f = [CIFilter filterWithName:@"CIGaborGradients" withInputParameters:@{kCIInputImageKey: srcClamped}];
        renderCI(f.outputImage, "app2d_64_ci_gabor_gradients");
    }
    // 65. CISRGBToneCurveToLinear -> CIToneCurve -> CILinearToSRGBToneCurve
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CISRGBToneCurveToLinear" withInputParameters:@{kCIInputImageKey: srcA}];
        CIFilter *f2 = [CIFilter filterWithName:@"CIToneCurve" withInputParameters:@{
            kCIInputImageKey: f1.outputImage,
            @"inputPoint0": [CIVector vectorWithX:0.0 Y:0.05],
            @"inputPoint1": [CIVector vectorWithX:0.25 Y:0.18],
            @"inputPoint2": [CIVector vectorWithX:0.5 Y:0.58],
            @"inputPoint3": [CIVector vectorWithX:0.75 Y:0.85],
            @"inputPoint4": [CIVector vectorWithX:1.0 Y:0.98]}];
        CIFilter *f3 = [CIFilter filterWithName:@"CILinearToSRGBToneCurve" withInputParameters:@{kCIInputImageKey: f2.outputImage}];
        renderCI(f3.outputImage, "app2d_65_ci_tone_curve_srgb_linear");
    }
    // 66. CoreImage rendered to MTLPixelFormatRGBA16Float offscreen RT
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt16 = [dev newTextureWithDescriptor:td];
        CIFilter *f = [CIFilter filterWithName:@"CIGaussianBlur" withInputParameters:@{kCIInputImageKey: srcClamped, kCIInputRadiusKey: @2.0}];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:full] toMTLTexture:rt16 commandBuffer:cb bounds:full colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        uint16_t *raw16 = (uint16_t *)calloc(1, W * H * 4 * sizeof(uint16_t));
        [rt16 getBytes:raw16 bytesPerRow:W * 8 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        uint8_t *out8 = (uint8_t *)calloc(1, W * H * 4);
        for (NSUInteger i = 0; i < W * H * 4; ++i) {
            float v = f16_to_f32_rd(raw16[i]);
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;
            out8[i] = (uint8_t)(v * 255.0f + 0.5f);
        }
        write_raw(out_dir, "app2d_66_ci_rgba16f_rt", out8, W * H * 4, "u8x4");
        free(raw16); free(out8);
    }
    // 67. CARenderer rendered to MTLPixelFormatBGRA8Unorm_sRGB (exact macOS CAMetalLayer swapchain format!)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rtSrgb = [dev newTextureWithDescriptor:td];
        CARenderer *carSrgb = [CARenderer rendererWithMTLTexture:rtSrgb options:@{kCARendererMetalCommandQueue: queue}];
        carSrgb.bounds = CGRectMake(0, 0, W, H);
        CALayer *rootS = [CALayer layer];
        rootS.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *gS = [CAGradientLayer layer];
        gS.frame = CGRectMake(0, 0, W, H);
        gS.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:0.85 green:0.25 blue:0.15 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.55 blue:0.85 alpha:1.0].CGColor,
        ];
        [rootS addSublayer:gS];
        CALayer *badge = [CALayer layer];
        badge.frame = CGRectMake(14, 14, 36, 36);
        badge.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.85 blue:0.25 alpha:0.75].CGColor;
        badge.cornerRadius = 10.0;
        [rootS addSublayer:badge];
        render_ca_case(carSrgb, queue, rtSrgb, rootS, out_dir, "app2d_67_ca_bgra8_srgb_rt");
    }
    // 68. CIRowAverage + CIColumnAverage (1D directional GPU reductions!)
    {
        CIVector *ext = [CIVector vectorWithCGRect:full];
        CIImage *rowAvg = [[CIFilter filterWithName:@"CIRowAverage" withInputParameters:@{kCIInputImageKey: srcA, kCIInputExtentKey: ext}].outputImage imageByClampingToExtent];
        CIImage *colAvg = [[CIFilter filterWithName:@"CIColumnAverage" withInputParameters:@{kCIInputImageKey: srcA, kCIInputExtentKey: ext}].outputImage imageByClampingToExtent];
        CIImage *comp = [[rowAvg imageByCroppingToRect:CGRectMake(0, 0, 32, 64)]
            imageByCompositingOverImage:[colAvg imageByCroppingToRect:CGRectMake(32, 0, 32, 64)]];
        renderCI(comp, "app2d_68_ci_row_col_average");
    }
    // 69. CARenderer on Display P3 wide-gamut BGRA8Unorm render target (MacBook Pro / iMac P3 swapchain!)
    {
        CGColorSpaceRef p3cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rtP3 = [dev newTextureWithDescriptor:td];
        CARenderer *carP3 = [CARenderer rendererWithMTLTexture:rtP3 options:@{
            kCARendererMetalCommandQueue: queue,
            kCARendererColorSpace: (__bridge id)p3cs}];
        carP3.bounds = CGRectMake(0, 0, W, H);
        CALayer *rootH = [CALayer layer];
        rootH.frame = CGRectMake(0, 0, W, H);
        rootH.contents = (__bridge id)hdrImg;
        CALayer *pill = [CALayer layer];
        pill.frame = CGRectMake(12, 16, 40, 32);
        pill.backgroundColor = [NSColor colorWithDisplayP3Red:1.0 green:0.25 blue:0.1 alpha:0.85].CGColor;
        pill.cornerRadius = 10.0;
        [rootH addSublayer:pill];
        render_ca_case(carP3, queue, rtP3, rootH, out_dir, "app2d_69_ca_display_p3_rt");
        CGColorSpaceRelease(p3cs);
    }
    // 70. CATransformLayer true 3D hierarchy (non-flattening 3D UI container!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.18 alpha:1.0].CGColor;
        CATransformLayer *tl = [CATransformLayer layer];
        tl.frame = CGRectMake(0, 0, W, H);
        CATransform3D t = CATransform3DIdentity;
        t.m34 = -1.0 / 180.0;
        t = CATransform3DRotate(t, 0.45, 0.0, 1.0, 0.0);
        t = CATransform3DRotate(t, 0.25, 1.0, 0.0, 0.0);
        tl.transform = t;
        CALayer *faceA = [CALayer layer];
        faceA.frame = CGRectMake(14, 14, 36, 36);
        faceA.backgroundColor = [NSColor colorWithSRGBRed:0.9 green:0.3 blue:0.25 alpha:1.0].CGColor;
        faceA.cornerRadius = 6.0;
        faceA.transform = CATransform3DMakeTranslation(0, 0, 12);
        CALayer *faceB = [CALayer layer];
        faceB.frame = CGRectMake(14, 14, 36, 36);
        faceB.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.75 blue:0.95 alpha:1.0].CGColor;
        faceB.cornerRadius = 6.0;
        faceB.transform = CATransform3DMakeTranslation(0, 0, -12);
        [tl addSublayer:faceB];
        [tl addSublayer:faceA];
        [root addSublayer:tl];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_70_ca_transform_layer_3d");
    }
    // 71. CIColorCubeWithColorSpace (Display P3 3D LUT)
    {
        const int dim = 8;
        float *cubeData = (float *)malloc((size_t)(dim * dim * dim * 4) * sizeof(float));
        for (int b = 0; b < dim; ++b)
            for (int g = 0; g < dim; ++g)
                for (int r = 0; r < dim; ++r) {
                    int idx = ((b * dim + g) * dim + r) * 4;
                    float rf = (float)r / 7.0f, gf = (float)g / 7.0f, bf = (float)b / 7.0f;
                    cubeData[idx + 0] = fminf(1.0f, rf * 0.9f + bf * 0.2f);
                    cubeData[idx + 1] = fminf(1.0f, gf * 0.85f + rf * 0.15f);
                    cubeData[idx + 2] = fminf(1.0f, bf * 0.8f + gf * 0.25f);
                    cubeData[idx + 3] = 1.0f;
                }
        NSData *cd = [NSData dataWithBytesNoCopy:cubeData length:(size_t)(dim * dim * dim * 4) * sizeof(float) freeWhenDone:YES];
        CGColorSpaceRef p3 = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        CIFilter *f = [CIFilter filterWithName:@"CIColorCubeWithColorSpace" withInputParameters:@{
            kCIInputImageKey: srcA, @"inputCubeDimension": @(dim), @"inputCubeData": cd, @"inputColorSpace": (__bridge id)p3}];
        renderCI(f.outputImage, "app2d_71_ci_color_cube_p3_cs");
        CGColorSpaceRelease(p3);
    }
    // 72. CILinearBurnBlendMode + CILinearDodgeBlendMode + CIVividLightBlendMode
    {
        CIFilter *bg = [CIFilter filterWithName:@"CICheckerboardGenerator" withInputParameters:@{
            kCIInputWidthKey: @8.0, @"inputColor0": [CIColor colorWithRed:0.75 green:0.4 blue:0.2], @"inputColor1": [CIColor colorWithRed:0.25 green:0.65 blue:0.85]}];
        CIFilter *f1 = [CIFilter filterWithName:@"CILinearBurnBlendMode" withInputParameters:@{kCIInputImageKey: srcA, kCIInputBackgroundImageKey: bg.outputImage}];
        CIFilter *f2 = [CIFilter filterWithName:@"CILinearDodgeBlendMode" withInputParameters:@{kCIInputImageKey: bg.outputImage, kCIInputBackgroundImageKey: f1.outputImage}];
        CIFilter *f3 = [CIFilter filterWithName:@"CIVividLightBlendMode" withInputParameters:@{kCIInputImageKey: srcA, kCIInputBackgroundImageKey: f2.outputImage}];
        renderCI(f3.outputImage, "app2d_72_ci_linear_vivid_blends");
    }
    // 73. CIDroste (recursive complex-log conformal warp!)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIDroste" withInputParameters:@{
            kCIInputImageKey: srcClamped,
            @"inputInsetPoint0": [CIVector vectorWithX:16 Y:16],
            @"inputInsetPoint1": [CIVector vectorWithX:48 Y:48],
            @"inputStrands": @1.0, @"inputPeriodicity": @1.0, @"inputRotation": @0.2, @"inputZoom": @1.0}];
        renderCI(f.outputImage, "app2d_73_ci_droste_warp");
    }
    // 74. CIEdgeWork (on non-linear curved pattern so DoG != 0.0)
    {
        CIFilter *chk = [CIFilter filterWithName:@"CICheckerboardGenerator" withInputParameters:@{
            kCIInputWidthKey: @12.0, @"inputColor0": [CIColor colorWithRed:0.9 green:0.85 blue:0.8], @"inputColor1": [CIColor colorWithRed:0.15 green:0.2 blue:0.25]}];
        CIFilter *f = [CIFilter filterWithName:@"CIEdgeWork" withInputParameters:@{
            kCIInputImageKey: [chk.outputImage imageByCroppingToRect:full], kCIInputRadiusKey: @2.0}];
        renderCI(f.outputImage, "app2d_74_ci_edge_work");
    }
    // 75. CIMedianFilter + CINoiseReduction (9-element sorting network!)
    {
        CIFilter *m = [CIFilter filterWithName:@"CIMedianFilter" withInputParameters:@{kCIInputImageKey: srcClamped}];
        CIFilter *n = [CIFilter filterWithName:@"CINoiseReduction" withInputParameters:@{
            kCIInputImageKey: m.outputImage, @"inputNoiseLevel": @0.04, kCIInputSharpnessKey: @0.6}];
        renderCI(n.outputImage, "app2d_75_ci_median_noise_reduction");
    }
    // 76. CIShadedMaterial (2D height-field normal + spherical env reflection!)
    {
        CIFilter *env = [CIFilter filterWithName:@"CIRadialGradient" withInputParameters:@{
            kCIInputCenterKey: [CIVector vectorWithX:20 Y:44], @"inputRadius0": @4.0, @"inputRadius1": @36.0,
            @"inputColor0": [CIColor colorWithRed:1.0 green:0.95 blue:0.8], @"inputColor1": [CIColor colorWithRed:0.15 green:0.25 blue:0.65]}];
        CIFilter *f = [CIFilter filterWithName:@"CIShadedMaterial" withInputParameters:@{
            kCIInputImageKey: srcClamped, @"inputShadingImage": [env.outputImage imageByCroppingToRect:full], kCIInputScaleKey: @12.0}];
        renderCI(f.outputImage, "app2d_76_ci_shaded_material");
    }

    CGColorSpaceRelease(srgb);
    CGImageRelease(hiResImg);
    CGImageRelease(hdrImg);
}

static void render_sk_case(SKRenderer *skr, id<MTLCommandQueue> queue, id<MTLTexture> rt,
                           id<MTLTexture> depthStencil, SKScene *scene,
                           const char *out_dir, const char *name) {
    skr.scene = scene;
    [skr updateAtTime:1.0];
    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = rt;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.14, 1.0);
    rpd.depthAttachment.texture = depthStencil;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;
    rpd.stencilAttachment.texture = depthStencil;
    rpd.stencilAttachment.loadAction = MTLLoadActionClear;
    rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
    rpd.stencilAttachment.clearStencil = 0;

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [skr renderWithViewport:CGRectMake(0, 0, rt.width, rt.height) commandBuffer:cb renderPassDescriptor:rpd];
    [cb commit];
    [cb waitUntilCompleted];
    dump_tex_rgba8(out_dir, name, rt, rt.width, rt.height);
}

static void run_spritekit_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 6: SpriteKit (SKRenderer, 12 cases) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                   width:W height:H mipmapped:NO];
    dsd.usage = MTLTextureUsageRenderTarget;
    dsd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> ds = [dev newTextureWithDescriptor:dsd];

    SKRenderer *skr = [SKRenderer rendererWithDevice:dev];

    // Procedural RGBA8 SKTexture (32x32 circle + gradient)
    uint8_t *tpx = (uint8_t *)calloc(1, 32 * 32 * 4);
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            uint8_t *p = tpx + (y * 32 + x) * 4;
            int dx = x - 16, dy = y - 16;
            float r = sqrtf((float)(dx * dx + dy * dy));
            p[0] = (uint8_t)(x * 8);
            p[1] = (uint8_t)(y * 8);
            p[2] = (uint8_t)(r < 12.0f ? 240 : 90);
            p[3] = (uint8_t)(r < 14.5f ? 255 : 0);
        }
    }
    SKTexture *discTex = [SKTexture textureWithData:[NSData dataWithBytes:tpx length:32 * 32 * 4] size:CGSizeMake(32, 32)];
    free(tpx);

    // 1. SKSpriteNode with texture, colorBlendFactor, alpha, rotation
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.15 blue:0.22 alpha:1.0];
        SKSpriteNode *s1 = [SKSpriteNode spriteNodeWithTexture:discTex size:CGSizeMake(36, 36)];
        s1.position = CGPointMake(26, 30);
        s1.zRotation = 0.45;
        [sc addChild:s1];
        SKSpriteNode *s2 = [SKSpriteNode spriteNodeWithTexture:discTex size:CGSizeMake(30, 30)];
        s2.position = CGPointMake(42, 36);
        s2.color = [NSColor colorWithSRGBRed:1.0 green:0.25 blue:0.2 alpha:1.0];
        s2.colorBlendFactor = 0.65;
        s2.alpha = 0.8;
        [sc addChild:s2];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_01_sprite_alpha_blend");
    }

    // 2. SKShapeNode with stroke, fill, glowWidth
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.08 blue:0.14 alpha:1.0];
        SKShapeNode *sh = [SKShapeNode shapeNodeWithCircleOfRadius:18.0];
        sh.position = CGPointMake(32, 32);
        sh.fillColor = [NSColor colorWithSRGBRed:0.2 green:0.55 blue:0.95 alpha:0.9];
        sh.strokeColor = [NSColor colorWithSRGBRed:1.0 green:0.85 blue:0.25 alpha:1.0];
        sh.lineWidth = 3.0;
        sh.glowWidth = 4.0;
        [sc addChild:sh];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_02_shape_circle_glow");
    }

    // 3. SKCropNode (2D Metal Stencil mask!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.14 green:0.14 blue:0.18 alpha:1.0];
        SKCropNode *crop = [SKCropNode node];
        crop.position = CGPointMake(32, 32);
        SKSpriteNode *mask = [SKSpriteNode spriteNodeWithTexture:discTex size:CGSizeMake(44, 44)];
        crop.maskNode = mask;
        SKSpriteNode *child1 = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.95 green:0.35 blue:0.2 alpha:1.0] size:CGSizeMake(60, 26)];
        child1.position = CGPointMake(0, 12);
        SKSpriteNode *child2 = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.2 green:0.85 blue:0.45 alpha:1.0] size:CGSizeMake(60, 26)];
        child2.position = CGPointMake(0, -12);
        [crop addChild:child1];
        [crop addChild:child2];
        [sc addChild:crop];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_03_crop_node_stencil");
    }

    // 4. SKEffectNode with CIFilter (CoreImage inside SpriteKit!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.16 alpha:1.0];
        SKEffectNode *eff = [SKEffectNode node];
        eff.shouldEnableEffects = YES;
        eff.filter = [CIFilter filterWithName:@"CIGaussianBlur" withInputParameters:@{kCIInputRadiusKey: @2.5}];
        SKSpriteNode *box = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.95 green:0.55 blue:0.15 alpha:1.0] size:CGSizeMake(30, 30)];
        box.position = CGPointMake(32, 32);
        box.zRotation = 0.35;
        [eff addChild:box];
        [sc addChild:eff];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_04_effect_node_cifilter");
    }

    // 5. SpriteKit blend modes: Add, Multiply, Subtract, Screen
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.35 green:0.4 blue:0.55 alpha:1.0];
        SKBlendMode bms[4] = {SKBlendModeAdd, SKBlendModeMultiply, SKBlendModeSubtract, SKBlendModeScreen};
        for (int i = 0; i < 4; ++i) {
            SKSpriteNode *n = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.85 green:0.35 blue:0.25 alpha:0.9] size:CGSizeMake(24, 24)];
            n.position = CGPointMake((i & 1) * 32 + 16, (i >> 1) * 32 + 16);
            n.blendMode = bms[i];
            [sc addChild:n];
        }
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_05_blend_modes_add_mul_sub_scr");
    }

    // 6. SKLightNode + normal-mapped SKSpriteNode (2D dynamic lighting!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.05 green:0.05 blue:0.08 alpha:1.0];
        SKTexture *normTex = [discTex textureByGeneratingNormalMapWithSmoothness:0.3 contrast:1.5];
        SKSpriteNode *lit = [SKSpriteNode spriteNodeWithTexture:discTex normalMap:normTex];
        lit.size = CGSizeMake(48, 48);
        lit.position = CGPointMake(32, 32);
        lit.lightingBitMask = 1;
        [sc addChild:lit];
        SKLightNode *light = [SKLightNode node];
        light.position = CGPointMake(18, 46);
        light.categoryBitMask = 1;
        light.lightColor = [NSColor colorWithSRGBRed:1.0 green:0.88 blue:0.7 alpha:1.0];
        light.ambientColor = [NSColor colorWithSRGBRed:0.15 green:0.18 blue:0.28 alpha:1.0];
        light.falloff = 0.8;
        [sc addChild:light];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_06_light_node_normal_map");
    }

    // 7. SKLabelNode (CoreText glyph atlas!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.14 blue:0.2 alpha:1.0];
        SKLabelNode *lbl = [SKLabelNode labelNodeWithFontNamed:@"Helvetica-Bold"];
        lbl.text = @"2D!";
        lbl.fontSize = 26.0;
        lbl.fontColor = [NSColor colorWithSRGBRed:0.95 green:0.88 blue:0.3 alpha:1.0];
        lbl.position = CGPointMake(32, 22);
        [sc addChild:lbl];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_07_label_node_text");
    }

    // 8. SKWarpGeometryGrid (2D mesh deformation!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.16 alpha:1.0];
        SKSpriteNode *sp = [SKSpriteNode spriteNodeWithTexture:discTex size:CGSizeMake(48, 48)];
        sp.position = CGPointMake(32, 32);
        vector_float2 srcPos[9] = {
            {0.0f, 0.0f}, {0.5f, 0.0f}, {1.0f, 0.0f},
            {0.0f, 0.5f}, {0.5f, 0.5f}, {1.0f, 0.5f},
            {0.0f, 1.0f}, {0.5f, 1.0f}, {1.0f, 1.0f},
        };
        vector_float2 dstPos[9] = {
            {0.05f, 0.0f}, {0.5f, 0.15f}, {0.95f, 0.0f},
            {0.15f, 0.5f}, {0.65f, 0.55f}, {0.85f, 0.5f},
            {0.0f, 1.0f},  {0.5f, 0.85f}, {1.0f, 1.0f},
        };
        sp.warpGeometry = [SKWarpGeometryGrid gridWithColumns:2 rows:2 sourcePositions:srcPos destPositions:dstPos];
        [sc addChild:sp];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_08_warp_geometry_grid");
    }

    // 9. Custom SKShader (GLSL -> Apple MSL -> AIR -> SPIR-V with SKUniforms!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.06 green:0.08 blue:0.12 alpha:1.0];
        SKSpriteNode *sp = [SKSpriteNode spriteNodeWithTexture:discTex size:CGSizeMake(52, 52)];
        sp.position = CGPointMake(32, 32);
        NSString *glsl =
            @"void main() {\n"
            @"  vec4 c = texture2D(u_texture, v_tex_coord);\n"
            @"  float wave = 0.5 + 0.5 * sin(v_tex_coord.x * u_freq + v_tex_coord.y * 6.0);\n"
            @"  vec3 tint = mix(vec3(0.2, 0.7, 1.0), vec3(1.0, 0.4, 0.2), wave);\n"
            @"  gl_FragColor = vec4(c.rgb * tint, c.a);\n"
            @"}\n";
        SKShader *sh = [SKShader shaderWithSource:glsl uniforms:@[[SKUniform uniformWithName:@"u_freq" float:12.0f]]];
        sp.shader = sh;
        [sc addChild:sp];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_09_custom_skshader_glsl");
    }

    // 10. SKLightNode + shadowCastBitMask (2D real-time cast shadows!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.1 blue:0.14 alpha:1.0];
        SKSpriteNode *bg = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.65 green:0.68 blue:0.75 alpha:1.0] size:CGSizeMake(W, H)];
        bg.position = CGPointMake(32, 32);
        bg.lightingBitMask = 1;
        bg.shadowedBitMask = 1;
        [sc addChild:bg];
        SKSpriteNode *occluder = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.85 green:0.25 blue:0.2 alpha:1.0] size:CGSizeMake(14, 14)];
        occluder.position = CGPointMake(32, 32);
        occluder.shadowCastBitMask = 1;
        [sc addChild:occluder];
        SKLightNode *light = [SKLightNode node];
        light.position = CGPointMake(14, 50);
        light.categoryBitMask = 1;
        light.lightColor = [NSColor colorWithSRGBRed:1.0 green:0.95 blue:0.8 alpha:1.0];
        light.ambientColor = [NSColor colorWithSRGBRed:0.2 green:0.22 blue:0.28 alpha:1.0];
        light.shadowColor = [NSColor colorWithSRGBRed:0.05 green:0.05 blue:0.12 alpha:0.8];
        light.falloff = 0.5;
        [sc addChild:light];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_10_light_cast_shadow");
    }

    // 11. SKTileMapNode (batched 2D tile grid!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.16 alpha:1.0];
        SKTileDefinition *td1 = [SKTileDefinition tileDefinitionWithTexture:discTex size:CGSizeMake(16, 16)];
        SKTileGroup *tg = [SKTileGroup tileGroupWithTileDefinition:td1];
        SKTileSet *ts = [SKTileSet tileSetWithTileGroups:@[tg]];
        SKTileMapNode *tm = [SKTileMapNode tileMapNodeWithTileSet:ts columns:4 rows:4 tileSize:CGSizeMake(16, 16)];
        tm.position = CGPointMake(32, 32);
        for (NSInteger r = 0; r < 4; ++r)
            for (NSInteger c = 0; c < 4; ++c)
                if (((r + c) & 1) == 0) [tm setTileGroup:tg forColumn:c row:r];
        [sc addChild:tm];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_11_tile_map_node");
    }

    // 12. SKCameraNode (zoomed + rotated 2D camera viewport!)
    {
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.14 blue:0.2 alpha:1.0];
        SKCameraNode *cam = [SKCameraNode node];
        cam.position = CGPointMake(36, 28);
        cam.xScale = 0.8; cam.yScale = 0.8;
        cam.zRotation = 0.3;
        sc.camera = cam;
        [sc addChild:cam];
        SKSpriteNode *sp = [SKSpriteNode spriteNodeWithTexture:discTex size:CGSizeMake(36, 36)];
        sp.position = CGPointMake(32, 32);
        [sc addChild:sp];
        SKSpriteNode *bar = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.95 green:0.4 blue:0.2 alpha:1.0] size:CGSizeMake(48, 8)];
        bar.position = CGPointMake(32, 18);
        [sc addChild:bar];
        render_sk_case(skr, queue, rt, ds, sc, out_dir, "sk_12_camera_zoom_rotate");
    }
}

static CVPixelBufferRef make_nv12_pixel_buffer(int w, int h, OSType fmt) {
    NSDictionary *attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
    };
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, (size_t)w, (size_t)h, fmt, (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess || !pb)
        return NULL;
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *yPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t yBpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint8_t *uvPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t uvBpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            int dx = x - w / 2, dy = y - h / 2;
            int inCirc = (dx * dx + dy * dy < 16 * 16);
            yPlane[y * yBpr + x] = (uint8_t)(inCirc ? 210 : (30 + (x * 180) / w));
        }
    }
    for (int y = 0; y < h / 2; ++y) {
        for (int x = 0; x < w / 2; ++x) {
            int dx = x * 2 - w / 2, dy = y * 2 - h / 2;
            int inCirc = (dx * dx + dy * dy < 16 * 16);
            uvPlane[y * uvBpr + x * 2 + 0] = (uint8_t)(inCirc ? 60 : (40 + (x * 180) / (w / 2)));   // Cb (U)
            uvPlane[y * uvBpr + x * 2 + 1] = (uint8_t)(inCirc ? 215 : (210 - (y * 160) / (h / 2))); // Cr (V)
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

static void run_2d_app_wave3_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5c: 2D App Wave 3 (28 cases: app2d_77..104) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    CARenderer *car = [CARenderer rendererWithMTLTexture:rt options:@{kCARendererMetalCommandQueue: queue}];
    car.bounds = CGRectMake(0, 0, W, H);
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev options:@{kCIContextWorkingColorSpace: (__bridge id)srgb}];
    CGRect full = CGRectMake(0, 0, W, H);

    uint8_t *srcPx = (uint8_t *)malloc((size_t)(W * H * 4));
    for (NSUInteger y = 0; y < H; ++y) {
        for (NSUInteger x = 0; x < W; ++x) {
            uint8_t *p = srcPx + (y * W + x) * 4;
            int dx = (int)x - 32, dy = (int)y - 32;
            int inCirc = (dx * dx + dy * dy < 17 * 17);
            int chk = (((int)x / 8) ^ ((int)y / 8)) & 1;
            p[0] = (uint8_t)(inCirc ? 235 : (chk ? 45 : (x * 4)));
            p[1] = (uint8_t)(inCirc ? 105 : (chk ? 210 : (y * 4)));
            p[2] = (uint8_t)(inCirc ? 55  : (chk ? 235 : (255 - (x + y) * 2)));
            p[3] = 255;
        }
    }
    NSData *srcData = [NSData dataWithBytesNoCopy:srcPx length:(size_t)(W * H * 4) freeWhenDone:YES];
    CIImage *srcA = [CIImage imageWithBitmapData:srcData bytesPerRow:(size_t)(W * 4) size:CGSizeMake(W, H) format:kCIFormatRGBA8 colorSpace:srgb];
    CIImage *srcClamped = [srcA imageByClampingToExtent];
    CIImage *srcB = [[CIFilter filterWithName:@"CIRadialGradient" withInputParameters:@{
        kCIInputCenterKey: [CIVector vectorWithX:24 Y:38], @"inputRadius0": @6.0, @"inputRadius1": @34.0,
        @"inputColor0": [CIColor colorWithRed:0.95 green:0.85 blue:0.2], @"inputColor1": [CIColor colorWithRed:0.15 green:0.25 blue:0.75]}].outputImage imageByCroppingToRect:full];

    void (^renderCI)(CIImage *, const char *) = ^(CIImage *img, const char *name) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[img imageByCroppingToRect:full] toMTLTexture:rt commandBuffer:cb bounds:full colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, name, rt, W, H);
    };

    CVPixelBufferRef nv12Vid = make_nv12_pixel_buffer((int)W, (int)H, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
    CVPixelBufferRef nv12Full = make_nv12_pixel_buffer((int)W, (int)H, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);

    // 77. QuartzCore CALayer.contents = NV12 YCbCr bi-planar IOSurface (video playback path!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        if (nv12Vid) root.contents = (__bridge id)CVPixelBufferGetIOSurface(nv12Vid);
        render_ca_case(car, queue, rt, root, out_dir, "app2d_77_ca_nv12_ycbcr_video");
    }
    // 78. CoreImage CIImage from NV12 VideoRange CVPixelBuffer + CIColorControls
    {
        CIImage *vimg = nv12Vid ? [CIImage imageWithCVPixelBuffer:nv12Vid] : srcA;
        CIFilter *f = [CIFilter filterWithName:@"CIColorControls" withInputParameters:@{
            kCIInputImageKey: vimg, kCIInputSaturationKey: @1.3, kCIInputContrastKey: @1.15}];
        renderCI(f.outputImage, "app2d_78_ci_nv12_ycbcr_video");
    }
    // 79. CoreImage CIImage from NV12 FullRange CVPixelBuffer + CIGaussianBlur
    {
        CIImage *vimg = nv12Full ? [CIImage imageWithCVPixelBuffer:nv12Full] : srcA;
        CIFilter *f = [CIFilter filterWithName:@"CIGaussianBlur" withInputParameters:@{
            kCIInputImageKey: [vimg imageByClampingToExtent], kCIInputRadiusKey: @2.5}];
        renderCI(f.outputImage, "app2d_79_ci_nv12_fullrange_blur");
    }
    // 80. CoreImage CIImage from packed YUV 4:2:2 (2vuy) CVPixelBuffer
    {
        NSDictionary *attrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        CVPixelBufferRef yuv422 = NULL;
        CVPixelBufferCreate(kCFAllocatorDefault, W, H, kCVPixelFormatType_422YpCbCr8, (__bridge CFDictionaryRef)attrs, &yuv422);
        if (yuv422) {
            CVPixelBufferLockBaseAddress(yuv422, 0);
            uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(yuv422);
            size_t bpr = CVPixelBufferGetBytesPerRow(yuv422);
            for (NSUInteger y = 0; y < H; ++y) {
                for (NSUInteger x = 0; x < W; x += 2) {
                    uint8_t *p = base + y * bpr + x * 2;
                    p[0] = (uint8_t)(40 + (x * 180) / W);   // Cb
                    p[1] = (uint8_t)(30 + (y * 190) / H);   // Y0
                    p[2] = (uint8_t)(220 - (y * 160) / H);  // Cr
                    p[3] = (uint8_t)(30 + ((y + 1) * 190) / H); // Y1
                }
            }
            CVPixelBufferUnlockBaseAddress(yuv422, 0);
        }
        CIImage *vimg = yuv422 ? [CIImage imageWithCVPixelBuffer:yuv422] : srcA;
        renderCI(vimg, "app2d_80_ci_yuv422_2vuy");
        if (yuv422) CVPixelBufferRelease(yuv422);
    }
    // 81. Modern CoreImage CIRenderDestination API
    {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        CIRenderDestination *dest = [[CIRenderDestination alloc] initWithMTLTexture:rt commandBuffer:cb];
        dest.colorSpace = srgb;
        CIFilter *f = [CIFilter filterWithName:@"CISepiaTone" withInputParameters:@{kCIInputImageKey: srcA, kCIInputIntensityKey: @0.8}];
        NSError *err = nil;
        [ciCtx startTaskToRender:[f.outputImage imageByCroppingToRect:full] toDestination:dest error:&err];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_81_ci_render_destination", rt, W, H);
    }
    // 82. Non-power-of-2 cropped intermediate + non-zero bounds origin
    {
        CIImage *sub = [[srcA imageByCroppingToRect:CGRectMake(7, 5, 53, 47)] imageByClampingToExtent];
        CIFilter *f = [CIFilter filterWithName:@"CIGaussianBlur" withInputParameters:@{kCIInputImageKey: sub, kCIInputRadiusKey: @2.0}];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:f.outputImage toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(5, 3, W, H) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_82_ci_npot_nonzero_bounds", rt, W, H);
    }
    // 83. CoreImage alpha-premultiplied CIRenderDestination with blendMode
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBloom" withInputParameters:@{
            kCIInputImageKey: srcClamped, kCIInputRadiusKey: @4.0, kCIInputIntensityKey: @0.9}];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        CIRenderDestination *dest = [[CIRenderDestination alloc] initWithMTLTexture:rt commandBuffer:cb];
        dest.colorSpace = srgb;
        dest.alphaMode = CIRenderDestinationAlphaPremultiplied;
        [ciCtx startTaskToRender:[f.outputImage imageByCroppingToRect:full] toDestination:dest error:nil];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_83_ci_dest_bloom_premul", rt, W, H);
    }
    // 84. CARenderer partial dirty-rect update (MTLLoadActionLoad over previous frame!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.15 green:0.25 blue:0.65 alpha:1.0].CGColor;
        CALayer *box = [CALayer layer];
        box.frame = CGRectMake(8, 8, 48, 48);
        box.backgroundColor = [NSColor colorWithSRGBRed:0.9 green:0.35 blue:0.2 alpha:1.0].CGColor;
        box.cornerRadius = 8.0;
        [root addSublayer:box];
        car.layer = root;
        [CATransaction flush];
        [car beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        [car addUpdateRect:car.bounds];
        [car render];
        [car endFrame];
        // Now mutate a small child and ONLY update a 28x28 dirty sub-rect!
        CALayer *dot = [CALayer layer];
        dot.frame = CGRectMake(20, 20, 24, 24);
        dot.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.95 blue:0.45 alpha:1.0].CGColor;
        dot.cornerRadius = 12.0;
        [root addSublayer:dot];
        [CATransaction flush];
        [car beginFrameAtTime:CACurrentMediaTime() + 0.016 timeStamp:NULL];
        [car addUpdateRect:CGRectMake(18, 18, 28, 28)];
        [car render];
        [car endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_84_ca_partial_dirty_rect", rt, W, H);
    }
    // 85. CALayer with BOTH backgroundFilters + compositingFilter + cornerRadius
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *bg = [CAGradientLayer layer];
        bg.frame = CGRectMake(0, 0, W, H);
        bg.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.9 green:0.2 blue:0.3 alpha:1].CGColor,
                      (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.45 blue:0.9 alpha:1].CGColor];
        [root addSublayer:bg];
        CALayer *stripe = [CALayer layer];
        stripe.frame = CGRectMake(0, 26, 64, 12);
        stripe.backgroundColor = [NSColor colorWithSRGBRed:1.0 green:0.95 blue:0.2 alpha:1].CGColor;
        [root addSublayer:stripe];
        CALayer *glass = [CALayer layer];
        glass.frame = CGRectMake(10, 10, 44, 44);
        glass.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.25 blue:0.35 alpha:0.45].CGColor;
        glass.cornerRadius = 12.0;
        glass.masksToBounds = YES;
        glass.backgroundFilters = @[[CIFilter filterWithName:@"CIGaussianBlur" withInputParameters:@{kCIInputRadiusKey: @3.0}]];
        glass.compositingFilter = [CIFilter filterWithName:@"CIScreenBlendMode"];
        [root addSublayer:glass];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_85_ca_backdrop_and_compositing");
    }
    // 86. CALayer with CIColorMatrix filter + cornerRadius + drop shadow
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.9 green:0.92 blue:0.95 alpha:1].CGColor;
        CALayer *box = [CALayer layer];
        box.frame = CGRectMake(12, 12, 40, 40);
        box.backgroundColor = [NSColor colorWithSRGBRed:0.85 green:0.3 blue:0.2 alpha:1].CGColor;
        box.cornerRadius = 10.0;
        box.shadowColor = [NSColor blackColor].CGColor;
        box.shadowOpacity = 0.7f;
        box.shadowRadius = 4.0;
        box.shadowOffset = CGSizeMake(2, -2);
        CIFilter *cm = [CIFilter filterWithName:@"CIColorMatrix" withInputParameters:@{
            @"inputRVector": [CIVector vectorWithX:0.2 Y:0.8 Z:0.0 W:0],
            @"inputGVector": [CIVector vectorWithX:0.1 Y:0.2 Z:0.7 W:0],
            @"inputBVector": [CIVector vectorWithX:0.8 Y:0.1 Z:0.1 W:0]}];
        box.filters = @[cm];
        [root addSublayer:box];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_86_ca_filter_shadow_corner");
    }
    // 87. CAReplicatorLayer with RGBA color offsets + rotation transform
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.1 blue:0.15 alpha:1].CGColor;
        CAReplicatorLayer *rep = [CAReplicatorLayer layer];
        rep.frame = CGRectMake(0, 0, W, H);
        rep.instanceCount = 6;
        rep.instanceTransform = CATransform3DMakeRotation((CGFloat)(M_PI / 3.0), 0, 0, 1);
        rep.instanceRedOffset = -0.12f;
        rep.instanceGreenOffset = 0.14f;
        rep.instanceBlueOffset = 0.12f;
        rep.instanceAlphaOffset = -0.08f;
        CALayer *petal = [CALayer layer];
        petal.frame = CGRectMake(26, 6, 12, 18);
        petal.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.2 blue:0.25 alpha:1].CGColor;
        petal.cornerRadius = 5.0;
        [rep addSublayer:petal];
        [root addSublayer:rep];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_87_ca_replicator_color_offset");
    }
    // 88. CATextLayer wrapped + centered + truncation + shadow
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.14 blue:0.2 alpha:1].CGColor;
        CATextLayer *tl = [CATextLayer layer];
        tl.frame = CGRectMake(4, 8, 56, 48);
        tl.string = @"Hello VMIA 2D Metal Diff Test";
        tl.fontSize = 13.0;
        tl.foregroundColor = [NSColor colorWithSRGBRed:0.98 green:0.92 blue:0.35 alpha:1].CGColor;
        tl.alignmentMode = kCAAlignmentCenter;
        tl.wrapped = YES;
        tl.truncationMode = kCATruncationEnd;
        tl.shadowColor = [NSColor blackColor].CGColor;
        tl.shadowOpacity = 0.9f;
        tl.shadowRadius = 2.0;
        tl.shadowOffset = CGSizeMake(1, -1);
        [root addSublayer:tl];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_88_ca_text_wrapped_shadow");
    }
    // 89. CAShapeLayer multi-segment dash pattern + dashPhase + square cap
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.16 alpha:1].CGColor;
        CAShapeLayer *sh = [CAShapeLayer layer];
        sh.frame = CGRectMake(0, 0, W, H);
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathAddRoundedRect(path, NULL, CGRectMake(10, 10, 44, 44), 10, 10);
        sh.path = path;
        CGPathRelease(path);
        sh.fillColor = [NSColor colorWithSRGBRed:0.18 green:0.32 blue:0.55 alpha:0.8].CGColor;
        sh.strokeColor = [NSColor colorWithSRGBRed:0.95 green:0.75 blue:0.2 alpha:1].CGColor;
        sh.lineWidth = 3.5;
        sh.lineDashPattern = @[@6, @3, @2, @3];
        sh.lineDashPhase = 4.0;
        sh.lineCap = kCALineCapSquare;
        sh.lineJoin = kCALineJoinRound;
        [root addSublayer:sh];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_89_ca_shape_dash_phase");
    }
    // 90. Rotated CALayer with allowsEdgeAntialiasing
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.12 blue:0.16 alpha:1].CGColor;
        CALayer *rot = [CALayer layer];
        rot.frame = CGRectMake(14, 14, 36, 36);
        rot.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.45 blue:0.15 alpha:1].CGColor;
        rot.allowsEdgeAntialiasing = YES;
        rot.transform = CATransform3DMakeRotation(0.35, 0, 0, 1);
        [root addSublayer:rot];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_90_ca_edge_antialiasing");
    }
    // 91. CIAccordionFoldTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIAccordionFoldTransition" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputTargetImageKey: srcB,
            @"inputBottomHeight": @4.0, @"inputNumberOfFolds": @3.0, @"inputFoldShadowAmount": @0.5, kCIInputTimeKey: @0.45}];
        renderCI(f.outputImage, "app2d_91_ci_accordion_fold");
    }
    // 92. CIPageCurlTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIPageCurlTransition" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputTargetImageKey: srcB, @"inputBacksideImage": srcB,
            kCIInputExtentKey: [CIVector vectorWithCGRect:full], kCIInputTimeKey: @0.4, kCIInputAngleKey: @0.3, kCIInputRadiusKey: @24.0}];
        renderCI(f.outputImage, "app2d_92_ci_page_curl");
    }
    // 93. CIRippleTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIRippleTransition" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputTargetImageKey: srcB, @"inputShadingImage": srcB,
            kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputExtentKey: [CIVector vectorWithCGRect:full],
            kCIInputTimeKey: @0.45, kCIInputWidthKey: @18.0, kCIInputScaleKey: @12.0}];
        renderCI(f.outputImage, "app2d_93_ci_ripple_transition");
    }
    // 94. CISwipeTransition + CIBarsSwipeTransition
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CISwipeTransition" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputTargetImageKey: srcB,
            kCIInputExtentKey: [CIVector vectorWithCGRect:full], kCIInputTimeKey: @0.5, kCIInputAngleKey: @0.4, kCIInputWidthKey: @16.0}];
        CIFilter *f2 = [CIFilter filterWithName:@"CIBarsSwipeTransition" withInputParameters:@{
            kCIInputImageKey: f1.outputImage, kCIInputTargetImageKey: srcA,
            kCIInputAngleKey: @0.8, kCIInputWidthKey: @10.0, @"inputBarOffset": @2.0, kCIInputTimeKey: @0.35}];
        renderCI(f2.outputImage, "app2d_94_ci_swipe_bars_transition");
    }
    // 95. CIAztecCodeGenerator (bitwise barcode shader!)
    {
        CIFilter *az = [CIFilter filterWithName:@"CIAztecCodeGenerator" withInputParameters:@{
            @"inputMessage": [@"VMIA-AZTEC" dataUsingEncoding:NSUTF8StringEncoding], @"inputCorrectionLevel": @23.0}];
        CIImage *img = [[az.outputImage imageBySamplingNearest] imageByApplyingTransform:CGAffineTransformMakeScale(3.0, 3.0)];
        renderCI([img imageByClampingToExtent], "app2d_95_ci_aztec_code");
    }
    // 96. CIHueSaturationValueGradient (HSV color wheel shader!)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHueSaturationValueGradient" withInputParameters:@{
            @"inputColorSpace": (__bridge id)srgb, @"inputDither": @0.0, @"inputRadius": @30.0, @"inputSoftness": @0.5, @"inputValue": @0.9}];
        renderCI(f.outputImage, "app2d_96_ci_hsv_color_wheel");
    }
    // 97. CICircularScreen + CILineScreen
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CICircularScreen" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputWidthKey: @6.0, kCIInputSharpnessKey: @0.7}];
        CIFilter *f2 = [CIFilter filterWithName:@"CILineScreen" withInputParameters:@{
            kCIInputImageKey: f1.outputImage, kCIInputCenterKey: [CIVector vectorWithX:32 Y:32], kCIInputAngleKey: @0.5, kCIInputWidthKey: @5.0, kCIInputSharpnessKey: @0.6}];
        renderCI(f2.outputImage, "app2d_97_ci_circular_line_screen");
    }
    // 98. CICrystallize (Voronoi cellular distance shader!)
    {
        CIFilter *f = [CIFilter filterWithName:@"CICrystallize" withInputParameters:@{
            kCIInputImageKey: srcClamped, kCIInputRadiusKey: @10.0, kCIInputCenterKey: [CIVector vectorWithX:32 Y:32]}];
        renderCI(f.outputImage, "app2d_98_ci_crystallize_voronoi");
    }
    // 99. CIKMeans + CIPalettize (GPU k-means clustering!)
    {
        CIFilter *km = [CIFilter filterWithName:@"CIKMeans" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputExtentKey: [CIVector vectorWithCGRect:full],
            @"inputCount": @4, @"inputPasses": @3, @"inputPerceptual": @NO}];
        CIFilter *pal = [CIFilter filterWithName:@"CIPalettize" withInputParameters:@{
            kCIInputImageKey: srcA, @"inputPaletteImage": km.outputImage, @"inputPerceptual": @NO}];
        renderCI(pal.outputImage, "app2d_99_ci_kmeans_palettize");
    }
    // 100. CIUnpremultiply -> CIGammaAdjust -> CIPremultiply
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIUnpremultiply" withInputParameters:@{kCIInputImageKey: srcA}];
        CIFilter *f2 = [CIFilter filterWithName:@"CIGammaAdjust" withInputParameters:@{kCIInputImageKey: f1.outputImage, @"inputPower": @1.6}];
        CIFilter *f3 = [CIFilter filterWithName:@"CIPremultiply" withInputParameters:@{kCIInputImageKey: f2.outputImage}];
        renderCI(f3.outputImage, "app2d_100_ci_unpremul_gamma_premul");
    }
    // 101. CILabDeltaE (CIE Lab cube-root color difference!)
    {
        CIFilter *f = [CIFilter filterWithName:@"CILabDeltaE" withInputParameters:@{kCIInputImageKey: srcA, @"inputImage2": srcB}];
        renderCI(f.outputImage, "app2d_101_ci_lab_delta_e");
    }
    // 102. CIThermal + CIXRay
    {
        CIFilter *t = [CIFilter filterWithName:@"CIThermal" withInputParameters:@{kCIInputImageKey: srcA}];
        CIFilter *x = [CIFilter filterWithName:@"CIXRay" withInputParameters:@{kCIInputImageKey: srcB}];
        CIImage *comp = [[t.outputImage imageByCroppingToRect:CGRectMake(0, 0, 32, 64)]
            imageByCompositingOverImage:[x.outputImage imageByCroppingToRect:CGRectMake(32, 0, 32, 64)]];
        renderCI(comp, "app2d_102_ci_thermal_xray");
    }
    // 103. CITriangleKaleidoscope + CIFourfoldRotatedTile
    {
        CIFilter *tk = [CIFilter filterWithName:@"CITriangleKaleidoscope" withInputParameters:@{
            kCIInputImageKey: srcClamped, @"inputPoint": [CIVector vectorWithX:32 Y:32], @"inputSize": @24.0, @"inputRotation": @0.4, @"inputDecay": @0.85}];
        renderCI(tk.outputImage, "app2d_103_ci_triangle_kaleidoscope");
    }
    // 104. SpriteKit 4x MSAA render target + MTLStoreActionMultisampleResolve!
    {
        MTLTextureDescriptor *msaaTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        msaaTd.textureType = MTLTextureType2DMultisample;
        msaaTd.sampleCount = 4;
        msaaTd.usage = MTLTextureUsageRenderTarget;
        msaaTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msaaTex = [dev newTextureWithDescriptor:msaaTd];

        MTLTextureDescriptor *dsTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:NO];
        dsTd.textureType = MTLTextureType2DMultisample;
        dsTd.sampleCount = 4;
        dsTd.usage = MTLTextureUsageRenderTarget;
        dsTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msaaDs = [dev newTextureWithDescriptor:dsTd];

        SKRenderer *skr = [SKRenderer rendererWithDevice:dev];
        SKScene *sc = [SKScene sceneWithSize:CGSizeMake(W, H)];
        sc.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.18 alpha:1.0];
        SKSpriteNode *box = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.95 green:0.45 blue:0.15 alpha:1.0] size:CGSizeMake(34, 34)];
        box.position = CGPointMake(32, 32);
        box.zRotation = 0.4;
        [sc addChild:box];
        skr.scene = sc;
        [skr updateAtTime:1.0];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = msaaTex;
        rpd.colorAttachments[0].resolveTexture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.12, 0.18, 1.0);
        rpd.depthAttachment.texture = msaaDs;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = msaaDs;
        rpd.stencilAttachment.loadAction = MTLLoadActionClear;
        rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [skr renderWithViewport:CGRectMake(0, 0, W, H) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "sk_13_msaa4x_resolve", rt, W, H);
    }

    if (nv12Vid) CVPixelBufferRelease(nv12Vid);
    if (nv12Full) CVPixelBufferRelease(nv12Full);
    CGColorSpaceRelease(srgb);
}

static CVPixelBufferRef make_x420_10bit_pixel_buffer(int w, int h) {
    NSDictionary *attrs = @{
        (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
        (id)kCVPixelBufferMetalCompatibilityKey: @YES,
    };
    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, (size_t)w, (size_t)h,
                            kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess || !pb)
        return NULL;
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *yBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t yBpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    uint8_t *uvBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t uvBpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (int y = 0; y < h; ++y) {
        uint16_t *yr = (uint16_t *)(yBase + (size_t)y * yBpr);
        for (int x = 0; x < w; ++x) {
            int dx = x - w / 2, dy = y - h / 2;
            int inCirc = (dx * dx + dy * dy < 16 * 16);
            uint32_t y10 = (uint32_t)(inCirc ? 840 : (120 + (x * 720) / w));
            yr[x] = (uint16_t)(y10 << 6); // 10-bit MSB-aligned in 16-bit
        }
    }
    for (int y = 0; y < h / 2; ++y) {
        uint16_t *uvr = (uint16_t *)(uvBase + (size_t)y * uvBpr);
        for (int x = 0; x < w / 2; ++x) {
            int dx = x * 2 - w / 2, dy = y * 2 - h / 2;
            int inCirc = (dx * dx + dy * dy < 16 * 16);
            uint32_t cb10 = (uint32_t)(inCirc ? 240 : (160 + (x * 720) / (w / 2)));
            uint32_t cr10 = (uint32_t)(inCirc ? 860 : (840 - (y * 640) / (h / 2)));
            uvr[x * 2 + 0] = (uint16_t)(cb10 << 6);
            uvr[x * 2 + 1] = (uint16_t)(cr10 << 6);
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

static void run_2d_app_wave4_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5d: 2D App Wave 4 (32 cases: app2d_105..136) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    CARenderer *car = [CARenderer rendererWithMTLTexture:rt options:@{kCARendererMetalCommandQueue: queue}];
    car.bounds = CGRectMake(0, 0, W, H);
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev options:@{kCIContextWorkingColorSpace: (__bridge id)srgb}];
    CGRect full = CGRectMake(0, 0, W, H);

    uint8_t *srcPx = (uint8_t *)malloc((size_t)(W * H * 4));
    for (NSUInteger y = 0; y < H; ++y) {
        for (NSUInteger x = 0; x < W; ++x) {
            uint8_t *p = srcPx + (y * W + x) * 4;
            int dx = (int)x - 32, dy = (int)y - 32;
            int inCirc = (dx * dx + dy * dy < 17 * 17);
            int chk = (((int)x / 8) ^ ((int)y / 8)) & 1;
            p[0] = (uint8_t)(inCirc ? 235 : (chk ? 45 : (x * 4)));
            p[1] = (uint8_t)(inCirc ? 105 : (chk ? 210 : (y * 4)));
            p[2] = (uint8_t)(inCirc ? 55  : (chk ? 235 : (255 - (x + y) * 2)));
            p[3] = 255;
        }
    }
    NSData *srcData = [NSData dataWithBytesNoCopy:srcPx length:(size_t)(W * H * 4) freeWhenDone:YES];
    CIImage *srcA = [CIImage imageWithBitmapData:srcData bytesPerRow:(size_t)(W * 4) size:CGSizeMake(W, H) format:kCIFormatRGBA8 colorSpace:srgb];
    CIImage *srcClamped = [srcA imageByClampingToExtent];

    void (^renderCI)(CIImage *, const char *) = ^(CIImage *img, const char *name) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[img imageByCroppingToRect:full] toMTLTexture:rt commandBuffer:cb bounds:full colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, name, rt, W, H);
    };

    CVPixelBufferRef x420 = make_x420_10bit_pixel_buffer((int)W, (int)H);

    // 105. QuartzCore CALayer.contents = 10-bit x420 HDR YCbCr IOSurface
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        if (x420) root.contents = (__bridge id)CVPixelBufferGetIOSurface(x420);
        render_ca_case(car, queue, rt, root, out_dir, "app2d_105_ca_nv12_10bit_x420");
    }
    // 106. CoreImage CIImage from 10-bit x420 CVPixelBuffer
    {
        CIImage *vimg = x420 ? [CIImage imageWithCVPixelBuffer:x420] : srcA;
        renderCI(vimg, "app2d_106_ci_nv12_10bit_x420");
    }
    // 107. CoreImage rendered to MTLPixelFormatRGB10A2Unorm (10-bit packed RGB!)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt10 = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:srcA toMTLTexture:rt10 commandBuffer:cb bounds:full colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        uint32_t *raw10 = (uint32_t *)calloc(1, W * H * 4);
        [rt10 getBytes:raw10 bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        uint8_t *out8 = (uint8_t *)calloc(1, W * H * 4);
        for (NSUInteger i = 0; i < W * H; ++i) {
            uint32_t v = raw10[i];
            out8[i * 4 + 0] = (uint8_t)(((v >> 0)  & 0x3FFu) >> 2);
            out8[i * 4 + 1] = (uint8_t)(((v >> 10) & 0x3FFu) >> 2);
            out8[i * 4 + 2] = (uint8_t)(((v >> 20) & 0x3FFu) >> 2);
            out8[i * 4 + 3] = (uint8_t)(((v >> 30) & 0x3u) * 85u);
        }
        write_raw(out_dir, "app2d_107_ci_rgb10a2_rt", out8, W * H * 4, "u8x4");
        free(raw10); free(out8);
    }
    // 108. CARenderer rendered to MTLPixelFormatBGR10A2Unorm (10-bit macOS HDR display swapchain!)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt10 = [dev newTextureWithDescriptor:td];
        CARenderer *car10 = [CARenderer rendererWithMTLTexture:rt10 options:@{kCARendererMetalCommandQueue: queue}];
        car10.bounds = CGRectMake(0, 0, W, H);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *g = [CAGradientLayer layer];
        g.frame = CGRectMake(0, 0, W, H);
        g.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.9 green:0.25 blue:0.15 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.6 blue:0.95 alpha:1].CGColor];
        [root addSublayer:g];
        CALayer *box = [CALayer layer];
        box.frame = CGRectMake(14, 14, 36, 36);
        box.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.85 blue:0.2 alpha:0.8].CGColor;
        box.cornerRadius = 8.0;
        [root addSublayer:box];
        car10.layer = root;
        [CATransaction flush];
        [car10 beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        [car10 addUpdateRect:car10.bounds];
        [car10 render];
        [car10 endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb commit]; [cb waitUntilCompleted];
        uint32_t *raw10 = (uint32_t *)calloc(1, W * H * 4);
        [rt10 getBytes:raw10 bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        uint8_t *out8 = (uint8_t *)calloc(1, W * H * 4);
        for (NSUInteger i = 0; i < W * H; ++i) {
            uint32_t v = raw10[i];
            out8[i * 4 + 0] = (uint8_t)(((v >> 20) & 0x3FFu) >> 2); // R
            out8[i * 4 + 1] = (uint8_t)(((v >> 10) & 0x3FFu) >> 2); // G
            out8[i * 4 + 2] = (uint8_t)(((v >> 0)  & 0x3FFu) >> 2); // B
            out8[i * 4 + 3] = (uint8_t)(((v >> 30) & 0x3u) * 85u);  // A
        }
        write_raw(out_dir, "app2d_108_ca_bgr10a2_rt", out8, W * H * 4, "u8x4");
        free(raw10); free(out8);
    }
    // 109. CoreImage 16-bit integer MTLPixelFormatRGBA16Unorm photo input (PNG16/TIFF/RAW!)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> t16 = [dev newTextureWithDescriptor:td];
        uint16_t *px16 = (uint16_t *)calloc(1, W * H * 4 * sizeof(uint16_t));
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                uint16_t *p = px16 + (y * W + x) * 4;
                p[0] = (uint16_t)(x * 1024u);
                p[1] = (uint16_t)(y * 1024u);
                p[2] = (uint16_t)(65535u - ((x + y) * 512u));
                p[3] = 65535u;
            }
        [t16 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px16 bytesPerRow:W * 8];
        free(px16);
        CIImage *im = [CIImage imageWithMTLTexture:t16 options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *f = [CIFilter filterWithName:@"CIVibrance" withInputParameters:@{kCIInputImageKey: im, @"inputAmount": @0.8}];
        renderCI(f.outputImage, "app2d_109_ci_rgba16_unorm_photo");
    }
    // 110. CoreImage single-channel MTLPixelFormatR8Unorm texture
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tr8 = [dev newTextureWithDescriptor:td];
        uint8_t *px8 = (uint8_t *)calloc(1, W * H);
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x)
                px8[y * W + x] = (uint8_t)(((x * 3 + y * 2) * 255) / 320);
        [tr8 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px8 bytesPerRow:W];
        free(px8);
        CIImage *im = [CIImage imageWithMTLTexture:tr8 options:@{kCIImageColorSpace: (__bridge id)srgb}];
        renderCI(im, "app2d_110_ci_r8_unorm_tex");
    }
    // 111. CoreImage 2-channel MTLPixelFormatRG8Unorm texture
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> trg = [dev newTextureWithDescriptor:td];
        uint8_t *px = (uint8_t *)calloc(1, W * H * 2);
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                px[(y * W + x) * 2 + 0] = (uint8_t)(x * 4);
                px[(y * W + x) * 2 + 1] = (uint8_t)(y * 4);
            }
        [trg replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 2];
        free(px);
        CIImage *im = [CIImage imageWithMTLTexture:trg options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *f = [CIFilter filterWithName:@"CIDisplacementDistortion" withInputParameters:@{
            kCIInputImageKey: srcClamped, @"inputDisplacementImage": im, kCIInputScaleKey: @10.0}];
        renderCI(f.outputImage, "app2d_111_ci_rg8_displacement");
    }
    // 112. CoreImage MTLPixelFormatR16Float depth/disparity map -> CIMaskedVariableBlur
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Float width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tr16f = [dev newTextureWithDescriptor:td];
        uint16_t *px = (uint16_t *)calloc(1, W * H * sizeof(uint16_t));
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                float d = (float)x / 63.0f;
                px[y * W + x] = f32_to_f16_rd(d);
            }
        [tr16f replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px bytesPerRow:W * 2];
        free(px);
        CIImage *maskIm = [CIImage imageWithMTLTexture:tr16f options:@{kCIImageColorSpace: [NSNull null]}];
        CIFilter *f = [CIFilter filterWithName:@"CIMaskedVariableBlur" withInputParameters:@{
            kCIInputImageKey: srcClamped, @"inputMask": [maskIm imageByClampingToExtent], kCIInputRadiusKey: @5.0}];
        renderCI(f.outputImage, "app2d_112_ci_r16f_variable_blur");
    }
    // 113. MTLTextureView format reinterpretation: RGBA8Unorm -> RGBA8Unorm_sRGB rendered by CARenderer!
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> baseTex = [dev newTextureWithDescriptor:td];
        id<MTLTexture> srgbView = [baseTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
        CARenderer *carV = [CARenderer rendererWithMTLTexture:srgbView options:@{kCARendererMetalCommandQueue: queue}];
        carV.bounds = CGRectMake(0, 0, W, H);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        CAGradientLayer *g = [CAGradientLayer layer];
        g.frame = CGRectMake(0, 0, W, H);
        g.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.85 green:0.3 blue:0.15 alpha:1].CGColor,
                     (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.45 blue:0.9 alpha:1].CGColor];
        [root addSublayer:g];
        render_ca_case(carV, queue, baseTex, root, out_dir, "app2d_113_ca_texture_view_srgb");
    }
    // 114. 5-level deep nested masksToBounds + cornerRadius + rotation
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.1 blue:0.14 alpha:1].CGColor;
        CALayer *cur = root;
        NSArray *cols = @[
            [NSColor colorWithSRGBRed:0.9 green:0.25 blue:0.2 alpha:1],
            [NSColor colorWithSRGBRed:0.95 green:0.65 blue:0.15 alpha:1],
            [NSColor colorWithSRGBRed:0.2 green:0.8 blue:0.4 alpha:1],
            [NSColor colorWithSRGBRed:0.15 green:0.55 blue:0.95 alpha:1],
            [NSColor colorWithSRGBRed:0.75 green:0.25 blue:0.85 alpha:1],
        ];
        for (int i = 0; i < 5; ++i) {
            CALayer *l = [CALayer layer];
            CGFloat sz = 56.0 - i * 8.0;
            l.frame = CGRectMake(4, 4, sz, sz);
            l.backgroundColor = ((NSColor *)cols[i]).CGColor;
            l.cornerRadius = 10.0 - i * 1.2;
            l.masksToBounds = YES;
            l.transform = CATransform3DMakeRotation((i & 1) ? 0.18 : -0.18, 0, 0, 1);
            [cur addSublayer:l];
            cur = l;
        }
        render_ca_case(car, queue, rt, root, out_dir, "app2d_114_ca_deep_nested_5_clips");
    }
    // 115. allowsGroupOpacity YES vs NO side-by-side with overlapping children
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.14 blue:0.18 alpha:1].CGColor;
        for (int side = 0; side < 2; ++side) {
            CALayer *grp = [CALayer layer];
            grp.frame = CGRectMake(side * 32, 0, 32, 64);
            grp.opacity = 0.55f;
            grp.allowsGroupOpacity = (side == 0);
            CALayer *a = [CALayer layer];
            a.frame = CGRectMake(4, 10, 20, 28);
            a.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.2 blue:0.2 alpha:1].CGColor;
            CALayer *b = [CALayer layer];
            b.frame = CGRectMake(10, 24, 20, 28);
            b.backgroundColor = [NSColor colorWithSRGBRed:0.2 green:0.7 blue:0.95 alpha:1].CGColor;
            [grp addSublayer:a];
            [grp addSublayer:b];
            [root addSublayer:grp];
        }
        render_ca_case(car, queue, rt, root, out_dir, "app2d_115_ca_group_opacity_compare");
    }
    // 116. shouldRasterize parent containing CATextLayer + CAShapeLayer + CAGradientLayer + shadow
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.92 green:0.93 blue:0.96 alpha:1].CGColor;
        CALayer *card = [CALayer layer];
        card.frame = CGRectMake(8, 8, 48, 48);
        card.shouldRasterize = YES;
        card.rasterizationScale = 2.0;
        card.shadowColor = [NSColor blackColor].CGColor;
        card.shadowOpacity = 0.65f;
        card.shadowRadius = 4.0;
        card.shadowOffset = CGSizeMake(2, -2);
        CAGradientLayer *bg = [CAGradientLayer layer];
        bg.frame = CGRectMake(0, 0, 48, 48);
        bg.cornerRadius = 10.0;
        bg.colors = @[(__bridge id)[NSColor colorWithSRGBRed:0.2 green:0.5 blue:0.95 alpha:1].CGColor,
                      (__bridge id)[NSColor colorWithSRGBRed:0.55 green:0.2 blue:0.85 alpha:1].CGColor];
        [card addSublayer:bg];
        CATextLayer *t = [CATextLayer layer];
        t.frame = CGRectMake(4, 14, 40, 22);
        t.string = @"UI";
        t.fontSize = 18.0;
        t.alignmentMode = kCAAlignmentCenter;
        t.foregroundColor = [NSColor whiteColor].CGColor;
        [card addSublayer:t];
        [root addSublayer:card];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_116_ca_rasterize_composite_shadow");
    }
    // 117. CIPDF417BarcodeGenerator + CICode128BarcodeGenerator
    {
        CIFilter *b1 = [CIFilter filterWithName:@"CIPDF417BarcodeGenerator" withInputParameters:@{
            @"inputMessage": [@"VMIA-PDF417" dataUsingEncoding:NSUTF8StringEncoding]}];
        CIFilter *b2 = [CIFilter filterWithName:@"CICode128BarcodeGenerator" withInputParameters:@{
            @"inputMessage": [@"VMIA128" dataUsingEncoding:NSUTF8StringEncoding]}];
        CIImage *top = [[b1.outputImage imageBySamplingNearest] imageByCroppingToRect:CGRectMake(0, 0, 64, 32)];
        CIImage *bot = [[[b2.outputImage imageBySamplingNearest] imageByApplyingTransform:CGAffineTransformMakeTranslation(0, 32)] imageByCroppingToRect:CGRectMake(0, 32, 64, 32)];
        renderCI([top imageByCompositingOverImage:bot], "app2d_117_ci_pdf417_code128");
    }
    // 118. Extended HDR (>1.0) exposure + blur + clamp
    {
        CIFilter *exp = [CIFilter filterWithName:@"CIExposureAdjust" withInputParameters:@{kCIInputImageKey: srcClamped, kCIInputEVKey: @1.5}];
        CIFilter *bl = [CIFilter filterWithName:@"CIGaussianBlur" withInputParameters:@{kCIInputImageKey: exp.outputImage, kCIInputRadiusKey: @2.5}];
        CIFilter *cl = [CIFilter filterWithName:@"CIColorClamp" withInputParameters:@{
            kCIInputImageKey: bl.outputImage,
            @"inputMinComponents": [CIVector vectorWithX:0.05 Y:0.05 Z:0.05 W:0],
            @"inputMaxComponents": [CIVector vectorWithX:0.95 Y:0.95 Z:0.95 W:1]}];
        renderCI(cl.outputImage, "app2d_118_ci_hdr_exposure_blur_clamp");
    }
    // 119. High-ratio 4x Lanczos downscale (256x256 -> 64x64) + CISharpenLuminance
    {
        uint8_t *bigPx = (uint8_t *)malloc(256 * 256 * 4);
        for (int y = 0; y < 256; ++y)
            for (int x = 0; x < 256; ++x) {
                uint8_t *p = bigPx + (y * 256 + x) * 4;
                int chk = ((x / 6) ^ (y / 6)) & 1;
                p[0] = chk ? 240 : 25;
                p[1] = (uint8_t)x;
                p[2] = (uint8_t)y;
                p[3] = 255;
            }
        NSData *bd = [NSData dataWithBytesNoCopy:bigPx length:256 * 256 * 4 freeWhenDone:YES];
        CIImage *bigIm = [CIImage imageWithBitmapData:bd bytesPerRow:256 * 4 size:CGSizeMake(256, 256) format:kCIFormatRGBA8 colorSpace:srgb];
        CIFilter *sc = [CIFilter filterWithName:@"CILanczosScaleTransform" withInputParameters:@{
            kCIInputImageKey: [bigIm imageByClampingToExtent], kCIInputScaleKey: @0.25, kCIInputAspectRatioKey: @1.0}];
        CIFilter *sh = [CIFilter filterWithName:@"CISharpenLuminance" withInputParameters:@{
            kCIInputImageKey: sc.outputImage, kCIInputSharpnessKey: @0.8}];
        renderCI(sh.outputImage, "app2d_119_ci_lanczos_4x_sharpen");
    }
    // 120. CIPerspectiveTransformWithExtent
    {
        CIFilter *f = [CIFilter filterWithName:@"CIPerspectiveTransformWithExtent" withInputParameters:@{
            kCIInputImageKey: srcA,
            kCIInputExtentKey: [CIVector vectorWithCGRect:full],
            @"inputTopLeft": [CIVector vectorWithX:8 Y:58],
            @"inputTopRight": [CIVector vectorWithX:56 Y:62],
            @"inputBottomRight": [CIVector vectorWithX:60 Y:6],
            @"inputBottomLeft": [CIVector vectorWithX:4 Y:10]}];
        renderCI(f.outputImage, "app2d_120_ci_perspective_extent");
    }
    // 121. CISpotLight (3D-lit 2D surface with height + spotlight cone!)
    {
        CIFilter *f = [CIFilter filterWithName:@"CISpotLight" withInputParameters:@{
            kCIInputImageKey: srcClamped,
            @"inputLightPosition": [CIVector vectorWithX:16 Y:48 Z:40],
            @"inputLightPointsAt": [CIVector vectorWithX:36 Y:28 Z:0],
            @"inputBrightness": @2.5, @"inputConcentration": @0.25,
            kCIInputColorKey: [CIColor colorWithRed:1.0 green:0.92 blue:0.75]}];
        renderCI(f.outputImage, "app2d_121_ci_spot_light");
    }
    // 122. CIMorphologyRectangleMinimum + CIMorphologyRectangleMaximum
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIMorphologyRectangleMinimum" withInputParameters:@{
            kCIInputImageKey: srcClamped, kCIInputWidthKey: @5.0, @"inputHeight": @3.0}];
        CIFilter *f2 = [CIFilter filterWithName:@"CIMorphologyRectangleMaximum" withInputParameters:@{
            kCIInputImageKey: f1.outputImage, kCIInputWidthKey: @3.0, @"inputHeight": @5.0}];
        renderCI(f2.outputImage, "app2d_122_ci_morph_rect_min_max");
    }
    // 123. CIDither + CIColorPosterize
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIDither" withInputParameters:@{kCIInputImageKey: srcA, kCIInputIntensityKey: @0.25}];
        CIFilter *f2 = [CIFilter filterWithName:@"CIColorPosterize" withInputParameters:@{kCIInputImageKey: f1.outputImage, @"inputLevels": @6.0}];
        renderCI(f2.outputImage, "app2d_123_ci_dither_posterize");
    }
    // 124. CIKMeans perceptual CIELab + CIPalettize perceptual
    {
        CIFilter *km = [CIFilter filterWithName:@"CIKMeans" withInputParameters:@{
            kCIInputImageKey: srcA, kCIInputExtentKey: [CIVector vectorWithCGRect:full],
            @"inputCount": @5, @"inputPasses": @3, @"inputPerceptual": @YES}];
        CIFilter *pal = [CIFilter filterWithName:@"CIPalettize" withInputParameters:@{
            kCIInputImageKey: srcA, @"inputPaletteImage": km.outputImage, @"inputPerceptual": @YES}];
        renderCI(pal.outputImage, "app2d_124_ci_kmeans_perceptual");
    }
    // 125. MPSImageLanczosScale (256x256 -> 64x64)
    {
        id<MTLTexture> bigTex = make_rgba8_tex(dev, 256, 256, MTLTextureUsageShaderRead);
        fill_test_pattern(bigTex, 256, 256);
        MPSImageLanczosScale *sc = [[MPSImageLanczosScale alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [sc encodeToCommandBuffer:cb sourceTexture:bigTex destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_125_mps_lanczos_scale", rt, W, H);
    }
    // 126. MPSImageGaussianPyramid (in-place mipmap level generation!)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:128 height:128 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> pyr = [dev newTextureWithDescriptor:td];
        fill_test_pattern(pyr, 128, 128);
        MPSImageGaussianPyramid *gp = [[MPSImageGaussianPyramid alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [gp encodeToCommandBuffer:cb inPlaceTexture:&pyr fallbackCopyAllocator:nil];
        [cb commit]; [cb waitUntilCompleted];
        // Dump mip level 1 (64x64)!
        uint8_t *mip1 = (uint8_t *)calloc(1, W * H * 4);
        [pyr getBytes:mip1 bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:1];
        write_raw(out_dir, "app2d_126_mps_gaussian_pyramid_mip1", mip1, W * H * 4, "u8x4");
        free(mip1);
    }
    // 127. MPSImageTent + MPSImageLaplacian
    {
        id<MTLTexture> srcT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLTexture> midT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(srcT, W, H);
        MPSImageTent *tent = [[MPSImageTent alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        MPSImageLaplacian *lap = [[MPSImageLaplacian alloc] initWithDevice:dev];
        lap.bias = 0.5f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [tent encodeToCommandBuffer:cb sourceTexture:srcT destinationTexture:midT];
        [lap encodeToCommandBuffer:cb sourceTexture:midT destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_127_mps_tent_laplacian", rt, W, H);
    }
    // 128. MPSImageConversion (RGBA16Float -> BGRA8Unorm!)
    {
        MTLTextureDescriptor *td16 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        td16.usage = MTLTextureUsageShaderRead;
        td16.storageMode = MTLStorageModeShared;
        id<MTLTexture> src16 = [dev newTextureWithDescriptor:td16];
        uint16_t *px16 = (uint16_t *)calloc(1, W * H * 4 * sizeof(uint16_t));
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                uint16_t *p = px16 + (y * W + x) * 4;
                p[0] = f32_to_f16_rd((float)x / 63.0f);
                p[1] = f32_to_f16_rd((float)y / 63.0f);
                p[2] = f32_to_f16_rd(1.0f - 0.5f * ((float)x + (float)y) / 63.0f);
                p[3] = f32_to_f16_rd(1.0f);
            }
        [src16 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px16 bytesPerRow:W * 8];
        free(px16);
        MTLTextureDescriptor *tdB = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        tdB.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        tdB.storageMode = MTLStorageModeShared;
        id<MTLTexture> dstB = [dev newTextureWithDescriptor:tdB];
        MPSImageConversion *conv = [[MPSImageConversion alloc] initWithDevice:dev srcAlpha:MPSAlphaTypeAlphaIsOne destAlpha:MPSAlphaTypeAlphaIsOne backgroundColor:NULL conversionInfo:NULL];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [conv encodeToCommandBuffer:cb sourceTexture:src16 destinationTexture:dstB];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_128_mps_conv_rgba16f_bgra8", dstB, W, H);
    }
    // 129. Non-identity MTLTextureSwizzleChannels view (R->B, G->R, B->G, A->One) -> CoreImage!
    {
        id<MTLTexture> baseT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
        fill_test_pattern(baseT, W, H);
        MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(
            MTLTextureSwizzleBlue, MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleOne);
        id<MTLTexture> swView = [baseT newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(0, 1)
                                                             swizzle:sw];
        CIImage *im = [CIImage imageWithMTLTexture:swView options:@{kCIImageColorSpace: (__bridge id)srgb}];
        renderCI(im, "app2d_129_ci_texture_swizzle_view");
    }
    // 130. MTLPixelFormatA8Unorm (8-bit alpha-only glyph atlas format!) -> CoreImage
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> ta8 = [dev newTextureWithDescriptor:td];
        uint8_t *px8 = (uint8_t *)calloc(1, W * H);
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                int dx = (int)x - 32, dy = (int)y - 32;
                float r = sqrtf((float)(dx * dx + dy * dy));
                px8[y * W + x] = (r < 22.0f) ? (uint8_t)(255.0f * (1.0f - r / 22.0f)) : 0;
            }
        [ta8 replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:px8 bytesPerRow:W];
        free(px8);
        CIImage *aIm = [CIImage imageWithMTLTexture:ta8 options:@{kCIImageColorSpace: [NSNull null]}];
        CIFilter *bg = [CIFilter filterWithName:@"CIConstantColorGenerator" withInputParameters:@{
            kCIInputColorKey: [CIColor colorWithRed:0.15 green:0.2 blue:0.35]}];
        CIFilter *fg = [CIFilter filterWithName:@"CIConstantColorGenerator" withInputParameters:@{
            kCIInputColorKey: [CIColor colorWithRed:0.95 green:0.8 blue:0.2]}];
        CIFilter *bl = [CIFilter filterWithName:@"CIBlendWithAlphaMask" withInputParameters:@{
            kCIInputImageKey: fg.outputImage, kCIInputBackgroundImageKey: bg.outputImage, kCIInputMaskImageKey: aIm}];
        renderCI(bl.outputImage, "app2d_130_ci_a8_unorm_glyph_mask");
    }
    // 131. Packed YUV 4:2:2 'yuvs' (MTLPixelFormatGBGR422 = 240!) -> CoreImage
    {
        NSDictionary *attrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        CVPixelBufferRef yuvs = NULL;
        CVPixelBufferCreate(kCFAllocatorDefault, W, H, kCVPixelFormatType_422YpCbCr8_yuvs, (__bridge CFDictionaryRef)attrs, &yuvs);
        if (yuvs) {
            CVPixelBufferLockBaseAddress(yuvs, 0);
            uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(yuvs);
            size_t bpr = CVPixelBufferGetBytesPerRow(yuvs);
            for (NSUInteger y = 0; y < H; ++y) {
                for (NSUInteger x = 0; x < W; x += 2) {
                    uint8_t *p = base + y * bpr + x * 2;
                    p[0] = (uint8_t)(30 + (y * 190) / H);        // Y0
                    p[1] = (uint8_t)(40 + (x * 180) / W);        // Cb
                    p[2] = (uint8_t)(30 + ((y + 1) * 190) / H);  // Y1
                    p[3] = (uint8_t)(220 - (y * 160) / H);       // Cr
                }
            }
            CVPixelBufferUnlockBaseAddress(yuvs, 0);
        }
        CIImage *vimg = yuvs ? [CIImage imageWithCVPixelBuffer:yuvs] : srcA;
        renderCI(vimg, "app2d_131_ci_yuv422_yuvs");
        if (yuvs) CVPixelBufferRelease(yuvs);
    }
    // 132. 4:4:4 bi-planar YCbCr ('444v') on CARenderer + CoreImage
    {
        NSDictionary *attrs = @{
            (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        CVPixelBufferRef y444 = NULL;
        CVPixelBufferCreate(kCFAllocatorDefault, W, H, kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)attrs, &y444);
        if (y444) {
            CVPixelBufferLockBaseAddress(y444, 0);
            uint8_t *yp = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(y444, 0);
            size_t ybpr = CVPixelBufferGetBytesPerRowOfPlane(y444, 0);
            uint8_t *uvp = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(y444, 1);
            size_t uvbpr = CVPixelBufferGetBytesPerRowOfPlane(y444, 1);
            for (NSUInteger y = 0; y < H; ++y)
                for (NSUInteger x = 0; x < W; ++x) {
                    yp[y * ybpr + x] = (uint8_t)(30 + (x * 190) / W);
                    uvp[y * uvbpr + x * 2 + 0] = (uint8_t)(40 + (y * 180) / H);
                    uvp[y * uvbpr + x * 2 + 1] = (uint8_t)(210 - (x * 160) / W);
                }
            CVPixelBufferUnlockBaseAddress(y444, 0);
        }
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        if (y444) root.contents = (__bridge id)CVPixelBufferGetIOSurface(y444);
        render_ca_case(car, queue, rt, root, out_dir, "app2d_132_ca_ycbcr_444v");
        if (y444) CVPixelBufferRelease(y444);
    }
    // 133. MTLBlitCommandEncoder generateMipmapsForTexture + mip level 2 readback!
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:256 height:256 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> mipT = [dev newTextureWithDescriptor:td];
        fill_test_pattern(mipT, 256, 256);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit generateMipmapsForTexture:mipT];
        [blit endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t *mip2 = (uint8_t *)calloc(1, W * H * 4);
        [mipT getBytes:mip2 bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:2];
        write_raw(out_dir, "app2d_133_blit_generate_mipmaps_lvl2", mip2, W * H * 4, "u8x4");
        free(mip2);
    }
    // 134. CARenderer contentsGravity kCAGravityResizeAspectFill + nearest magnification
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.1 blue:0.14 alpha:1].CGColor;
        CALayer *box = [CALayer layer];
        box.frame = CGRectMake(7, 12, 50, 40);
        box.masksToBounds = YES;
        box.cornerRadius = 6.0;
        box.contentsGravity = kCAGravityResizeAspectFill;
        box.magnificationFilter = kCAFilterNearest;
        uint8_t smallPx[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint8_t *p = smallPx + (y * 16 + x) * 4;
                p[0] = (uint8_t)(x * 16); p[1] = (uint8_t)(y * 16);
                p[2] = (uint8_t)(((x ^ y) & 1) ? 230 : 40); p[3] = 255;
            }
        CGContextRef cg = CGBitmapContextCreate(smallPx, 16, 16, 8, 64, srgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        CGImageRef smallImg = CGBitmapContextCreateImage(cg);
        CGContextRelease(cg);
        box.contents = (__bridge id)smallImg;
        [root addSublayer:box];
        render_ca_case(car, queue, rt, root, out_dir, "app2d_134_ca_aspect_fill_nearest");
        CGImageRelease(smallImg);
    }
    // 135. MPSImageHistogram + MPSImageHistogramEqualization (auto-contrast photo enhancement!)
    {
        id<MTLTexture> srcT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, W, H);
        MPSImageHistogramInfo hinfo = { .numberOfHistogramEntries = 256, .histogramForAlpha = NO,
            .minPixelValue = {0, 0, 0, 0}, .maxPixelValue = {1, 1, 1, 1} };
        MPSImageHistogram *hist = [[MPSImageHistogram alloc] initWithDevice:dev histogramInfo:&hinfo];
        size_t hbytes = [hist histogramSizeForSourceFormat:MTLPixelFormatRGBA8Unorm];
        id<MTLBuffer> hbuf = [dev newBufferWithLength:hbytes options:MTLResourceStorageModeShared];
        MPSImageHistogramEqualization *eq = [[MPSImageHistogramEqualization alloc] initWithDevice:dev histogramInfo:&hinfo];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [hist encodeToCommandBuffer:cb sourceTexture:srcT histogram:hbuf histogramOffset:0];
        [eq encodeTransformToCommandBuffer:cb sourceTexture:srcT histogram:hbuf histogramOffset:0];
        [eq encodeToCommandBuffer:cb sourceTexture:srcT destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_135_mps_histogram_equalization", rt, W, H);
    }
    // 136. CoreImage 16x16x16 3D LUT (CIColorCube) + CIUnsharpMask
    {
        const int dim = 16;
        float *cube = (float *)malloc((size_t)(dim * dim * dim * 4) * sizeof(float));
        for (int b = 0; b < dim; ++b)
            for (int g = 0; g < dim; ++g)
                for (int r = 0; r < dim; ++r) {
                    int idx = ((b * dim + g) * dim + r) * 4;
                    float rf = (float)r / 15.0f, gf = (float)g / 15.0f, bf = (float)b / 15.0f;
                    cube[idx + 0] = powf(rf, 0.85f);
                    cube[idx + 1] = powf(gf, 1.1f);
                    cube[idx + 2] = fminf(1.0f, powf(bf, 0.9f) + 0.08f * rf);
                    cube[idx + 3] = 1.0f;
                }
        NSData *cd = [NSData dataWithBytesNoCopy:cube length:(size_t)(dim * dim * dim * 4) * sizeof(float) freeWhenDone:YES];
        CIFilter *lut = [CIFilter filterWithName:@"CIColorCube" withInputParameters:@{
            kCIInputImageKey: srcA, @"inputCubeDimension": @(dim), @"inputCubeData": cd}];
        CIFilter *usm = [CIFilter filterWithName:@"CIUnsharpMask" withInputParameters:@{
            kCIInputImageKey: [lut.outputImage imageByClampingToExtent], kCIInputRadiusKey: @2.0, kCIInputIntensityKey: @0.7}];
        renderCI(usm.outputImage, "app2d_136_ci_16x16x16_lut_unsharp");
    }

    if (x420) CVPixelBufferRelease(x420);
    CGColorSpaceRelease(srgb);
}

// Custom CIImageProcessorKernel (real Apple CoreImage Metal plugin API used by Pixelmator/Lightroom!)
@interface VmiaWave5CIProcessor : CIImageProcessorKernel
@end
@implementation VmiaWave5CIProcessor
+ (BOOL)processWithInputs:(NSArray<id<CIImageProcessorInput>> *)inputs
                arguments:(NSDictionary<NSString *, id> *)arguments
                   output:(id<CIImageProcessorOutput>)output
                    error:(NSError **)error {
    (void)arguments; (void)error;
    id<CIImageProcessorInput> in0 = inputs.firstObject;
    if (!in0 || !output.metalTexture || !output.metalCommandBuffer) return NO;
    id<MTLDevice> dev = output.metalTexture.device;
    static id<MTLComputePipelineState> cps = nil;
    if (!cps) {
        NSString *msl =
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"kernel void ci_proc_edge(texture2d<half, access::read> src [[texture(0)]],\n"
            @"                         texture2d<half, access::write> dst [[texture(1)]],\n"
            @"                         uint2 gid [[thread_position_in_grid]]) {\n"
            @"    if (gid.x >= dst.get_width() || gid.y >= dst.get_height()) return;\n"
            @"    half4 c = src.read(gid);\n"
            @"    uint2 gx = uint2(min(gid.x + 1u, src.get_width() - 1u), gid.y);\n"
            @"    uint2 gy = uint2(gid.x, min(gid.y + 1u, src.get_height() - 1u));\n"
            @"    half4 dx = abs(src.read(gx) - c);\n"
            @"    half4 dy = abs(src.read(gy) - c);\n"
            @"    half3 outc = clamp(c.rgb * half(0.6) + (dx.rgb + dy.rgb) * half(2.0), half3(0.0), half3(1.0));\n"
            @"    dst.write(half4(outc, half(1.0)), gid);\n"
            @"}\n";
        NSError *lerr = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&lerr];
        id<MTLFunction> fn = [lib newFunctionWithName:@"ci_proc_edge"];
        cps = [dev newComputePipelineStateWithFunction:fn error:&lerr];
    }
    if (!cps) return NO;
    id<MTLComputeCommandEncoder> enc = [output.metalCommandBuffer computeCommandEncoder];
    [enc setComputePipelineState:cps];
    [enc setTexture:in0.metalTexture atIndex:0];
    [enc setTexture:output.metalTexture atIndex:1];
    MTLSize tg = MTLSizeMake(8, 8, 1);
    MTLSize grid = MTLSizeMake((output.metalTexture.width + 7) / 8, (output.metalTexture.height + 7) / 8, 1);
    [enc dispatchThreadgroups:grid threadsPerThreadgroup:tg];
    [enc endEncoding];
    return YES;
}
+ (CIFormat)outputFormat { return kCIFormatRGBA8; }
+ (CIFormat)formatForInputAtIndex:(int)input { (void)input; return kCIFormatRGBA8; }
@end

static void run_2d_app_wave5_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5e: 2D UI/Engine Metal Wave 5 (14 cases: app2d_137..150) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // Compile all Wave-5 2D UI/Engine MSL shaders in one library via newLibraryWithSource:
    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; float4 col; uint layer; };\n"
        @"vertex VOut v_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = uvs[vid]; o.col = float4(1); o.layer = 0; return o;\n"
        @"}\n"
        // 137: Dual-source blending (Skia / Chromium / Electron LCD subpixel text!)
        @"struct DualOut { float4 c0 [[color(0), index(0)]]; float4 c1 [[color(0), index(1)]]; };\n"
        @"fragment DualOut f_dual_source(VOut in [[stage_in]]) {\n"
        @"    DualOut o;\n"
        @"    o.c0 = float4(0.95, 0.35, 0.15, 1.0);\n"
        @"    o.c1 = float4(in.uv.x, 1.0 - in.uv.x, in.uv.y, 1.0);\n"
        @"    return o;\n"
        @"}\n"
        // 138: Programmable blending / Framebuffer fetch (Skia / Flutter Impeller!)
        @"fragment float4 f_fb_fetch(VOut in [[stage_in]], float4 dst [[color(0)]]) {\n"
        @"    float3 src = float3(in.uv.x, in.uv.y, 0.8);\n"
        @"    // Difference + overlay hybrid using fetched framebuffer dst\n"
        @"    float3 diff = abs(dst.rgb - src);\n"
        @"    float m = step(0.5, in.uv.x);\n"
        @"    float3 ov = mix(2.0 * dst.rgb * src, 1.0 - 2.0 * (1.0 - dst.rgb) * (1.0 - src), step(0.5, dst.rgb));\n"
        @"    return float4(mix(diff, ov, m), 1.0);\n"
        @"}\n"
        // 139: Two-sided Stencil-then-Cover (Skia / Figma concave 2D vector path fill!)
        @"vertex float4 v_pos2(const device float2 *pts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
        @"    return float4(pts[vid], 0.0, 1.0);\n"
        @"}\n"
        @"fragment float4 f_solid(constant float4 &col [[buffer(0)]]) { return col; }\n"
        // 140: 2D Texture Array (multi-page glyph / icon atlas!)
        @"fragment float4 f_tex2d_array(VOut in [[stage_in]], texture2d_array<float> arr [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    uint slice = (in.uv.x > 0.5 ? 1u : 0u) + (in.uv.y > 0.5 ? 2u : 0u);\n"
        @"    float2 luv = fract(in.uv * 2.0);\n"
        @"    return arr.sample(s, luv, slice);\n"
        @"}\n"
        // 141: Instanced 2D UI rects with packed vertex formats (Short2Normalized + UChar4Normalized + Half2 + PerInstance!)
        @"struct PackedVIn {\n"
        @"    float2 pos [[attribute(0)]];\n"
        @"    float4 col [[attribute(1)]];\n"
        @"    float2 instOff [[attribute(2)]];\n"
        @"    float2 instScale [[attribute(3)]];\n"
        @"};\n"
        @"vertex VOut v_packed_inst(PackedVIn in [[stage_in]], uint iid [[instance_id]]) {\n"
        @"    VOut o;\n"
        @"    float2 p = in.pos * in.instScale + in.instOff;\n"
        @"    o.pos = float4(p, 0.0, 1.0);\n"
        @"    o.uv = in.pos * 0.5 + 0.5;\n"
        @"    o.col = float4(in.col.rgb, 1.0);\n"
        @"    o.layer = iid;\n"
        @"    return o;\n"
        @"}\n"
        @"fragment float4 f_vcol(VOut in [[stage_in]]) { return in.col; }\n"
        // 142: Constant BlendColor + ColorWriteMask
        @"fragment float4 f_grad(VOut in [[stage_in]]) {\n"
        @"    return float4(in.uv.x, in.uv.y, 1.0 - in.uv.x, 1.0);\n"
        @"}\n"
        // 143: Compute-to-Graphics SDF rounded-rect + fragment sample in same command buffer
        @"kernel void cs_sdf_ui(texture2d<float, access::write> out [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
        @"    if (gid.x >= 64 || gid.y >= 64) return;\n"
        @"    float2 p = (float2(gid) + 0.5) - float2(32.0, 32.0);\n"
        @"    float2 q = abs(p) - float2(18.0, 14.0);\n"
        @"    float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - 6.0;\n"
        @"    float cov = clamp(0.5 - d, 0.0, 1.0);\n"
        @"    float border = clamp(1.0 - abs(d) * 0.5, 0.0, 1.0);\n"
        @"    float3 rgb = mix(float3(0.15, 0.45, 0.9), float3(1.0, 0.85, 0.25), border);\n"
        @"    out.write(float4(rgb * cov, cov), gid);\n"
        @"}\n"
        @"fragment float4 f_sample_tex(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    return t.sample(s, in.uv);\n"
        @"}\n"
        // 144: Integer texture (R16Uint / RGBA8Uint) glyph/tile ID lookup in fragment shader
        @"fragment float4 f_uint_tile_id(VOut in [[stage_in]], texture2d<uint> idTex [[texture(0)]]) {\n"
        @"    uint2 coord = uint2(clamp(in.uv * 8.0, 0.0, 7.0));\n"
        @"    uint4 idv = idTex.read(coord);\n"
        @"    return float4(float(idv.r) / 255.0, float(idv.g) / 255.0, float(idv.b) / 255.0, 1.0);\n"
        @"}\n"
        // 145: 2D Half-float (half4) + fwidth / dfdx / dfdy screen-space AA vector line!
        @"fragment half4 f_sdf_fwidth_aa(VOut in [[stage_in]]) {\n"
        @"    float2 p = in.uv * 2.0 - 1.0;\n"
        @"    float r = length(p) - 0.6;\n"
        @"    float w = max(fwidth(r), 0.001);\n"
        @"    float ring = 1.0 - smoothstep(0.08 - w, 0.08 + w, abs(r));\n"
        @"    return half4(half3(mix(float3(0.1, 0.14, 0.22), float3(0.95, 0.75, 0.2), ring)), half(1.0));\n"
        @"}\n"
        // 146: Compute prefix-sum / simdgroup / threadgroup shared memory 2D box filter!
        @"kernel void cs_tg_box_blur(texture2d<float, access::read> src [[texture(0)]],\n"
        @"                           texture2d<float, access::write> dst [[texture(1)]],\n"
        @"                           uint2 gid [[thread_position_in_grid]],\n"
        @"                           uint2 lid [[thread_position_in_threadgroup]]) {\n"
        @"    threadgroup float4 tile[10][10];\n"
        @"    int2 base = int2(gid) - int2(lid) - int2(1, 1);\n"
        @"    for (uint ty = lid.y; ty < 10; ty += 8) {\n"
        @"        for (uint tx = lid.x; tx < 10; tx += 8) {\n"
        @"            int2 sc = clamp(base + int2(tx, ty), int2(0), int2(63));\n"
        @"            tile[ty][tx] = src.read(uint2(sc));\n"
        @"        }\n"
        @"    }\n"
        @"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        @"    if (gid.x >= 64 || gid.y >= 64) return;\n"
        @"    float4 acc = float4(0);\n"
        @"    for (int dy = 0; dy < 3; ++dy)\n"
        @"        for (int dx = 0; dx < 3; ++dx)\n"
        @"            acc += tile[lid.y + dy][lid.x + dx];\n"
        @"    dst.write(acc / 9.0, gid);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[real_diff] wave5 MSL compile failed: %s\n", err.localizedDescription.UTF8String);
        return;
    }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v_quad"];

    // 137. Dual-source blending (Skia / Chromium LCD subpixel text!)
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_dual_source"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSource1Color;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Color;
        pd.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorZero;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.15, 0.25, 0.55, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        if (pso) { [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_137_dual_source_blend", rt, W, H);
    }

    // 138. Programmable blending / Framebuffer fetch ([[color(0)]] fragment input!)
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_fb_fetch"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.65, 0.35, 0.25, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        if (pso) { [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_138_framebuffer_fetch", rt, W, H);
    }

    // 139. Two-sided Stencil-then-Cover (2D concave star polygon fill!)
    {
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:NO];
        dsd.usage = MTLTextureUsageRenderTarget;
        dsd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ds = [dev newTextureWithDescriptor:dsd];

        // 5-pointed star fan from (0,0) -> 5 overlapping triangles (non-zero winding rule!)
        float starPts[5][2];
        for (int i = 0; i < 5; ++i) {
            float a = (float)M_PI * 0.5f + (float)i * (float)(4.0 * M_PI / 5.0);
            starPts[i][0] = cosf(a) * 0.8f;
            starPts[i][1] = sinf(a) * 0.8f;
        }
        float fan[15][2];
        for (int i = 0; i < 5; ++i) {
            fan[i * 3 + 0][0] = 0.0f; fan[i * 3 + 0][1] = 0.0f;
            fan[i * 3 + 1][0] = starPts[i][0]; fan[i * 3 + 1][1] = starPts[i][1];
            fan[i * 3 + 2][0] = starPts[(i + 1) % 5][0]; fan[i * 3 + 2][1] = starPts[(i + 1) % 5][1];
        }
        id<MTLBuffer> vbuf = [dev newBufferWithBytes:fan length:sizeof(fan) options:MTLResourceStorageModeShared];

        MTLRenderPipelineDescriptor *spd = [MTLRenderPipelineDescriptor new];
        spd.vertexFunction = [lib newFunctionWithName:@"v_pos2"];
        spd.fragmentFunction = nil;
        spd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        spd.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        spd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        spd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> stencilPso = [dev newRenderPipelineStateWithDescriptor:spd error:&err];

        MTLRenderPipelineDescriptor *cpd = [MTLRenderPipelineDescriptor new];
        cpd.vertexFunction = vQuad;
        cpd.fragmentFunction = [lib newFunctionWithName:@"f_solid"];
        cpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        cpd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        cpd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> coverPso = [dev newRenderPipelineStateWithDescriptor:cpd error:&err];

        MTLDepthStencilDescriptor *dsWrite = [MTLDepthStencilDescriptor new];
        MTLStencilDescriptor *sf = [MTLStencilDescriptor new];
        sf.stencilCompareFunction = MTLCompareFunctionAlways;
        sf.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        MTLStencilDescriptor *sb = [MTLStencilDescriptor new];
        sb.stencilCompareFunction = MTLCompareFunctionAlways;
        sb.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
        dsWrite.frontFaceStencil = sf;
        dsWrite.backFaceStencil = sb;
        id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:dsWrite];

        MTLDepthStencilDescriptor *dsCover = [MTLDepthStencilDescriptor new];
        MTLStencilDescriptor *sc = [MTLStencilDescriptor new];
        sc.stencilCompareFunction = MTLCompareFunctionNotEqual;
        sc.readMask = 0xFF; sc.writeMask = 0x00;
        dsCover.frontFaceStencil = sc;
        dsCover.backFaceStencil = sc;
        id<MTLDepthStencilState> dssCover = [dev newDepthStencilStateWithDescriptor:dsCover];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.12, 0.18, 1.0);
        rpd.depthAttachment.texture = ds; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = ds; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare; rpd.stencilAttachment.clearStencil = 0;

        float col[4] = {0.95f, 0.72f, 0.18f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:stencilPso];
        [enc setDepthStencilState:dssWrite];
        [enc setVertexBuffer:vbuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:15];
        [enc setRenderPipelineState:coverPso];
        [enc setDepthStencilState:dssCover];
        [enc setStencilReferenceValue:0];
        [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_139_two_sided_stencil_cover", rt, W, H);
    }

    // 140. 2D Texture Array (MTLTextureType2DArray, 4 slices!)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.textureType = MTLTextureType2DArray;
        td.arrayLength = 4;
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:td];
        uint8_t slicePx[16 * 16 * 4];
        for (NSUInteger s = 0; s < 4; ++s) {
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    uint8_t *p = slicePx + (y * 16 + x) * 4;
                    p[0] = (uint8_t)((s == 0 || s == 3) ? (x * 16) : 30);
                    p[1] = (uint8_t)((s == 1 || s == 3) ? (y * 16) : 40);
                    p[2] = (uint8_t)((s == 2) ? ((x + y) * 8) : 200);
                    p[3] = 255;
                }
            [arr replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:s withBytes:slicePx bytesPerRow:64 bytesPerImage:16 * 64];
        }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_tex2d_array"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:arr atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_140_tex2d_array_atlas", rt, W, H);
    }

    // 141. Instanced 2D UI rects with packed vertex formats (Short2Normalized + UChar4Normalized + Half2 + PerInstance + baseInstance!)
    {
        struct V { int16_t x, y; uint8_t r, g, b, a; };
        struct V verts[4] = {
            {-32767, -32767, 240, 60, 40, 255},
            { 32767, -32767, 60, 230, 80, 255},
            {-32767,  32767, 40, 120, 245, 255},
            { 32767,  32767, 245, 220, 50, 255},
        };
        uint16_t idxs[6] = {0, 1, 2, 2, 1, 3};
        struct Inst { uint16_t ox, oy, sx, sy; };
        struct Inst insts[5];
        float offs[5][2] = {{0,0}, {-0.5f, -0.5f}, {0.5f, -0.5f}, {-0.5f, 0.5f}, {0.5f, 0.5f}};
        for (int i = 0; i < 5; ++i) {
            insts[i].ox = f32_to_f16_rd(offs[i][0]);
            insts[i].oy = f32_to_f16_rd(offs[i][1]);
            insts[i].sx = f32_to_f16_rd(0.35f);
            insts[i].sy = f32_to_f16_rd(0.35f);
        }
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idxs length:sizeof(idxs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> instb = [dev newBufferWithBytes:insts length:sizeof(insts) options:MTLResourceStorageModeShared];

        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatShort2Normalized; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 4; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(struct V); vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[2].format = MTLVertexFormatHalf2; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 1;
        vd.attributes[3].format = MTLVertexFormatHalf2; vd.attributes[3].offset = 4; vd.attributes[3].bufferIndex = 1;
        vd.layouts[1].stride = sizeof(struct Inst); vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v_packed_inst"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f_vcol"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.1, 0.14, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexBuffer:instb offset:0 atIndex:1];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0 instanceCount:4 baseVertex:0 baseInstance:1];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_141_packed_instanced_ui", rt, W, H);
    }

    // 142. Constant BlendColor + mid-pass ScissorRects + ColorWriteMask
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_grad"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        pd.colorAttachments[0].writeMask = MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.3, 0.75, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setBlendColorRed:0.8f green:0.4f blue:0.6f alpha:1.0f];
        MTLScissorRect sc1 = {4, 4, 26, 56};
        [enc setScissorRect:sc1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setBlendColorRed:0.25f green:0.9f blue:0.5f alpha:1.0f];
        MTLScissorRect sc2 = {34, 12, 26, 40};
        [enc setScissorRect:sc2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_142_blend_color_scissor_mask", rt, W, H);
    }

    // 143. Compute-to-Graphics SDF UI rounded-rect in single command buffer!
    {
        id<MTLTexture> sdfTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_sdf_ui"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_sample_tex"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> rps = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        [cenc setComputePipelineState:cps];
        [cenc setTexture:sdfTex atIndex:0];
        [cenc dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [cenc endEncoding];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.14, 0.18, 1.0);
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rpd];
        [renc setRenderPipelineState:rps];
        [renc setFragmentTexture:sdfTex atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [renc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_143_compute_to_graphics_sdf", rt, W, H);
    }

    // 144. Integer texture (RGBA8Uint) tile-ID lookup in fragment shader
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Uint width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> uTex = [dev newTextureWithDescriptor:td];
        uint8_t px[8 * 8 * 4];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                uint8_t *p = px + (y * 8 + x) * 4;
                p[0] = (uint8_t)(x * 32 + 15); p[1] = (uint8_t)(y * 32 + 15); p[2] = (uint8_t)(((x ^ y) & 1) ? 220 : 40); p[3] = 255;
            }
        [uTex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_uint_tile_id"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:uTex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_144_uint_texture_read", rt, W, H);
    }

    // 145. Half-float fragment + fwidth() screen-space AA vector stroke!
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_sdf_fwidth_aa"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_145_fwidth_sdf_aa", rt, W, H);
    }

    // 146. Compute threadgroup shared-memory 2D tile blur!
    {
        id<MTLTexture> srcT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, W, H);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs_tg_box_blur"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setTexture:srcT atIndex:0];
        [enc setTexture:rt atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_146_compute_tg_tile_blur", rt, W, H);
    }

    // 147. MTLPixelFormatRG11B10Float HDR 2D render target!
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG11B10Float width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> rt11 = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_grad"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRG11B10Float;
        id<MTLRenderPipelineState> pso11 = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad;
        pd2.fragmentFunction = [lib newFunctionWithName:@"f_sample_tex"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoCopy = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = rt11; rpd1.colorAttachments[0].loadAction = MTLLoadActionClear; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd1];
        [e1 setRenderPipelineState:pso11]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = rt; rpd2.colorAttachments[0].loadAction = MTLLoadActionClear; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpd2];
        [e2 setRenderPipelineState:psoCopy]; [e2 setFragmentTexture:rt11 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_147_rg11b10float_hdr_rt", rt, W, H);
    }

    // 148. Custom CIImageProcessorKernel (Apple CoreImage custom Metal plugin!)
    {
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev options:@{kCIContextWorkingColorSpace: (__bridge id)srgb}];
        id<MTLTexture> srcT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, W, H);
        CIImage *inIm = [CIImage imageWithMTLTexture:srcT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        NSError *perr = nil;
        CIImage *outIm = [VmiaWave5CIProcessor applyWithExtent:CGRectMake(0, 0, W, H) inputs:@[inIm] arguments:@{} error:&perr];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:outIm toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0, 0, W, H) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_148_ci_image_processor_kernel", rt, W, H);
        CGColorSpaceRelease(srgb);
    }

    // 149. Multi-pass LoadActionLoad + Blit copyFromTexture:toTexture: subrect!
    {
        id<MTLTexture> srcT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, W, H);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_solid"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float bg[4] = {0.15f, 0.2f, 0.3f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentBytes:bg length:sizeof(bg) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:srcT sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(12, 12, 0) sourceSize:MTLSizeMake(36, 36, 1)
                  toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(14, 14, 0)];
        [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_149_render_then_blit_subrect", rt, W, H);
    }

    // 150. DrawPrimitives Indirect (GPU-driven 2D draw!)
    {
        MTLDrawPrimitivesIndirectArguments args = { .vertexCount = 6, .instanceCount = 1, .vertexStart = 0, .baseInstance = 0 };
        id<MTLBuffer> indBuf = [dev newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad;
        pd.fragmentFunction = [lib newFunctionWithName:@"f_grad"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:indBuf indirectBufferOffset:0];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_150_indirect_2d_draw", rt, W, H);
    }
}

static void run_2d_app_wave6_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5f: 2D Metal Wave 6 (10 cases: app2d_151..160) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; float4 col; };\n"
        @"vertex VOut v6_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = uvs[vid]; o.col = float4(1); return o;\n"
        @"}\n"
        // 151: MRT with mixed formats (RGBA8Unorm color + R16Uint hit-test ID buffer!)
        @"struct MrtOut { float4 c0 [[color(0)]]; uint id1 [[color(1)]]; };\n"
        @"fragment MrtOut f6_mrt_hittest(VOut in [[stage_in]]) {\n"
        @"    MrtOut o;\n"
        @"    uint qx = in.uv.x >= 0.5 ? 1u : 0u;\n"
        @"    uint qy = in.uv.y >= 0.5 ? 2u : 0u;\n"
        @"    uint id = 10u + qx + qy;\n"
        @"    o.c0 = float4(in.uv.x, in.uv.y, float(qx + qy) * 0.3, 1.0);\n"
        @"    o.id1 = id;\n"
        @"    return o;\n"
        @"}\n"
        @"fragment float4 f6_vis_mrt(VOut in [[stage_in]], texture2d<float> ctex [[texture(0)]], texture2d<uint> idtex [[texture(1)]]) {\n"
        @"    uint2 p = uint2(clamp(in.uv * 64.0, 0.0, 63.0));\n"
        @"    float4 c = ctex.read(p);\n"
        @"    uint id = idtex.read(p).r;\n"
        @"    return float4(c.r * 0.5 + float(id - 10u) * 0.15, c.g * 0.7, float(id == 13u ? 1.0 : c.b), 1.0);\n"
        @"}\n"
        // 152: discard_fragment() alpha-cutout + depth write
        @"fragment float4 f6_discard_cutout(VOut in [[stage_in]]) {\n"
        @"    float2 d = in.uv * 2.0 - 1.0;\n"
        @"    float r = length(d);\n"
        @"    if (r < 0.35 || r > 0.8) discard_fragment();\n"
        @"    return float4(0.95, 0.35 + in.uv.x * 0.5, 0.15 + in.uv.y * 0.6, 1.0);\n"
        @"}\n"
        // 153: Metal Argument Buffer (bindless 2D textures + sampler!)
        @"struct IconArgs {\n"
        @"    texture2d<float> t0 [[id(0)]];\n"
        @"    texture2d<float> t1 [[id(1)]];\n"
        @"    sampler s0 [[id(2)]];\n"
        @"};\n"
        @"fragment float4 f6_argbuf(VOut in [[stage_in]], constant IconArgs &args [[buffer(0)]]) {\n"
        @"    if (in.uv.x < 0.5) return args.t0.sample(args.s0, float2(in.uv.x * 2.0, in.uv.y));\n"
        @"    return args.t1.sample(args.s0, float2((in.uv.x - 0.5) * 2.0, in.uv.y));\n"
        @"}\n"
        // 154: Function-constant specialized 2D UI uber-shader
        @"constant int kMode [[function_constant(0)]];\n"
        @"constant float kGain [[function_constant(1)]];\n"
        @"fragment float4 f6_fc_uber(VOut in [[stage_in]]) {\n"
        @"    float3 base = float3(in.uv.x, in.uv.y, 1.0 - in.uv.x);\n"
        @"    if (kMode == 1) return float4(clamp(base * kGain, 0.0, 1.0), 1.0);\n"
        @"    if (kMode == 2) return float4(clamp((1.0 - base) * kGain, 0.0, 1.0), 1.0);\n"
        @"    return float4(base, 1.0);\n"
        @"}\n"
        // 155: Sampler wrap modes (Repeat / MirrorRepeat / ClampToBorder OpaqueWhite)
        @"fragment float4 f6_sampler_wrap(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]],\n"
        @"                                sampler sRep [[sampler(0)]], sampler sMir [[sampler(1)]], sampler sBdr [[sampler(2)]]) {\n"
        @"    float2 uv = in.uv * 2.5 - 0.25;\n"
        @"    if (in.uv.x < 0.333) return tex.sample(sRep, uv);\n"
        @"    if (in.uv.x < 0.666) return tex.sample(sMir, uv);\n"
        @"    return tex.sample(sBdr, uv);\n"
        @"}\n"
        // 156: Sample linear buffer-backed texture
        @"fragment float4 f6_sample(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    return tex.sample(s, in.uv);\n"
        @"}\n"
        // 157: Sub-viewport color quad
        @"fragment float4 f6_const_col(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) {\n"
        @"    return float4(c.rgb * (0.5 + 0.5 * in.uv.x), 1.0);\n"
        @"}\n"
        // 158: TriangleStrip + 0xFFFF restart + Points ([[point_size]] + [[point_coord]])
        @"struct PtOut { float4 pos [[position]]; float psize [[point_size]]; float4 col; };\n"
        @"vertex VOut v6_strip(const device float2 *pts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = pts[vid] * 0.5 + 0.5; o.col = float4(0.25, 0.7, 0.95, 1.0); return o;\n"
        @"}\n"
        @"fragment float4 f6_vcol(VOut in [[stage_in]]) { return in.col; }\n"
        @"vertex PtOut v6_points(const device float2 *pts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
        @"    PtOut o; o.pos = float4(pts[vid], 0, 1); o.psize = 12.0; o.col = float4(0.95, 0.4, 0.15, 1.0); return o;\n"
        @"}\n"
        @"fragment float4 f6_point_dab(PtOut in [[stage_in]], float2 pc [[point_coord]]) {\n"
        @"    float d = length(pc - 0.5) * 2.0;\n"
        @"    if (d > 1.0) discard_fragment();\n"
        @"    return float4(in.col.rgb * (1.0 - d * 0.5), 1.0);\n"
        @"}\n"
        // 159: Non-uniform dispatchThreads (53x47 image with 8x8 threadgroup!)
        @"kernel void cs6_non_uniform(texture2d<float, access::write> out [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
        @"    out.write(float4(float(gid.x) / 52.0, float(gid.y) / 46.0, 0.75, 1.0), gid);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "[real_diff] wave6 MSL compile failed: %s\n", err.localizedDescription.UTF8String);
        return;
    }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v6_quad"];

    // 151. MRT mixed formats (RGBA8Unorm + R16Uint hit-test ID buffer!)
    {
        id<MTLTexture> c0 = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        MTLTextureDescriptor *idTd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Uint width:W height:H mipmapped:NO];
        idTd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        idTd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> id1 = [dev newTextureWithDescriptor:idTd];

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = vQuad; pd1.fragmentFunction = [lib newFunctionWithName:@"f6_mrt_hittest"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.colorAttachments[1].pixelFormat = MTLPixelFormatR16Uint;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f6_vis_mrt"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = c0; rpd1.colorAttachments[0].loadAction = MTLLoadActionClear; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd1.colorAttachments[1].texture = id1; rpd1.colorAttachments[1].loadAction = MTLLoadActionClear; rpd1.colorAttachments[1].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd1];
        if (pso1) { [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6]; }
        [e1 endEncoding];

        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = rt; rpd2.colorAttachments[0].loadAction = MTLLoadActionClear; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpd2];
        if (pso2) {
            [e2 setRenderPipelineState:pso2];
            [e2 setFragmentTexture:c0 atIndex:0];
            [e2 setFragmentTexture:id1 atIndex:1];
            [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_151_mrt_mixed_rgba8_r16uint", rt, W, H);
    }

    // 152. discard_fragment() alpha-cutout ring
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f6_discard_cutout"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.14, 0.24, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_152_discard_alpha_cutout", rt, W, H);
    }

    // 153. Metal Argument Buffer (MTLArgumentEncoder bindless 2D textures + sampler!)
    {
        id<MTLFunction> fArg = [lib newFunctionWithName:@"f6_argbuf"];
        id<MTLArgumentEncoder> argEnc = [fArg newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLTexture> t0 = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        id<MTLTexture> t1 = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        fill_test_pattern(t0, 16, 16);
        uint8_t px1[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint8_t *p = px1 + (y * 16 + x) * 4;
                p[0] = (uint8_t)(255 - x * 16); p[1] = (uint8_t)(y * 16); p[2] = 220; p[3] = 255;
            }
        [t1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px1 bytesPerRow:64];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = MTLSamplerMinMagFilterLinear; sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> smp = [dev newSamplerStateWithDescriptor:sd];
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTexture:t0 atIndex:0];
        [argEnc setTexture:t1 atIndex:1];
        [argEnc setSamplerState:smp atIndex:2];

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = fArg;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc useResource:t0 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [enc useResource:t1 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [enc setFragmentBuffer:argBuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_153_argbuf_bindless_2d", rt, W, H);
    }

    // 154. Runtime MTLFunctionConstantValues specialization (2 modes side-by-side!)
    {
        MTLFunctionConstantValues *fc1 = [MTLFunctionConstantValues new];
        int m1 = 1; float g1 = 1.25f;
        [fc1 setConstantValue:&m1 type:MTLDataTypeInt atIndex:0];
        [fc1 setConstantValue:&g1 type:MTLDataTypeFloat atIndex:1];
        MTLFunctionConstantValues *fc2 = [MTLFunctionConstantValues new];
        int m2 = 2; float g2 = 0.85f;
        [fc2 setConstantValue:&m2 type:MTLDataTypeInt atIndex:0];
        [fc2 setConstantValue:&g2 type:MTLDataTypeFloat atIndex:1];
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = vQuad; pd1.fragmentFunction = [lib newFunctionWithName:@"f6_fc_uber" constantValues:fc1 error:&err];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f6_fc_uber" constantValues:fc2 error:&err];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        MTLScissorRect scL = {0, 0, 32, 64}, scR = {32, 0, 32, 64};
        [enc setScissorRect:scL]; [enc setRenderPipelineState:pso1]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setScissorRect:scR]; [enc setRenderPipelineState:pso2]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_154_func_const_2d_uber", rt, W, H);
    }

    // 155. Sampler Repeat / MirrorRepeat / ClampToBorderColor (OpaqueWhite)
    {
        id<MTLTexture> pat = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        fill_test_pattern(pat, 16, 16);
        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.minFilter = MTLSamplerMinMagFilterLinear; sd0.magFilter = MTLSamplerMinMagFilterLinear;
        sd0.sAddressMode = MTLSamplerAddressModeRepeat; sd0.tAddressMode = MTLSamplerAddressModeRepeat;
        MTLSamplerDescriptor *sd1 = [sd0 copy];
        sd1.sAddressMode = MTLSamplerAddressModeMirrorRepeat; sd1.tAddressMode = MTLSamplerAddressModeMirrorRepeat;
        MTLSamplerDescriptor *sd2 = [sd0 copy];
        sd2.sAddressMode = MTLSamplerAddressModeClampToBorderColor; sd2.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd2.borderColor = MTLSamplerBorderColorOpaqueWhite;
        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0];
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd2];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f6_sampler_wrap"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:pat atIndex:0];
        [enc setFragmentSamplerState:s0 atIndex:0];
        [enc setFragmentSamplerState:s1 atIndex:1];
        [enc setFragmentSamplerState:s2 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_155_sampler_wrap_mirror_border", rt, W, H);
    }

    // 156. Linear MTLBuffer-backed MTLTexture (zero-copy CPU->GPU 2D bitmap streaming!)
    {
        NSUInteger align = [dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm];
        if (align < 64) align = 64;
        NSUInteger bpr = ((W * 4 + align - 1) / align) * align;
        id<MTLBuffer> linBuf = [dev newBufferWithLength:bpr * H options:MTLResourceStorageModeShared];
        uint8_t *bp = (uint8_t *)linBuf.contents;
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                uint8_t *p = bp + y * bpr + x * 4;
                p[0] = (uint8_t)(x * 4); p[1] = (uint8_t)(255 - y * 4); p[2] = (uint8_t)((x ^ y) * 4); p[3] = 255;
            }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> linTex = [linBuf newTextureWithDescriptor:td offset:0 bytesPerRow:bpr];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f6_sample"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        if (linTex) [enc setFragmentTexture:linTex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_156_buffer_backed_linear_tex", rt, W, H);
    }

    // 157. Sub-viewport split-pane (non-zero originX/originY!)
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f6_const_col"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0);
        float c1[4] = {0.95f, 0.3f, 0.2f, 1.0f};
        float c2[4] = {0.2f, 0.85f, 0.45f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        MTLViewport vp1 = {4, 6, 26, 24, 0, 1};
        [enc setViewport:vp1]; [enc setFragmentBytes:c1 length:sizeof(c1) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        MTLViewport vp2 = {34, 34, 24, 26, 0, 1};
        [enc setViewport:vp2]; [enc setFragmentBytes:c2 length:sizeof(c2) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_157_sub_viewport_split", rt, W, H);
    }

    // 158. TriangleStrip + 0xFFFF primitive restart + Point dabs ([[point_size]] + [[point_coord]])
    {
        float stripPts[8][2] = {
            {-0.8f, 0.2f}, {-0.8f, 0.7f}, {-0.2f, 0.2f}, {-0.2f, 0.7f},
            { 0.2f,-0.7f}, { 0.2f,-0.2f}, { 0.8f,-0.7f}, { 0.8f,-0.2f},
        };
        uint16_t stripIdx[9] = {0, 1, 2, 3, 0xFFFF, 4, 5, 6, 7};
        float ptPos[3][2] = {{-0.5f, -0.5f}, {0.0f, 0.0f}, {0.5f, 0.5f}};
        id<MTLBuffer> sb = [dev newBufferWithBytes:stripPts length:sizeof(stripPts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:stripIdx length:sizeof(stripIdx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> pb = [dev newBufferWithBytes:ptPos length:sizeof(ptPos) options:MTLResourceStorageModeShared];

        MTLRenderPipelineDescriptor *pdS = [MTLRenderPipelineDescriptor new];
        pdS.vertexFunction = [lib newFunctionWithName:@"v6_strip"]; pdS.fragmentFunction = [lib newFunctionWithName:@"f6_vcol"];
        pdS.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoS = [dev newRenderPipelineStateWithDescriptor:pdS error:&err];

        MTLRenderPipelineDescriptor *pdP = [MTLRenderPipelineDescriptor new];
        pdP.vertexFunction = [lib newFunctionWithName:@"v6_points"]; pdP.fragmentFunction = [lib newFunctionWithName:@"f6_point_dab"];
        pdP.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoP = [dev newRenderPipelineStateWithDescriptor:pdP error:&err];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.12, 0.16, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoS]; [enc setVertexBuffer:sb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc setRenderPipelineState:psoP]; [enc setVertexBuffer:pb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_158_strip_restart_point_dabs", rt, W, H);
    }

    // 159. Non-uniform dispatchThreads (53x47 with 8x8 threadgroup -> no out-of-bounds write!)
    {
        id<MTLTexture> nuTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        uint8_t zero[64 * 64 * 4] = {0};
        [nuTex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:zero bytesPerRow:W * 4];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"cs6_non_uniform"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:cps];
        [enc setTexture:nuTex atIndex:0];
        [enc dispatchThreads:MTLSizeMake(53, 47, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_159_non_uniform_dispatch_threads", nuTex, W, H);
    }

    // 160. BlendOperations: Min (Darken), Max (Lighten), ReverseSubtract!
    {
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.45, 0.55, 0.65, 1.0);
        MTLBlendOperation ops[3] = {MTLBlendOperationMin, MTLBlendOperationMax, MTLBlendOperationReverseSubtract};
        id<MTLRenderPipelineState> psos[3];
        for (int i = 0; i < 3; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f6_const_col"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = ops[i];
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        }
        float col[4] = {0.8f, 0.35f, 0.9f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setFragmentBytes:col length:sizeof(col) atIndex:0];
        for (int i = 0; i < 3; ++i) {
            MTLScissorRect sc = {(NSUInteger)(i * 21), 0, 21, 64};
            [enc setScissorRect:sc];
            [enc setRenderPipelineState:psos[i]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_160_blend_ops_min_max_revsub", rt, W, H);
    }
}

static void run_2d_app_wave7_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5g: 2D Metal Wave 7 (12 cases: app2d_161..172) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; float4 col; };\n"
        @"vertex VOut v7_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = uvs[vid]; o.col = float4(1); return o;\n"
        @"}\n"
        // 161: Argument Buffer with inline constant + sub-offset buffer + texture + non-zero argBuf offset
        @"struct MixedArgs {\n"
        @"    texture2d<float> tex [[id(0)]];\n"
        @"    device const float4 *pal [[id(1)]];\n"
        @"    float4 tint [[id(2)]];\n"
        @"};\n"
        @"fragment float4 f7_argbuf_mixed(VOut in [[stage_in]], constant MixedArgs &args [[buffer(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    float4 c = args.tex.sample(s, in.uv);\n"
        @"    uint idx = (in.uv.x > 0.5) ? 1u : 0u;\n"
        @"    return float4(clamp(c.rgb * args.tint.rgb + args.pal[idx].rgb * 0.35, 0.0, 1.0), 1.0);\n"
        @"}\n"
        // 162: Packed 2D UI vertex formats (Short2Norm pos + UChar4Norm col + Half2 uv)
        @"struct V7In {\n"
        @"    float2 pos [[attribute(0)]];\n"
        @"    float4 col [[attribute(1)]];\n"
        @"    half2 uv   [[attribute(2)]];\n"
        @"};\n"
        @"vertex VOut v7_packed(V7In in [[stage_in]]) {\n"
        @"    VOut o; o.pos = float4(in.pos, 0, 1); o.uv = float2(in.uv); o.col = in.col; return o;\n"
        @"}\n"
        @"fragment float4 f7_vcol_uv(VOut in [[stage_in]]) {\n"
        @"    return float4(in.col.rgb * (0.4 + 0.6 * in.uv.x), 1.0);\n"
        @"}\n"
        // 163: texture2d.gather + sample with int2 offset + get_width/get_height
        @"fragment float4 f7_gather_off(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    float w = float(tex.get_width()), h = float(tex.get_height());\n"
        @"    if (in.uv.x < 0.5) {\n"
        @"        float4 g = tex.gather(s, float2(in.uv.x * 2.0, in.uv.y), int2(0, 0), component::x);\n"
        @"        return float4(g.x, g.y, g.z, 1.0);\n"
        @"    }\n"
        @"    float4 off = tex.sample(s, float2((in.uv.x - 0.5) * 2.0, in.uv.y), int2(2, -1));\n"
        @"    return float4(off.rg, clamp(w / (w + h), 0.0, 1.0), 1.0);\n"
        @"}\n"
        // 164: Unnormalized coordinates sampler (pixel-space sampling)
        @"fragment float4 f7_unnorm(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]],\n"
        @"                          sampler sNear [[sampler(0)]], sampler sLin [[sampler(1)]]) {\n"
        @"    float2 px = in.uv * float2(16.0, 16.0);\n"
        @"    if (in.uv.x < 0.5) return tex.sample(sNear, float2(px.x * 2.0, px.y));\n"
        @"    return tex.sample(sLin, float2((px.x - 8.0) * 2.0, px.y));\n"
        @"}\n"
        // 165: 1D LUT + 3D Color LUT
        @"fragment float4 f7_lut1d_3d(VOut in [[stage_in]], texture1d<float> lut1 [[texture(0)]], texture3d<float> lut3 [[texture(1)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    if (in.uv.y < 0.5) return lut1.sample(s, in.uv.x);\n"
        @"    float3 uvw = float3(in.uv.x, (in.uv.y - 0.5) * 2.0, 0.5 * (in.uv.x + in.uv.y));\n"
        @"    return lut3.sample(s, uvw);\n"
        @"}\n"
        // 166: Custom MSAA resolve using texture2d_ms<float>
        @"fragment float4 f7_msaa_src(VOut in [[stage_in]]) {\n"
        @"    float2 d = in.uv * 2.0 - 1.0;\n"
        @"    float ang = atan2(d.y, d.x);\n"
        @"    float r = length(d);\n"
        @"    if (r > 0.72 + 0.12 * sin(ang * 5.0)) discard_fragment();\n"
        @"    return float4(0.9, 0.4 + 0.4 * in.uv.x, 0.2 + 0.6 * in.uv.y, 1.0);\n"
        @"}\n"
        @"fragment float4 f7_msaa_resolve(VOut in [[stage_in]], texture2d_ms<float> ms [[texture(0)]]) {\n"
        @"    uint2 p = uint2(clamp(in.uv * 64.0, 0.0, 63.0));\n"
        @"    uint n = ms.get_num_samples();\n"
        @"    float4 sum = float4(0.0);\n"
        @"    for (uint i = 0; i < n; ++i) sum += ms.read(p, i);\n"
        @"    return float4((sum / float(max(n, 1u))).rgb, 1.0);\n"
        @"}\n"
        // 168: sRGB blend pass
        @"fragment float4 f7_srgb_left(VOut in [[stage_in]]) {\n"
        @"    return (in.uv.x < 0.65) ? float4(in.uv.x, 0.25, in.uv.y, 1.0) : float4(0.08, 0.12, 0.18, 1.0);\n"
        @"}\n"
        @"fragment float4 f7_srgb_over(VOut in [[stage_in]]) {\n"
        @"    float2 d = in.uv - float2(0.55, 0.5);\n"
        @"    if (length(d) > 0.35) discard_fragment();\n"
        @"    return float4(0.95, 0.75, 0.15, 0.55);\n"
        @"}\n"
        // 169: Line & LineStrip 2D vector
        @"vertex VOut v7_line(const device float2 *pts [[buffer(0)]], constant float4 &col [[buffer(1)]], uint vid [[vertex_id]]) {\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = float2(0); o.col = col; return o;\n"
        @"}\n"
        @"fragment float4 f7_flat_col(VOut in [[stage_in]]) { return in.col; }\n"
        // 170: half4 arithmetic + pack/unpack unorm4x8 & snorm2x16
        @"fragment float4 f7_pack_half(VOut in [[stage_in]]) {\n"
        @"    half4 h = half4(half(in.uv.x), half(in.uv.y), half(1.0 - in.uv.x), half(1.0));\n"
        @"    uint p8 = pack_float_to_unorm4x8(float4(h));\n"
        @"    float4 u8 = unpack_unorm4x8_to_float(p8);\n"
        @"    uint p16 = pack_float_to_snorm2x16(float2(in.uv.x * 2.0 - 1.0, in.uv.y * 2.0 - 1.0));\n"
        @"    float2 u16 = unpack_snorm2x16_to_float(p16) * 0.5 + 0.5;\n"
        @"    if (in.uv.x < 0.5) return float4(u8.rgb, 1.0);\n"
        @"    return float4(u16.x, u16.y, u8.b, 1.0);\n"
        @"}\n"
        // 171: Compute atomic tile binning
        @"kernel void k7_atomic_bin(device atomic_uint *tiles [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
        @"    if (gid >= 64u) return;\n"
        @"    uint tx = (gid * 3u + 1u) & 7u;\n"
        @"    uint ty = (gid * 5u + 2u) & 7u;\n"
        @"    atomic_fetch_add_explicit(&tiles[ty * 8u + tx], 1u, memory_order_relaxed);\n"
        @"    atomic_fetch_add_explicit(&tiles[((ty + 1u) & 7u) * 8u + tx], 2u, memory_order_relaxed);\n"
        @"}\n"
        @"fragment float4 f7_vis_tiles(VOut in [[stage_in]], device const uint *tiles [[buffer(0)]]) {\n"
        @"    uint tx = min(uint(in.uv.x * 8.0), 7u);\n"
        @"    uint ty = min(uint(in.uv.y * 8.0), 7u);\n"
        @"    float v = clamp(float(tiles[ty * 8u + tx]) / 6.0, 0.0, 1.0);\n"
        @"    return float4(v, 1.0 - v * 0.6, 0.25 + 0.5 * v, 1.0);\n"
        @"}\n"
        // 172: [[flat]] and [[center_no_perspective]] interpolation
        @"struct InterpOut {\n"
        @"    float4 pos [[position]];\n"
        @"    float2 uv_persp;\n"
        @"    float2 uv_nopersp [[center_no_perspective]];\n"
        @"    uint tag [[flat]];\n"
        @"};\n"
        @"vertex InterpOut v7_interp(uint vid [[vertex_id]]) {\n"
        @"    // Trapezoid with varying w to distinguish perspective vs noperspective\n"
        @"    const float4 pts[6] = {\n"
        @"        {-0.9, -0.9, 0.0, 1.0}, {0.9, -0.9, 0.0, 1.0}, {-0.9, 0.9, 0.0, 2.5},\n"
        @"        {-0.9,  0.9, 0.0, 2.5}, {0.9, -0.9, 0.0, 1.0}, { 0.9, 0.9, 0.0, 2.5}\n"
        @"    };\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    const uint tags[6] = {1u, 2u, 3u, 4u, 5u, 6u};\n"
        @"    InterpOut o; o.pos = pts[vid]; o.uv_persp = uvs[vid]; o.uv_nopersp = uvs[vid]; o.tag = tags[vid]; return o;\n"
        @"}\n"
        @"fragment float4 f7_interp(InterpOut in [[stage_in]]) {\n"
        @"    float t = float(in.tag) / 6.0;\n"
        @"    if (in.uv_nopersp.x < 0.5) return float4(in.uv_persp.x, in.uv_persp.y, t, 1.0);\n"
        @"    return float4(in.uv_nopersp.x, in.uv_nopersp.y, t, 1.0);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) { fprintf(stderr, "[real_diff] 2d7 compile failed: %s\n", err.localizedDescription.UTF8String); return; }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v7_quad"];

    // 161. Argument Buffer with inline constant + sub-offset buffer + texture + non-zero argBuf offset
    {
        id<MTLFunction> fArg = [lib newFunctionWithName:@"f7_argbuf_mixed"];
        id<MTLArgumentEncoder> argEnc = [fArg newArgumentEncoderWithBufferIndex:0];
        NSUInteger stride = MAX(argEnc.encodedLength, (NSUInteger)64);
        stride = (stride + 63) & ~(NSUInteger)63;
        id<MTLBuffer> argBuf = [dev newBufferWithLength:stride * 2 options:MTLResourceStorageModeShared];
        id<MTLTexture> tex = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        fill_test_pattern(tex, 16, 16);
        float palData[16] = {0}; // 64 bytes -> put palette at offset 32 (8 floats in)
        palData[8] = 0.9f; palData[9] = 0.2f; palData[10] = 0.1f; palData[11] = 1.0f;
        palData[12] = 0.1f; palData[13] = 0.85f; palData[14] = 0.95f; palData[15] = 1.0f;
        id<MTLBuffer> palBuf = [dev newBufferWithBytes:palData length:sizeof(palData) options:MTLResourceStorageModeShared];
        [argEnc setArgumentBuffer:argBuf offset:stride];
        [argEnc setTexture:tex atIndex:0];
        [argEnc setBuffer:palBuf offset:32 atIndex:1];
        float *tint = (float *)[argEnc constantDataAtIndex:2];
        if (tint) { tint[0] = 0.85f; tint[1] = 0.7f; tint[2] = 0.95f; tint[3] = 1.0f; }

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = fArg;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc useResource:tex usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [enc useResource:palBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [enc setFragmentBuffer:argBuf offset:stride atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_161_argbuf_const_and_offset", rt, W, H);
    }

    // 162. Packed 2D UI vertex formats (Short2Norm + UChar4Norm + Half2) + setVertexBufferOffset:
    {
        typedef struct { int16_t x, y; uint8_t r, g, b, a; uint16_t u, v; } PackedV; // 12 bytes
        // Two quads back-to-back; draw the second quad via setVertexBufferOffset:
        const uint16_t H0 = 0x0000, H1 = 0x3C00; // float16 0.0 and 1.0
        PackedV verts[12];
        memset(verts, 0, sizeof(verts));
        int16_t p2[6][2] = {{-26000, -26000}, {26000, -26000}, {-26000, 26000}, {-26000, 26000}, {26000, -26000}, {26000, 26000}};
        uint8_t c2[6][4] = {{255,40,40,255},{40,255,80,255},{60,100,255,255},{60,100,255,255},{40,255,80,255},{255,220,40,255}};
        uint16_t u2[6][2] = {{H0,H1},{H1,H1},{H0,H0},{H0,H0},{H1,H1},{H1,H0}};
        for (int i = 0; i < 6; ++i) {
            verts[6 + i] = (PackedV){p2[i][0], p2[i][1], c2[i][0], c2[i][1], c2[i][2], c2[i][3], u2[i][0], u2[i][1]};
        }
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatShort2Normalized; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized; vd.attributes[1].offset = 4; vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatHalf2;            vd.attributes[2].offset = 8; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = sizeof(PackedV);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v7_packed"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f7_vcol_uv"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexBufferOffset:6 * sizeof(PackedV) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_162_vertex_formats_packed", rt, W, H);
    }

    // 163. texture2d.gather + sample with int2 offset + get_width/get_height
    {
        id<MTLTexture> tex = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        fill_test_pattern(tex, 16, 16);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f7_gather_off"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_163_tex_gather_and_offset", rt, W, H);
    }

    // 164. Unnormalized coordinates sampler (pixel-space sampling)
    {
        id<MTLTexture> tex = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        fill_test_pattern(tex, 16, 16);
        MTLSamplerDescriptor *sdN = [MTLSamplerDescriptor new];
        sdN.normalizedCoordinates = NO; sdN.minFilter = MTLSamplerMinMagFilterNearest; sdN.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *sdL = [MTLSamplerDescriptor new];
        sdL.normalizedCoordinates = NO; sdL.minFilter = MTLSamplerMinMagFilterLinear; sdL.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> sN = [dev newSamplerStateWithDescriptor:sdN];
        id<MTLSamplerState> sL = [dev newSamplerStateWithDescriptor:sdL];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f7_unnorm"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:sN atIndex:0];
        [enc setFragmentSamplerState:sL atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_164_unnorm_sampler_2d", rt, W, H);
    }

    // 165. 1D gradient LUT + 3D 8x8x8 Color LUT
    {
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor new];
        td1.textureType = MTLTextureType1D; td1.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td1.width = 16; td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut1 = [dev newTextureWithDescriptor:td1];
        uint8_t p1[16 * 4];
        for (int i = 0; i < 16; ++i) { p1[i*4+0] = (uint8_t)(i*17); p1[i*4+1] = (uint8_t)(255 - i*15); p1[i*4+2] = (uint8_t)((i*37)&255); p1[i*4+3] = 255; }
        [lut1 replaceRegion:MTLRegionMake1D(0, 16) mipmapLevel:0 withBytes:p1 bytesPerRow:0];

        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D; td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 8; td3.height = 8; td3.depth = 8; td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut3 = [dev newTextureWithDescriptor:td3];
        uint8_t p3[8 * 8 * 8 * 4];
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int idx = ((z * 8 + y) * 8 + x) * 4;
                    p3[idx+0] = (uint8_t)(x * 36); p3[idx+1] = (uint8_t)(y * 36); p3[idx+2] = (uint8_t)(z * 36); p3[idx+3] = 255;
                }
        [lut3 replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0 withBytes:p3 bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f7_lut1d_3d"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:lut1 atIndex:0];
        [enc setFragmentTexture:lut3 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_165_tex1d_and_tex3d_lut", rt, W, H);
    }

    // 166. Custom MSAA resolve using texture2d_ms<float>
    {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample; msd.sampleCount = 4;
        msd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        msd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:msd];

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = vQuad; pd1.fragmentFunction = [lib newFunctionWithName:@"f7_msaa_src"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f7_msaa_resolve"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = msTex; rpd1.colorAttachments[0].loadAction = MTLLoadActionClear; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd1.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.15, 0.25, 1.0);
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd1];
        [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = rt; rpd2.colorAttachments[0].loadAction = MTLLoadActionClear; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpd2];
        [e2 setRenderPipelineState:pso2]; [e2 setFragmentTexture:msTex atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_166_msaa_custom_resolve_tex2dms", rt, W, H);
    }

    // 167. Blit fillBuffer + sub-buffer copy + padded copyFromBuffer:toTexture:
    {
        const NSUInteger stride = 320; // > 64*4=256 (padded row stride!)
        id<MTLBuffer> bA = [dev newBufferWithLength:stride * H + 256 options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:stride * H + 256 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl fillBuffer:bA range:NSMakeRange(0, bA.length) value:0x30];
        [bl fillBuffer:bA range:NSMakeRange(64, stride * 32) value:0xB8];
        [bl copyFromBuffer:bA sourceOffset:64 toBuffer:bB destinationOffset:128 size:stride * H];
        [bl copyFromBuffer:bB sourceOffset:128 sourceBytesPerRow:stride sourceBytesPerImage:stride * H
                sourceSize:MTLSizeMake(W, H, 1) toTexture:rt destinationSlice:0 destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
        [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_167_blit_fill_and_subbuf_copy", rt, W, H);
    }

    // 168. BGRA8Unorm_sRGB render target + MTLLoadActionLoad second pass alpha blend
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:W height:H mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> srgbRT = [dev newTextureWithDescriptor:sd];

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = vQuad; pd1.fragmentFunction = [lib newFunctionWithName:@"f7_srgb_left"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f7_srgb_over"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        pd2.colorAttachments[0].blendingEnabled = YES;
        pd2.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd2.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        pd2.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd2.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = srgbRT; rpd1.colorAttachments[0].loadAction = MTLLoadActionClear; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd1];
        [e1 setRenderPipelineState:pso1]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = srgbRT; rpd2.colorAttachments[0].loadAction = MTLLoadActionLoad; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpd2];
        [e2 setRenderPipelineState:pso2]; [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];

        uint8_t bgra[64 * 64 * 4], rgba[64 * 64 * 4];
        [srgbRT getBytes:bgra bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        for (NSUInteger i = 0; i < W * H; ++i) {
            rgba[i*4+0] = bgra[i*4+2]; rgba[i*4+1] = bgra[i*4+1]; rgba[i*4+2] = bgra[i*4+0]; rgba[i*4+3] = bgra[i*4+3];
        }
        write_raw(out_dir, "app2d_168_load_action_load_bgra_srgb", rgba, W * H * 4, "u8x4");
    }

    // 169. MTLPrimitiveTypeLine + MTLPrimitiveTypeLineStrip
    {
        float lines[8] = {-0.8f, -0.7f, 0.8f, -0.7f, -0.8f, 0.7f, 0.8f, 0.7f};
        float strip[10] = {-0.7f, -0.3f, -0.2f, 0.4f, 0.2f, -0.2f, 0.7f, 0.5f, 0.7f, -0.5f};
        float c1[4] = {0.2f, 0.9f, 0.5f, 1.0f}, c2[4] = {1.0f, 0.4f, 0.2f, 1.0f};
        id<MTLBuffer> bL = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bS = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v7_line"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f7_flat_col"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:bL offset:0 atIndex:0]; [enc setVertexBytes:c1 length:sizeof(c1) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:4];
        [enc setVertexBuffer:bS offset:0 atIndex:0]; [enc setVertexBytes:c2 length:sizeof(c2) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:5];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_169_line_strip_and_lines", rt, W, H);
    }

    // 170. half4 arithmetic + pack/unpack unorm4x8 & snorm2x16
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f7_pack_half"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_170_pack_unpack_half_math", rt, W, H);
    }

    // 171. Compute atomic tile binning -> fragment heatmap
    {
        id<MTLBuffer> tiles = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(tiles.contents, 0, 64 * sizeof(uint32_t));
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k7_atomic_bin"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f7_vis_tiles"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:tiles offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setFragmentBuffer:tiles offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_171_compute_atomic_tile_binning", rt, W, H);
    }

    // 172. [[flat]] and [[center_no_perspective]] interpolation
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v7_interp"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f7_interp"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_172_flat_and_noperspective_interp", rt, W, H);
    }
}

static void run_2d_app_wave8_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5h: 2D Metal & QuartzCore Wave 8 (10 cases: app2d_173..182) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; float4 col; };\n"
        @"vertex VOut v8_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = uvs[vid]; o.col = float4(1); return o;\n"
        @"}\n"
        // 173: Per-instance vertex stepRate = 2 (divisor = 2!)
        @"struct V8InstIn {\n"
        @"    float2 pos [[attribute(0)]];\n"
        @"    float2 off [[attribute(1)]];\n"
        @"    float4 col [[attribute(2)]];\n"
        @"};\n"
        @"vertex VOut v8_inst_div2(V8InstIn in [[stage_in]]) {\n"
        @"    VOut o; o.pos = float4(in.pos + in.off, 0, 1); o.uv = float2(0); o.col = in.col; return o;\n"
        @"}\n"
        @"fragment float4 f8_col(VOut in [[stage_in]]) { return in.col; }\n"
        // 174: texture2d.sample with explicit bias() and gradient2d()
        @"fragment float4 f8_mip_grad_bias(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
        @"    if (in.uv.x < 0.5) return tex.sample(s, float2(in.uv.x * 2.0, in.uv.y), bias(1.5));\n"
        @"    return tex.sample(s, float2((in.uv.x - 0.5) * 2.0, in.uv.y), gradient2d(float2(0.125, 0.0), float2(0.0, 0.125)));\n"
        @"}\n"
        // 175: R8Unorm glyph mask swizzled to (0,0,0,R) via texture view
        @"fragment float4 f8_swizzle_glyph(VOut in [[stage_in]], texture2d<float> mask [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    float4 m = mask.sample(s, in.uv);\n"
        @"    return float4(m.rgb * 0.5 + float3(0.9, 0.3, 0.15) * m.a, 1.0);\n"
        @"}\n"
        // 176: Compute threadgroup atomic_uint histogram (workgroup-scope atomics!)
        @"kernel void k8_tg_atomic_hist(device const uint *src [[buffer(0)]], device uint *outHist [[buffer(1)]],\n"
        @"                              uint tid [[thread_index_in_threadgroup]]) {\n"
        @"    threadgroup atomic_uint bins[16];\n"
        @"    if (tid < 16u) atomic_store_explicit(&bins[tid], 0u, memory_order_relaxed);\n"
        @"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        @"    uint b = src[tid] & 15u;\n"
        @"    atomic_fetch_add_explicit(&bins[b], 1u, memory_order_relaxed);\n"
        @"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        @"    if (tid < 16u) outHist[tid] = atomic_load_explicit(&bins[tid], memory_order_relaxed);\n"
        @"}\n"
        @"fragment float4 f8_vis_hist16(VOut in [[stage_in]], device const uint *hist [[buffer(0)]]) {\n"
        @"    uint b = min(uint(in.uv.x * 16.0), 15u);\n"
        @"    float h = float(hist[b]) / 12.0;\n"
        @"    float on = ((1.0 - in.uv.y) <= h) ? 1.0 : 0.15;\n"
        @"    return float4(on * (0.2 + 0.8 * float(b) / 15.0), on * 0.75, 0.25 + 0.6 * on, 1.0);\n"
        @"}\n"
        // 177: Compute quad_sum + quad_shuffle_xor + simd_prefix_exclusive_sum (subgroup-width portable: 4 lanes)
        @"kernel void k8_simd_scan(device const float *inVals [[buffer(0)]], device float *outVals [[buffer(1)]],\n"
        @"                         uint tid [[thread_position_in_grid]]) {\n"
        @"    if (tid >= 32u) return;\n"
        @"    float v = inVals[tid];\n"
        @"    float qs = quad_sum(v);\n"
        @"    float qx = quad_shuffle_xor(v, 1u);\n"
        @"    float p = simd_prefix_exclusive_sum(v);\n"
        @"    float s = simd_sum(v);\n"
        @"    // Combine quad ops (4-wide on all GPUs) + normalized 4-lane simd scan\n"
        @"    outVals[tid] = clamp((qs * 0.03 + qx * 0.05) + ((s > 0.0 && tid < 4u) ? (p / s) * 0.4 : 0.0), 0.0, 1.0);\n"
        @"}\n"
        @"fragment float4 f8_vis_scan32(VOut in [[stage_in]], device const float *vals [[buffer(0)]]) {\n"
        @"    uint idx = min(uint(in.uv.x * 32.0), 31u);\n"
        @"    float v = clamp(vals[idx], 0.0, 1.0);\n"
        @"    return float4(v, 1.0 - v, 0.5 * sin(v * 3.14159) + 0.5, 1.0);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) { fprintf(stderr, "[real_diff] 2d8 compile failed: %s\n", err.localizedDescription.UTF8String); return; }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v8_quad"];

    // 173. Per-instance vertex stepRate = 2 (4 instances share 2 colors!)
    {
        float quad[12] = {-0.2f,-0.2f, 0.2f,-0.2f, -0.2f,0.2f, -0.2f,0.2f, 0.2f,-0.2f, 0.2f,0.2f};
        float offs[8]  = {-0.55f,-0.55f, 0.55f,-0.55f, -0.55f,0.55f, 0.55f,0.55f};
        float cols[8]  = {0.95f,0.25f,0.2f,1.0f, 0.2f,0.85f,0.95f,1.0f}; // only 2 colors for 4 instances (stepRate=2)!
        id<MTLBuffer> bQ = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bO = [dev newBufferWithBytes:offs length:sizeof(offs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat2; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.attributes[2].format = MTLVertexFormatFloat4; vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 2;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;   vd.layouts[0].stepRate = 1;
        vd.layouts[1].stride = 8;  vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[1].stepRate = 1;
        vd.layouts[2].stride = 16; vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance; vd.layouts[2].stepRate = 2;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v8_inst_div2"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f8_col"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:bQ offset:0 atIndex:0];
        [enc setVertexBuffer:bO offset:0 atIndex:1];
        [enc setVertexBuffer:bC offset:0 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_173_vertex_inst_steprate2", rt, W, H);
    }

    // 174. texture2d.sample with explicit bias() and gradient2d() across distinct manual mip levels
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:YES];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> mipT = [dev newTextureWithDescriptor:td];
        uint8_t m0[16*16*4], m1[8*8*4], m2[4*4*4], m3[2*2*4], m4[4];
        for (int i = 0; i < 16*16; ++i) { m0[i*4+0]=240; m0[i*4+1]=40;  m0[i*4+2]=40;  m0[i*4+3]=255; }
        for (int i = 0; i < 8*8;   ++i) { m1[i*4+0]=40;  m1[i*4+1]=230; m1[i*4+2]=60;  m1[i*4+3]=255; }
        for (int i = 0; i < 4*4;   ++i) { m2[i*4+0]=50;  m2[i*4+1]=90;  m2[i*4+2]=245; m2[i*4+3]=255; }
        for (int i = 0; i < 2*2;   ++i) { m3[i*4+0]=240; m3[i*4+1]=220; m3[i*4+2]=40;  m3[i*4+3]=255; }
        m4[0]=220; m4[1]=60; m4[2]=220; m4[3]=255;
        [mipT replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:m0 bytesPerRow:16*4];
        [mipT replaceRegion:MTLRegionMake2D(0,0,8,8)   mipmapLevel:1 withBytes:m1 bytesPerRow:8*4];
        [mipT replaceRegion:MTLRegionMake2D(0,0,4,4)   mipmapLevel:2 withBytes:m2 bytesPerRow:4*4];
        [mipT replaceRegion:MTLRegionMake2D(0,0,2,2)   mipmapLevel:3 withBytes:m3 bytesPerRow:2*4];
        [mipT replaceRegion:MTLRegionMake2D(0,0,1,1)   mipmapLevel:4 withBytes:m4 bytesPerRow:4];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f8_mip_grad_bias"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:mipT atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_174_tex_sample_bias_and_grad", rt, W, H);
    }

    // 175. R8Unorm glyph mask swizzled to (0,0,0,R) via texture view
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:32 height:32 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> r8 = [dev newTextureWithDescriptor:td];
        uint8_t glyph[32*32];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                float dx = (x - 15.5f) / 12.0f, dy = (y - 15.5f) / 12.0f;
                float v = fmaxf(0.0f, fminf(1.0f, 1.3f - sqrtf(dx*dx + dy*dy)));
                glyph[y*32 + x] = (uint8_t)(v * 255.0f + 0.5f);
            }
        [r8 replaceRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0 withBytes:glyph bytesPerRow:32];
        MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleRed);
        id<MTLTexture> view = [r8 newTextureViewWithPixelFormat:MTLPixelFormatR8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1) swizzle:sw];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f8_swizzle_glyph"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:view atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_175_r8_glyph_swizzle_view", rt, W, H);
    }

    // 176. Compute threadgroup atomic_uint histogram
    {
        uint32_t src[64];
        for (uint32_t i = 0; i < 64; ++i) src[i] = (i * i + 3u * i) & 15u;
        id<MTLBuffer> bSrc = [dev newBufferWithBytes:src length:sizeof(src) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bHist = [dev newBufferWithLength:16 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k8_tg_atomic_hist"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f8_vis_hist16"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bSrc offset:0 atIndex:0]; [ce setBuffer:bHist offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setFragmentBuffer:bHist offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_176_tg_atomic_histogram", rt, W, H);
    }

    // 177. Compute simd_sum + simd_prefix_exclusive_sum
    {
        float inV[32];
        for (int i = 0; i < 32; ++i) inV[i] = (float)((i % 7) + 1);
        id<MTLBuffer> bIn = [dev newBufferWithBytes:inV length:sizeof(inV) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:sizeof(inV) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k8_simd_scan"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f8_vis_scan32"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bIn offset:0 atIndex:0]; [ce setBuffer:bOut offset:0 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setFragmentBuffer:bOut offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_177_simd_prefix_sum", rt, W, H);
    }

    // 178. Blit copyFromTexture:toBuffer: with padded destinationBytesPerRow + non-zero destinationOffset
    {
        id<MTLTexture> srcT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, W, H);
        const NSUInteger dstStride = 320;
        id<MTLBuffer> rb = [dev newBufferWithLength:dstStride * H + 128 options:MTLResourceStorageModeShared];
        memset(rb.contents, 0, rb.length);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:srcT sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                   toBuffer:rb destinationOffset:64 destinationBytesPerRow:dstStride destinationBytesPerImage:dstStride * H];
        [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t outPx[64 * 64 * 4];
        const uint8_t *base = (const uint8_t *)rb.contents + 64;
        for (NSUInteger y = 0; y < H; ++y) memcpy(outPx + y * W * 4, base + y * dstStride, W * 4);
        write_raw(out_dir, "app2d_178_blit_tex_to_buf_padded", outPx, sizeof(outPx), "u8x4");
    }

    // 179. QuartzCore CALayer 9-slice contentsCenter (macOS UI button scaling!)
    {
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        uint8_t btn[24 * 24 * 4];
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 24; ++x) {
                uint8_t *p = btn + (y * 24 + x) * 4;
                int border = (x < 4 || x >= 20 || y < 4 || y >= 20);
                p[0] = border ? 40 : 210; p[1] = border ? 110 : 230; p[2] = border ? 240 : 250; p[3] = 255;
            }
        CGContextRef cg = CGBitmapContextCreate(btn, 24, 24, 8, 24 * 4, srgb, kCGImageAlphaPremultipliedLast);
        CGImageRef img = CGBitmapContextCreateImage(cg);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.12, 0.14, 0.18, 1.0);
        CALayer *b = [CALayer layer];
        b.frame = CGRectMake(12, 36, 104, 56);
        b.contents = (__bridge id)img;
        b.contentsCenter = CGRectMake(6.0/24.0, 6.0/24.0, 12.0/24.0, 12.0/24.0);
        [root addSublayer:b];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> syncCB = [queue commandBuffer]; [syncCB commit]; [syncCB waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_179_ca_9slice_contents_center", caRT, 128, 128);
        CGImageRelease(img); CGContextRelease(cg); CGColorSpaceRelease(srgb);
    }

    // 180. QuartzCore CAReplicatorLayer (macOS spinner / tiled instances!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.08, 0.1, 0.16, 1.0);
        CAReplicatorLayer *rep = [CAReplicatorLayer layer];
        rep.frame = CGRectMake(0, 0, 128, 128);
        rep.instanceCount = 8;
        rep.instanceTransform = CATransform3DMakeRotation((CGFloat)(M_PI * 2.0 / 8.0), 0, 0, 1);
        rep.instanceAlphaOffset = -0.09f;
        rep.instanceRedOffset = -0.06f;
        rep.instanceBlueOffset = 0.08f;
        CALayer *dot = [CALayer layer];
        dot.frame = CGRectMake(58, 14, 12, 24);
        dot.cornerRadius = 6;
        dot.backgroundColor = CGColorCreateGenericRGB(0.95, 0.75, 0.25, 1.0);
        [rep addSublayer:dot];
        [root addSublayer:rep];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> syncCB = [queue commandBuffer]; [syncCB commit]; [syncCB waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_180_ca_replicator_spinner", caRT, 128, 128);
    }

    // 181. QuartzCore CALayer compositingFilter (CIMultiplyBlendMode) + continuous squircle cornerCurve
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.92, 0.88, 0.78, 1.0);
        CALayer *bg = [CALayer layer];
        bg.frame = CGRectMake(14, 14, 76, 76);
        bg.cornerRadius = 20;
        bg.cornerCurve = kCACornerCurveContinuous;
        bg.backgroundColor = CGColorCreateGenericRGB(0.95, 0.35, 0.25, 1.0);
        [root addSublayer:bg];
        CALayer *ov = [CALayer layer];
        ov.frame = CGRectMake(38, 38, 76, 76);
        ov.cornerRadius = 20;
        ov.cornerCurve = kCACornerCurveContinuous;
        ov.backgroundColor = CGColorCreateGenericRGB(0.25, 0.7, 0.95, 1.0);
        ov.compositingFilter = [CIFilter filterWithName:@"CIMultiplyBlendMode"];
        [root addSublayer:ov];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> syncCB = [queue commandBuffer]; [syncCB commit]; [syncCB waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_181_ca_squircle_compositing_filter", caRT, 128, 128);
    }

    // 182. QuartzCore CALayer backgroundFilters (macOS vibrancy / frosted glass blur!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.15, 0.2, 0.3, 1.0);
        CALayer *stripe1 = [CALayer layer];
        stripe1.frame = CGRectMake(10, 10, 108, 28);
        stripe1.backgroundColor = CGColorCreateGenericRGB(0.95, 0.3, 0.25, 1.0);
        [root addSublayer:stripe1];
        CALayer *stripe2 = [CALayer layer];
        stripe2.frame = CGRectMake(10, 50, 108, 28);
        stripe2.backgroundColor = CGColorCreateGenericRGB(0.2, 0.85, 0.45, 1.0);
        [root addSublayer:stripe2];
        CALayer *stripe3 = [CALayer layer];
        stripe3.frame = CGRectMake(10, 90, 108, 28);
        stripe3.backgroundColor = CGColorCreateGenericRGB(0.25, 0.55, 0.98, 1.0);
        [root addSublayer:stripe3];
        CALayer *glass = [CALayer layer];
        glass.frame = CGRectMake(28, 24, 72, 80);
        glass.cornerRadius = 14;
        glass.masksToBounds = YES;
        glass.backgroundColor = CGColorCreateGenericRGB(1.0, 1.0, 1.0, 0.25);
        CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"];
        [blur setValue:@(6.0) forKey:kCIInputRadiusKey];
        glass.backgroundFilters = @[blur];
        [root addSublayer:glass];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> syncCB = [queue commandBuffer]; [syncCB commit]; [syncCB waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_182_ca_vibrancy_background_blur", caRT, 128, 128);
    }
}

static void run_2d_app_wave9_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5i: 2D Metal & Frameworks Wave 9 (12 cases: app2d_183..194) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; float4 col; };\n"
        @"vertex VOut v9_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = uvs[vid]; o.col = float4(1); return o;\n"
        @"}\n"
        @"fragment float4 f9_solid_grad(VOut in [[stage_in]], constant float4 &tint [[buffer(0)]]) {\n"
        @"    return float4(clamp(tint.rgb * (0.35 + 0.65 * in.uv.x) + float3(0, 0.25 * in.uv.y, 0), 0.0, 1.0), 1.0);\n"
        @"}\n"
        // 183: Sample mip 1 (left) and mip 2 (right)
        @"fragment float4 f9_sample_mips(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::nearest, min_filter::nearest, mip_filter::nearest, address::clamp_to_edge);\n"
        @"    if (in.uv.x < 0.5) return tex.sample(s, float2(in.uv.x * 2.0, in.uv.y), level(1.0));\n"
        @"    return tex.sample(s, float2((in.uv.x - 0.5) * 2.0, in.uv.y), level(2.0));\n"
        @"}\n"
        // 184: Sample 2DArray slice 1 (left) + 2D view of slice 2 (right)
        @"fragment float4 f9_sample_arr_and_view(VOut in [[stage_in]], texture2d_array<float> arr [[texture(0)]], texture2d<float> view2 [[texture(1)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    if (in.uv.x < 0.5) return arr.sample(s, float2(in.uv.x * 2.0, in.uv.y), 1);\n"
        @"    return view2.sample(s, float2((in.uv.x - 0.5) * 2.0, in.uv.y));\n"
        @"}\n"
        // 185: Dynamic threadgroup memory [[threadgroup(0)]]
        @"kernel void k9_dyn_tg(device const float *inB [[buffer(0)]], device float *outB [[buffer(1)]],\n"
        @"                      threadgroup float *smem [[threadgroup(0)]],\n"
        @"                      uint tid [[thread_index_in_threadgroup]]) {\n"
        @"    smem[tid] = inB[tid];\n"
        @"    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
        @"    float rev = smem[31u - tid];\n"
        @"    float nb  = smem[(tid + 1u) & 31u];\n"
        @"    outB[tid] = clamp(0.5 * rev + 0.5 * nb, 0.0, 1.0);\n"
        @"}\n"
        @"fragment float4 f9_vis_f32(VOut in [[stage_in]], device const float *vals [[buffer(0)]]) {\n"
        @"    uint idx = min(uint(in.uv.x * 32.0), 31u);\n"
        @"    float v = vals[idx];\n"
        @"    return float4(v, 1.0 - v * 0.7, 0.2 + 0.8 * in.uv.y * v, 1.0);\n"
        @"}\n"
        // 186: In-place texture2d<float, access::read_write>
        @"kernel void k9_rw_inplace(texture2d<float, access::read_write> tex [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
        @"    if (gid.x >= tex.get_width() || gid.y >= tex.get_height()) return;\n"
        @"    float4 c = tex.read(gid);\n"
        @"    float4 out = float4(1.0 - c.r, c.b, c.g * 0.8 + 0.1, 1.0);\n"
        @"    tex.write(out, gid);\n"
        @"}\n"
        // 187: Argument Buffer with array<texture2d<float>, 3>
        @"struct ArrArgs {\n"
        @"    array<texture2d<float>, 3> texs [[id(0)]];\n"
        @"};\n"
        @"fragment float4 f9_argbuf_arr3(VOut in [[stage_in]], constant ArrArgs &args [[buffer(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    if (in.uv.x < 0.333) return args.texs[0].sample(s, float2(in.uv.x * 3.0, in.uv.y));\n"
        @"    if (in.uv.x < 0.666) return args.texs[1].sample(s, float2((in.uv.x - 0.333) * 3.0, in.uv.y));\n"
        @"    return args.texs[2].sample(s, float2((in.uv.x - 0.666) * 3.0, in.uv.y));\n"
        @"}\n"
        // 188: MTLVertexStepFunctionConstant (stepRate = 0)
        @"struct V9ConstIn {\n"
        @"    float2 pos [[attribute(0)]];\n"
        @"    float4 tint [[attribute(1)]];\n"
        @"};\n"
        @"vertex VOut v9_step_const(V9ConstIn in [[stage_in]]) {\n"
        @"    VOut o; o.pos = float4(in.pos, 0, 1); o.uv = in.pos * 0.5 + 0.5; o.col = in.tint; return o;\n"
        @"}\n"
        @"fragment float4 f9_col_uv(VOut in [[stage_in]]) {\n"
        @"    return float4(in.col.rgb * (0.4 + 0.6 * in.uv.x), 1.0);\n"
        @"}\n"
        // 189: [[front_facing]] + [[position]] (FragCoord) in non-zero viewport
        @"vertex VOut v9_two_tris(uint vid [[vertex_id]]) {\n"
        @"    // Tri 0 (left): CCW; Tri 1 (right): CW\n"
        @"    const float2 pts[6] = {{-0.9,-0.8},{-0.05,-0.8},{-0.45,0.8}, {0.05,-0.8},{0.45,0.8},{0.9,-0.8}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = float2(0); o.col = float4(1); return o;\n"
        @"}\n"
        @"fragment float4 f9_ff_fragcoord(VOut in [[stage_in]], bool ff [[front_facing]]) {\n"
        @"    float2 fc = clamp((in.pos.xy - float2(8.0, 8.0)) / 48.0, 0.0, 1.0);\n"
        @"    return ff ? float4(0.9, fc.x, fc.y, 1.0) : float4(0.15, fc.y, 0.95 - fc.x * 0.5, 1.0);\n"
        @"}\n"
        // 190: RGBA8Uint view over RGBA8Unorm texture
        @"fragment float4 f9_uint_view(VOut in [[stage_in]], texture2d<uint> utex [[texture(0)]]) {\n"
        @"    uint2 p = uint2(clamp(in.uv * 16.0, 0.0, 15.0));\n"
        @"    uint4 u = utex.read(p);\n"
        @"    return float4(float3((u.rgb ^ uint3(0x55u)) & 0xFFu) / 255.0, 1.0);\n"
        @"}\n"
        // 191: R16Unorm + RGBA8Snorm sampling
        @"fragment float4 f9_r16u_rgba8s(VOut in [[stage_in]], texture2d<float> r16 [[texture(0)]], texture2d<float> s8 [[texture(1)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    if (in.uv.x < 0.5) {\n"
        @"        float v = r16.sample(s, float2(in.uv.x * 2.0, in.uv.y)).r;\n"
        @"        return float4(v, v * 0.6, 1.0 - v, 1.0);\n"
        @"    }\n"
        @"    float4 sn = s8.sample(s, float2((in.uv.x - 0.5) * 2.0, in.uv.y));\n"
        @"    return float4(sn.rgb * 0.5 + 0.5, 1.0);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) { fprintf(stderr, "[real_diff] 2d9 compile failed: %s\n", err.localizedDescription.UTF8String); return; }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v9_quad"];

    // 183. Render directly into mip level 1 and mip level 2
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> mipT = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = vQuad; pd1.fragmentFunction = [lib newFunctionWithName:@"f9_solid_grad"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f9_sample_mips"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];
        float t1[4] = {0.95f, 0.25f, 0.2f, 1.0f}, t2[4] = {0.15f, 0.45f, 0.98f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger lv = 1; lv <= 2; ++lv) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = mipT; rpd.colorAttachments[0].level = lv;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpd];
            [e setRenderPipelineState:pso1];
            [e setFragmentBytes:(lv == 1 ? t1 : t2) length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding];
        }
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpd];
        [e setRenderPipelineState:pso2]; [e setFragmentTexture:mipT atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_183_render_to_mip_level", rt, W, H);
    }

    // 184. Render directly into 2DArray slice 1 & slice 2 + 2D texture view of slice 2
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> arrT = [dev newTextureWithDescriptor:td];
        id<MTLTexture> view2 = [arrT newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(2, 1)];
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = vQuad; pd1.fragmentFunction = [lib newFunctionWithName:@"f9_solid_grad"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f9_sample_arr_and_view"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];
        float t1[4] = {0.2f, 0.9f, 0.45f, 1.0f}, t2[4] = {0.95f, 0.7f, 0.15f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (NSUInteger sl = 1; sl <= 2; ++sl) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = arrT; rpd.colorAttachments[0].slice = sl;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpd];
            [e setRenderPipelineState:pso1];
            [e setFragmentBytes:(sl == 1 ? t1 : t2) length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [e endEncoding];
        }
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rpd];
        [e setRenderPipelineState:pso2]; [e setFragmentTexture:arrT atIndex:0]; [e setFragmentTexture:view2 atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_184_render_to_array_slice_and_view", rt, W, H);
    }

    // 185. Compute dynamic threadgroup memory (setThreadgroupMemoryLength:atIndex:)
    {
        float inV[32];
        for (int i = 0; i < 32; ++i) inV[i] = (float)i / 31.0f;
        id<MTLBuffer> bIn = [dev newBufferWithBytes:inV length:sizeof(inV) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bOut = [dev newBufferWithLength:sizeof(inV) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k9_dyn_tg"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f9_vis_f32"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:bIn offset:0 atIndex:0]; [ce setBuffer:bOut offset:0 atIndex:1];
        [ce setThreadgroupMemoryLength:256 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setFragmentBuffer:bOut offset:0 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_185_dynamic_threadgroup_mem", rt, W, H);
    }

    // 186. Compute in-place texture2d<float, access::read_write>
    {
        id<MTLTexture> rwT = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(rwT, W, H);
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k9_rw_inplace"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:rwT atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_186_compute_read_write_inplace", rwT, W, H);
    }

    // 187. Argument Buffer with array<texture2d<float>, 3>
    {
        id<MTLFunction> fArg = [lib newFunctionWithName:@"f9_argbuf_arr3"];
        id<MTLArgumentEncoder> argEnc = [fArg newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLTexture> ts[3];
        uint8_t cols[3][3] = {{230, 60, 50}, {50, 210, 90}, {60, 110, 240}};
        for (int k = 0; k < 3; ++k) {
            ts[k] = make_rgba8_tex(dev, 8, 8, MTLTextureUsageShaderRead);
            uint8_t px[8*8*4];
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    uint8_t *p = px + (y*8+x)*4;
                    p[0] = (uint8_t)((cols[k][0] * (8 + x)) / 15);
                    p[1] = (uint8_t)((cols[k][1] * (8 + y)) / 15);
                    p[2] = cols[k][2]; p[3] = 255;
                }
            [ts[k] replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 withBytes:px bytesPerRow:32];
        }
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setTextures:ts withRange:NSMakeRange(0, 3)];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = fArg;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc useResources:ts count:3 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [enc setFragmentBuffer:argBuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_187_argbuf_tex_array3", rt, W, H);
    }

    // 188. Vertex MTLVertexStepFunctionConstant (stepRate = 0)
    {
        float quad[12] = {-0.8f,-0.8f, 0.8f,-0.8f, -0.8f,0.8f, -0.8f,0.8f, 0.8f,-0.8f, 0.8f,0.8f};
        float tint[4] = {0.25f, 0.85f, 0.95f, 1.0f};
        id<MTLBuffer> bQ = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bT = [dev newBufferWithBytes:tint length:sizeof(tint) options:MTLResourceStorageModeShared];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[0].stride = 8;  vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex; vd.layouts[0].stepRate = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionConstant;  vd.layouts[1].stepRate = 0;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v9_step_const"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f9_col_uv"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:bQ offset:0 atIndex:0];
        [enc setVertexBuffer:bT offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_188_vertex_step_constant", rt, W, H);
    }

    // 189. [[front_facing]] + [[position]] (FragCoord) in non-zero viewport
    {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v9_two_tris"];
        pd.fragmentFunction = [lib newFunctionWithName:@"f9_ff_fragcoord"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setCullMode:MTLCullModeNone];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        MTLViewport vp = {8.0, 8.0, 48.0, 48.0, 0.0, 1.0};
        [enc setViewport:vp];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_189_front_facing_and_fragcoord", rt, W, H);
    }

    // 190. RGBA8Uint texture view over RGBA8Unorm texture
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> baseT = [dev newTextureWithDescriptor:td];
        fill_test_pattern(baseT, 16, 16);
        id<MTLTexture> uView = [baseT newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Uint];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f9_uint_view"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:uView atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_190_tex_view_format_reinterpret", rt, W, H);
    }

    // 191. R16Unorm + RGBA8Snorm upload & sample
    {
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> r16 = [dev newTextureWithDescriptor:td1];
        uint16_t p16[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                p16[y*16+x] = (uint16_t)(((x + y) * 65535) / 30);
        [r16 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p16 bytesPerRow:16*2];

        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Snorm width:16 height:16 mipmapped:NO];
        td2.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> s8 = [dev newTextureWithDescriptor:td2];
        int8_t ps8[16*16*4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int8_t *p = ps8 + (y*16+x)*4;
                p[0] = (int8_t)((x - 8) * 15); p[1] = (int8_t)((y - 8) * 15); p[2] = (int8_t)(((x - y) * 7)); p[3] = 127;
            }
        [s8 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:ps8 bytesPerRow:16*4];

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f9_r16u_rgba8s"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:r16 atIndex:0]; [enc setFragmentTexture:s8 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_191_r16unorm_and_rgba8snorm", rt, W, H);
    }

    // 192. QuartzCore CAGradientLayer (Conic + Radial) masked by CAShapeLayer
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.1, 0.12, 0.18, 1.0);
        CAGradientLayer *conic = [CAGradientLayer layer];
        conic.frame = CGRectMake(8, 8, 112, 112);
        conic.type = kCAGradientLayerConic;
        conic.startPoint = CGPointMake(0.5, 0.5);
        conic.endPoint = CGPointMake(1.0, 0.5);
        conic.colors = @[
            (__bridge id)CGColorCreateGenericRGB(0.95, 0.2, 0.2, 1.0),
            (__bridge id)CGColorCreateGenericRGB(0.2, 0.9, 0.3, 1.0),
            (__bridge id)CGColorCreateGenericRGB(0.2, 0.4, 0.95, 1.0),
            (__bridge id)CGColorCreateGenericRGB(0.95, 0.2, 0.2, 1.0)
        ];
        CAShapeLayer *mask = [CAShapeLayer layer];
        CGMutablePathRef path = CGPathCreateMutable();
        for (int i = 0; i < 10; ++i) {
            double ang = i * M_PI / 5.0 - M_PI / 2.0;
            double r = (i & 1) ? 22.0 : 50.0;
            CGFloat px = (CGFloat)(56.0 + cos(ang) * r), py = (CGFloat)(56.0 + sin(ang) * r);
            if (i == 0) CGPathMoveToPoint(path, NULL, px, py); else CGPathAddLineToPoint(path, NULL, px, py);
        }
        CGPathCloseSubpath(path);
        mask.path = path;
        conic.mask = mask;
        [root addSublayer:conic];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> syncCB = [queue commandBuffer]; [syncCB commit]; [syncCB waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_192_ca_conic_gradient_shape_mask", caRT, 128, 128);
        CGPathRelease(path);
    }

    // 193. CoreImage CIColorCubeWithColorSpace (real 3D LUT!)
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        id<MTLTexture> srcT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, 64, 64);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:srcT options:@{kCIImageColorSpace: (__bridge id)CGColorSpaceCreateWithName(kCGColorSpaceSRGB)}];
        const int N = 8;
        float cube[8 * 8 * 8 * 4];
        for (int b = 0; b < N; ++b)
            for (int g = 0; g < N; ++g)
                for (int r = 0; r < N; ++r) {
                    int idx = ((b * N + g) * N + r) * 4;
                    float fr = (float)r / (N - 1), fg = (float)g / (N - 1), fb = (float)b / (N - 1);
                    cube[idx+0] = fminf(1.0f, fr * 0.8f + fb * 0.3f);
                    cube[idx+1] = fminf(1.0f, fg * 0.9f + fr * 0.15f);
                    cube[idx+2] = fminf(1.0f, (1.0f - fb) * 0.6f + fg * 0.4f);
                    cube[idx+3] = 1.0f;
                }
        CIFilter *f = [CIFilter filterWithName:@"CIColorCubeWithColorSpace"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:@(N) forKey:@"inputCubeDimension"];
        [f setValue:[NSData dataWithBytes:cube length:sizeof(cube)] forKey:@"inputCubeData"];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        [f setValue:(__bridge id)srgb forKey:@"inputColorSpace"];
        CIImage *ciOut = [f.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:ciOut toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_193_ci_color_cube_3d_lut", rt, W, H);
        CGColorSpaceRelease(srgb);
    }

    // 194. CoreImage CIDisplacementDistortion + CICircularScreen
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> srcT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, 64, 64);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:srcT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *scr = [CIFilter filterWithName:@"CICircularScreen"];
        [scr setValue:ciIn forKey:kCIInputImageKey];
        [scr setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [scr setValue:@(6.0) forKey:kCIInputWidthKey];
        [scr setValue:@(0.75) forKey:kCIInputSharpnessKey];
        CIImage *ciOut = [scr.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:ciOut toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_194_ci_circular_screen", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave10_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5j: 2D Pixel Formats Wave 10 (6 cases: app2d_195..200) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; };\n"
        @"vertex VOut v10_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = uvs[vid]; return o;\n"
        @"}\n"
        @"fragment float4 f10_sample2(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]], texture2d<float> t1 [[texture(1)]]) {\n"
        @"    constexpr sampler s(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);\n"
        @"    if (in.uv.x < 0.5) {\n"
        @"        float4 c = t0.sample(s, float2(in.uv.x * 2.0, in.uv.y));\n"
        @"        return float4(c.rgb * c.a + float3(0.1, 0.05, 0.15) * (1.0 - c.a), 1.0);\n"
        @"    }\n"
        @"    float4 c = t1.sample(s, float2((in.uv.x - 0.5) * 2.0, in.uv.y));\n"
        @"    return float4(c.rgb * c.a + float3(0.1, 0.05, 0.15) * (1.0 - c.a), 1.0);\n"
        @"}\n"
        @"fragment float4 f10_sample1(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);\n"
        @"    float4 c = t0.sample(s, in.uv);\n"
        @"    return float4(c.rgb * c.a + float3(0.1, 0.12, 0.18) * (1.0 - c.a), 1.0);\n"
        @"}\n"
        @"fragment float4 f10_xr_write(VOut in [[stage_in]]) {\n"
        @"    // Write extended-range HDR + negative wide-gamut colors into BGRA10_XR_sRGB\n"
        @"    return float4(in.uv.x * 1.4 - 0.15, in.uv.y * 1.2, 0.5 + 0.5 * sin(in.uv.x * 6.28), 1.0);\n"
        @"}\n"
        @"fragment float4 f10_xr_read(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    float4 c = t0.sample(s, in.uv);\n"
        @"    return float4(clamp((c.rgb + 0.2) * 0.6, 0.0, 1.0), 1.0);\n"
        @"}\n"
        @"fragment float4 f10_hdr_tonemap(VOut in [[stage_in]], texture2d<float> t0 [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);\n"
        @"    float3 c = t0.sample(s, in.uv).rgb;\n"
        @"    return float4(c / (1.0 + c), 1.0);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) { fprintf(stderr, "[real_diff] 2d10 compile failed: %s\n", err.localizedDescription.UTF8String); return; }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v10_quad"];

    MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
    pd1.vertexFunction = vQuad; pd1.fragmentFunction = [lib newFunctionWithName:@"f10_sample1"];
    pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

    MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
    pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f10_sample2"];
    pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

    // 195. R8Unorm_sRGB + RG8Unorm_sRGB
    {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm_sRGB width:16 height:16 mipmapped:NO];
        td0.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        uint8_t p0[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
                p0[y*16+x] = (uint8_t)((x + y) * 8 + 15);
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:16];

        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Unorm_sRGB width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        uint8_t p1[16*16*2];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                p1[(y*16+x)*2+0] = (uint8_t)(x * 16 + 8);
                p1[(y*16+x)*2+1] = (uint8_t)(y * 16 + 8);
            }
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:32];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso2]; [enc setFragmentTexture:t0 atIndex:0]; [enc setFragmentTexture:t1 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_195_r8_srgb_and_rg8_srgb", rt, W, H);
    }

    // 196. B5G6R5Unorm (16-bit RGB565)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatB5G6R5Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint16_t px[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint16_t r = (uint16_t)(x * 2);      // 5 bits (0..30)
                uint16_t g = (uint16_t)(y * 4);      // 6 bits (0..60)
                uint16_t b = (uint16_t)(31 - x * 2); // 5 bits
                px[y*16+x] = (uint16_t)((r << 11) | (g << 5) | b);
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso1]; [enc setFragmentTexture:t atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_196_b5g6r5_unorm_tex", rt, W, H);
    }

    // 197. ABGR4Unorm (16-bit RGBA4444)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatABGR4Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint16_t px[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint16_t r = (uint16_t)x, g = (uint16_t)y, b = (uint16_t)(15 - x), a = (uint16_t)((x + y) / 2);
                px[y*16+x] = (uint16_t)((r << 12) | (g << 8) | (b << 4) | a);
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:32];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso1]; [enc setFragmentTexture:t atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_197_abgr4_unorm_tex", rt, W, H);
    }

    // 198. BGR5A1Unorm + A1BGR5Unorm
    {
        MTLTextureDescriptor *td0 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR5A1Unorm width:16 height:16 mipmapped:NO];
        td0.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = [dev newTextureWithDescriptor:td0];
        uint16_t p0[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint16_t a = (uint16_t)(((x + y) & 1) ? 1 : 0);
                uint16_t r = (uint16_t)(x * 2), g = (uint16_t)(y * 2), b = (uint16_t)(31 - y * 2);
                p0[y*16+x] = (uint16_t)((a << 15) | (r << 10) | (g << 5) | b);
            }
        [t0 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p0 bytesPerRow:32];

        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatA1BGR5Unorm width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:td1];
        uint16_t p1[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint16_t a = (uint16_t)(((x ^ y) & 2) ? 1 : 0);
                uint16_t r = (uint16_t)(31 - x * 2), g = (uint16_t)(y * 2), b = (uint16_t)(x * 2);
                p1[y*16+x] = (uint16_t)((r << 11) | (g << 6) | (b << 1) | a);
            }
        [t1 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:p1 bytesPerRow:32];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso2]; [enc setFragmentTexture:t0 atIndex:0]; [enc setFragmentTexture:t1 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_198_bgr5a1_and_a1bgr5_tex", rt, W, H);
    }

    // 199. BGRA10_XR_sRGB wide-color / extended-range render target
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA10_XR_sRGB width:W height:H mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> xr = [dev newTextureWithDescriptor:td];
        MTLRenderPipelineDescriptor *pdW = [MTLRenderPipelineDescriptor new];
        pdW.vertexFunction = vQuad; pdW.fragmentFunction = [lib newFunctionWithName:@"f10_xr_write"];
        pdW.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA10_XR_sRGB;
        id<MTLRenderPipelineState> psoW = [dev newRenderPipelineStateWithDescriptor:pdW error:&err];
        MTLRenderPipelineDescriptor *pdR = [MTLRenderPipelineDescriptor new];
        pdR.vertexFunction = vQuad; pdR.fragmentFunction = [lib newFunctionWithName:@"f10_xr_read"];
        pdR.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoR = [dev newRenderPipelineStateWithDescriptor:pdR error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = xr; rpd1.colorAttachments[0].loadAction = MTLLoadActionClear; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd1];
        [e1 setRenderPipelineState:psoW]; [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = rt; rpd2.colorAttachments[0].loadAction = MTLLoadActionClear; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpd2];
        [e2 setRenderPipelineState:psoR]; [e2 setFragmentTexture:xr atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_199_bgra10_xr_srgb_rt", rt, W, H);
    }

    // 200. RGB9E5Float shared-exponent HDR texture
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB9E5Float width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint32_t px[16*16];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                uint32_t exp = (uint32_t)(15 + (x / 4)); // 2^0 .. 2^3
                uint32_t r = (uint32_t)(x * 32), g = (uint32_t)(y * 32), b = (uint32_t)((15 - x) * 32);
                px[y*16+x] = (exp << 27) | ((b & 511u) << 18) | ((g & 511u) << 9) | (r & 511u);
            }
        [t replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:px bytesPerRow:64];
        MTLRenderPipelineDescriptor *pdH = [MTLRenderPipelineDescriptor new];
        pdH.vertexFunction = vQuad; pdH.fragmentFunction = [lib newFunctionWithName:@"f10_hdr_tonemap"];
        pdH.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoH = [dev newRenderPipelineStateWithDescriptor:pdH error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoH]; [enc setFragmentTexture:t atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_200_rgb9e5_float_hdr_tex", rt, W, H);
    }
}

static void run_2d_app_wave11_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5k: 2D Texture Views & Sub-rect Wave 11 (4 cases: app2d_201..204) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; };\n"
        @"vertex VOut v11_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6] = {{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6] = {{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos = float4(pts[vid], 0, 1); o.uv = uvs[vid]; return o;\n"
        @"}\n"
        @"fragment float4 f11_grad(VOut in [[stage_in]]) {\n"
        @"    return float4(in.uv.x, in.uv.y, 1.0 - 0.5 * (in.uv.x + in.uv.y), 1.0);\n"
        @"}\n"
        @"fragment float4 f11_sample(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);\n"
        @"    return tex.sample(s, in.uv);\n"
        @"}\n"
        @"fragment float4 f11_sample_arr2(VOut in [[stage_in]], texture2d_array<float> arr [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);\n"
        @"    return arr.sample(s, in.uv, 2);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) { fprintf(stderr, "[real_diff] 2d11 compile failed: %s\n", err.localizedDescription.UTF8String); return; }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v11_quad"];

    MTLRenderPipelineDescriptor *pdG = [MTLRenderPipelineDescriptor new];
    pdG.vertexFunction = vQuad; pdG.fragmentFunction = [lib newFunctionWithName:@"f11_grad"];
    pdG.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> psoG = [dev newRenderPipelineStateWithDescriptor:pdG error:&err];

    MTLRenderPipelineDescriptor *pdS = [MTLRenderPipelineDescriptor new];
    pdS.vertexFunction = vQuad; pdS.fragmentFunction = [lib newFunctionWithName:@"f11_sample"];
    pdS.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> psoS = [dev newRenderPipelineStateWithDescriptor:pdS error:&err];

    // 201. Render directly into a mip-1 texture view (32x32 view of 64x64 mipmapped texture!)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> mipT = [dev newTextureWithDescriptor:td];
        id<MTLTexture> mip1View = [mipT newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                               levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        fprintf(stderr, "[real_diff] 201 mip1View size=%lux%lu\n", (unsigned long)mip1View.width, (unsigned long)mip1View.height);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = mip1View;
        rpd1.colorAttachments[0].loadAction = MTLLoadActionClear; rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rpd1];
        [e1 setRenderPipelineState:psoG];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];

        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = rt; rpd2.colorAttachments[0].loadAction = MTLLoadActionClear; rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rpd2];
        [e2 setRenderPipelineState:psoS]; [e2 setFragmentTexture:mip1View atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_201_render_to_mip1_view", rt, W, H);
    }

    // 202. Upload via replaceRegion: on slice-2 2D view of a 2DArray, then sample parent array slice 2 + readback via view
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        td.textureType = MTLTextureType2DArray; td.arrayLength = 3;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> arrT = [dev newTextureWithDescriptor:td];
        id<MTLTexture> sl2View = [arrT newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1) slices:NSMakeRange(2, 1)];
        uint8_t px[32*32*4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                uint8_t *p = px + (y*32+x)*4;
                p[0] = (uint8_t)(x * 8); p[1] = (uint8_t)(255 - y * 8); p[2] = 210; p[3] = 255;
            }
        [sl2View replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:px bytesPerRow:32*4];

        MTLRenderPipelineDescriptor *pdA = [MTLRenderPipelineDescriptor new];
        pdA.vertexFunction = vQuad; pdA.fragmentFunction = [lib newFunctionWithName:@"f11_sample_arr2"];
        pdA.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoA = [dev newRenderPipelineStateWithDescriptor:pdA error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoA]; [enc setFragmentTexture:arrT atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_202_slice2_view_upload", rt, W, H);
    }

    // 203. B5G6R5Unorm sub-rect replaceRegion + getBytes readback
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatB5G6R5Unorm width:16 height:16 mipmapped:NO];
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:td];
        uint16_t bg[16*16];
        for (int i = 0; i < 16*16; ++i) bg[i] = (uint16_t)((4 << 11) | (12 << 5) | 28);
        [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:bg bytesPerRow:32];
        uint16_t sub[8*8];
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x)
                sub[y*8+x] = (uint16_t)(((x * 4 + 3) << 11) | ((y * 8 + 4) << 5) | 4);
        [t replaceRegion:MTLRegionMake2D(4, 4, 8, 8) mipmapLevel:0 withBytes:sub bytesPerRow:16];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoS]; [enc setFragmentTexture:t atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_203_b5g6r5_subrect_replace", rt, W, H);
    }

    // 204. Glyph atlas: 4 separate non-zero-origin sub-rect replaceRegion calls
    {
        id<MTLTexture> atlas = make_rgba8_tex(dev, 32, 32, MTLTextureUsageShaderRead);
        uint8_t zero[32*32*4]; memset(zero, 20, sizeof(zero));
        [atlas replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:zero bytesPerRow:32*4];
        uint8_t tile[12*12*4];
        int ox[4] = {2, 18, 2, 18}, oy[4] = {2, 2, 18, 18};
        uint8_t tc[4][3] = {{240, 50, 40}, {40, 230, 80}, {50, 120, 245}, {245, 210, 40}};
        for (int k = 0; k < 4; ++k) {
            for (int y = 0; y < 12; ++y)
                for (int x = 0; x < 12; ++x) {
                    uint8_t *p = tile + (y*12+x)*4;
                    p[0] = (uint8_t)((tc[k][0] * (x + 4)) / 15);
                    p[1] = (uint8_t)((tc[k][1] * (y + 4)) / 15);
                    p[2] = tc[k][2]; p[3] = 255;
                }
            [atlas replaceRegion:MTLRegionMake2D(ox[k], oy[k], 12, 12) mipmapLevel:0 withBytes:tile bytesPerRow:12*4];
        }
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoS]; [enc setFragmentTexture:atlas atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_204_subrect_glyph_atlas_replace", rt, W, H);
    }
}

static void run_2d_app_wave12_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5l: Real Apple 2D Frameworks Wave 12 (10 cases: app2d_205..214) ===\n");
    const NSUInteger W = 128, H = 128;
    id<MTLTexture> caRT = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> ciRT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 205. QuartzCore CALayer.filters (layer-level CIFilter: CIColorControls + CIGaussianBlur)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.1, 0.14, 0.22, 1.0);
        CALayer *card = [CALayer layer];
        card.frame = CGRectMake(20, 20, 88, 88);
        card.cornerRadius = 16;
        card.backgroundColor = CGColorCreateGenericRGB(0.85, 0.35, 0.2, 1.0);
        CALayer *inner = [CALayer layer];
        inner.frame = CGRectMake(16, 16, 56, 56);
        inner.cornerRadius = 10;
        inner.backgroundColor = CGColorCreateGenericRGB(0.2, 0.8, 0.55, 1.0);
        [card addSublayer:inner];
        CIFilter *cc = [CIFilter filterWithName:@"CIColorControls"];
        [cc setValue:@(1.6) forKey:kCIInputSaturationKey];
        [cc setValue:@(1.2) forKey:kCIInputContrastKey];
        CIFilter *bl = [CIFilter filterWithName:@"CIGaussianBlur"];
        [bl setValue:@(2.5) forKey:kCIInputRadiusKey];
        card.filters = @[cc, bl];
        [root addSublayer:card];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_205_ca_layer_cifilters", caRT, W, H);
    }

    // 206. QuartzCore CALayer custom CGPath shadowPath + shouldRasterize Retina 2x
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.92, 0.93, 0.96, 1.0);
        CAShapeLayer *star = [CAShapeLayer layer];
        star.frame = CGRectMake(14, 14, 100, 100);
        CGMutablePathRef p = CGPathCreateMutable();
        for (int i = 0; i < 10; ++i) {
            double ang = i * M_PI / 5.0 - M_PI / 2.0;
            double r = (i & 1) ? 20.0 : 44.0;
            CGFloat px = (CGFloat)(50.0 + cos(ang) * r), py = (CGFloat)(50.0 + sin(ang) * r);
            if (i == 0) CGPathMoveToPoint(p, NULL, px, py); else CGPathAddLineToPoint(p, NULL, px, py);
        }
        CGPathCloseSubpath(p);
        star.path = p;
        star.fillColor = CGColorCreateGenericRGB(0.22, 0.52, 0.95, 1.0);
        star.shadowPath = p;
        star.shadowColor = CGColorCreateGenericRGB(0.05, 0.08, 0.2, 1.0);
        star.shadowOpacity = 0.7f;
        star.shadowRadius = 7.0;
        star.shadowOffset = CGSizeMake(5, -6);
        star.shouldRasterize = YES;
        star.rasterizationScale = 2.0;
        [root addSublayer:star];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_206_ca_shadowpath_rasterize2x", caRT, W, H);
        CGPathRelease(p);
    }

    // 207. QuartzCore CAShapeLayer dashed/rounded progress ring (strokeStart/strokeEnd/lineDashPattern)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.09, 0.11, 0.15, 1.0);
        CAShapeLayer *ring = [CAShapeLayer layer];
        ring.frame = CGRectMake(0, 0, W, H);
        CGPathRef circle = CGPathCreateWithEllipseInRect(CGRectMake(18, 18, 92, 92), NULL);
        ring.path = circle;
        ring.fillColor = NULL;
        ring.strokeColor = CGColorCreateGenericRGB(0.2, 0.88, 0.62, 1.0);
        ring.lineWidth = 10.0;
        ring.lineCap = kCALineCapRound;
        ring.lineDashPattern = @[@14, @8];
        ring.strokeStart = 0.08;
        ring.strokeEnd = 0.86;
        [root addSublayer:ring];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_207_ca_dashed_progress_ring", caRT, W, H);
        CGPathRelease(circle);
    }

    // 208. QuartzCore 3D perspective card flip (m34 + CATransform3DRotate + doubleSided=NO)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.12, 0.14, 0.2, 1.0);
        CATransform3D persp = CATransform3DIdentity;
        persp.m34 = -1.0 / 260.0;
        root.sublayerTransform = persp;
        CALayer *front = [CALayer layer];
        front.frame = CGRectMake(24, 24, 80, 80);
        front.cornerRadius = 12;
        front.backgroundColor = CGColorCreateGenericRGB(0.95, 0.45, 0.2, 1.0);
        front.borderWidth = 4;
        front.borderColor = CGColorCreateGenericRGB(1.0, 0.9, 0.6, 1.0);
        front.doubleSided = NO;
        front.transform = CATransform3DMakeRotation(0.55, 0.3, 1.0, 0.0);
        [root addSublayer:front];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_208_ca_3d_perspective_card", caRT, W, H);
    }

    // 209. CoreImage RGBA16Float HDR render target + exposure/bloom chain
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> srcT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, 64, 64);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:srcT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *bloom = [CIFilter filterWithName:@"CIBloom"];
        [bloom setValue:ciIn forKey:kCIInputImageKey];
        [bloom setValue:@(8.0) forKey:kCIInputRadiusKey];
        [bloom setValue:@(0.85) forKey:kCIInputIntensityKey];
        MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:64 height:64 mipmapped:NO];
        hd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> hdrT = [dev newTextureWithDescriptor:hd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[bloom.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:hdrT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        CIImage *hdrImg = [[CIImage alloc] initWithMTLTexture:hdrT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        [ciCtx render:hdrImg toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_209_ci_hdr_rgba16f_bloom", ciRT, 64, 64);
        CGColorSpaceRelease(srgb);
    }

    // 210. CoreImage CIDisplacementDistortion (2-input distortion map!)
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> srcT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, 64, 64);
        id<MTLTexture> dispT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
        uint8_t dpx[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                uint8_t *p = dpx + (y*64+x)*4;
                p[0] = (uint8_t)(128.0 + 100.0 * sin(x * 0.2));
                p[1] = (uint8_t)(128.0 + 100.0 * cos(y * 0.2));
                p[2] = 128; p[3] = 255;
            }
        [dispT replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:dpx bytesPerRow:64*4];
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:srcT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIImage *ciDisp = [[CIImage alloc] initWithMTLTexture:dispT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *f = [CIFilter filterWithName:@"CIDisplacementDistortion"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:ciDisp forKey:@"inputDisplacementImage"];
        [f setValue:@(12.0) forKey:kCIInputScaleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_210_ci_displacement_distortion", ciRT, 64, 64);
        CGColorSpaceRelease(srgb);
    }

    // 211. CoreImage CIPerspectiveTransform (4-corner homography warp!)
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> srcT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, 64, 64);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:srcT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *f = [CIFilter filterWithName:@"CIPerspectiveTransform"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:10 Y:58] forKey:@"inputTopLeft"];
        [f setValue:[CIVector vectorWithX:56 Y:60] forKey:@"inputTopRight"];
        [f setValue:[CIVector vectorWithX:60 Y:6]  forKey:@"inputBottomRight"];
        [f setValue:[CIVector vectorWithX:4  Y:12] forKey:@"inputBottomLeft"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_211_ci_perspective_transform", ciRT, 64, 64);
        CGColorSpaceRelease(srgb);
    }

    // 212. CoreImage CIMotionBlur + CISpotLight
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> srcT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
        fill_test_pattern(srcT, 64, 64);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:srcT options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *mb = [CIFilter filterWithName:@"CIMotionBlur"];
        [mb setValue:ciIn forKey:kCIInputImageKey];
        [mb setValue:@(7.0) forKey:kCIInputRadiusKey];
        [mb setValue:@(0.6) forKey:kCIInputAngleKey];
        CIFilter *sl = [CIFilter filterWithName:@"CISpotLight"];
        [sl setValue:mb.outputImage forKey:kCIInputImageKey];
        [sl setValue:[CIVector vectorWithX:16 Y:48 Z:40] forKey:@"inputLightPosition"];
        [sl setValue:[CIVector vectorWithX:36 Y:28 Z:0]  forKey:@"inputLightPointsAt"];
        [sl setValue:@(2.5) forKey:@"inputBrightness"];
        [sl setValue:@(0.35) forKey:@"inputConcentration"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[sl.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_212_ci_motion_blur_spotlight", ciRT, 64, 64);
        CGColorSpaceRelease(srgb);
    }

    // 213. SpriteKit SKCropNode (alpha mask cropping)
    {
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(128, 128)];
        scene.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.18 alpha:1.0];
        SKCropNode *crop = [SKCropNode node];
        crop.position = CGPointMake(64, 64);
        SKShapeNode *mask = [SKShapeNode shapeNodeWithCircleOfRadius:44];
        mask.fillColor = [NSColor whiteColor];
        mask.strokeColor = [NSColor clearColor];
        crop.maskNode = mask;
        SKSpriteNode *s1 = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.95 green:0.3 blue:0.25 alpha:1.0] size:CGSizeMake(110, 40)];
        s1.position = CGPointMake(0, 22);
        SKSpriteNode *s2 = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.2 green:0.8 blue:0.95 alpha:1.0] size:CGSizeMake(110, 40)];
        s2.position = CGPointMake(0, -22);
        [crop addChild:s1]; [crop addChild:s2];
        [scene addChild:crop];
        SKRenderer *skr = [SKRenderer rendererWithDevice:dev];
        skr.scene = scene;
        [skr updateAtTime:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = caRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        [skr renderWithViewport:CGRectMake(0, 0, W, H) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_213_sk_crop_node", caRT, W, H);
    }

    // 214. SpriteKit SKLightNode (2D dynamic normal-mapped lighting!)
    {
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(128, 128)];
        scene.backgroundColor = [NSColor colorWithSRGBRed:0.05 green:0.06 blue:0.1 alpha:1.0];
        uint8_t nrm[32*32*4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                float dx = (x - 15.5f) / 16.0f, dy = (y - 15.5f) / 16.0f;
                float dz = sqrtf(fmaxf(0.05f, 1.0f - dx*dx - dy*dy));
                uint8_t *p = nrm + (y*32+x)*4;
                p[0] = (uint8_t)((dx * 0.5f + 0.5f) * 255.0f);
                p[1] = (uint8_t)((dy * 0.5f + 0.5f) * 255.0f);
                p[2] = (uint8_t)((dz * 0.5f + 0.5f) * 255.0f);
                p[3] = 255;
            }
        SKTexture *nTex = [SKTexture textureWithData:[NSData dataWithBytes:nrm length:sizeof(nrm)] size:CGSizeMake(32, 32)];
        SKSpriteNode *sp = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.85 green:0.85 blue:0.9 alpha:1.0] size:CGSizeMake(88, 88)];
        sp.position = CGPointMake(64, 64);
        sp.normalTexture = nTex;
        sp.lightingBitMask = 1;
        [scene addChild:sp];
        SKLightNode *light = [SKLightNode node];
        light.position = CGPointMake(36, 92);
        light.categoryBitMask = 1;
        light.lightColor = [NSColor colorWithSRGBRed:1.0 green:0.85 blue:0.55 alpha:1.0];
        light.ambientColor = [NSColor colorWithSRGBRed:0.15 green:0.2 blue:0.3 alpha:1.0];
        light.falloff = 1.2f;
        [scene addChild:light];
        SKRenderer *skr = [SKRenderer rendererWithDevice:dev];
        skr.scene = scene;
        [skr updateAtTime:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = caRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        [skr renderWithViewport:CGRectMake(0, 0, W, H) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_214_sk_light_node_normalmap", caRT, W, H);
    }
}

static void run_2d_app_wave13_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5m: Real Apple 2D Frameworks Wave 13 (16 cases: app2d_215..230) ===\n");
    const NSUInteger W = 128, H = 128;
    id<MTLTexture> caRT = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> ciRT = make_rgba8_tex(dev, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    id<MTLTexture> src64 = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead);
    fill_test_pattern(src64, 64, 64);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src64 options:@{kCIImageColorSpace: (__bridge id)srgb}];

    // 215. CoreImage CIKaleidoscope
    {
        CIFilter *f = [CIFilter filterWithName:@"CIKaleidoscope"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:@(6) forKey:@"inputCount"];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(0.4) forKey:kCIInputAngleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_215_ci_kaleidoscope", ciRT, 64, 64);
    }

    // 216. CoreImage CITwirlDistortion + CIBumpDistortion
    {
        CIFilter *tw = [CIFilter filterWithName:@"CITwirlDistortion"];
        [tw setValue:ciIn forKey:kCIInputImageKey];
        [tw setValue:[CIVector vectorWithX:26 Y:32] forKey:kCIInputCenterKey];
        [tw setValue:@(24.0) forKey:kCIInputRadiusKey];
        [tw setValue:@(2.2) forKey:kCIInputAngleKey];
        CIFilter *bp = [CIFilter filterWithName:@"CIBumpDistortion"];
        [bp setValue:tw.outputImage forKey:kCIInputImageKey];
        [bp setValue:[CIVector vectorWithX:42 Y:32] forKey:kCIInputCenterKey];
        [bp setValue:@(22.0) forKey:kCIInputRadiusKey];
        [bp setValue:@(0.65) forKey:kCIInputScaleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[bp.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_216_ci_twirl_and_bump", ciRT, 64, 64);
    }

    // 217. CoreImage CICMYKHalftone
    {
        CIFilter *f = [CIFilter filterWithName:@"CICMYKHalftone"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(5.0) forKey:kCIInputWidthKey];
        [f setValue:@(0.3) forKey:kCIInputAngleKey];
        [f setValue:@(0.7) forKey:kCIInputSharpnessKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_217_ci_cmyk_halftone", ciRT, 64, 64);
    }

    // 218. CoreImage CICrystallize (Voronoi multi-pass)
    {
        CIFilter *f = [CIFilter filterWithName:@"CICrystallize"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:@(9.0) forKey:kCIInputRadiusKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_218_ci_crystallize_voronoi", ciRT, 64, 64);
    }

    // 219. CoreImage CIPointillize
    {
        CIFilter *f = [CIFilter filterWithName:@"CIPointillize"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:@(7.0) forKey:kCIInputRadiusKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_219_ci_pointillize", ciRT, 64, 64);
    }

    // 220. CoreImage CIBlendWithAlphaMask (3-input compositing!)
    {
        CIImage *bg = [CIImage imageWithColor:[CIColor colorWithRed:0.12 green:0.25 blue:0.55 alpha:1.0]];
        CIFilter *rg = [CIFilter filterWithName:@"CIRadialGradient"];
        [rg setValue:[CIVector vectorWithX:32 Y:32] forKey:@"inputCenter"];
        [rg setValue:@(8.0) forKey:@"inputRadius0"];
        [rg setValue:@(28.0) forKey:@"inputRadius1"];
        [rg setValue:[CIColor colorWithRed:1 green:1 blue:1 alpha:1] forKey:@"inputColor0"];
        [rg setValue:[CIColor colorWithRed:0 green:0 blue:0 alpha:0] forKey:@"inputColor1"];
        CIFilter *bm = [CIFilter filterWithName:@"CIBlendWithAlphaMask"];
        [bm setValue:ciIn forKey:kCIInputImageKey];
        [bm setValue:bg forKey:kCIInputBackgroundImageKey];
        [bm setValue:rg.outputImage forKey:kCIInputMaskImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[bm.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 64)]
         toMTLTexture:ciRT commandBuffer:cb bounds:CGRectMake(0, 0, 64, 64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_220_ci_blend_with_alpha_mask", ciRT, 64, 64);
    }

    // 221. QuartzCore CATextLayer with NSAttributedString (multi-color rich text + Retina 2x)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.11, 0.13, 0.18, 1.0);
        CATextLayer *tl = [CATextLayer layer];
        tl.frame = CGRectMake(8, 28, 112, 72);
        tl.contentsScale = 2.0;
        tl.wrapped = YES;
        NSMutableAttributedString *as = [[NSMutableAttributedString alloc] initWithString:@"VMIA 2D\nMetal OK"];
        [as addAttributes:@{
            NSFontAttributeName: [NSFont boldSystemFontOfSize:20],
            NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.98 green:0.55 blue:0.2 alpha:1.0]
        } range:NSMakeRange(0, 7)];
        [as addAttributes:@{
            NSFontAttributeName: [NSFont systemFontOfSize:17],
            NSForegroundColorAttributeName: [NSColor colorWithSRGBRed:0.3 green:0.88 blue:0.95 alpha:1.0]
        } range:NSMakeRange(8, 8)];
        tl.string = as;
        [root addSublayer:tl];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_221_ca_text_layer_attributed_rich", caRT, W, H);
    }

    // 222. QuartzCore CALayer contentsRect sprite-sheet crop + kCAGravityResizeAspectFill
    {
        uint8_t sheet[32*32*4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                uint8_t *p = sheet + (y*32+x)*4;
                int q = (x >= 16 ? 1 : 0) + (y >= 16 ? 2 : 0);
                p[0] = (q == 0 || q == 3) ? 235 : 40;
                p[1] = (q == 1 || q == 3) ? 215 : 55;
                p[2] = (q == 2) ? 245 : 70;
                p[3] = 255;
            }
        CGContextRef cg = CGBitmapContextCreate(sheet, 32, 32, 8, 32*4, srgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        CGImageRef img = CGBitmapContextCreateImage(cg);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.08, 0.1, 0.14, 1.0);
        CALayer *sp = [CALayer layer];
        sp.frame = CGRectMake(14, 24, 100, 80);
        sp.contents = (__bridge id)img;
        sp.contentsRect = CGRectMake(0.25, 0.25, 0.5, 0.5);
        sp.contentsGravity = kCAGravityResizeAspectFill;
        sp.masksToBounds = YES;
        sp.cornerRadius = 14;
        [root addSublayer:sp];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_222_ca_contents_rect_aspect_fill", caRT, W, H);
        CGImageRelease(img); CGContextRelease(cg);
    }

    // 223. QuartzCore allowsGroupOpacity = YES (forces offscreen group compositing!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.15, 0.18, 0.24, 1.0);
        CALayer *grp = [CALayer layer];
        grp.frame = CGRectMake(10, 10, 108, 108);
        grp.allowsGroupOpacity = YES;
        grp.opacity = 0.55f;
        CALayer *c1 = [CALayer layer];
        c1.frame = CGRectMake(6, 6, 68, 68);
        c1.cornerRadius = 12;
        c1.backgroundColor = CGColorCreateGenericRGB(0.95, 0.28, 0.22, 1.0);
        CALayer *c2 = [CALayer layer];
        c2.frame = CGRectMake(34, 34, 68, 68);
        c2.cornerRadius = 12;
        c2.backgroundColor = CGColorCreateGenericRGB(0.22, 0.85, 0.48, 1.0);
        [grp addSublayer:c1]; [grp addSublayer:c2];
        [root addSublayer:grp];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_223_ca_group_opacity_offscreen", caRT, W, H);
    }

    // 224. QuartzCore CAGradientLayer Radial + border + maskedCorners (selective corners!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, W, H);
        root.backgroundColor = CGColorCreateGenericRGB(0.08, 0.1, 0.15, 1.0);
        CAGradientLayer *rg = [CAGradientLayer layer];
        rg.frame = CGRectMake(14, 14, 100, 100);
        rg.type = kCAGradientLayerRadial;
        rg.startPoint = CGPointMake(0.4, 0.4);
        rg.endPoint = CGPointMake(1.0, 1.0);
        rg.colors = @[
            (__bridge id)CGColorCreateGenericRGB(1.0, 0.92, 0.35, 1.0),
            (__bridge id)CGColorCreateGenericRGB(0.95, 0.32, 0.25, 1.0),
            (__bridge id)CGColorCreateGenericRGB(0.22, 0.15, 0.55, 1.0)
        ];
        rg.cornerRadius = 26;
        rg.maskedCorners = kCALayerMinXMaxYCorner | kCALayerMaxXMinYCorner;
        rg.borderWidth = 4;
        rg.borderColor = CGColorCreateGenericRGB(0.9, 0.95, 1.0, 1.0);
        [root addSublayer:rg];
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, W, H);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_224_ca_radial_gradient_masked_corners", caRT, W, H);
    }

    // 225. SpriteKit SKShader (runtime GLSL->Metal custom shader + SKUniform!)
    {
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(W, H)];
        scene.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.1 blue:0.16 alpha:1.0];
        SKShader *sh = [SKShader shaderWithSource:
            @"void main() {\n"
            @"  vec2 uv = v_tex_coord;\n"
            @"  float wave = 0.5 + 0.5 * sin(uv.x * 12.0 + u_phase);\n"
            @"  gl_FragColor = vec4(u_tint.r * wave, u_tint.g * uv.y, u_tint.b * (1.0 - uv.x), 1.0);\n"
            @"}\n"
            uniforms:@[
                [SKUniform uniformWithName:@"u_phase" float:1.1f],
                [SKUniform uniformWithName:@"u_tint" vectorFloat3:(vector_float3){0.95f, 0.85f, 0.9f}]
            ]];
        SKSpriteNode *sp = [SKSpriteNode spriteNodeWithColor:[NSColor whiteColor] size:CGSizeMake(96, 96)];
        sp.position = CGPointMake(64, 64);
        sp.shader = sh;
        [scene addChild:sp];
        SKRenderer *skr = [SKRenderer rendererWithDevice:dev];
        skr.scene = scene; [skr updateAtTime:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = caRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        [skr renderWithViewport:CGRectMake(0, 0, W, H) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_225_sk_custom_shader_uniforms", caRT, W, H);
    }

    // 226. SpriteKit SKBlendMode (Add / Multiply / Screen / Subtract)
    {
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(W, H)];
        scene.backgroundColor = [NSColor colorWithSRGBRed:0.35 green:0.42 blue:0.55 alpha:1.0];
        SKBlendMode modes[4] = {SKBlendModeAdd, SKBlendModeMultiply, SKBlendModeScreen, SKBlendModeSubtract};
        CGPoint pts[4] = {{36, 92}, {92, 92}, {36, 36}, {92, 36}};
        for (int i = 0; i < 4; ++i) {
            SKSpriteNode *sp = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.75 green:0.45 blue:0.25 alpha:0.9] size:CGSizeMake(48, 48)];
            sp.position = pts[i];
            sp.blendMode = modes[i];
            [scene addChild:sp];
        }
        SKRenderer *skr = [SKRenderer rendererWithDevice:dev];
        skr.scene = scene; [skr updateAtTime:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = caRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        [skr renderWithViewport:CGRectMake(0, 0, W, H) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_226_sk_blend_modes_add_mul_screen_sub", caRT, W, H);
    }

    // 227. SpriteKit SKWarpGeometryGrid (2D mesh warp!)
    {
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(W, H)];
        scene.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.1 blue:0.14 alpha:1.0];
        uint8_t chk[32*32*4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                uint8_t *p = chk + (y*32+x)*4;
                int c = ((x / 8) + (y / 8)) & 1;
                p[0] = c ? 240 : 40; p[1] = c ? 190 : 120; p[2] = c ? 50 : 230; p[3] = 255;
            }
        SKTexture *tex = [SKTexture textureWithData:[NSData dataWithBytes:chk length:sizeof(chk)] size:CGSizeMake(32, 32)];
        SKSpriteNode *sp = [SKSpriteNode spriteNodeWithTexture:tex size:CGSizeMake(96, 96)];
        sp.position = CGPointMake(64, 64);
        vector_float2 srcPos[9] = {
            {0,0}, {0.5f,0}, {1,0},
            {0,0.5f}, {0.5f,0.5f}, {1,0.5f},
            {0,1}, {0.5f,1}, {1,1}
        };
        vector_float2 dstPos[9] = {
            {0.1f,0.05f}, {0.5f,0.18f}, {0.9f,0.05f},
            {0.02f,0.5f}, {0.65f,0.58f}, {0.98f,0.5f},
            {0.12f,0.95f}, {0.5f,0.82f}, {0.88f,0.95f}
        };
        sp.warpGeometry = [SKWarpGeometryGrid gridWithColumns:2 rows:2 sourcePositions:srcPos destPositions:dstPos];
        [scene addChild:sp];
        SKRenderer *skr = [SKRenderer rendererWithDevice:dev];
        skr.scene = scene; [skr updateAtTime:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = caRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        [skr renderWithViewport:CGRectMake(0, 0, W, H) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_227_sk_warp_geometry_grid", caRT, W, H);
    }

    // 228. MPSImageLanczosScale (high-quality 2D image scaling)
    {
        MPSImageLanczosScale *sc = [[MPSImageLanczosScale alloc] initWithDevice:dev];
        id<MTLTexture> dst = make_rgba8_tex(dev, 96, 96, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [sc encodeToCommandBuffer:cb sourceTexture:src64 destinationTexture:dst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_228_mps_lanczos_scale", dst, 96, 96);
    }

    // 229. MPSImageSobel + MPSImageLaplacian
    {
        MPSImageSobel *sobel = [[MPSImageSobel alloc] initWithDevice:dev];
        MPSImageLaplacian *lap = [[MPSImageLaplacian alloc] initWithDevice:dev];
        id<MTLTexture> mid = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [sobel encodeToCommandBuffer:cb sourceTexture:src64 destinationTexture:mid];
        [lap encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:ciRT];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_229_mps_sobel_laplacian", ciRT, 64, 64);
    }

    // 230. MPSImageAreaMin (erode) + MPSImageAreaMax (dilate)
    {
        MPSImageAreaMin *erode = [[MPSImageAreaMin alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        MPSImageAreaMax *dilate = [[MPSImageAreaMax alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        id<MTLTexture> mid = make_rgba8_tex(dev, 64, 64, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [erode encodeToCommandBuffer:cb sourceTexture:src64 destinationTexture:mid];
        [dilate encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:ciRT];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_230_mps_morph_open_erode_dilate", ciRT, 64, 64);
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave14_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5n: 2D Frameworks Wave 14 (12 cases: app2d_231..242) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CIImage *ciAlt = [CIImage imageWithColor:[CIColor colorWithRed:0.15 green:0.75 blue:0.85 alpha:1.0]];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 231. CIColorPosterize
    {
        CIFilter *f = [CIFilter filterWithName:@"CIColorPosterize"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:@(5.0) forKey:@"inputLevels"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_231_ci_color_posterize", rt, W, H);
    }
    // 232. CIThermal + CIXRay
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIThermal"]; [f1 setValue:ciIn forKey:kCIInputImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIXRay"];    [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_232_ci_thermal_and_xray", rt, W, H);
    }
    // 233. CIDither + CIVignetteEffect
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIDither"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:@(0.25) forKey:kCIInputIntensityKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIVignetteEffect"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        [f2 setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey]; [f2 setValue:@(28.0) forKey:kCIInputRadiusKey]; [f2 setValue:@(0.8) forKey:kCIInputIntensityKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_233_ci_dither_and_vignette", rt, W, H);
    }
    // 234. CIGloom + CISharpenLuminance
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIGloom"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:@(6.0) forKey:kCIInputRadiusKey]; [f1 setValue:@(0.7) forKey:kCIInputIntensityKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CISharpenLuminance"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:@(0.6) forKey:kCIInputSharpnessKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_234_ci_gloom_and_sharpen", rt, W, H);
    }
    // 235. CIHexagonalPixellate
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHexagonalPixellate"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey]; [f setValue:@(8.0) forKey:kCIInputScaleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_235_ci_hexagonal_pixellate", rt, W, H);
    }
    // 236. CISunbeamsGenerator
    {
        CIFilter *f = [CIFilter filterWithName:@"CISunbeamsGenerator"];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:[CIColor colorWithRed:1.0 green:0.75 blue:0.25 alpha:1.0] forKey:kCIInputColorKey];
        [f setValue:@(14.0) forKey:@"inputSunRadius"]; [f setValue:@(1.8) forKey:@"inputMaxStriationRadius"];
        [f setValue:@(0.6) forKey:@"inputStriationStrength"]; [f setValue:@(1.2) forKey:@"inputStriationContrast"];
        [f setValue:@(0.35) forKey:kCIInputTimeKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_236_ci_sunbeams_generator", rt, W, H);
    }
    // 237. CIPageCurlTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIPageCurlTransition"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[ciAlt imageByCroppingToRect:r64] forKey:kCIInputTargetImageKey];
        [f setValue:[CIVector vectorWithX:0 Y:0 Z:64 W:64] forKey:kCIInputExtentKey];
        [f setValue:@(0.45) forKey:kCIInputTimeKey]; [f setValue:@(0.4) forKey:kCIInputAngleKey]; [f setValue:@(14.0) forKey:kCIInputRadiusKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_237_ci_page_curl_transition", rt, W, H);
    }
    // 238. CIRippleTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIRippleTransition"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[ciAlt imageByCroppingToRect:r64] forKey:kCIInputTargetImageKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:[CIVector vectorWithX:0 Y:0 Z:64 W:64] forKey:kCIInputExtentKey];
        [f setValue:@(0.45) forKey:kCIInputTimeKey]; [f setValue:@(12.0) forKey:kCIInputWidthKey]; [f setValue:@(25.0) forKey:kCIInputScaleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_238_ci_ripple_transition", rt, W, H);
    }
    // 239. MPSImageTranspose
    {
        MPSImageTranspose *tr = [[MPSImageTranspose alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [tr encodeToCommandBuffer:cb sourceTexture:src destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_239_mps_image_transpose", rt, W, H);
    }
    // 240. MPSImageDilate (custom 5x5 structuring element)
    {
        float weights[25];
        for (int y = 0; y < 5; ++y)
            for (int x = 0; x < 5; ++x)
                weights[y*5+x] = (abs(x-2) + abs(y-2) <= 2) ? 0.0f : 0.25f;
        MPSImageDilate *dil = [[MPSImageDilate alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5 values:weights];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [dil encodeToCommandBuffer:cb sourceTexture:src destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_240_mps_image_dilate_custom", rt, W, H);
    }
    // 241. MPSImageThresholdBinary + MPSImageThresholdTruncate
    {
        MPSImageThresholdTruncate *t1 = [[MPSImageThresholdTruncate alloc] initWithDevice:dev thresholdValue:0.75f linearGrayColorTransform:NULL];
        MPSImageThresholdBinary *t2 = [[MPSImageThresholdBinary alloc] initWithDevice:dev thresholdValue:0.38f maximumValue:0.95f linearGrayColorTransform:NULL];
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [t1 encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [t2 encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_241_mps_threshold_truncate_binary", rt, W, H);
    }
    // 242. QuartzCore doubleSided=NO backface culling vs doubleSided=YES
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.1, 0.12, 0.18, 1.0);
        CALayer *l1 = [CALayer layer];
        l1.frame = CGRectMake(12, 24, 46, 80);
        l1.backgroundColor = CGColorCreateGenericRGB(0.95, 0.25, 0.2, 1.0);
        l1.doubleSided = NO;
        l1.transform = CATransform3DMakeRotation((CGFloat)M_PI, 0, 1, 0); // backface -> MUST be culled!
        CALayer *l2 = [CALayer layer];
        l2.frame = CGRectMake(70, 24, 46, 80);
        l2.backgroundColor = CGColorCreateGenericRGB(0.2, 0.85, 0.55, 1.0);
        l2.doubleSided = YES;
        l2.transform = CATransform3DMakeRotation((CGFloat)M_PI, 0, 1, 0); // visible!
        [root addSublayer:l1]; [root addSublayer:l2];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_242_ca_doublesided_backface_cull", caRT, 128, 128);
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave15_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5o: 2D Frameworks Wave 15 (10 cases: app2d_243..252) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CIImage *ciAlt = [CIImage imageWithColor:[CIColor colorWithRed:0.85 green:0.35 blue:0.2 alpha:1.0]];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 243. CIColorMonochrome + CIHueAdjust + CITemperatureAndTint
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CITemperatureAndTint"];
        [f1 setValue:ciIn forKey:kCIInputImageKey];
        [f1 setValue:[CIVector vectorWithX:6500 Y:0] forKey:@"inputNeutral"];
        [f1 setValue:[CIVector vectorWithX:4800 Y:25] forKey:@"inputTargetNeutral"];
        CIFilter *f2 = [CIFilter filterWithName:@"CIHueAdjust"];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:@(0.85) forKey:kCIInputAngleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_243_ci_temp_tint_hue", rt, W, H);
    }
    // 244. CIHighlightShadowAdjust (macOS Photos tone mapping!)
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHighlightShadowAdjust"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:@(0.6) forKey:@"inputHighlightAmount"];
        [f setValue:@(0.45) forKey:@"inputShadowAmount"];
        [f setValue:@(3.0) forKey:kCIInputRadiusKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_244_ci_highlight_shadow_adjust", rt, W, H);
    }
    // 245. CINoiseReduction + CIUnsharpMask
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CINoiseReduction"];
        [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:@(0.05) forKey:@"inputNoiseLevel"]; [f1 setValue:@(0.6) forKey:kCIInputSharpnessKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIUnsharpMask"];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:@(2.5) forKey:kCIInputRadiusKey]; [f2 setValue:@(0.75) forKey:kCIInputIntensityKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_245_ci_noise_reduce_unsharp", rt, W, H);
    }
    // 246. CIDroste + CITorusLensDistortion
    {
        CIFilter *f = [CIFilter filterWithName:@"CITorusLensDistortion"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(24.0) forKey:kCIInputRadiusKey]; [f setValue:@(10.0) forKey:kCIInputWidthKey]; [f setValue:@(1.6) forKey:@"inputRefraction"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_246_ci_torus_lens_distortion", rt, W, H);
    }
    // 247. CIAccordionFoldTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIAccordionFoldTransition"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[ciAlt imageByCroppingToRect:r64] forKey:kCIInputTargetImageKey];
        [f setValue:@(3.0) forKey:@"inputNumberOfFolds"]; [f setValue:@(0.35) forKey:@"inputFoldShadowAmount"]; [f setValue:@(0.4) forKey:kCIInputTimeKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_247_ci_accordion_fold_transition", rt, W, H);
    }
    // 248. CIQRCodeGenerator scaled via CIAffineTransform
    {
        CIFilter *qr = [CIFilter filterWithName:@"CIQRCodeGenerator"];
        [qr setValue:[@"https://wisp.me/vmia" dataUsingEncoding:NSUTF8StringEncoding] forKey:@"inputMessage"];
        [qr setValue:@"M" forKey:@"inputCorrectionLevel"];
        CIImage *scaled = [qr.outputImage imageByApplyingTransform:CGAffineTransformMakeScale(2.0, 2.0)];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[scaled imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_248_ci_qr_code_generator", rt, W, H);
    }
    // 249. MPSImageBox + MPSImageTent
    {
        MPSImageBox *box = [[MPSImageBox alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        MPSImageTent *tent = [[MPSImageTent alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [box encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [tent encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_249_mps_box_and_tent", rt, W, H);
    }
    // 250. MPSImageMedian + MPSImageBilinearScale
    {
        MPSImageMedian *med = [[MPSImageMedian alloc] initWithDevice:dev kernelDiameter:3];
        MPSImageBilinearScale *bs = [[MPSImageBilinearScale alloc] initWithDevice:dev];
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLTexture> dst = make_rgba8_tex(dev, 48, 48, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [med encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [bs encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:dst];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_250_mps_median_bilinear_scale", dst, 48, 48);
    }
    // 251. MPSImageStatisticsMeanAndVariance (2x1 reduction output!)
    {
        MPSImageStatisticsMeanAndVariance *mv = [[MPSImageStatisticsMeanAndVariance alloc] initWithDevice:dev];
        id<MTLTexture> statT = make_rgba8_tex(dev, 2, 1, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [mv encodeToCommandBuffer:cb sourceTexture:src destinationTexture:statT];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t s8[8];
        [statT getBytes:s8 bytesPerRow:8 fromRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0];
        uint8_t vis[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
                memcpy(vis + (y*64+x)*4, (x < 32) ? s8 : (s8 + 4), 4);
        write_raw(out_dir, "app2d_251_mps_statistics_mean_var", vis, sizeof(vis), "u8x4");
    }
    // 252. QuartzCore nested CIScreenBlendMode + CIHueAdjust + border
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.18, 0.22, 0.32, 1.0);
        CALayer *a = [CALayer layer];
        a.frame = CGRectMake(12, 12, 74, 74); a.cornerRadius = 16;
        a.backgroundColor = CGColorCreateGenericRGB(0.85, 0.25, 0.35, 1.0);
        [root addSublayer:a];
        CALayer *b = [CALayer layer];
        b.frame = CGRectMake(40, 40, 74, 74); b.cornerRadius = 16;
        b.backgroundColor = CGColorCreateGenericRGB(0.25, 0.75, 0.9, 1.0);
        b.borderWidth = 3; b.borderColor = CGColorCreateGenericRGB(1, 0.95, 0.7, 1);
        b.compositingFilter = [CIFilter filterWithName:@"CIScreenBlendMode"];
        CIFilter *hue = [CIFilter filterWithName:@"CIHueAdjust"]; [hue setValue:@(1.2) forKey:kCIInputAngleKey];
        b.filters = @[hue];
        [root addSublayer:b];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_252_ca_screen_blend_hue_filter", caRT, 128, 128);
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave16_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5p: 2D Frameworks Wave 16 (10 cases: app2d_253..262) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CIImage *ciAlt = [CIImage imageWithColor:[CIColor colorWithRed:0.2 green:0.55 blue:0.9 alpha:1.0]];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 253. CIColorCurves
    {
        float curve[9] = {0.0f, 0.05f, 0.1f, 0.45f, 0.65f, 0.4f, 0.95f, 0.9f, 1.0f};
        CIFilter *f = [CIFilter filterWithName:@"CIColorCurves"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[NSData dataWithBytes:curve length:sizeof(curve)] forKey:@"inputCurvesData"];
        [f setValue:[CIVector vectorWithX:0 Y:1] forKey:@"inputCurvesDomain"];
        [f setValue:(__bridge id)srgb forKey:@"inputColorSpace"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_253_ci_color_curves", rt, W, H);
    }
    // 254. CILabDeltaE
    {
        CIFilter *f = [CIFilter filterWithName:@"CILabDeltaE"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[ciAlt imageByCroppingToRect:r64] forKey:@"inputImage2"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_254_ci_lab_delta_e", rt, W, H);
    }
    // 255. CIMeshGenerator
    {
        CIFilter *f = [CIFilter filterWithName:@"CIMeshGenerator"];
        [f setValue:@[[CIVector vectorWithX:8 Y:8 Z:56 W:14],
                      [CIVector vectorWithX:56 Y:14 Z:48 W:56],
                      [CIVector vectorWithX:48 Y:56 Z:10 W:48]] forKey:@"inputMesh"];
        [f setValue:@(3.5) forKey:kCIInputWidthKey];
        [f setValue:[CIColor colorWithRed:0.95 green:0.75 blue:0.2 alpha:1.0] forKey:kCIInputColorKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_255_ci_mesh_generator", rt, W, H);
    }
    // 256. CIRoundedRectangleGenerator
    {
        CIFilter *f = [CIFilter filterWithName:@"CIRoundedRectangleGenerator"];
        [f setValue:[CIVector vectorWithX:8 Y:10 Z:48 W:44] forKey:kCIInputExtentKey];
        [f setValue:@(12.0) forKey:kCIInputRadiusKey];
        [f setValue:[CIColor colorWithRed:0.25 green:0.72 blue:0.98 alpha:1.0] forKey:kCIInputColorKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_256_ci_rounded_rect_generator", rt, W, H);
    }
    // 257. CICode128BarcodeGenerator
    {
        CIFilter *f = [CIFilter filterWithName:@"CICode128BarcodeGenerator"];
        [f setValue:[@"VMIA2027" dataUsingEncoding:NSASCIIStringEncoding] forKey:@"inputMessage"];
        [f setValue:@(4.0) forKey:@"inputQuietSpace"];
        [f setValue:@(48.0) forKey:@"inputBarcodeHeight"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_257_ci_barcode_code128", rt, W, H);
    }
    // 258. CICopyMachineTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CICopyMachineTransition"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[ciAlt imageByCroppingToRect:r64] forKey:kCIInputTargetImageKey];
        [f setValue:[CIVector vectorWithX:0 Y:0 Z:64 W:64] forKey:kCIInputExtentKey];
        [f setValue:@(0.45) forKey:kCIInputTimeKey]; [f setValue:@(12.0) forKey:kCIInputWidthKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_258_ci_copy_machine_transition", rt, W, H);
    }
    // 259. CIColorMap (gradient LUT remap)
    {
        CIFilter *grad = [CIFilter filterWithName:@"CILinearGradient"];
        [grad setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputPoint0"];
        [grad setValue:[CIVector vectorWithX:64 Y:0] forKey:@"inputPoint1"];
        [grad setValue:[CIColor colorWithRed:0.1 green:0.05 blue:0.4 alpha:1.0] forKey:@"inputColor0"];
        [grad setValue:[CIColor colorWithRed:1.0 green:0.85 blue:0.2 alpha:1.0] forKey:@"inputColor1"];
        CIFilter *f = [CIFilter filterWithName:@"CIColorMap"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[grad.outputImage imageByCroppingToRect:CGRectMake(0, 0, 64, 1)] forKey:@"inputGradientImage"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_259_ci_color_map", rt, W, H);
    }
    // 260. CIPhotoEffectChrome + CIPhotoEffectNoir
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIPhotoEffectChrome"]; [f1 setValue:ciIn forKey:kCIInputImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIPhotoEffectNoir"];   [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_260_ci_photo_chrome_noir", rt, W, H);
    }
    // 261. MPSImageGaussianBlur on RGBA16Float (FP16 compute!)
    {
        MTLTextureDescriptor *fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        fd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> f16In = [dev newTextureWithDescriptor:fd];
        id<MTLTexture> f16Out = [dev newTextureWithDescriptor:fd];
        MPSImageConversion *toF16 = [[MPSImageConversion alloc] initWithDevice:dev srcAlpha:MPSAlphaTypeNonPremultiplied destAlpha:MPSAlphaTypeNonPremultiplied backgroundColor:NULL conversionInfo:NULL];
        MPSImageGaussianBlur *gb = [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:3.0f];
        MPSImageConversion *toU8 = [[MPSImageConversion alloc] initWithDevice:dev srcAlpha:MPSAlphaTypeNonPremultiplied destAlpha:MPSAlphaTypeNonPremultiplied backgroundColor:NULL conversionInfo:NULL];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [toF16 encodeToCommandBuffer:cb sourceTexture:src destinationTexture:f16In];
        [gb encodeToCommandBuffer:cb sourceTexture:f16In destinationTexture:f16Out];
        [toU8 encodeToCommandBuffer:cb sourceTexture:f16Out destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_261_mps_gaussian_blur_rgba16f", rt, W, H);
    }
    // 262. MPSImageConvolution 5x5 custom sharpen/emboss with bias
    {
        float k[25] = {
            0,  0, -1,  0,  0,
            0, -1, -1, -1,  0,
           -1, -1, 13, -1, -1,
            0, -1, -1, -1,  0,
            0,  0, -1,  0,  0
        };
        for (int i = 0; i < 25; ++i) k[i] *= 0.25f;
        MPSImageConvolution *conv = [[MPSImageConvolution alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5 weights:k];
        conv.bias = 0.08f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [conv encodeToCommandBuffer:cb sourceTexture:src destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_262_mps_convolution_5x5_bias", rt, W, H);
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave17_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5q: 2D Frameworks & Metal Wave 17 (10 cases: app2d_263..272) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    id<MTLTexture> bgTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    {
        uint8_t bpx[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                uint8_t *p = bpx + (y*64+x)*4;
                p[0] = (uint8_t)(40 + x * 3); p[1] = (uint8_t)(220 - y * 3); p[2] = (uint8_t)(90 + ((x + y) & 127)); p[3] = 255;
            }
        [bgTex replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:bpx bytesPerRow:64*4];
    }
    CIImage *ciBg = [[CIImage alloc] initWithMTLTexture:bgTex options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 263. CIColorBurn + CIColorDodge + CIDivide blend modes
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIColorBurnBlendMode"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:ciBg forKey:kCIInputBackgroundImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIColorDodgeBlendMode"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:ciBg forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_263_ci_color_burn_dodge_blend", rt, W, H);
    }
    // 264. Non-separable HSL blends: CIHueBlendMode + CISaturationBlendMode + CILuminosityBlendMode
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIHueBlendMode"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:ciBg forKey:kCIInputBackgroundImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CILuminosityBlendMode"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:ciIn forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_264_ci_hsl_hue_luminosity_blend", rt, W, H);
    }
    // 265. CIHardLight + CISoftLight + CIPinLight blend modes
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIHardLightBlendMode"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:ciBg forKey:kCIInputBackgroundImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CISoftLightBlendMode"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:ciIn forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_265_ci_hard_soft_light_blend", rt, W, H);
    }
    // 266. CICircleSplashDistortion + CIPinchDistortion
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIPinchDistortion"];
        [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f1 setValue:@(28.0) forKey:kCIInputRadiusKey]; [f1 setValue:@(0.55) forKey:kCIInputScaleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f1.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_266_ci_pinch_distortion", rt, W, H);
    }
    // 267. CILightTunnel + CIVortexDistortion
    {
        CIFilter *f = [CIFilter filterWithName:@"CIVortexDistortion"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(28.0) forKey:kCIInputRadiusKey]; [f setValue:@(12.0) forKey:kCIInputAngleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_267_ci_vortex_distortion", rt, W, H);
    }
    // 268. CIOpTile + CITriangleTile
    {
        CIFilter *f = [CIFilter filterWithName:@"CITriangleTile"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(0.4) forKey:kCIInputAngleKey]; [f setValue:@(16.0) forKey:kCIInputWidthKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_268_ci_triangle_tile", rt, W, H);
    }
    // 269. CIDotScreen + CIHatchedScreen
    {
        CIFilter *f = [CIFilter filterWithName:@"CIHatchedScreen"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(0.5) forKey:kCIInputAngleKey]; [f setValue:@(6.0) forKey:kCIInputWidthKey]; [f setValue:@(0.7) forKey:kCIInputSharpnessKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_269_ci_hatched_screen", rt, W, H);
    }
    // 270. CIFlashTransition + CIModTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIModTransition"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:ciBg forKey:kCIInputTargetImageKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(0.45) forKey:kCIInputTimeKey]; [f setValue:@(0.5) forKey:kCIInputAngleKey];
        [f setValue:@(12.0) forKey:kCIInputRadiusKey]; [f setValue:@(20.0) forKey:@"inputCompression"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_270_ci_mod_transition", rt, W, H);
    }
    // 271. MPSImageLaplacianPyramid (multi-level pyramid!)
    {
        MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:YES];
        pd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> pyr = [dev newTextureWithDescriptor:pd];
        MPSImageLaplacianPyramid *lp = [[MPSImageLaplacianPyramid alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [lp encodeToCommandBuffer:cb sourceTexture:src destinationTexture:pyr];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:pyr sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                  toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_271_mps_laplacian_pyramid", rt, W, H);
    }
    // 272. Metal 2D bit-manipulation + fmod + rotate + absdiff edge cases (incl. clz(0), ctz(0))
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
            @"using namespace metal;\n"
            @"struct VOut { float4 pos [[position]]; float2 uv; };\n"
            @"vertex VOut v17_q(uint vid [[vertex_id]]) {\n"
            @"    const float2 pts[6]={{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
            @"    const float2 uvs[6]={{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
            @"    VOut o; o.pos=float4(pts[vid],0,1); o.uv=uvs[vid]; return o;\n"
            @"}\n"
            @"fragment float4 f17_bitops(VOut in [[stage_in]]) {\n"
            @"    uint x = uint(in.uv.x * 64.0), y = uint(in.uv.y * 64.0);\n"
            @"    uint v = (x == 0u && y == 0u) ? 0u : ((x * 2654435761u) ^ (y * 2246822519u));\n"
            @"    uint a = clz(v) + ctz(v);\n"
            @"    uint b = popcount(reverse_bits(v));\n"
            @"    uint c = extract_bits(rotate(v, 7u), 4u, 8u);\n"
            @"    uint d = insert_bits(c, b, 2u, 4u);\n"
            @"    float fm = fmod(float(x) * 0.058 + float(y) * 0.036 + 0.013, 0.85);\n"
            @"    uint ad = absdiff(x, y);\n"
            @"    return float4(float(a & 63u) / 64.0, float((d + ad) & 255u) / 255.0, clamp(fm, 0.0, 1.0), 1.0);\n"
            @"}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *rpd0 = [MTLRenderPipelineDescriptor new];
        rpd0.vertexFunction = [lib newFunctionWithName:@"v17_q"];
        rpd0.fragmentFunction = [lib newFunctionWithName:@"f17_bitops"];
        rpd0.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:rpd0 error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_272_metal_bitops_fmod_rotate", rt, W, H);
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave18_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5r: 2D Tile/Generators/MPS Wave 18 (10 cases: app2d_273..282) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 273..277. CoreImage symmetry tile warps
    const char *tileNames[5] = {
        "CIFourfoldReflectedTile", "CIEightfoldReflectedTile", "CISixfoldRotatedTile",
        "CIGlideReflectedTile", "CIParallelogramTile"
    };
    const char *tileOut[5] = {
        "app2d_273_ci_fourfold_reflected_tile", "app2d_274_ci_eightfold_reflected_tile",
        "app2d_275_ci_sixfold_rotated_tile", "app2d_276_ci_glide_reflected_tile",
        "app2d_277_ci_parallelogram_tile"
    };
    for (int i = 0; i < 5; ++i) {
        CIFilter *f = [CIFilter filterWithName:[NSString stringWithUTF8String:tileNames[i]]];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:@(0.35) forKey:kCIInputAngleKey];
        [f setValue:@(22.0) forKey:kCIInputWidthKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, tileOut[i], rt, W, H);
    }
    // 278. CIAffineTile
    {
        CIFilter *f = [CIFilter filterWithName:@"CIAffineTile"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        NSAffineTransform *at = [NSAffineTransform transform];
        [at scaleBy:0.45]; [at rotateByDegrees:18.0];
        [f setValue:at forKey:kCIInputTransformKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_278_ci_affine_tile", rt, W, H);
    }
    // 279. CIStarShineGenerator
    {
        CIFilter *f = [CIFilter filterWithName:@"CIStarShineGenerator"];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:[CIColor colorWithRed:1.0 green:0.85 blue:0.4 alpha:1.0] forKey:kCIInputColorKey];
        [f setValue:@(14.0) forKey:kCIInputRadiusKey];
        [f setValue:@(12.0) forKey:@"inputCrossScale"];
        [f setValue:@(0.5) forKey:@"inputCrossAngle"];
        [f setValue:@(-1.5) forKey:@"inputCrossOpacity"];
        [f setValue:@(2.0) forKey:@"inputCrossWidth"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_279_ci_star_shine_generator", rt, W, H);
    }
    // 280. CILenticularHaloGenerator
    {
        CIFilter *f = [CIFilter filterWithName:@"CILenticularHaloGenerator"];
        [f setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [f setValue:[CIColor colorWithRed:1.0 green:0.9 blue:0.8 alpha:1.0] forKey:kCIInputColorKey];
        [f setValue:@(16.0) forKey:@"inputHaloRadius"];
        [f setValue:@(10.0) forKey:@"inputHaloWidth"];
        [f setValue:@(0.7) forKey:@"inputHaloOverlap"];
        [f setValue:@(0.5) forKey:@"inputStriationStrength"];
        [f setValue:@(1.0) forKey:@"inputStriationContrast"];
        [f setValue:@(0.25) forKey:kCIInputTimeKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_280_ci_lenticular_halo_generator", rt, W, H);
    }
    // 281. CICheckerboardGenerator + CIStripesGenerator + CIOverlayBlendMode
    {
        CIFilter *ck = [CIFilter filterWithName:@"CICheckerboardGenerator"];
        [ck setValue:[CIVector vectorWithX:0 Y:0] forKey:kCIInputCenterKey];
        [ck setValue:[CIColor colorWithRed:0.9 green:0.3 blue:0.2 alpha:1.0] forKey:@"inputColor0"];
        [ck setValue:[CIColor colorWithRed:0.15 green:0.2 blue:0.35 alpha:1.0] forKey:@"inputColor1"];
        [ck setValue:@(12.0) forKey:kCIInputWidthKey]; [ck setValue:@(0.9) forKey:kCIInputSharpnessKey];
        CIFilter *st = [CIFilter filterWithName:@"CIStripesGenerator"];
        [st setValue:[CIVector vectorWithX:0 Y:0] forKey:kCIInputCenterKey];
        [st setValue:[CIColor colorWithRed:0.2 green:0.85 blue:0.95 alpha:1.0] forKey:@"inputColor0"];
        [st setValue:[CIColor colorWithRed:0.1 green:0.1 blue:0.15 alpha:1.0] forKey:@"inputColor1"];
        [st setValue:@(10.0) forKey:kCIInputWidthKey]; [st setValue:@(0.85) forKey:kCIInputSharpnessKey];
        CIFilter *ov = [CIFilter filterWithName:@"CIOverlayBlendMode"];
        [ov setValue:st.outputImage forKey:kCIInputImageKey]; [ov setValue:ck.outputImage forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[ov.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_281_ci_checker_stripes_overlay", rt, W, H);
    }
    // 282. MPSImageIntegral (2D summed-area table prefix-sum compute kernel!)
    {
        MTLTextureDescriptor *fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:W height:H mipmapped:NO];
        fd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> sat = [dev newTextureWithDescriptor:fd];
        MPSImageIntegral *integ = [[MPSImageIntegral alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [integ encodeToCommandBuffer:cb sourceTexture:src destinationTexture:sat];
        [cb commit]; [cb waitUntilCompleted];
        float *satPx = (float *)calloc(W * H * 4, sizeof(float));
        [sat getBytes:satPx bytesPerRow:W * 16 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        uint8_t outPx[64 * 64 * 4];
        float norm = 1.0f / (float)(W * H);
        for (NSUInteger i = 0; i < W * H; ++i) {
            for (int c = 0; c < 3; ++c) {
                float v = fminf(1.0f, fmaxf(0.0f, satPx[i*4 + c] * norm));
                outPx[i*4 + c] = (uint8_t)(v * 255.0f + 0.5f);
            }
            outPx[i*4 + 3] = 255;
        }
        free(satPx);
        write_raw(out_dir, "app2d_282_mps_image_integral_sat", outPx, sizeof(outPx), "u8x4");
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave19_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5s: 2D Reductions/Color/MPS Wave 19 (10 cases: app2d_283..292) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 283. CIColorClamp + CIColorPolynomial
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIColorPolynomial"];
        [f1 setValue:ciIn forKey:kCIInputImageKey];
        [f1 setValue:[CIVector vectorWithX:0.05 Y:0.8 Z:0.2 W:-0.1] forKey:@"inputRedCoefficients"];
        [f1 setValue:[CIVector vectorWithX:0.0  Y:1.1 Z:-0.15 W:0.05] forKey:@"inputGreenCoefficients"];
        [f1 setValue:[CIVector vectorWithX:0.1  Y:0.7 Z:0.25 W:-0.05] forKey:@"inputBlueCoefficients"];
        CIFilter *f2 = [CIFilter filterWithName:@"CIColorClamp"];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        [f2 setValue:[CIVector vectorWithX:0.1 Y:0.1 Z:0.1 W:1.0] forKey:@"inputMinComponents"];
        [f2 setValue:[CIVector vectorWithX:0.9 Y:0.9 Z:0.9 W:1.0] forKey:@"inputMaxComponents"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_283_ci_color_poly_clamp", rt, W, H);
    }
    // 284. CIColorCrossPolynomial
    {
        CGFloat rC[10] = {0.7, 0.2, 0.1, 0.1, -0.05, 0.05, 0.0, 0.0, 0.0, 0.05};
        CGFloat gC[10] = {0.1, 0.8, 0.1, -0.05, 0.1, 0.0, 0.05, 0.0, 0.0, 0.02};
        CGFloat bC[10] = {0.1, 0.1, 0.75, 0.0, 0.0, 0.1, -0.05, 0.05, 0.0, 0.05};
        CIFilter *f = [CIFilter filterWithName:@"CIColorCrossPolynomial"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithValues:rC count:10] forKey:@"inputRedCoefficients"];
        [f setValue:[CIVector vectorWithValues:gC count:10] forKey:@"inputGreenCoefficients"];
        [f setValue:[CIVector vectorWithValues:bC count:10] forKey:@"inputBlueCoefficients"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_284_ci_color_cross_poly", rt, W, H);
    }
    // 285. CIFalseColor + CIMaskToAlpha
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIFalseColor"];
        [f1 setValue:ciIn forKey:kCIInputImageKey];
        [f1 setValue:[CIColor colorWithRed:0.1 green:0.05 blue:0.35 alpha:1.0] forKey:@"inputColor0"];
        [f1 setValue:[CIColor colorWithRed:1.0 green:0.85 blue:0.3 alpha:1.0] forKey:@"inputColor1"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f1.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_285_ci_false_color", rt, W, H);
    }
    // 286. CIMaximumComponent + CIMinimumComponent
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIMaximumComponent"]; [f1 setValue:ciIn forKey:kCIInputImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIMinimumComponent"]; [f2 setValue:ciIn forKey:kCIInputImageKey];
        CIFilter *diff = [CIFilter filterWithName:@"CIDifferenceBlendMode"];
        [diff setValue:f1.outputImage forKey:kCIInputImageKey]; [diff setValue:f2.outputImage forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[diff.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_286_ci_max_min_component_diff", rt, W, H);
    }
    // 287. CIAreaAverage + CIAreaMaximum (CoreImage GPU reductions!)
    {
        CIFilter *avg = [CIFilter filterWithName:@"CIAreaAverage"];
        [avg setValue:ciIn forKey:kCIInputImageKey]; [avg setValue:[CIVector vectorWithCGRect:r64] forKey:kCIInputExtentKey];
        id<MTLTexture> t1 = make_rgba8_tex(dev, 1, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:avg.outputImage toMTLTexture:t1 commandBuffer:cb bounds:CGRectMake(0,0,1,1) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t px1[4], vis[64*64*4];
        [t1 getBytes:px1 bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
        for (int i = 0; i < 64*64; ++i) memcpy(vis + i*4, px1, 4);
        write_raw(out_dir, "app2d_287_ci_area_average", vis, sizeof(vis), "u8x4");
    }
    // 288. CIRowAverage + CIColumnAverage
    {
        CIFilter *ra = [CIFilter filterWithName:@"CIRowAverage"];
        [ra setValue:ciIn forKey:kCIInputImageKey]; [ra setValue:[CIVector vectorWithCGRect:r64] forKey:kCIInputExtentKey];
        CIImage *stretched = [ra.outputImage imageByApplyingTransform:CGAffineTransformMakeScale(1.0, 64.0)];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[stretched imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_288_ci_row_average", rt, W, H);
    }
    // 289. CILinearToSRGBToneCurve + CISRGBToneCurveToLinear
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CILinearToSRGBToneCurve"]; [f1 setValue:ciIn forKey:kCIInputImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f1.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_289_ci_linear_to_srgb_curve", rt, W, H);
    }
    // 290. MPSImageErode custom 5x5 structuring element
    {
        float weights[25];
        for (int y = 0; y < 5; ++y)
            for (int x = 0; x < 5; ++x)
                weights[y*5+x] = (abs(x-2) + abs(y-2) <= 2) ? 0.0f : 0.2f;
        MPSImageErode *er = [[MPSImageErode alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5 values:weights];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [er encodeToCommandBuffer:cb sourceTexture:src destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_290_mps_image_erode_custom", rt, W, H);
    }
    // 291. MPSImageThresholdToZero + MPSImageThresholdToZeroInverse
    {
        MPSImageThresholdToZero *t1 = [[MPSImageThresholdToZero alloc] initWithDevice:dev thresholdValue:0.25f linearGrayColorTransform:NULL];
        MPSImageThresholdToZeroInverse *t2 = [[MPSImageThresholdToZeroInverse alloc] initWithDevice:dev thresholdValue:0.85f linearGrayColorTransform:NULL];
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [t1 encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [t2 encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_291_mps_threshold_to_zero_band", rt, W, H);
    }
    // 292. MPSImageStatisticsMinAndMax (2x1 min/max reduction!)
    {
        MPSImageStatisticsMinAndMax *mm = [[MPSImageStatisticsMinAndMax alloc] initWithDevice:dev];
        id<MTLTexture> statT = make_rgba8_tex(dev, 2, 1, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [mm encodeToCommandBuffer:cb sourceTexture:src destinationTexture:statT];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t s8[8], vis[64*64*4];
        [statT getBytes:s8 bytesPerRow:8 fromRegion:MTLRegionMake2D(0,0,2,1) mipmapLevel:0];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
                memcpy(vis + (y*64+x)*4, (x < 32) ? s8 : (s8 + 4), 4);
        write_raw(out_dir, "app2d_292_mps_statistics_min_max", vis, sizeof(vis), "u8x4");
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave20_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5t: 2D CoreImage Wave 20 (10 cases: app2d_293..302) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CIImage *ciAlt = [CIImage imageWithColor:[CIColor colorWithRed:0.3 green:0.75 blue:0.45 alpha:1.0]];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 293. CIExposureAdjust + CIGammaAdjust + CIVibrance + CIWhitePointAdjust
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIExposureAdjust"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:@(0.4) forKey:kCIInputEVKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIGammaAdjust"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:@(1.3) forKey:@"inputPower"];
        CIFilter *f3 = [CIFilter filterWithName:@"CIVibrance"]; [f3 setValue:f2.outputImage forKey:kCIInputImageKey]; [f3 setValue:@(0.6) forKey:@"inputAmount"];
        CIFilter *f4 = [CIFilter filterWithName:@"CIWhitePointAdjust"]; [f4 setValue:f3.outputImage forKey:kCIInputImageKey];
        [f4 setValue:[CIColor colorWithRed:0.95 green:0.92 blue:0.85 alpha:1.0] forKey:kCIInputColorKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f4.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_293_ci_exposure_gamma_vibrance_wp", rt, W, H);
    }
    // 294. CIPhotoEffectInstant + CIPhotoEffectProcess + CIPhotoEffectTransfer
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIPhotoEffectInstant"]; [f1 setValue:ciIn forKey:kCIInputImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CIPhotoEffectTransfer"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_294_ci_photo_instant_transfer", rt, W, H);
    }
    // 295. CISpotColor
    {
        CIFilter *f = [CIFilter filterWithName:@"CISpotColor"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[CIColor colorWithRed:0.9 green:0.2 blue:0.2 alpha:1.0] forKey:@"inputCenterColor1"];
        [f setValue:[CIColor colorWithRed:0.2 green:0.9 blue:0.8 alpha:1.0] forKey:@"inputReplacementColor1"];
        [f setValue:@(0.35) forKey:@"inputCloseness1"]; [f setValue:@(0.8) forKey:@"inputContrast1"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_295_ci_spot_color", rt, W, H);
    }
    // 296. CIStraightenFilter + CILanczosScaleTransform
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIStraightenFilter"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:@(0.25) forKey:kCIInputAngleKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CILanczosScaleTransform"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:@(0.85) forKey:kCIInputScaleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_296_ci_straighten_lanczos", rt, W, H);
    }
    // 297. CIBicubicScaleTransform
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBicubicScaleTransform"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:@(1.25) forKey:kCIInputScaleKey];
        [f setValue:@(0.0) forKey:@"inputB"]; [f setValue:@(0.5) forKey:@"inputC"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_297_ci_bicubic_scale_transform", rt, W, H);
    }
    // 298. CIBokehBlur
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBokehBlur"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:@(6.0) forKey:kCIInputRadiusKey];
        [f setValue:@(0.6) forKey:@"inputRingAmount"]; [f setValue:@(0.2) forKey:@"inputRingSize"]; [f setValue:@(0.5) forKey:@"inputSoftness"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_298_ci_bokeh_blur", rt, W, H);
    }
    // 299. CIMorphologyGradient
    {
        CIFilter *f = [CIFilter filterWithName:@"CIMorphologyGradient"];
        [f setValue:ciIn forKey:kCIInputImageKey]; [f setValue:@(3.0) forKey:kCIInputRadiusKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_299_ci_morphology_gradient", rt, W, H);
    }
    // 300. CIMorphologyRectangleMinimum + CIMorphologyRectangleMaximum
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIMorphologyRectangleMinimum"];
        [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:@(5.0) forKey:kCIInputWidthKey]; [f1 setValue:@(3.0) forKey:@"inputHeight"];
        CIFilter *f2 = [CIFilter filterWithName:@"CIMorphologyRectangleMaximum"];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:@(3.0) forKey:kCIInputWidthKey]; [f2 setValue:@(5.0) forKey:@"inputHeight"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_300_ci_morphology_rect_min_max", rt, W, H);
    }
    // 301. CIColorInvert + CISRGBToneCurveToLinear
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIColorInvert"]; [f1 setValue:ciIn forKey:kCIInputImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CISRGBToneCurveToLinear"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_301_ci_invert_srgb_to_linear", rt, W, H);
    }
    // 302. CIExclusionBlendMode + CISubtractBlendMode + CILightenBlendMode
    {
        CIFilter *f1 = [CIFilter filterWithName:@"CIExclusionBlendMode"]; [f1 setValue:ciIn forKey:kCIInputImageKey]; [f1 setValue:[ciAlt imageByCroppingToRect:r64] forKey:kCIInputBackgroundImageKey];
        CIFilter *f2 = [CIFilter filterWithName:@"CILightenBlendMode"]; [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:ciIn forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_302_ci_exclusion_lighten_blend", rt, W, H);
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave21_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5u: 2D Metal Engine & Frameworks Wave 21 (10 cases: app2d_303..312) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; float4 col; };\n"
        @"vertex VOut v21_quad(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6]={{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6]={{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos=float4(pts[vid],0.5,1); o.uv=uvs[vid]; o.col=float4(1); return o;\n"
        @"}\n"
        // 303: Two triangles (left CCW front, right CW back) for separate front/back stencil ref
        @"vertex VOut v21_two_tris(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6]={{-0.85,-0.75},{-0.05,-0.75},{-0.45,0.75}, {0.05,-0.75},{0.45,0.75},{0.85,-0.75}};\n"
        @"    VOut o; o.pos=float4(pts[vid],0.5,1); o.uv=pts[vid]*0.5+0.5; o.col=float4(1); return o;\n"
        @"}\n"
        @"fragment float4 f21_const(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n"
        // 304: Fragment [[depth(any)]] intersecting 2D discs
        @"struct DOut { float4 col [[color(0)]]; float depth [[depth(any)]]; };\n"
        @"fragment DOut f21_depth_disc(VOut in [[stage_in]], constant float4 &params [[buffer(0)]]) {\n"
        @"    float2 d = in.uv - params.xy;\n"
        @"    float r = length(d);\n"
        @"    if (r > 0.38) discard_fragment();\n"
        @"    DOut o;\n"
        @"    o.depth = clamp(0.2 + r * params.z + params.w, 0.01, 0.99);\n"
        @"    o.col = float4(params.x, params.y, 1.0 - r * 2.0, 1.0);\n"
        @"    return o;\n"
        @"}\n"
        // 305: Indexed U32 + baseVertex + baseInstance
        @"vertex VOut v21_idx_bv_bi(const device float2 *pts [[buffer(0)]], const device float4 *cols [[buffer(1)]],\n"
        @"                          uint vid [[vertex_id]], uint iid [[instance_id]]) {\n"
        @"    VOut o; o.pos = float4(pts[vid] + float2(float(iid - 2u) * 0.45 - 0.22, 0.0), 0.5, 1.0);\n"
        @"    o.uv = float2(0); o.col = cols[iid]; return o;\n"
        @"}\n"
        @"fragment float4 f21_vcol(VOut in [[stage_in]]) { return in.col; }\n"
        // 306: Indirect compute dispatch
        @"kernel void k21_indirect(texture2d<float, access::write> outT [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
        @"    if (gid.x >= 64u || gid.y >= 64u) return;\n"
        @"    float2 uv = float2(gid) / 63.0;\n"
        @"    outT.write(float4(uv.x, 1.0 - uv.y, 0.5 + 0.4 * sin(uv.x * 10.0), 1.0), gid);\n"
        @"}\n"
        // 307: texture_buffer<float, access::read>
        @"fragment float4 f21_texbuf(VOut in [[stage_in]], texture_buffer<float, access::read> tb [[texture(0)]]) {\n"
        @"    uint idx = min(uint(in.uv.x * 16.0), 15u);\n"
        @"    float4 c = tb.read(idx);\n"
        @"    return float4(c.rgb * (0.4 + 0.6 * in.uv.y), 1.0);\n"
        @"}\n"
        // 308: Alpha-to-coverage 5 exact 4x-MSAA steps (avoids HW-specific sub-step dither)
        @"fragment float4 f21_a2c(VOut in [[stage_in]]) {\n"
        @"    float a = floor(clamp(in.uv.x, 0.0, 0.999) * 5.0) * 0.25;\n"
        @"    return float4(0.95, 0.45, 0.15, a);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) { fprintf(stderr, "[real_diff] 2d21 compile failed: %s\n", err.localizedDescription.UTF8String); return; }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v21_quad"];

    // 303. Depth32Float_Stencil8 + separate front/back stencil reference values
    {
        MTLTextureDescriptor *dsd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:NO];
        dsd.usage = MTLTextureUsageRenderTarget; dsd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsd];

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"v21_two_tris"]; pd1.fragmentFunction = [lib newFunctionWithName:@"f21_const"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd1.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        pd1.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; pd1.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> psoMask = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = vQuad; pd2.fragmentFunction = [lib newFunctionWithName:@"f21_const"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd2.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8; pd2.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> psoFill = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        MTLDepthStencilDescriptor *dsW = [MTLDepthStencilDescriptor new];
        dsW.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways; dsW.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dsW.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;  dsW.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dssW = [dev newDepthStencilStateWithDescriptor:dsW];

        MTLDepthStencilDescriptor *dsR = [MTLDepthStencilDescriptor new];
        dsR.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual; dsR.backFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        id<MTLDepthStencilState> dssR = [dev newDepthStencilStateWithDescriptor:dsR];

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.1, 0.16, 1.0);
        rpd.depthAttachment.texture = dsTex; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = dsTex; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.clearStencil = 0; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;

        float cF[4] = {0.95f, 0.35f, 0.2f, 1.0f}, cB[4] = {0.2f, 0.85f, 0.95f, 1.0f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setCullMode:MTLCullModeNone]; [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setRenderPipelineState:psoMask]; [enc setDepthStencilState:dssW];
        [enc setStencilFrontReferenceValue:2 backReferenceValue:5];
        [enc setFragmentBytes:cF length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setRenderPipelineState:psoFill]; [enc setDepthStencilState:dssR];
        [enc setStencilReferenceValue:2]; [enc setFragmentBytes:cF length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:5]; [enc setFragmentBytes:cB length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_303_metal_sep_front_back_stencil_ref", rt, W, H);
    }

    // 304. Fragment [[depth(any)]] intersecting 2D discs
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dTex = [dev newTextureWithDescriptor:dd];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f21_depth_disc"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.depthAttachment.texture = dTex; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        float p1[4] = {0.38f, 0.5f, 1.4f, 0.0f}, p2[4] = {0.62f, 0.5f, -1.0f, 0.55f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        [enc setFragmentBytes:p1 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setFragmentBytes:p2 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_304_metal_frag_depth_any_discs", rt, W, H);
    }

    // 305. Indexed UInt32 + baseVertex=4 + baseInstance=2
    {
        float pts[16] = {0,0, 0,0, 0,0, 0,0, -0.18f,-0.45f, 0.18f,-0.45f, -0.18f,0.45f, 0.18f,0.45f};
        uint32_t idxs[6] = {0, 1, 2, 2, 1, 3};
        float cols[16] = {0,0,0,1, 0,0,0,1, 0.95f,0.3f,0.2f,1.0f, 0.2f,0.85f,0.45f,1.0f};
        id<MTLBuffer> bP = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bI = [dev newBufferWithBytes:idxs length:sizeof(idxs) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"v21_idx_bv_bi"]; pd.fragmentFunction = [lib newFunctionWithName:@"f21_vcol"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:bP offset:0 atIndex:0]; [enc setVertexBuffer:bC offset:0 atIndex:1];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32
                       indexBuffer:bI indexBufferOffset:0 instanceCount:2 baseVertex:4 baseInstance:2];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_305_metal_indexed_u32_bv_bi", rt, W, H);
    }

    // 306. Indirect compute dispatch (dispatchThreadgroupsWithIndirectBuffer:)
    {
        MTLDispatchThreadgroupsIndirectArguments args = {8, 8, 1};
        id<MTLBuffer> ind = [dev newBufferWithBytes:&args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k21_indirect"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:0 threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_306_metal_compute_indirect_dispatch", rt, W, H);
    }

    // 307. texture_buffer<float, access::read> backed by MTLBuffer
    {
        uint8_t pal[16 * 4];
        for (int i = 0; i < 16; ++i) { pal[i*4+0]=(uint8_t)(i*17); pal[i*4+1]=(uint8_t)(255-i*14); pal[i*4+2]=(uint8_t)((i*41)&255); pal[i*4+3]=255; }
        id<MTLBuffer> buf = [dev newBufferWithBytes:pal length:sizeof(pal) options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureTypeTextureBuffer; td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 16; td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tb = [buf newTextureWithDescriptor:td offset:0 bytesPerRow:sizeof(pal)];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f21_texbuf"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:tb atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_307_metal_texture_buffer_1d", rt, W, H);
    }

    // 308. 4x MSAA alphaToCoverageEnabled
    {
        MTLTextureDescriptor *msd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        msd.textureType = MTLTextureType2DMultisample; msd.sampleCount = 4;
        msd.usage = MTLTextureUsageRenderTarget; msd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:msd];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f21_a2c"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = 4; pd.alphaToCoverageEnabled = YES;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = msTex; rpd.colorAttachments[0].resolveTexture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.15, 0.25, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_308_metal_msaa4x_alpha_to_coverage", rt, W, H);
    }

    // 309. MPSImageConversion sRGB -> Display P3 color space
    {
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGColorSpaceRef p3 = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        CGColorConversionInfoRef cci = CGColorConversionInfoCreate(srgb, p3);
        MPSImageConversion *conv = [[MPSImageConversion alloc] initWithDevice:dev srcAlpha:MPSAlphaTypeNonPremultiplied destAlpha:MPSAlphaTypeNonPremultiplied backgroundColor:NULL conversionInfo:cci];
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [conv encodeToCommandBuffer:cb sourceTexture:src destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_309_mps_srgb_to_display_p3", rt, W, H);
        CFRelease(cci); CGColorSpaceRelease(p3); CGColorSpaceRelease(srgb);
    }

    // 310. SpriteKit SKLabelNode + SKShapeNode stroked rounded rect
    {
        id<MTLTexture> skRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(128, 128)];
        scene.backgroundColor = [NSColor colorWithSRGBRed:0.1 green:0.12 blue:0.18 alpha:1.0];
        SKShapeNode *box = [SKShapeNode shapeNodeWithRectOfSize:CGSizeMake(100, 60) cornerRadius:12];
        box.position = CGPointMake(64, 64);
        box.fillColor = [NSColor colorWithSRGBRed:0.2 green:0.35 blue:0.65 alpha:1.0];
        box.strokeColor = [NSColor colorWithSRGBRed:0.95 green:0.8 blue:0.25 alpha:1.0];
        box.lineWidth = 4.0;
        [scene addChild:box];
        SKLabelNode *lbl = [SKLabelNode labelNodeWithText:@"HI 2D"];
        lbl.fontName = @"Helvetica-Bold"; lbl.fontSize = 22;
        lbl.fontColor = [NSColor whiteColor];
        lbl.verticalAlignmentMode = SKLabelVerticalAlignmentModeCenter;
        lbl.position = CGPointMake(64, 64);
        [scene addChild:lbl];
        SKRenderer *skr = [SKRenderer rendererWithDevice:dev];
        skr.scene = scene; [skr updateAtTime:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = skRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        [skr renderWithViewport:CGRectMake(0, 0, 128, 128) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "sk_14_label_and_shape_stroke", skRT, 128, 128);
    }

    // 311. QuartzCore CALayer masked by horizontal CAGradientLayer (scroll-view fade!)
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.1, 0.12, 0.18, 1.0);
        CALayer *content = [CALayer layer];
        content.frame = CGRectMake(12, 24, 104, 80);
        content.backgroundColor = CGColorCreateGenericRGB(0.95, 0.45, 0.2, 1.0);
        CAGradientLayer *mask = [CAGradientLayer layer];
        mask.frame = content.bounds;
        mask.startPoint = CGPointMake(0.0, 0.5); mask.endPoint = CGPointMake(1.0, 0.5);
        mask.colors = @[
            (__bridge id)CGColorCreateGenericRGB(0, 0, 0, 0.0),
            (__bridge id)CGColorCreateGenericRGB(0, 0, 0, 1.0),
            (__bridge id)CGColorCreateGenericRGB(0, 0, 0, 1.0),
            (__bridge id)CGColorCreateGenericRGB(0, 0, 0, 0.0)
        ];
        mask.locations = @[@0.0, @0.25, @0.75, @1.0];
        content.mask = mask;
        [root addSublayer:content];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_311_ca_gradient_edge_fade_mask", caRT, 128, 128);
    }

    // 312. CoreImage CIAztecCodeGenerator
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CIFilter *f = [CIFilter filterWithName:@"CIAztecCodeGenerator"];
        [f setValue:[@"VMIA-METAL-2D" dataUsingEncoding:NSUTF8StringEncoding] forKey:@"inputMessage"];
        CIImage *sc = [f.outputImage imageByApplyingTransform:CGAffineTransformMakeScale(3.0, 3.0)];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[sc imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_312_ci_aztec_code_generator", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave22_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5v: 2D CoreImage Compositing & Transitions Wave 22 (10 cases: app2d_313..322) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    fill_test_pattern(src, W, H);
    id<MTLTexture> bgTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
    {
        uint8_t px[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                uint8_t *p = px + (y*64+x)*4;
                int inC = ((x - 32)*(x - 32) + (y - 32)*(y - 32)) < 24*24;
                p[0] = (uint8_t)(240 - x * 3); p[1] = (uint8_t)(40 + y * 3); p[2] = 180; p[3] = inC ? 220 : 80;
            }
        [bgTex replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 withBytes:px bytesPerRow:64*4];
    }
    CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CIImage *ciA = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CIImage *ciB = [[CIImage alloc] initWithMTLTexture:bgTex options:@{kCIImageColorSpace: (__bridge id)srgb}];
    CGRect r64 = CGRectMake(0, 0, 64, 64);

    // 313..319. Porter-Duff & Photoshop blend chains
    const char *pairs[7][3] = {
        {"CISourceAtopCompositing", "CISourceInCompositing",   "app2d_313_ci_porter_duff_atop_in"},
        {"CIMinimumCompositing",    "CIMaximumCompositing",    "app2d_314_ci_min_max_compositing"},
        {"CIMultiplyCompositing",   "CIAdditionCompositing",   "app2d_315_ci_mul_add_compositing"},
        {"CILinearDodgeBlendMode",  "CILinearBurnBlendMode",   "app2d_316_ci_linear_dodge_burn"},
        {"CIDivideBlendMode",       "CISubtractBlendMode",     "app2d_317_ci_divide_subtract_blend"},
        {"CIColorBlendMode",        "CISaturationBlendMode",   "app2d_318_ci_color_saturation_blend"},
        {"CIDarkenBlendMode",       "CIDifferenceBlendMode",   "app2d_319_ci_darken_difference_blend"},
    };
    for (int i = 0; i < 7; ++i) {
        CIFilter *f1 = [CIFilter filterWithName:[NSString stringWithUTF8String:pairs[i][0]]];
        [f1 setValue:ciA forKey:kCIInputImageKey]; [f1 setValue:ciB forKey:kCIInputBackgroundImageKey];
        CIFilter *f2 = [CIFilter filterWithName:[NSString stringWithUTF8String:pairs[i][1]]];
        [f2 setValue:f1.outputImage forKey:kCIInputImageKey]; [f2 setValue:ciA forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f2.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, pairs[i][2], rt, W, H);
    }
    // 320. CISwipeTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CISwipeTransition"];
        [f setValue:ciA forKey:kCIInputImageKey]; [f setValue:ciB forKey:kCIInputTargetImageKey];
        [f setValue:[CIVector vectorWithCGRect:r64] forKey:kCIInputExtentKey];
        [f setValue:@(0.45) forKey:kCIInputTimeKey]; [f setValue:@(0.5) forKey:kCIInputAngleKey]; [f setValue:@(16.0) forKey:kCIInputWidthKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_320_ci_swipe_transition", rt, W, H);
    }
    // 321. CIBarsSwipeTransition
    {
        CIFilter *f = [CIFilter filterWithName:@"CIBarsSwipeTransition"];
        [f setValue:ciA forKey:kCIInputImageKey]; [f setValue:ciB forKey:kCIInputTargetImageKey];
        [f setValue:@(0.45) forKey:kCIInputTimeKey]; [f setValue:@(1.2) forKey:kCIInputAngleKey];
        [f setValue:@(10.0) forKey:kCIInputWidthKey]; [f setValue:@(3.0) forKey:@"inputBarOffset"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_321_ci_bars_swipe_transition", rt, W, H);
    }
    // 322. CIDisintegrateWithMaskTransition
    {
        CIFilter *grad = [CIFilter filterWithName:@"CILinearGradient"];
        [grad setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputPoint0"];
        [grad setValue:[CIVector vectorWithX:64 Y:64] forKey:@"inputPoint1"];
        [grad setValue:[CIColor colorWithRed:0 green:0 blue:0 alpha:1] forKey:@"inputColor0"];
        [grad setValue:[CIColor colorWithRed:1 green:1 blue:1 alpha:1] forKey:@"inputColor1"];
        CIFilter *f = [CIFilter filterWithName:@"CIDisintegrateWithMaskTransition"];
        [f setValue:ciA forKey:kCIInputImageKey]; [f setValue:ciB forKey:kCIInputTargetImageKey];
        [f setValue:[grad.outputImage imageByCroppingToRect:r64] forKey:kCIInputMaskImageKey];
        [f setValue:@(0.5) forKey:kCIInputTimeKey]; [f setValue:@(4.0) forKey:@"inputShadowRadius"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:r64] toMTLTexture:rt commandBuffer:cb bounds:r64 colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_322_ci_disintegrate_mask_transition", rt, W, H);
    }

    CGColorSpaceRelease(srgb);
}

static void run_2d_app_wave23_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5w: 2D Metal Math/CFG/MultiPass & CA/MPS/CI Wave 23 (10 cases: app2d_323..332) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    NSString *msl =
        @"#include <metal_stdlib>\n"
        @"using namespace metal;\n"
        @"struct VOut { float4 pos [[position]]; float2 uv; };\n"
        @"vertex VOut v23_q(uint vid [[vertex_id]]) {\n"
        @"    const float2 pts[6]={{-1,-1},{1,-1},{-1,1},{-1,1},{1,-1},{1,1}};\n"
        @"    const float2 uvs[6]={{0,1},{1,1},{0,0},{0,0},{1,1},{1,0}};\n"
        @"    VOut o; o.pos=float4(pts[vid],0,1); o.uv=uvs[vid]; return o;\n"
        @"}\n"
        // 323: Trig/hyperbolic/exp/log/pow/rsqrt/smoothstep
        @"fragment float4 f23_math(VOut in [[stage_in]]) {\n"
        @"    float x = in.uv.x * 0.8 + 0.1, y = in.uv.y * 0.8 + 0.1;\n"
        @"    float a = 0.5 + 0.25 * sin(x * 6.0) * cos(y * 5.0) + 0.15 * tanh(x - y);\n"
        @"    float b = clamp(log2(exp2(x * 1.5)) * 0.4 + log10(exp10(y * 0.5)) * 0.6, 0.0, 1.0);\n"
        @"    float c = clamp(smoothstep(0.15, 0.85, pow(x, 1.4)) * rsqrt(1.0 + y * y), 0.0, 1.0);\n"
        @"    return float4(clamp(a,0.0,1.0), b, c, 1.0);\n"
        @"}\n"
        // 324: float2x2, float3x3, float4x4 + transpose
        @"fragment float4 f23_mats(VOut in [[stage_in]]) {\n"
        @"    float2x2 m2 = float2x2(float2(0.8, 0.6), float2(-0.6, 0.8));\n"
        @"    float2 p2 = transpose(m2) * (in.uv - 0.5) + 0.5;\n"
        @"    float3x3 m3 = float3x3(float3(0.7,0.2,0.1), float3(0.1,0.75,0.15), float3(0.2,0.05,0.75));\n"
        @"    float3 c3 = m3 * float3(clamp(p2.x,0.0,1.0), clamp(p2.y,0.0,1.0), 0.5);\n"
        @"    float4x4 m4 = float4x4(float4(0.9,0,0,0), float4(0,0.9,0,0), float4(0,0,0.9,0), float4(0.05,0.05,0.05,1));\n"
        @"    return clamp(m4 * float4(c3, 1.0), 0.0, 1.0);\n"
        @"}\n"
        // 325: Multi-case switch + loop with break/continue
        @"fragment float4 f23_cfg(VOut in [[stage_in]]) {\n"
        @"    uint band = min(uint(in.uv.x * 5.0), 4u);\n"
        @"    float3 col = float3(0.1);\n"
        @"    switch (band) {\n"
        @"        case 0u: col = float3(0.9, 0.25, 0.2); break;\n"
        @"        case 1u: col = float3(0.25, 0.85, 0.35); break;\n"
        @"        case 2u: col = float3(0.2, 0.45, 0.95); break;\n"
        @"        case 3u: col = float3(0.95, 0.8, 0.2); break;\n"
        @"        default: col = float3(0.8, 0.3, 0.9); break;\n"
        @"    }\n"
        @"    float acc = 0.0;\n"
        @"    for (int i = 0; i < 8; ++i) {\n"
        @"        if (i == 2) continue;\n"
        @"        acc += 0.12;\n"
        @"        if (float(i) > in.uv.y * 7.0) break;\n"
        @"    }\n"
        @"    return float4(clamp(col * (0.3 + acc), 0.0, 1.0), 1.0);\n"
        @"}\n"
        // 326: Nested struct SSBO with non-256B offset (48 bytes)
        @"struct Style { float4 c0; float4 c1; float w; float pad0; float pad1; float pad2; };\n"
        @"fragment float4 f23_ssbo_off(VOut in [[stage_in]], device const Style &st [[buffer(0)]]) {\n"
        @"    return mix(st.c0, st.c1, clamp(in.uv.x * st.w + in.uv.y * (1.0 - st.w), 0.0, 1.0));\n"
        @"}\n"
        // 327: Multi-pass chain helper
        @"fragment float4 f23_pass(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], constant float4 &k [[buffer(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::linear, min_filter::linear, address::clamp_to_edge);\n"
        @"    float4 c = t.sample(s, in.uv);\n"
        @"    return float4(clamp(c.rgb * k.x + k.yzw, 0.0, 1.0), 1.0);\n"
        @"}\n"
        // 328: Compute RGBA16Float -> RG16Float
        @"kernel void k23_f16_to_rg16f(texture2d<float, access::read> inT [[texture(0)]],\n"
        @"                             texture2d<float, access::write> outT [[texture(1)]],\n"
        @"                             uint2 gid [[thread_position_in_grid]]) {\n"
        @"    if (gid.x >= 64u || gid.y >= 64u) return;\n"
        @"    float4 c = inT.read(gid);\n"
        @"    outT.write(float4(c.r * 0.6 + c.b * 0.4, c.g, 0.0, 1.0), gid);\n"
        @"}\n"
        @"fragment float4 f23_vis_rg16f(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
        @"    constexpr sampler s(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);\n"
        @"    float2 rg = t.sample(s, in.uv).rg;\n"
        @"    return float4(rg.x, rg.y, 1.0 - 0.5 * (rg.x + rg.y), 1.0);\n"
        @"}\n";

    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
    if (!lib) { fprintf(stderr, "[real_diff] 2d23 compile failed: %s\n", err.localizedDescription.UTF8String); return; }
    id<MTLFunction> vQuad = [lib newFunctionWithName:@"v23_q"];

    // 323..325. Simple full-screen quad shaders
    const char *fnames[3] = {"f23_math", "f23_mats", "f23_cfg"};
    const char *onames[3] = {"app2d_323_metal_trig_exp_log_math", "app2d_324_metal_mat2_mat3_mat4", "app2d_325_metal_switch_and_loops"};
    for (int i = 0; i < 3; ++i) {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:[NSString stringWithUTF8String:fnames[i]]];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, onames[i], rt, W, H);
    }

    // 326. Nested struct SSBO with setFragmentBufferOffset:48
    {
        float data[32] = {0}; // 128 bytes; Style #1 at byte offset 48 (float index 12)
        data[12]=0.95f; data[13]=0.2f;  data[14]=0.3f;  data[15]=1.0f;
        data[16]=0.15f; data[17]=0.85f; data[18]=0.95f; data[19]=1.0f;
        data[20]=0.65f;
        id<MTLBuffer> b = [dev newBufferWithBytes:data length:sizeof(data) options:MTLResourceStorageModeShared];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f23_ssbo_off"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentBuffer:b offset:0 atIndex:0]; [enc setFragmentBufferOffset:48 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_326_metal_ssbo_frag_offset48", rt, W, H);
    }

    // 327. 4 chained render passes in one MTLCommandBuffer (ping-pong + LoadActionLoad)
    {
        id<MTLTexture> tA = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> tB = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        fill_test_pattern(tA, W, H);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f23_pass"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float k1[4]={0.8f, 0.1f, 0.05f, 0.0f}, k2[4]={0.9f, 0.0f, 0.08f, 0.12f}, k3[4]={1.05f, 0.02f, 0.02f, 0.02f};
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int p = 0; p < 3; ++p) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = (p == 0) ? tB : ((p == 1) ? tA : rt);
            rpd.colorAttachments[0].loadAction = (p == 1) ? MTLLoadActionLoad : MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso];
            [enc setFragmentTexture:(p == 0 ? tA : (p == 1 ? tB : tA)) atIndex:0];
            [enc setFragmentBytes:(p == 0 ? k1 : (p == 1 ? k2 : k3)) length:16 atIndex:0];
            if (p == 1) { MTLScissorRect sc = {16, 16, 32, 32}; [enc setScissorRect:sc]; }
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_327_metal_multipass_pingpong_load", rt, W, H);
    }

    // 328. Compute RGBA16Float -> RG16Float -> fragment vis
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
        d1.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float width:W height:H mipmapped:NO];
        d2.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tF16 = [dev newTextureWithDescriptor:d1], tRG16 = [dev newTextureWithDescriptor:d2];
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        MPSImageConversion *toF16 = [[MPSImageConversion alloc] initWithDevice:dev srcAlpha:MPSAlphaTypeNonPremultiplied destAlpha:MPSAlphaTypeNonPremultiplied backgroundColor:NULL conversionInfo:NULL];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k23_f16_to_rg16f"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = vQuad; pd.fragmentFunction = [lib newFunctionWithName:@"f23_vis_rg16f"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [toF16 encodeToCommandBuffer:cb sourceTexture:src destinationTexture:tF16];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:tF16 atIndex:0]; [ce setTexture:tRG16 atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rpd];
        [re setRenderPipelineState:pso]; [re setFragmentTexture:tRG16 atIndex:0];
        [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [re endEncoding]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_328_metal_compute_rgba16f_to_rg16f", rt, W, H);
    }

    // 329. QuartzCore negative scale flip + rotation + shadow
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.12, 0.14, 0.2, 1.0);
        CAGradientLayer *g = [CAGradientLayer layer];
        g.frame = CGRectMake(28, 28, 72, 72);
        g.cornerRadius = 14;
        g.colors = @[(__bridge id)CGColorCreateGenericRGB(0.95, 0.3, 0.2, 1), (__bridge id)CGColorCreateGenericRGB(0.2, 0.8, 0.95, 1)];
        CATransform3D t = CATransform3DMakeScale(-1.0, -1.0, 1.0);
        t = CATransform3DRotate(t, 0.45, 0, 0, 1);
        g.transform = t;
        g.shadowOpacity = 0.65f; g.shadowRadius = 6.0; g.shadowOffset = CGSizeMake(4, -4);
        [root addSublayer:g];
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_329_ca_neg_scale_flip_rotate_shadow", caRT, 128, 128);
    }

    // 330. QuartzCore CAShapeLayer kCAFillRuleEvenOdd vs kCAFillRuleNonZero
    {
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = CGColorCreateGenericRGB(0.08, 0.1, 0.15, 1.0);
        for (int side = 0; side < 2; ++side) {
            CAShapeLayer *sh = [CAShapeLayer layer];
            sh.frame = CGRectMake(side * 64, 0, 64, 128);
            CGMutablePathRef p = CGPathCreateMutable();
            CGPathAddEllipseInRect(p, NULL, CGRectMake(8, 36, 48, 48));
            CGPathAddEllipseInRect(p, NULL, CGRectMake(20, 48, 24, 24));
            sh.path = p;
            sh.fillRule = (side == 0) ? kCAFillRuleEvenOdd : kCAFillRuleNonZero;
            sh.fillColor = (side == 0) ? CGColorCreateGenericRGB(0.95, 0.55, 0.2, 1) : CGColorCreateGenericRGB(0.25, 0.8, 0.95, 1);
            [root addSublayer:sh];
            CGPathRelease(p);
        }
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0 timeStamp:NULL]; [ren addUpdateRect:ren.bounds]; [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_330_ca_shape_evenodd_vs_nonzero", caRT, 128, 128);
    }

    // 331. MPSImageGaussianPyramid mip level 2 readback
    {
        MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        pd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> pyr = [dev newTextureWithDescriptor:pd];
        fill_test_pattern(pyr, 64, 64);
        MPSImageGaussianPyramid *gp = [[MPSImageGaussianPyramid alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [gp encodeToCommandBuffer:cb inPlaceTexture:&pyr fallbackCopyAllocator:nil];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t m2[16*16*4], vis[64*64*4];
        [pyr getBytes:m2 bytesPerRow:16*4 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:2];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
                memcpy(vis + (y*64+x)*4, m2 + ((y/4)*16 + (x/4))*4, 4);
        write_raw(out_dir, "app2d_331_mps_gaussian_pyramid_mip2", vis, sizeof(vis), "u8x4");
    }

    // 332. CoreImage CIPerspectiveCorrection (inverse homography deskew!)
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *f = [CIFilter filterWithName:@"CIPerspectiveCorrection"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:[CIVector vectorWithX:10 Y:56] forKey:@"inputTopLeft"];
        [f setValue:[CIVector vectorWithX:54 Y:58] forKey:@"inputTopRight"];
        [f setValue:[CIVector vectorWithX:58 Y:8]  forKey:@"inputBottomRight"];
        [f setValue:[CIVector vectorWithX:6  Y:12] forKey:@"inputBottomLeft"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[f.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_332_ci_perspective_correction", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave24_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5x: 2D Textures(3D/1D/BC/Array), BlendColor, PrimRestart, Blit, Atomics & CI Wave 24 (10 cases: app2d_333..342) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 333. 3D Texture LUT (8x8x8 RGBA8Unorm) with trilinear sampling (photo/video 3D LUT grading)
    {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = MTLTextureType3D;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = 8; td.height = 8; td.depth = 8;
        td.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut = [dev newTextureWithDescriptor:td];
        uint8_t data[8 * 8 * 8 * 4];
        for (int z = 0; z < 8; ++z)
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    int i = ((z * 8 + y) * 8 + x) * 4;
                    // Stylized warm-teal 3D LUT transform
                    float r = x / 7.0f, g = y / 7.0f, b = z / 7.0f;
                    float nr = fminf(1.0f, r * 0.85f + b * 0.25f);
                    float ng = fminf(1.0f, g * 0.90f + r * 0.10f);
                    float nb = fminf(1.0f, b * 0.70f + (1.0f - r) * 0.30f);
                    data[i+0] = (uint8_t)(nr * 255.0f + 0.5f);
                    data[i+1] = (uint8_t)(ng * 255.0f + 0.5f);
                    data[i+2] = (uint8_t)(nb * 255.0f + 0.5f);
                    data[i+3] = 255;
                }
        [lut replaceRegion:MTLRegionMake3D(0, 0, 0, 8, 8, 8) mipmapLevel:0 slice:0
                 withBytes:data bytesPerRow:8 * 4 bytesPerImage:8 * 8 * 4];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture3d<float> lut [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
             "  float3 rgb = float3(in.uv.x, in.uv.y, 0.5 + 0.4 * sin(in.uv.x * 6.0 + in.uv.y * 4.0));\n"
             "  float3 coord = (rgb * 7.0 + 0.5) / 8.0;\n"
             "  return float4(lut.sample(s, coord).rgb, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:lut atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_333_metal_3d_lut_trilinear", rt, W, H);
    }

    // 334. 1D Texture + 1D Texture Array (transfer ramp + palette bank)
    {
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor new];
        td1.textureType = MTLTextureType1D;
        td1.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td1.width = 32;
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1d = [dev newTextureWithDescriptor:td1];
        uint8_t ramp[32 * 4];
        for (int x = 0; x < 32; ++x) {
            ramp[x*4+0] = (uint8_t)(x * 8);
            ramp[x*4+1] = (uint8_t)(255 - x * 8);
            ramp[x*4+2] = (uint8_t)((x < 16 ? x * 16 : (31 - x) * 16));
            ramp[x*4+3] = 255;
        }
        [t1d replaceRegion:MTLRegionMake1D(0, 32) mipmapLevel:0 withBytes:ramp bytesPerRow:0];

        MTLTextureDescriptor *td1a = [MTLTextureDescriptor new];
        td1a.textureType = MTLTextureType1DArray;
        td1a.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td1a.width = 32;
        td1a.arrayLength = 4;
        td1a.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1da = [dev newTextureWithDescriptor:td1a];
        for (NSUInteger s = 0; s < 4; ++s) {
            uint8_t row[32 * 4];
            for (int x = 0; x < 32; ++x) {
                row[x*4+0] = (uint8_t)((s == 0 || s == 3) ? x * 8 : 40);
                row[x*4+1] = (uint8_t)((s == 1 || s == 3) ? x * 8 : 60);
                row[x*4+2] = (uint8_t)((s == 2 || s == 3) ? x * 8 : 80);
                row[x*4+3] = 255;
            }
            [t1da replaceRegion:MTLRegionMake1D(0, 32) mipmapLevel:0 slice:s withBytes:row bytesPerRow:0 bytesPerImage:0];
        }
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture1d<float> t1 [[texture(0)]], texture1d_array<float> ta [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
             "  if (in.uv.y < 0.25) return t1.sample(s, in.uv.x);\n"
             "  uint slice = min(3u, uint((in.uv.y - 0.25) / 0.75 * 4.0));\n"
             "  return ta.sample(s, in.uv.x, slice);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:t1d atIndex:0];
        [enc setFragmentTexture:t1da atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_334_metal_1d_and_1darray_lut", rt, W, H);
    }

    // 335. BC1_RGBA + BC3_RGBA compressed 2D sprite atlas textures
    {
        MTLTextureDescriptor *td1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA width:16 height:16 mipmapped:NO];
        td1.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc1 = [dev newTextureWithDescriptor:td1];
        uint8_t bc1Data[4 * 4 * 8];
        for (int by = 0; by < 4; ++by) {
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *blk = bc1Data + (by * 4 + bx) * 8;
                // c0 > c1 (4-color opaque mode), RGB565 endpoints
                uint16_t c0 = (uint16_t)(((bx * 8 + 7) << 11) | ((by * 16 + 15) << 5) | 28);
                uint16_t c1 = (uint16_t)((4 << 11) | (8 << 5) | 3);
                if (c0 <= c1) { uint16_t t = c0; c0 = c1 + 1; c1 = t; }
                blk[0] = c0 & 0xFF; blk[1] = c0 >> 8;
                blk[2] = c1 & 0xFF; blk[3] = c1 >> 8;
                blk[4] = 0xE4; blk[5] = 0xB1; blk[6] = 0x4E; blk[7] = 0x1B;
            }
        }
        [bc1 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:bc1Data bytesPerRow:4 * 8];

        MTLTextureDescriptor *td3 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC3_RGBA width:16 height:16 mipmapped:NO];
        td3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc3 = [dev newTextureWithDescriptor:td3];
        uint8_t bc3Data[4 * 4 * 16];
        for (int by = 0; by < 4; ++by) {
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *blk = bc3Data + (by * 4 + bx) * 16;
                // Alpha block: a0=240, a1=40, varied 3-bit indices
                blk[0] = 240; blk[1] = 40;
                blk[2] = 0x24; blk[3] = 0x92; blk[4] = 0x49;
                blk[5] = 0xDB; blk[6] = 0x6D; blk[7] = 0xB6;
                // Color block (same as BC1)
                uint16_t c0 = (uint16_t)((31 << 11) | ((bx * 16 + 10) << 5) | (by * 8 + 4));
                uint16_t c1 = (uint16_t)((2 << 11) | (10 << 5) | 25);
                blk[8]  = c0 & 0xFF; blk[9]  = c0 >> 8;
                blk[10] = c1 & 0xFF; blk[11] = c1 >> 8;
                blk[12] = 0x1B; blk[13] = 0x4E; blk[14] = 0xB1; blk[15] = 0xE4;
            }
        }
        [bc3 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:bc3Data bytesPerRow:4 * 16];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t1 [[texture(0)]], texture2d<float> t3 [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  if (in.uv.x < 0.5) return t1.sample(s, float2(in.uv.x * 2.0, in.uv.y));\n"
             "  float4 c = t3.sample(s, float2((in.uv.x - 0.5) * 2.0, in.uv.y));\n"
             "  return float4(mix(float3(0.1, 0.1, 0.15), c.rgb, c.a), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:bc1 atIndex:0];
        [enc setFragmentTexture:bc3 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_335_metal_bc1_bc3_compressed_2d", rt, W, H);
    }

    // 336. setBlendColorRed:green:blue:alpha: with BlendColor / OneMinusBlendColor / BlendAlpha
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) {\n"
             "  return float4(col.r * in.uv.x, col.g * in.uv.y, col.b, col.a);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.colorAttachments[0].blendingEnabled = YES;
        pd1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor;
        pd1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        pd1.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorBlendAlpha;
        pd1.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusBlendAlpha;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.2, 0.4, 0.8, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso1];
        [enc setBlendColorRed:0.75f green:0.35f blue:0.60f alpha:0.80f];
        float c1[4] = {1.0f, 0.9f, 0.2f, 0.9f};
        [enc setFragmentBytes:c1 length:sizeof(c1) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // Second draw with updated blend color in same encoder
        [enc setBlendColorRed:0.25f green:0.50f blue:0.30f alpha:1.0f];
        float c2[4] = {0.2f, 1.0f, 0.8f, 1.0f};
        [enc setFragmentBytes:c2 length:sizeof(c2) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_336_metal_blend_color_constant", rt, W, H);
    }

    // 337. Indexed TriangleStrip with UInt16 0xFFFF primitive restart (3 disconnected 2D ribbons)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VIn { float2 pos; float4 col; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(const device VIn *v [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(v[vid].pos, 0, 1); o.col = v[vid].col; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        struct { float x, y, pad0, pad1, r, g, b, a; } verts[12] = {
            // Strip 0 (top bar, red-yellow)
            {-0.85f,  0.80f, 0, 0, 1, 0.2f, 0.1f, 1}, {-0.85f,  0.40f, 0, 0, 1, 0.2f, 0.1f, 1},
            { 0.85f,  0.80f, 0, 0, 1, 0.9f, 0.1f, 1}, { 0.85f,  0.40f, 0, 0, 1, 0.9f, 0.1f, 1},
            // Strip 1 (middle bar, green-cyan)
            {-0.70f,  0.15f, 0, 0, 0.1f, 0.9f, 0.3f, 1}, {-0.70f, -0.15f, 0, 0, 0.1f, 0.9f, 0.3f, 1},
            { 0.70f,  0.15f, 0, 0, 0.1f, 0.8f, 0.9f, 1}, { 0.70f, -0.15f, 0, 0, 0.1f, 0.8f, 0.9f, 1},
            // Strip 2 (bottom bar, blue-magenta)
            {-0.85f, -0.40f, 0, 0, 0.2f, 0.3f, 1, 1}, {-0.85f, -0.80f, 0, 0, 0.2f, 0.3f, 1, 1},
            { 0.85f, -0.40f, 0, 0, 0.9f, 0.2f, 1, 1}, { 0.85f, -0.80f, 0, 0, 0.9f, 0.2f, 1, 1},
        };
        uint16_t idx[14] = { 0,1,2,3, 0xFFFF, 4,5,6,7, 0xFFFF, 8,9,10,11 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:14 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_337_metal_prim_restart_u16_strip", rt, W, H);
    }

    // 338. Blit fillBuffer + copyFromBuffer + copyFromBuffer:toTexture with offset=64 & padded stride=320
    {
        const NSUInteger stride = 320; // 64*4 = 256 + 64 bytes padding
        const NSUInteger offset = 64;
        id<MTLBuffer> srcBuf = [dev newBufferWithLength:offset + stride * H options:MTLResourceStorageModeShared];
        id<MTLBuffer> midBuf = [dev newBufferWithLength:offset + stride * H options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)srcBuf.contents;
        memset(p, 0xCC, offset + stride * H);
        for (NSUInteger y = 0; y < H; ++y) {
            uint8_t *row = p + offset + y * stride;
            for (NSUInteger x = 0; x < W; ++x) {
                row[x*4+0] = (uint8_t)(x * 4);
                row[x*4+1] = (uint8_t)(y * 4);
                row[x*4+2] = (uint8_t)(((x ^ y) & 15) * 16);
                row[x*4+3] = 255;
            }
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit fillBuffer:midBuf range:NSMakeRange(0, offset + stride * H) value:0x22];
        [blit copyFromBuffer:srcBuf sourceOffset:offset toBuffer:midBuf destinationOffset:offset size:stride * H];
        // Overwrite a middle band of midBuf with fillBuffer to verify ordering
        [blit fillBuffer:midBuf range:NSMakeRange(offset + 28 * stride, 8 * stride) value:0xAA];
        [blit copyFromBuffer:midBuf sourceOffset:offset sourceBytesPerRow:stride sourceBytesPerImage:stride * H
                  sourceSize:MTLSizeMake(W, H, 1) toTexture:rt destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_338_metal_blit_buf_to_tex_padded", rt, W, H);
    }

    // 339. Compute atomic_fetch_add_explicit 64-bin luminance histogram + bar visualization
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        id<MTLBuffer> bins = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(bins.contents, 0, 64 * sizeof(uint32_t));
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void hist_build(texture2d<float, access::read> src [[texture(0)]],\n"
             "                       device atomic_uint *bins [[buffer(0)]],\n"
             "                       uint2 gid [[thread_position_in_grid]]) {\n"
             "  if (gid.x >= 64 || gid.y >= 64) return;\n"
             "  float4 c = src.read(gid);\n"
             "  float lum = clamp(dot(c.rgb, float3(0.299, 0.587, 0.114)), 0.0, 0.999);\n"
             "  uint b = uint(lum * 64.0);\n"
             "  atomic_fetch_add_explicit(&bins[b], 1u, memory_order_relaxed);\n"
             "}\n"
             "kernel void hist_vis(device const uint *bins [[buffer(0)]],\n"
             "                     texture2d<float, access::write> dst [[texture(0)]],\n"
             "                     uint2 gid [[thread_position_in_grid]]) {\n"
             "  if (gid.x >= 64 || gid.y >= 64) return;\n"
             "  uint h = min(64u, bins[gid.x] / 3u);\n"
             "  bool on = (63u - gid.y) < h;\n"
             "  float4 col = on ? float4(float(gid.x) / 63.0, 0.85, 1.0 - float(gid.x) / 63.0, 1.0) : float4(0.08, 0.08, 0.12, 1.0);\n"
             "  dst.write(col, gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"hist_build"] error:&err];
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"hist_vis"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps1];
        [ce setTexture:src atIndex:0];
        [ce setBuffer:bins offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce setComputePipelineState:cps2];
        [ce setBuffer:bins offset:0 atIndex:0];
        [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_339_metal_compute_atomic_histogram", rt, W, H);
    }

    // 340. Render to 3 slices of MTLTextureType2DArray + composite all 3 slices
    {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        ad.textureType = MTLTextureType2DArray;
        ad.arrayLength = 3;
        ad.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arrTex = [dev newTextureWithDescriptor:ad];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_fill(VOut in [[stage_in]], constant uint &slice [[buffer(0)]]) {\n"
             "  if (slice == 0) return float4(in.uv.x, 0.2, 0.1, 1.0);\n"
             "  if (slice == 1) return float4(0.1, in.uv.y, 0.2, 1.0);\n"
             "  return float4(0.2, 0.1, 1.0 - 0.5*(in.uv.x + in.uv.y), 1.0);\n"
             "}\n"
             "fragment float4 fs_comp(VOut in [[stage_in]], texture2d_array<float> arr [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
             "  float4 a = arr.sample(s, in.uv, 0);\n"
             "  float4 b = arr.sample(s, in.uv, 1);\n"
             "  float4 c = arr.sample(s, in.uv, 2);\n"
             "  return float4(a.r, b.g, c.b, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_fill"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_comp"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (uint32_t s = 0; s < 3; ++s) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = arrTex;
            rpd.colorAttachments[0].slice = s;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso1];
            [enc setFragmentBytes:&s length:sizeof(s) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso2];
            [enc setFragmentTexture:arrTex atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_340_metal_render_2darray_slices", rt, W, H);
    }

    // 341. CoreImage CIColorCube (real Apple CoreImage 3D LUT filter)
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        const int dim = 8;
        float cube[8 * 8 * 8 * 4];
        for (int b = 0; b < dim; ++b)
            for (int g = 0; g < dim; ++g)
                for (int r = 0; r < dim; ++r) {
                    int i = ((b * dim + g) * dim + r) * 4;
                    float rf = r / 7.0f, gf = g / 7.0f, bf = b / 7.0f;
                    cube[i+0] = fminf(1.0f, rf * 0.7f + gf * 0.35f);
                    cube[i+1] = fminf(1.0f, gf * 0.6f + bf * 0.45f);
                    cube[i+2] = fminf(1.0f, bf * 0.75f + rf * 0.25f);
                    cube[i+3] = 1.0f;
                }
        NSData *cubeData = [NSData dataWithBytes:cube length:sizeof(cube)];
        CIFilter *f = [CIFilter filterWithName:@"CIColorCube"];
        [f setValue:ciIn forKey:kCIInputImageKey];
        [f setValue:@(dim) forKey:@"inputCubeDimension"];
        [f setValue:cubeData forKey:@"inputCubeData"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:f.outputImage toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_341_ci_color_cube_3d_lut", rt, W, H);
        CGColorSpaceRelease(srgb);
    }

    // 342. CoreImage CIKaleidoscope -> CIBloom multi-pass chain
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *k = [CIFilter filterWithName:@"CIKaleidoscope"];
        [k setValue:[ciIn imageByClampingToExtent] forKey:kCIInputImageKey];
        [k setValue:@6 forKey:@"inputCount"];
        [k setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [k setValue:@0.4 forKey:kCIInputAngleKey];
        CIFilter *bl = [CIFilter filterWithName:@"CIBloom"];
        [bl setValue:[k.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [bl setValue:@4.0 forKey:kCIInputRadiusKey];
        [bl setValue:@0.8 forKey:kCIInputIntensityKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[bl.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_342_ci_kaleidoscope_bloom", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave25_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5y: 2D BC4/BC5, TG Shared Blur, Stencil Wrap, Indirect Draw/Dispatch, DepthBias, ColorMask, CA/MPS/CI Wave 25 (10 cases: app2d_343..352) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 343. BC4_RUnorm (alpha mask) + BC5_RGUnorm (2D bump/normal map) compressed textures
    {
        MTLTextureDescriptor *td4 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC4_RUnorm width:16 height:16 mipmapped:NO];
        td4.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc4 = [dev newTextureWithDescriptor:td4];
        uint8_t d4[4 * 4 * 8];
        for (int by = 0; by < 4; ++by)
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *b = d4 + (by * 4 + bx) * 8;
                b[0] = (uint8_t)(200 + bx * 16); b[1] = (uint8_t)(20 + by * 20);
                b[2] = 0x24; b[3] = 0x92; b[4] = 0x49; b[5] = 0xDB; b[6] = 0x6D; b[7] = 0xB6;
            }
        [bc4 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:d4 bytesPerRow:4 * 8];

        MTLTextureDescriptor *td5 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC5_RGUnorm width:16 height:16 mipmapped:NO];
        td5.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc5 = [dev newTextureWithDescriptor:td5];
        uint8_t d5[4 * 4 * 16];
        for (int by = 0; by < 4; ++by)
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *b = d5 + (by * 4 + bx) * 16;
                b[0] = (uint8_t)(180 + bx * 20); b[1] = 40;
                b[2] = 0x49; b[3] = 0x92; b[4] = 0x24; b[5] = 0xB6; b[6] = 0x6D; b[7] = 0xDB;
                b[8] = (uint8_t)(160 + by * 25); b[9] = 30;
                b[10] = 0xDB; b[11] = 0x6D; b[12] = 0xB6; b[13] = 0x24; b[14] = 0x92; b[15] = 0x49;
            }
        [bc5 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:d5 bytesPerRow:4 * 16];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t4 [[texture(0)]], texture2d<float> t5 [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  float m = t4.sample(s, in.uv).r;\n"
             "  float2 rg = t5.sample(s, in.uv).rg;\n"
             "  return float4(rg.x, rg.y, m, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:bc4 atIndex:0];
        [enc setFragmentTexture:bc5 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_343_metal_bc4_bc5_normal_and_mask", rt, W, H);
    }

    // 344. Compute threadgroup shared memory tiled 3x3 box blur with halo + threadgroup_barrier
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void tg_blur(texture2d<float, access::read> src [[texture(0)]],\n"
             "                    texture2d<float, access::write> dst [[texture(1)]],\n"
             "                    uint2 gid [[thread_position_in_grid]],\n"
             "                    uint2 tid [[thread_position_in_threadgroup]],\n"
             "                    uint2 tg_id [[threadgroup_position_in_grid]]) {\n"
             "  threadgroup float4 tile[10][10];\n"
             "  int2 base = int2(tg_id * 8) - int2(1, 1);\n"
             "  // Each thread loads 1-2 texels to fill 10x10 halo tile\n"
             "  for (int dy = int(tid.y); dy < 10; dy += 8) {\n"
             "    for (int dx = int(tid.x); dx < 10; dx += 8) {\n"
             "      int2 p = clamp(base + int2(dx, dy), int2(0), int2(63));\n"
             "      tile[dy][dx] = src.read(uint2(p));\n"
             "    }\n"
             "  }\n"
             "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "  float4 acc = float4(0.0);\n"
             "  for (int oy = 0; oy < 3; ++oy)\n"
             "    for (int ox = 0; ox < 3; ++ox)\n"
             "      acc += tile[tid.y + oy][tid.x + ox];\n"
             "  dst.write(float4((acc / 9.0).rgb, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"tg_blur"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:src atIndex:0];
        [ce setTexture:rt atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_344_metal_compute_tg_shared_blur", rt, W, H);
    }

    // 345. Two-sided stencil IncrementWrap / DecrementWrap winding-number 2D path fill
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:W height:H mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget;
        sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> sten = [dev newTextureWithDescriptor:sd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs_tri(const device float2 *pts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(pts[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs_col(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pdMask = [MTLRenderPipelineDescriptor new];
        pdMask.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
        pdMask.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
        pdMask.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdMask.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        pdMask.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> psoMask = [dev newRenderPipelineStateWithDescriptor:pdMask error:&err];

        MTLRenderPipelineDescriptor *pdFill = [MTLRenderPipelineDescriptor new];
        pdFill.vertexFunction = [lib newFunctionWithName:@"vs_tri"];
        pdFill.fragmentFunction = [lib newFunctionWithName:@"fs_col"];
        pdFill.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pdFill.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> psoFill = [dev newRenderPipelineStateWithDescriptor:pdFill error:&err];

        MTLDepthStencilDescriptor *dsdMask = [MTLDepthStencilDescriptor new];
        dsdMask.frontFaceStencil = [MTLStencilDescriptor new];
        dsdMask.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsdMask.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationIncrementWrap;
        dsdMask.backFaceStencil = [MTLStencilDescriptor new];
        dsdMask.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dsdMask.backFaceStencil.depthStencilPassOperation = MTLStencilOperationDecrementWrap;
        id<MTLDepthStencilState> dssMask = [dev newDepthStencilStateWithDescriptor:dsdMask];

        MTLDepthStencilDescriptor *dsdFill = [MTLDepthStencilDescriptor new];
        dsdFill.frontFaceStencil = [MTLStencilDescriptor new];
        dsdFill.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionNotEqual;
        dsdFill.backFaceStencil = dsdFill.frontFaceStencil;
        id<MTLDepthStencilState> dssFill = [dev newDepthStencilStateWithDescriptor:dsdFill];

        // Outer quad (CCW, front) + inner hole quad (CW, back) -> stencil = 1 in ring, 0 in hole!
        float tris[12][2] = {
            // Outer CCW
            {-0.75f, -0.75f}, { 0.75f, -0.75f}, { 0.75f,  0.75f},
            {-0.75f, -0.75f}, { 0.75f,  0.75f}, {-0.75f,  0.75f},
            // Inner CW (reversed winding -> back face -> DecrementWrap!)
            {-0.35f, -0.35f}, { 0.35f,  0.35f}, { 0.35f, -0.35f},
            {-0.35f, -0.35f}, {-0.35f,  0.35f}, { 0.35f,  0.35f},
        };
        float full[6][2] = {
            {-1,-1},{1,-1},{1,1}, {-1,-1},{1,1},{-1,1}
        };
        id<MTLBuffer> vbMask = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbFull = [dev newBufferWithBytes:full length:sizeof(full) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.12, 0.2, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.stencilAttachment.texture = sten;
        rpd.stencilAttachment.loadAction = MTLLoadActionClear;
        rpd.stencilAttachment.clearStencil = 0;
        rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc setRenderPipelineState:psoMask];
        [enc setDepthStencilState:dssMask];
        float dummy[4] = {1,1,1,1};
        [enc setVertexBuffer:vbMask offset:0 atIndex:0];
        [enc setFragmentBytes:dummy length:sizeof(dummy) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];

        [enc setRenderPipelineState:psoFill];
        [enc setDepthStencilState:dssFill];
        [enc setStencilReferenceValue:0];
        float gold[4] = {0.95f, 0.72f, 0.18f, 1.0f};
        [enc setVertexBuffer:vbFull offset:0 atIndex:0];
        [enc setFragmentBytes:gold length:sizeof(gold) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_345_metal_stencil_inc_dec_wrap", rt, W, H);
    }

    // 346. Indirect indexed draw with non-zero indirectBufferOffset (20 bytes) + baseVertex + baseInstance
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(const device float2 *pos [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]]) {\n"
             "  float2 off = float2((float(iid) - 1.5) * 0.45, (iid % 2 == 0) ? 0.25 : -0.25);\n"
             "  VOut o; o.pos = float4(pos[vid] * 0.18 + off, 0, 1);\n"
             "  o.col = float4(0.2 + 0.25 * iid, 0.9 - 0.2 * iid, 0.4 + 0.15 * iid, 1.0);\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // 2 dummy verts + 4 quad verts (tested via baseVertex = 2)
        float verts[6][2] = { {0,0},{0,0}, {-1,-1},{1,-1},{1,1},{-1,1} };
        uint32_t idx[6] = { 0,1,2, 0,2,3 };
        // MTLDrawIndexedPrimitivesIndirectArguments = 5 uint32_t (20 bytes)
        MTLDrawIndexedPrimitivesIndirectArguments args[2] = {};
        args[1].indexCount = 6;
        args[1].instanceCount = 3;
        args[1].indexStart = 0;
        args[1].baseVertex = 2;
        args[1].baseInstance = 1;
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ind = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32
                       indexBuffer:ib indexBufferOffset:0
                    indirectBuffer:ind indirectBufferOffset:sizeof(MTLDrawIndexedPrimitivesIndirectArguments)];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_346_metal_indirect_draw_indexed", rt, W, H);
    }

    // 347. Compute indirect dispatch (kernel 1 writes MTLDispatchThreadgroupsIndirectArguments, kernel 2 dispatches from it)
    {
        id<MTLBuffer> ind = [dev newBufferWithLength:sizeof(MTLDispatchThreadgroupsIndirectArguments) * 2 options:MTLResourceStorageModeShared];
        memset(ind.contents, 0, sizeof(MTLDispatchThreadgroupsIndirectArguments) * 2);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void write_ind(device uint *args [[buffer(0)]], uint gid [[thread_position_in_grid]]) {\n"
             "  if (gid == 0) { args[3] = 8; args[4] = 8; args[5] = 1; }\n"
             "}\n"
             "kernel void fill_ind(texture2d<float, access::write> dst [[texture(0)]],\n"
             "                     uint2 gid [[thread_position_in_grid]]) {\n"
             "  float2 uv = float2(gid) / 63.0;\n"
             "  float chk = (((gid.x >> 3) ^ (gid.y >> 3)) & 1) ? 0.85 : 0.25;\n"
             "  dst.write(float4(uv.x, chk, uv.y, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"write_ind"] error:&err];
        id<MTLComputePipelineState> cps2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_ind"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps1];
        [ce setBuffer:ind offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [ce setComputePipelineState:cps2];
        [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroupsWithIndirectBuffer:ind indirectBufferOffset:sizeof(MTLDispatchThreadgroupsIndirectArguments)
                             threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_347_metal_compute_indirect_dispatch", rt, W, H);
    }

    // 348. DepthClipModeClamp + setDepthBias resolving coplanar 2D decals
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depthTex = [dev newTextureWithDescriptor:dd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct Params { float4 rect; float4 col; float z; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(constant Params &p [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  float2 xy = mix(p.rect.xy, p.rect.zw, c[vid]);\n"
             "  VOut o; o.pos = float4(xy, p.z, 1.0); o.col = p.col; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.1, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.depthAttachment.texture = depthTex;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.clearDepth = 1.0;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        [enc setDepthClipMode:MTLDepthClipModeClamp];
        struct { float r[4]; float c[4]; float z; float pad[3]; } p;
        // Base quad at z = 0.5
        p = (typeof(p)){ {-0.8f,-0.8f, 0.8f,0.8f}, {0.2f,0.4f,0.8f,1.0f}, 0.5f, {0,0,0} };
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:&p length:sizeof(p) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Coplanar decal at z = 0.5 with negative depth bias -> wins!
        p = (typeof(p)){ {-0.5f,-0.5f, 0.5f,0.5f}, {0.95f,0.45f,0.15f,1.0f}, 0.5f, {0,0,0} };
        [enc setDepthBias:-4.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:&p length:sizeof(p) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Out-of-range z = -0.5 clamped to 0.0 by DepthClipModeClamp -> visible on top!
        p = (typeof(p)){ {-0.2f,-0.2f, 0.2f,0.2f}, {0.2f,0.95f,0.4f,1.0f}, -0.5f, {0,0,0} };
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f];
        [enc setVertexBytes:&p length:sizeof(p) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_348_metal_depth_clip_clamp_and_bias", rt, W, H);
    }

    // 349. Per-channel MTLColorWriteMask (R, G, B, A drawn in 4 separate pipelines in 1 pass)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &m [[buffer(0)]]) {\n"
             "  return float4(in.uv.x * m.x, in.uv.y * m.y, (1.0 - in.uv.x) * m.z, m.w);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLColorWriteMask masks[4] = { MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue, MTLColorWriteMaskAlpha };
        id<MTLRenderPipelineState> psos[4];
        for (int i = 0; i < 4; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].writeMask = masks[i];
            psos[i] = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.5);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        float vals[4][4] = {
            {0.9f, 0.0f, 0.0f, 0.0f},
            {0.0f, 0.8f, 0.0f, 0.0f},
            {0.0f, 0.0f, 0.7f, 0.0f},
            {0.0f, 0.0f, 0.0f, 1.0f},
        };
        for (int i = 0; i < 4; ++i) {
            [enc setRenderPipelineState:psos[i]];
            [enc setFragmentBytes:vals[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_349_metal_color_write_mask_channels", rt, W, H);
    }

    // 350. QuartzCore CAReplicatorLayer (5 translated/color-shifted instances inside rounded clip)
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.12 blue:0.18 alpha:1.0].CGColor;
        CALayer *clip = [CALayer layer];
        clip.frame = CGRectMake(10, 14, 108, 100);
        clip.cornerRadius = 18.0;
        clip.masksToBounds = YES;
        clip.backgroundColor = [NSColor colorWithSRGBRed:0.16 green:0.20 blue:0.28 alpha:1.0].CGColor;
        CAReplicatorLayer *rep = [CAReplicatorLayer layer];
        rep.frame = clip.bounds;
        rep.instanceCount = 5;
        rep.instanceTransform = CATransform3DMakeTranslation(20.0, 14.0, 0.0);
        rep.instanceRedOffset = -0.15f;
        rep.instanceGreenOffset = 0.12f;
        rep.instanceBlueOffset = 0.15f;
        CALayer *dot = [CALayer layer];
        dot.frame = CGRectMake(6, 10, 22, 22);
        dot.cornerRadius = 6.0;
        dot.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.30 blue:0.20 alpha:1.0].CGColor;
        [rep addSublayer:dot];
        [clip addSublayer:rep];
        [root addSublayer:clip];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_350_ca_replicator_and_mask_rounded", caRT, 128, 128);
    }

    // 351. MPSImageSobel -> MPSImageLaplacian edge pipeline
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        MPSImageSobel *sobel = [[MPSImageSobel alloc] initWithDevice:dev];
        MPSImageLaplacian *lap = [[MPSImageLaplacian alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [sobel encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [lap encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_351_mps_image_sobel_and_laplacian", rt, W, H);
    }

    // 352. CoreImage CIHexagonalPixellate -> CIEdges artistic filter chain
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *hex = [CIFilter filterWithName:@"CIHexagonalPixellate"];
        [hex setValue:[ciIn imageByClampingToExtent] forKey:kCIInputImageKey];
        [hex setValue:@8.0 forKey:kCIInputScaleKey];
        [hex setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        CIFilter *ed = [CIFilter filterWithName:@"CIEdges"];
        [ed setValue:[hex.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [ed setValue:@2.5 forKey:kCIInputIntensityKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[ed.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_352_ci_hexpixellate_edges", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave26_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5z: 2D DepthWrite, PointSprites, ClipDist, CubeMap, MRT4, MSAA4x, IntTex, CA/MPS/CI Wave 26 (10 cases: app2d_353..362) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 353. Fragment [[depth(any)]] override (two intersecting analytical 2D depth domes)
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget;
        dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depthTex = [dev newTextureWithDescriptor:dd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct Params { float2 center; float2 pad; float4 col; };\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "struct FOut { float4 col [[color(0)]]; float depth [[depth(any)]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0.5, 1.0); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment FOut fs(VOut in [[stage_in]], constant Params &p [[buffer(0)]]) {\n"
             "  float d = length(in.uv - p.center);\n"
             "  FOut o;\n"
             "  o.depth = clamp(d, 0.05, 0.95);\n"
             "  o.col = float4(p.col.rgb * (1.0 - d * 0.6), 1.0);\n"
             "  return o;\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.depthAttachment.texture = depthTex;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.clearDepth = 1.0;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        struct { float cx, cy, p0, p1, r, g, b, a; } p1 = { 0.33f, 0.43f, 0, 0, 1.0f, 0.35f, 0.2f, 1.0f };
        struct { float cx, cy, p0, p1, r, g, b, a; } p2 = { 0.68f, 0.59f, 0, 0, 0.2f, 0.75f, 1.0f, 1.0f };
        [enc setFragmentBytes:&p1 length:sizeof(p1) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setFragmentBytes:&p2 length:sizeof(p2) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_353_metal_depth_frag_override", rt, W, H);
    }

    // 354. Point sprites: MTLPrimitiveTypePoint + [[point_size]] + [[point_coord]]
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct Pt { float2 pos; float size; float hue; };\n"
             "struct VOut { float4 pos [[position]]; float psize [[point_size]]; float hue; };\n"
             "vertex VOut vs(const device Pt *pts [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(pts[vid].pos, 0, 1); o.psize = pts[vid].size; o.hue = pts[vid].hue; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], float2 pc [[point_coord]]) {\n"
             "  float2 d = pc - float2(0.5);\n"
             "  float r = length(d) * 2.0;\n"
             "  if (r > 0.913) discard_fragment();\n"
             "  float soft = clamp(1.0 - r, 0.0, 1.0);\n"
             "  return float4(in.hue * soft + 0.1, (1.0 - in.hue) * soft + 0.1, pc.x * soft, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        struct { float x, y, sz, hue; } pts[6] = {
            {-0.625f, -0.50f, 16.0f, 0.1f},
            { 0.000f, -0.50f, 16.0f, 0.3f},
            { 0.625f, -0.50f, 16.0f, 0.5f},
            {-0.625f,  0.50f, 16.0f, 0.7f},
            { 0.000f,  0.50f, 16.0f, 0.85f},
            { 0.625f,  0.50f, 16.0f, 1.0f},
        };
        id<MTLBuffer> pb = [dev newBufferWithBytes:pts length:sizeof(pts) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.06, 0.10, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:pb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_354_metal_point_size_and_coord", rt, W, H);
    }

    // 355. Vertex [[clip_distance]][2] diagonal half-plane UI clip
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut {\n"
             "  float4 pos [[position]];\n"
             "  float2 uv;\n"
             "  float clip_dist [[clip_distance]][2];\n"
             "};\n"
             "struct FIn {\n"
             "  float4 pos [[position]];\n"
             "  float2 uv;\n"
             "};\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[6] = { float2(-0.9,-0.9),float2(0.9,-0.9),float2(0.9,0.9), float2(-0.9,-0.9),float2(0.9,0.9),float2(-0.9,0.9) };\n"
             "  VOut o;\n"
             "  o.pos = float4(p[vid], 0, 1);\n"
             "  o.uv = p[vid] * 0.5 + 0.5;\n"
             "  o.clip_dist[0] = p[vid].x + p[vid].y + 0.55;\n"
             "  o.clip_dist[1] = -p[vid].x + p[vid].y + 0.55;\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs(FIn in [[stage_in]]) {\n"
             "  return float4(in.uv.x, in.uv.y, 0.75, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.08, 0.14, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_355_metal_clip_distance_2d", rt, W, H);
    }

    // 356. CubeMap 6-face upload & spherical reflection preview
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> cube = [dev newTextureWithDescriptor:cd];
        const uint8_t faceCols[6][3] = {
            {230, 60, 60}, {60, 230, 60}, {60, 100, 240},
            {240, 210, 50}, {220, 60, 220}, {50, 220, 220}
        };
        for (NSUInteger f = 0; f < 6; ++f) {
            uint8_t px[16 * 16 * 4];
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 16; ++x) {
                    int i = (y * 16 + x) * 4;
                    float m = 0.5f + 0.5f * ((x + y) / 30.0f);
                    px[i+0] = (uint8_t)(faceCols[f][0] * m);
                    px[i+1] = (uint8_t)(faceCols[f][1] * m);
                    px[i+2] = (uint8_t)(faceCols[f][2] * m);
                    px[i+3] = 255;
                }
            [cube replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:f withBytes:px bytesPerRow:16 * 4 bytesPerImage:16 * 16 * 4];
        }
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texturecube<float> env [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
             "  float phi = (in.uv.x - 0.5) * 6.2831853;\n"
             "  float theta = (in.uv.y - 0.5) * 3.1415926;\n"
             "  float3 dir = float3(cos(theta) * cos(phi), sin(theta), cos(theta) * sin(phi));\n"
             "  return float4(env.sample(s, dir).rgb, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:cube atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_356_metal_cubemap_6face_sample", rt, W, H);
    }

    // 357. MRT 4 mixed-format targets (RGBA8Unorm, RGBA16Float, RG16Unorm, R32Float) + composite
    {
        MTLTextureUsage u = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> t0 = make_rgba8_tex(dev, W, H, u);
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO]; d1.usage = u;
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Unorm width:W height:H mipmapped:NO]; d2.usage = u;
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:W height:H mipmapped:NO]; d3.usage = u;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:d2];
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "struct MRTOut { float4 c0 [[color(0)]]; half4 c1 [[color(1)]]; float2 c2 [[color(2)]]; float c3 [[color(3)]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment MRTOut fs_mrt(VOut in [[stage_in]]) {\n"
             "  MRTOut o;\n"
             "  o.c0 = float4(in.uv.x, 0.2, 0.3, 1.0);\n"
             "  o.c1 = half4(half(in.uv.y * 2.0), half(0.5), half(0.25), half(1.0));\n"
             "  o.c2 = float2(1.0 - in.uv.x, in.uv.y);\n"
             "  o.c3 = 0.25 + 0.75 * sin(in.uv.x * 3.14159) * sin(in.uv.y * 3.14159);\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs_pack(VOut in [[stage_in]],\n"
             "                        texture2d<float> a0 [[texture(0)]], texture2d<float> a1 [[texture(1)]],\n"
             "                        texture2d<float> a2 [[texture(2)]], texture2d<float> a3 [[texture(3)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  float r = a0.sample(s, in.uv).r * 0.5 + a1.sample(s, in.uv).r * 0.25;\n"
             "  float g = a2.sample(s, in.uv).x * 0.6 + a2.sample(s, in.uv).y * 0.4;\n"
             "  float b = a3.sample(s, in.uv).r;\n"
             "  return float4(r, g, b, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_mrt"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd1.colorAttachments[1].pixelFormat = MTLPixelFormatRGBA16Float;
        pd1.colorAttachments[2].pixelFormat = MTLPixelFormatRG16Unorm;
        pd1.colorAttachments[3].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];
        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_pack"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            id<MTLTexture> ts[4] = {t0, t1, t2, t3};
            for (int i = 0; i < 4; ++i) {
                rpd.colorAttachments[i].texture = ts[i];
                rpd.colorAttachments[i].loadAction = MTLLoadActionClear;
                rpd.colorAttachments[i].storeAction = MTLStoreActionStore;
            }
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso2];
            [enc setFragmentTexture:t0 atIndex:0];
            [enc setFragmentTexture:t1 atIndex:1];
            [enc setFragmentTexture:t2 atIndex:2];
            [enc setFragmentTexture:t3 atIndex:3];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_357_metal_mrt_4targets_mixed_fmts", rt, W, H);
    }

    // 358. 4x MSAA resolve + 4x MSAA depth attachment (anti-aliased overlapping 2D diamonds)
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample;
        md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msColor = [dev newTextureWithDescriptor:md];

        MTLTextureDescriptor *mdd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        mdd.textureType = MTLTextureType2DMultisample;
        mdd.sampleCount = 4;
        mdd.usage = MTLTextureUsageRenderTarget;
        mdd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msDepth = [dev newTextureWithDescriptor:mdd];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(const device float4 *v [[buffer(0)]], constant float4 &col [[buffer(1)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = v[vid]; o.col = col; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        pd.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        // Half-pixel shifted axis-aligned quads give identical 2/4 coverage on both Apple & NVIDIA 4x MSAA grids
        float tri1[6][4] = {
            {-0.75f, -0.75f, 0.5f, 1}, {0.75f, -0.75f, 0.5f, 1}, {0.75f, 0.75f, 0.5f, 1},
            {-0.75f, -0.75f, 0.5f, 1}, {0.75f,  0.75f, 0.5f, 1}, {-0.75f, 0.75f, 0.5f, 1},
        };
        float tri2[6][4] = {
            {-0.5f + 1.0f/64.0f, -0.5f + 1.0f/64.0f, 0.3f, 1}, {0.5f - 1.0f/64.0f, -0.5f + 1.0f/64.0f, 0.3f, 1}, {0.5f - 1.0f/64.0f, 0.5f - 1.0f/64.0f, 0.3f, 1},
            {-0.5f + 1.0f/64.0f, -0.5f + 1.0f/64.0f, 0.3f, 1}, {0.5f - 1.0f/64.0f,  0.5f - 1.0f/64.0f, 0.3f, 1}, {-0.5f + 1.0f/64.0f, 0.5f - 1.0f/64.0f, 0.3f, 1},
        };
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:tri1 length:sizeof(tri1) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb2 = [dev newBufferWithBytes:tri2 length:sizeof(tri2) options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = msColor;
        rpd.colorAttachments[0].resolveTexture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        rpd.depthAttachment.texture = msDepth;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.clearDepth = 1.0;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setDepthStencilState:dss];
        float c1[4] = {0.95f, 0.35f, 0.20f, 1.0f};
        float c2[4] = {0.20f, 0.80f, 0.95f, 1.0f};
        [enc setVertexBuffer:vb1 offset:0 atIndex:0];
        [enc setVertexBytes:c1 length:16 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setVertexBuffer:vb2 offset:0 atIndex:0];
        [enc setVertexBytes:c2 length:16 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_358_metal_msaa4x_resolve_and_depth", rt, W, H);
    }

    // 359. Integer textures R32Uint (UI ID map) + RG16Sint (signed 2D offset field)
    {
        MTLTextureDescriptor *du = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:W height:H mipmapped:NO];
        du.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> idTex = [dev newTextureWithDescriptor:du];
        uint32_t ids[64 * 64];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
                ids[y * 64 + x] = (uint32_t)(((x / 8) * 17u + (y / 8) * 31u) & 255u);
        [idTex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:ids bytesPerRow:W * 4];

        MTLTextureDescriptor *di = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Sint width:W height:H mipmapped:NO];
        di.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> offTex = [dev newTextureWithDescriptor:di];
        int16_t offs[64 * 64 * 2];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                offs[(y * 64 + x) * 2 + 0] = (int16_t)((x - 32) * 4);
                offs[(y * 64 + x) * 2 + 1] = (int16_t)((y - 32) * 4);
            }
        [offTex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:offs bytesPerRow:W * 4];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]],\n"
             "                   texture2d<uint> idt [[texture(0)]],\n"
             "                   texture2d<int> offt [[texture(1)]]) {\n"
             "  uint2 p = uint2(in.pos.xy);\n"
             "  uint idv = idt.read(p).r;\n"
             "  int2 ov = offt.read(p).rg;\n"
             "  return float4(float(idv) / 255.0, float(ov.x + 128) / 255.0, float(ov.y + 128) / 255.0, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:idTex atIndex:0];
        [enc setFragmentTexture:offTex atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_359_metal_integer_textures_r32u_rg16i", rt, W, H);
    }

    // 360. QuartzCore CAGradientLayer Radial + Conic side-by-side
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.08 blue:0.12 alpha:1.0].CGColor;
        CAGradientLayer *rad = [CAGradientLayer layer];
        rad.type = kCAGradientLayerRadial;
        rad.frame = CGRectMake(6, 16, 54, 96);
        rad.startPoint = CGPointMake(0.5, 0.5);
        rad.endPoint = CGPointMake(1.0, 1.0);
        rad.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:1.0 green:0.9 blue:0.2 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.9 green:0.2 blue:0.3 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.1 blue:0.4 alpha:1.0].CGColor,
        ];
        rad.cornerRadius = 10.0;
        CAGradientLayer *con = [CAGradientLayer layer];
        con.type = kCAGradientLayerConic;
        con.frame = CGRectMake(68, 16, 54, 96);
        con.startPoint = CGPointMake(0.5, 0.5);
        con.endPoint = CGPointMake(1.0, 0.5);
        con.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:0.1 green:0.8 blue:0.9 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.3 green:0.9 blue:0.3 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.9 green:0.4 blue:0.1 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.1 green:0.8 blue:0.9 alpha:1.0].CGColor,
        ];
        con.cornerRadius = 10.0;
        [root addSublayer:rad];
        [root addSublayer:con];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_360_ca_gradient_radial_and_conic", caRT, 128, 128);
    }

    // 361. MPSImageMedian(3x3) -> MPSImageDilate(3x3)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        MPSImageMedian *med = [[MPSImageMedian alloc] initWithDevice:dev kernelDiameter:3];
        float probe[9] = { 0,0,0, 0,0,0, 0,0,0 };
        MPSImageDilate *dil = [[MPSImageDilate alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 values:probe];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [med encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [dil encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_361_mps_image_median_and_dilate", rt, W, H);
    }

    // 362. CoreImage CISpotLight -> CIVignetteEffect
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *spot = [CIFilter filterWithName:@"CISpotLight"];
        [spot setValue:ciIn forKey:kCIInputImageKey];
        [spot setValue:[CIVector vectorWithX:16 Y:48 Z:60] forKey:@"inputLightPosition"];
        [spot setValue:[CIVector vectorWithX:36 Y:28 Z:0] forKey:@"inputLightPointsAt"];
        [spot setValue:@2.5 forKey:@"inputBrightness"];
        [spot setValue:@0.35 forKey:@"inputConcentration"];
        CIFilter *vig = [CIFilter filterWithName:@"CIVignetteEffect"];
        [vig setValue:spot.outputImage forKey:kCIInputImageKey];
        [vig setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [vig setValue:@28.0 forKey:kCIInputRadiusKey];
        [vig setValue:@0.75 forKey:kCIInputIntensityKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[vig.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_362_ci_spotlight_and_vignette", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave27_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5aa: 2D FuncConst, MultiStream VDesc, SamplerBorder, DepthCompare, Gather, GenMips, DualSrcBlend, CA/MPS/CI Wave 27 (10 cases: app2d_363..372) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 363. MTLFunctionConstantValues (Bool + UInt + Float + Float4) uber-shader specialization
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant bool kInvert [[function_constant(0)]];\n"
             "constant uint kMode   [[function_constant(1)]];\n"
             "constant float kGain  [[function_constant(2)]];\n"
             "constant float4 kTint [[function_constant(3)]];\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) {\n"
             "  float3 c = (kMode == 1u) ? float3(in.uv.x, in.uv.y, 0.5) : float3(in.uv.y, 0.3, in.uv.x);\n"
             "  if (kInvert) c = 1.0 - c;\n"
             "  c = clamp(c * kGain * kTint.rgb, 0.0, 1.0);\n"
             "  return float4(c, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLFunctionConstantValues *fc1 = [MTLFunctionConstantValues new];
        bool b1 = false; uint32_t m1 = 1; float g1 = 1.1f; float t1[4] = {1.0f, 0.8f, 0.6f, 1.0f};
        [fc1 setConstantValue:&b1 type:MTLDataTypeBool atIndex:0];
        [fc1 setConstantValue:&m1 type:MTLDataTypeUInt atIndex:1];
        [fc1 setConstantValue:&g1 type:MTLDataTypeFloat atIndex:2];
        [fc1 setConstantValue:t1  type:MTLDataTypeFloat4 atIndex:3];
        MTLFunctionConstantValues *fc2 = [MTLFunctionConstantValues new];
        bool b2 = true; uint32_t m2 = 2; float g2 = 0.9f; float t2[4] = {0.7f, 1.0f, 0.9f, 1.0f};
        [fc2 setConstantValue:&b2 type:MTLDataTypeBool atIndex:0];
        [fc2 setConstantValue:&m2 type:MTLDataTypeUInt atIndex:1];
        [fc2 setConstantValue:&g2 type:MTLDataTypeFloat atIndex:2];
        [fc2 setConstantValue:t2  type:MTLDataTypeFloat4 atIndex:3];

        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs" constantValues:fc1 error:&err];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs" constantValues:fc2 error:&err];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setScissorRect:(MTLScissorRect){0, 0, 32, 64}];
        [enc setRenderPipelineState:pso1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:(MTLScissorRect){32, 0, 32, 64}];
        [enc setRenderPipelineState:pso2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_363_metal_function_constants_combo", rt, W, H);
    }

    // 364. Multi-stream MTLVertexDescriptor (Half2 + UChar4Normalized per-vertex; Float2 + Short2Normalized per-instance)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VIn {\n"
             "  float2 pos [[attribute(0)]];\n"
             "  float4 col [[attribute(1)]];\n"
             "  float2 off [[attribute(2)]];\n"
             "  float2 scl [[attribute(3)]];\n"
             "};\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(VIn in [[stage_in]]) {\n"
             "  VOut o;\n"
             "  o.pos = float4(in.pos * in.scl + in.off, 0.0, 1.0);\n"
             "  o.col = in.col;\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatHalf2;             vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUChar4Normalized;  vd.attributes[1].offset = 4; vd.attributes[1].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[2].format = MTLVertexFormatFloat2;            vd.attributes[2].offset = 0; vd.attributes[2].bufferIndex = 1;
        vd.attributes[3].format = MTLVertexFormatShort2Normalized;  vd.attributes[3].offset = 8; vd.attributes[3].bufferIndex = 1;
        vd.layouts[1].stride = 12; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // IEEE 754 half: +1.0 = 0x3C00, -1.0 = 0xBC00
        struct { uint16_t x, y; uint8_t r, g, b, a; } vdata[6] = {
            {0xBC00, 0xBC00, 255,  60,  40, 255}, {0x3C00, 0xBC00,  40, 240,  80, 255}, {0x3C00, 0x3C00,  40, 100, 255, 255},
            {0xBC00, 0xBC00, 255,  60,  40, 255}, {0x3C00, 0x3C00,  40, 100, 255, 255}, {0xBC00, 0x3C00, 250, 220,  40, 255},
        };
        struct { float ox, oy; int16_t sx, sy; } idata[4] = {
            {-0.50f, -0.50f,  9830,  9830}, // ~0.3
            { 0.50f, -0.50f, 11468,  8192}, // ~0.35, 0.25
            {-0.50f,  0.50f,  8192, 11468},
            { 0.50f,  0.50f,  9830,  9830},
        };
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:vdata length:sizeof(vdata) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:idata length:sizeof(idata) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb0 offset:0 atIndex:0];
        [enc setVertexBuffer:vb1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_364_metal_vertex_descriptor_multi_stream", rt, W, H);
    }

    // 365. Runtime MTLSamplerState: ClampToBorderColor (OpaqueWhite & TransparentBlack) + MirrorRepeat + Repeat
    {
        id<MTLTexture> src = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                px[i+0] = (uint8_t)(40 + x * 14);
                px[i+1] = (uint8_t)(40 + y * 14);
                px[i+2] = 180;
                px[i+3] = 255;
            }
        [src replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];

        MTLSamplerDescriptor *sd0 = [MTLSamplerDescriptor new];
        sd0.sAddressMode = sd0.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd0.borderColor = MTLSamplerBorderColorOpaqueWhite;
        sd0.minFilter = sd0.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.sAddressMode = sd1.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        sd1.borderColor = MTLSamplerBorderColorTransparentBlack;
        sd1.minFilter = sd1.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *sd2 = [MTLSamplerDescriptor new];
        sd2.sAddressMode = sd2.tAddressMode = MTLSamplerAddressModeMirrorRepeat;
        sd2.minFilter = sd2.magFilter = MTLSamplerMinMagFilterNearest;
        MTLSamplerDescriptor *sd3 = [MTLSamplerDescriptor new];
        sd3.sAddressMode = sd3.tAddressMode = MTLSamplerAddressModeRepeat;
        sd3.minFilter = sd3.magFilter = MTLSamplerMinMagFilterNearest;

        id<MTLSamplerState> s0 = [dev newSamplerStateWithDescriptor:sd0];
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd2];
        id<MTLSamplerState> s3 = [dev newSamplerStateWithDescriptor:sd3];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]],\n"
             "                   sampler s0 [[sampler(0)]], sampler s1 [[sampler(1)]],\n"
             "                   sampler s2 [[sampler(2)]], sampler s3 [[sampler(3)]]) {\n"
             "  float2 q = fract(in.uv * 2.0) * 2.0 - 0.5;\n"
             "  if (in.uv.x < 0.5 && in.uv.y < 0.5) return t.sample(s0, q);\n"
             "  if (in.uv.x >= 0.5 && in.uv.y < 0.5) { float4 c = t.sample(s1, q); return float4(c.rgb * c.a + float3(0.2,0.1,0.1)*(1.0-c.a), 1.0); }\n"
             "  if (in.uv.x < 0.5 && in.uv.y >= 0.5) return t.sample(s2, q);\n"
             "  return t.sample(s3, q);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:src atIndex:0];
        [enc setFragmentSamplerState:s0 atIndex:0];
        [enc setFragmentSamplerState:s1 atIndex:1];
        [enc setFragmentSamplerState:s2 atIndex:2];
        [enc setFragmentSamplerState:s3 atIndex:3];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_365_metal_sampler_border_and_mirror", rt, W, H);
    }

    // 366. Render to Depth32Float + sample_compare (depth2d<float> shadow comparison)
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dtex = [dev newTextureWithDescriptor:dd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs_occ(uint vid [[vertex_id]]) {\n"
             "  float2 p[6] = { float2(-0.5,-0.5),float2(0.5,-0.5),float2(0.5,0.5), float2(-0.5,-0.5),float2(0.5,0.5),float2(-0.5,0.5) };\n"
             "  VOut o; o.pos = float4(p[vid], 0.35 + 0.3 * (p[vid].x + 0.5), 1.0); o.uv = p[vid]; return o;\n"
             "}\n"
             "vertex VOut vs_fs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_cmp(VOut in [[stage_in]], depth2d<float> dt [[texture(0)]], sampler cmpS [[sampler(0)]]) {\n"
             "  float refZ = 0.50;\n"
             "  float lit = dt.sample_compare(cmpS, float2(in.uv.x, 1.0 - in.uv.y), refZ);\n"
             "  return float4(0.15 + 0.8 * lit, 0.2 + 0.6 * in.uv.x, 0.3 + 0.5 * (1.0 - lit), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pdD = [MTLRenderPipelineDescriptor new];
        pdD.vertexFunction = [lib newFunctionWithName:@"vs_occ"];
        pdD.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoD = [dev newRenderPipelineStateWithDescriptor:pdD error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLess;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        MTLRenderPipelineDescriptor *pdC = [MTLRenderPipelineDescriptor new];
        pdC.vertexFunction = [lib newFunctionWithName:@"vs_fs"];
        pdC.fragmentFunction = [lib newFunctionWithName:@"fs_cmp"];
        pdC.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoC = [dev newRenderPipelineStateWithDescriptor:pdC error:&err];

        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cmpS = [dev newSamplerStateWithDescriptor:sd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.depthAttachment.texture = dtex;
            rpd.depthAttachment.loadAction = MTLLoadActionClear;
            rpd.depthAttachment.clearDepth = 1.0;
            rpd.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoD];
            [enc setDepthStencilState:dss];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoC];
            [enc setFragmentTexture:dtex atIndex:0];
            [enc setFragmentSamplerState:cmpS atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_366_metal_render_to_depth_and_sample", rt, W, H);
    }

    // 367. texture2d::gather (component::x, y, z)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, 32, 32, MTLTextureUsageShaderRead);
        fill_test_pattern(src, 32, 32);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  float2 uv = (floor(in.uv * 31.0) + 0.25) / 32.0;\n"
             "  float4 gx = t.gather(s, uv, int2(0), component::x);\n"
             "  float4 gy = t.gather(s, uv, int2(0), component::y);\n"
             "  float4 gz = t.gather(s, uv, int2(0), component::z);\n"
             "  float r = dot(gx, float4(0.25));\n"
             "  float g = dot(gy, float4(0.25));\n"
             "  float b = dot(gz, float4(0.25));\n"
             "  return float4(r, g, b, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:src atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_367_metal_texture_gather_2d", rt, W, H);
    }

    // 368. Blit generateMipmapsForTexture + explicit level(0..3) sampling
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        md.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> mipTex = [dev newTextureWithDescriptor:md];
        fill_test_pattern(mipTex, 64, 64);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, mip_filter::nearest);\n"
             "  float2 q = fract(in.uv * 2.0);\n"
             "  float lod = (in.uv.x >= 0.5 ? 1.0 : 0.0) + (in.uv.y >= 0.5 ? 2.0 : 0.0);\n"
             "  return t.sample(s, q, level(lod));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit generateMipmapsForTexture:mipTex];
        [blit endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:mipTex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_368_metal_blit_generate_mipmaps_and_sample_lod", rt, W, H);
    }

    // 369. Blend operations: Subtract, ReverseSubtract, Min (Darken), Max (Lighten) across 4 quadrants
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_bg(VOut in [[stage_in]]) {\n"
             "  return float4(0.2 + 0.6 * in.uv.x, 0.3 + 0.5 * in.uv.y, 0.55, 1.0);\n"
             "}\n"
             "fragment float4 fs_fg(VOut in [[stage_in]]) {\n"
             "  return float4(0.65 * (1.0 - in.uv.y), 0.55 * in.uv.x + 0.2, 0.35, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pdBg = [MTLRenderPipelineDescriptor new];
        pdBg.vertexFunction = [lib newFunctionWithName:@"vs"];
        pdBg.fragmentFunction = [lib newFunctionWithName:@"fs_bg"];
        pdBg.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoBg = [dev newRenderPipelineStateWithDescriptor:pdBg error:&err];

        MTLBlendOperation ops[4] = {
            MTLBlendOperationSubtract,
            MTLBlendOperationReverseSubtract,
            MTLBlendOperationMin,
            MTLBlendOperationMax,
        };
        id<MTLRenderPipelineState> psos[4];
        for (int i = 0; i < 4; ++i) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            pd.vertexFunction = [lib newFunctionWithName:@"vs"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_fg"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.colorAttachments[0].blendingEnabled = YES;
            pd.colorAttachments[0].rgbBlendOperation = ops[i];
            pd.colorAttachments[0].alphaBlendOperation = MTLBlendOperationMax;
            pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
            psos[i] = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoBg];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        MTLScissorRect sc[4] = { {0,0,32,32}, {32,0,32,32}, {0,32,32,32}, {32,32,32,32} };
        for (int i = 0; i < 4; ++i) {
            [enc setScissorRect:sc[i]];
            [enc setRenderPipelineState:psos[i]];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_369_metal_blend_ops_sub_revsub_min_max", rt, W, H);
    }

    // 370. QuartzCore CATextLayer + border + drop shadow
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.14 blue:0.20 alpha:1.0].CGColor;
        CALayer *card = [CALayer layer];
        card.frame = CGRectMake(14, 24, 100, 80);
        card.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.96 blue:0.98 alpha:1.0].CGColor;
        card.cornerRadius = 12.0;
        card.borderWidth = 3.0;
        card.borderColor = [NSColor colorWithSRGBRed:0.20 green:0.55 blue:0.95 alpha:1.0].CGColor;
        card.shadowColor = [NSColor blackColor].CGColor;
        card.shadowOpacity = 0.55f;
        card.shadowRadius = 6.0;
        card.shadowOffset = CGSizeMake(0, -4);
        CATextLayer *tl = [CATextLayer layer];
        tl.frame = CGRectMake(6, 22, 88, 36);
        tl.string = @"VMIA";
        tl.font = (__bridge CFTypeRef)[NSFont boldSystemFontOfSize:24.0];
        tl.fontSize = 24.0;
        tl.alignmentMode = kCAAlignmentCenter;
        tl.foregroundColor = [NSColor colorWithSRGBRed:0.10 green:0.15 blue:0.28 alpha:1.0].CGColor;
        tl.contentsScale = 1.0;
        [card addSublayer:tl];
        [root addSublayer:card];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_370_ca_text_layer_and_border_shadow", caRT, 128, 128);
    }

    // 371. MPSImageErode(3x3) -> MPSImageThresholdBinary
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        float probe[9] = { 0,0,0, 0,0,0, 0,0,0 };
        MPSImageErode *erode = [[MPSImageErode alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 values:probe];
        MPSImageThresholdBinary *thr = [[MPSImageThresholdBinary alloc] initWithDevice:dev thresholdValue:0.45f maximumValue:1.0f linearGrayColorTransform:NULL];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [erode encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [thr encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_371_mps_image_erode_and_threshold", rt, W, H);
    }

    // 372. CoreImage CICheckerboardGenerator -> CITwirlDistortion -> CIGaussianBlur
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CIFilter *chk = [CIFilter filterWithName:@"CICheckerboardGenerator"];
        [chk setValue:[CIVector vectorWithX:0 Y:0] forKey:kCIInputCenterKey];
        [chk setValue:[CIColor colorWithRed:0.95 green:0.35 blue:0.15] forKey:@"inputColor0"];
        [chk setValue:[CIColor colorWithRed:0.12 green:0.25 blue:0.65] forKey:@"inputColor1"];
        [chk setValue:@8.0 forKey:@"inputWidth"];
        [chk setValue:@0.5 forKey:@"inputSharpness"];
        CIFilter *tw = [CIFilter filterWithName:@"CITwirlDistortion"];
        [tw setValue:[chk.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [tw setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [tw setValue:@28.0 forKey:kCIInputRadiusKey];
        [tw setValue:@2.4 forKey:kCIInputAngleKey];
        CIFilter *gb = [CIFilter filterWithName:@"CIGaussianBlur"];
        [gb setValue:[tw.outputImage imageByClampingToExtent] forKey:kCIInputImageKey];
        [gb setValue:@1.5 forKey:kCIInputRadiusKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[gb.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_372_ci_checkerboard_twirl_blur", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave28_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ab: 2D Cull/FrontFacing, Wireframe, MultiViewport, RWImage, DispatchThreads, BufOffset, sRGB View, CA/MPS/CI Wave 28 (10 cases: app2d_373..382) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 373. Dynamic setFrontFacingWinding + setCullMode + [[front_facing]] builtin
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(const device float2 *p [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], bool ff [[front_facing]]) {\n"
             "  return ff ? float4(0.2, 0.85, 0.35, 1.0) : float4(0.95, 0.25, 0.30, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // Left triangle CCW, right triangle CW
        float tris[6][2] = {
            {-0.85f, -0.7f}, {-0.05f, -0.7f}, {-0.45f, 0.7f}, // CCW
            { 0.05f, -0.7f}, { 0.45f,  0.7f}, { 0.85f, -0.7f}, // CW
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:tris length:sizeof(tris) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.14, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        // Q0: CCW front, CullNone -> left green, right red
        [enc setViewport:(MTLViewport){0, 0, 32, 32, 0, 1}];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeNone];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Q1: CCW front, CullBack -> only left green
        [enc setViewport:(MTLViewport){32, 0, 32, 32, 0, 1}];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeBack];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Q2: CW front, CullBack -> only right green
        [enc setViewport:(MTLViewport){0, 32, 32, 32, 0, 1}];
        [enc setFrontFacingWinding:MTLWindingClockwise];
        [enc setCullMode:MTLCullModeBack];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Q3: CCW front, CullFront -> only right red
        [enc setViewport:(MTLViewport){32, 32, 32, 32, 0, 1}];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise];
        [enc setCullMode:MTLCullModeFront];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_373_metal_cull_and_winding_toggle", rt, W, H);
    }

    // 374. MTLTriangleFillModeLines wireframe overlay on filled 2D quad mesh
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(const device float2 *p [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // Axis-aligned 2x2 grid of triangles (horizontal/vertical/45-deg edges)
        float verts[12][2] = {
            {-0.75f, -0.75f}, { 0.0f, -0.75f}, { 0.0f,  0.0f},
            {-0.75f, -0.75f}, { 0.0f,  0.0f}, {-0.75f,  0.0f},
            { 0.0f,   0.0f},  { 0.75f, 0.0f},  { 0.75f, 0.75f},
            { 0.0f,   0.0f},  { 0.75f, 0.75f}, { 0.0f,  0.75f},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.15, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        float fillCol[4] = {0.20f, 0.45f, 0.80f, 1.0f};
        float wireCol[4] = {1.00f, 0.90f, 0.25f, 1.0f};
        [enc setTriangleFillMode:MTLTriangleFillModeFill];
        [enc setFragmentBytes:fillCol length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [enc setTriangleFillMode:MTLTriangleFillModeLines];
        [enc setFragmentBytes:wireCol length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_374_metal_triangle_fill_mode_lines", rt, W, H);
    }

    // 375. Multi-pane dynamic setViewport + setScissorRect in a single render pass
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &tint [[buffer(0)]]) {\n"
             "  return float4(in.uv.x * tint.r, in.uv.y * tint.g, tint.b, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.12, 0.12, 0.12, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        MTLViewport vps[4] = {
            { 2,  2, 28, 28, 0, 1}, {34,  2, 28, 28, 0, 1},
            { 2, 34, 28, 28, 0, 1}, {34, 34, 28, 28, 0, 1},
        };
        MTLScissorRect scs[4] = {
            { 4,  4, 24, 24}, {36,  4, 24, 24},
            { 4, 36, 24, 24}, {36, 36, 24, 24},
        };
        float tints[4][4] = {
            {1.0f, 0.3f, 0.2f, 1}, {0.3f, 1.0f, 0.2f, 1},
            {0.2f, 0.4f, 1.0f, 1}, {0.9f, 0.8f, 0.3f, 1},
        };
        for (int i = 0; i < 4; ++i) {
            [enc setViewport:vps[i]];
            [enc setScissorRect:scs[i]];
            [enc setFragmentBytes:tints[i] length:16 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_375_metal_viewport_and_scissor_multi", rt, W, H);
    }

    // 376. Compute texture2d<float, access::read_write> in-place image adjustment
    {
        fill_test_pattern(rt, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void inplace_adj(texture2d<float, access::read_write> img [[texture(0)]],\n"
             "                        uint2 gid [[thread_position_in_grid]]) {\n"
             "  float4 c = img.read(gid);\n"
             "  float3 outc = clamp(float3(c.b * 0.9 + 0.1, c.g * 0.85 + 0.05, c.r * 0.95), 0.0, 1.0);\n"
             "  img.write(float4(outc, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"inplace_adj"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_376_metal_compute_read_write_image_inplace", rt, W, H);
    }

    // 377. Compute dispatchThreads with non-multiple-of-workgroup size (53x47 with 8x8 TG)
    {
        uint8_t bg[64 * 64 * 4];
        for (int i = 0; i < 64 * 64; ++i) { bg[i*4+0]=25; bg[i*4+1]=25; bg[i*4+2]=40; bg[i*4+3]=255; }
        [rt replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:bg bytesPerRow:W * 4];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void non_uniform(texture2d<float, access::write> dst [[texture(0)]],\n"
             "                        uint2 gid [[thread_position_in_grid]]) {\n"
             "  dst.write(float4(float(gid.x) / 52.0, float(gid.y) / 46.0, 0.7, 1.0), gid + uint2(5, 8));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"non_uniform"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:rt atIndex:0];
        [ce dispatchThreads:MTLSizeMake(53, 47, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_377_metal_non_uniform_threadgroups", rt, W, H);
    }

    // 378. Ring-buffer setVertexBufferOffset / setFragmentBufferOffset across 4 draws
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VUniform { float4 rect; };\n"
             "struct FUniform { float4 col; };\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(constant VUniform &u [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(u.rect.xy, u.rect.zw, c[vid]), 0, 1); o.uv = c[vid]; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant FUniform &f [[buffer(0)]]) {\n"
             "  return float4(f.col.rgb * (0.5 + 0.5 * in.uv.x), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // 256-byte aligned slots in ring buffers
        id<MTLBuffer> vRing = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> fRing = [dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        float rects[4][4] = {
            {-0.9f,-0.9f, -0.1f,-0.1f}, { 0.1f,-0.9f,  0.9f,-0.1f},
            {-0.9f, 0.1f, -0.1f, 0.9f}, { 0.1f, 0.1f,  0.9f, 0.9f},
        };
        float cols[4][4] = {
            {1.0f, 0.25f, 0.25f, 1}, {0.25f, 1.0f, 0.35f, 1},
            {0.25f, 0.50f, 1.0f, 1}, {1.0f, 0.85f, 0.20f, 1},
        };
        for (int i = 0; i < 4; ++i) {
            memcpy((uint8_t *)vRing.contents + i * 256, rects[i], 16);
            memcpy((uint8_t *)fRing.contents + i * 256, cols[i], 16);
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.06, 0.10, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vRing offset:0 atIndex:0];
        [enc setFragmentBuffer:fRing offset:0 atIndex:0];
        for (int i = 0; i < 4; ++i) {
            [enc setVertexBufferOffset:i * 256 atIndex:0];
            [enc setFragmentBufferOffset:i * 256 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_378_metal_vertex_buffer_offset_and_setbytes", rt, W, H);
    }

    // 379. Render to BGRA8Unorm_sRGB (linear blend + sRGB encode) + sample via BGRA8Unorm vs BGRA8Unorm_sRGB views
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm_sRGB width:W height:H mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> srgbRT = [dev newTextureWithDescriptor:sd];
        id<MTLTexture> linView = [srgbRT newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_draw(VOut in [[stage_in]]) {\n"
             "  return float4(in.uv.x * 0.5, in.uv.y * 0.5, 0.25, 0.5);\n"
             "}\n"
             "fragment float4 fs_cmp(VOut in [[stage_in]], texture2d<float> tSrgb [[texture(0)]], texture2d<float> tRaw [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  return (in.uv.x < 0.5) ? tSrgb.sample(s, in.uv) : tRaw.sample(s, in.uv);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
        pd1.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd1.fragmentFunction = [lib newFunctionWithName:@"fs_draw"];
        pd1.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
        pd1.colorAttachments[0].blendingEnabled = YES;
        pd1.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd1.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:pd1 error:&err];

        MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
        pd2.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd2.fragmentFunction = [lib newFunctionWithName:@"fs_cmp"];
        pd2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:pd2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = srgbRT;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.4, 1.0);
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso2];
            [enc setFragmentTexture:srgbRT atIndex:0];
            [enc setFragmentTexture:linView atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_379_metal_render_to_srgb_and_linear_read", rt, W, H);
    }

    // 380. QuartzCore CATransform3D perspective cards
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.10 blue:0.16 alpha:1.0].CGColor;
        CATransform3D persp = CATransform3DIdentity;
        persp.m34 = -1.0 / 260.0;
        root.sublayerTransform = persp;

        CALayer *c1 = [CALayer layer];
        c1.frame = CGRectMake(14, 22, 62, 84);
        c1.backgroundColor = [NSColor colorWithSRGBRed:0.92 green:0.35 blue:0.25 alpha:1.0].CGColor;
        c1.cornerRadius = 10.0;
        c1.borderWidth = 2.0;
        c1.borderColor = [NSColor colorWithSRGBRed:1.0 green:0.85 blue:0.5 alpha:1.0].CGColor;
        c1.transform = CATransform3DRotate(CATransform3DIdentity, 0.45, 0, 1, 0);

        CALayer *c2 = [CALayer layer];
        c2.frame = CGRectMake(54, 22, 62, 84);
        c2.backgroundColor = [NSColor colorWithSRGBRed:0.20 green:0.65 blue:0.95 alpha:0.92].CGColor;
        c2.cornerRadius = 10.0;
        c2.borderWidth = 2.0;
        c2.borderColor = [NSColor colorWithSRGBRed:0.8 green:0.95 blue:1.0 alpha:1.0].CGColor;
        c2.transform = CATransform3DRotate(CATransform3DIdentity, -0.45, 0, 1, 0);

        [root addSublayer:c1];
        [root addSublayer:c2];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_380_ca_transform3d_perspective_cards", caRT, 128, 128);
    }

    // 381. MPSImageBox(5x5) -> MPSImageTent(5x5)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        MPSImageBox *box = [[MPSImageBox alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        MPSImageTent *tent = [[MPSImageTent alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [box encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [tent encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_381_mps_image_box_and_tent", rt, W, H);
    }

    // 382. CoreImage CISepiaTone -> CIColorPosterize -> CIDotScreen
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *sep = [CIFilter filterWithName:@"CISepiaTone"];
        [sep setValue:ciIn forKey:kCIInputImageKey];
        [sep setValue:@0.85 forKey:kCIInputIntensityKey];
        CIFilter *post = [CIFilter filterWithName:@"CIColorPosterize"];
        [post setValue:sep.outputImage forKey:kCIInputImageKey];
        [post setValue:@5.0 forKey:@"inputLevels"];
        CIFilter *dot = [CIFilter filterWithName:@"CIDotScreen"];
        [dot setValue:post.outputImage forKey:kCIInputImageKey];
        [dot setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [dot setValue:@0.3 forKey:kCIInputAngleKey];
        [dot setValue:@6.0 forKey:kCIInputWidthKey];
        [dot setValue:@0.65 forKey:kCIInputSharpnessKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[dot.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_382_ci_sepia_posterize_dotscreen", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave29_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ac: 2D SIMD Ops, FP16 Pack/Unpack, BitOps, Derivatives, TexQuery, BlitRoundtrip, MultiCB Load, CA/MPS/CI Wave 29 (10 cases: app2d_383..392) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 383. Compute SIMD-group intrinsics: simd_sum, simd_min, simd_max, simd_shuffle_xor
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void simd_ops(texture2d<float, access::read> src [[texture(0)]],\n"
             "                     texture2d<float, access::write> dst [[texture(1)]],\n"
             "                     uint2 gid [[thread_position_in_grid]]) {\n"
             "  float4 c = src.read(gid);\n"
             "  float s = simd_sum(c.r) / simd_sum(1.0);\n"
             "  float mn = simd_min(c.g);\n"
             "  float mx = simd_max(c.b);\n"
             "  float sh = simd_shuffle_xor(c.r, 1u);\n"
             "  dst.write(float4(mix(s, sh, 0.5), mn, mx, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"simd_ops"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:src atIndex:0];
        [ce setTexture:rt atIndex:1];
        // 4x1 threadgroup so active lanes == 4 on both M1 Max (simd32) and SwiftShader (subgroup4)
        [ce dispatchThreadgroups:MTLSizeMake(16, 64, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_383_metal_simd_reduction_and_shuffle", rt, W, H);
    }

    // 384. Half-precision FP16 math + pack_half_to_unorm4x8 / unpack_unorm4x8_to_half
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) {\n"
             "  half2 huv = half2(in.uv);\n"
             "  half d = rsqrt(fma(huv.x, huv.x, huv.y * huv.y + half(0.25)));\n"
             "  half4 hc = half4(saturate(huv.x * d), saturate(huv.y * d), mix(half(0.2), half(0.9), huv.x), half(1.0));\n"
             "  uint packed = pack_half_to_unorm4x8(hc);\n"
             "  half4 unp = unpack_unorm4x8_to_half(packed);\n"
             "  return float4(unp);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_384_metal_half_precision_fp16_math", rt, W, H);
    }

    // 385. Bit manipulation intrinsics: popcount, clz, ctz, reverse_bits, extract_bits, insert_bits
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) {\n"
             "  uint x = uint(in.pos.x), y = uint(in.pos.y);\n"
             "  uint v = ((x + 1u) * 2654435761u) ^ ((y + 1u) * 40503u);\n"
             "  uint pc = popcount(v);\n"
             "  uint lz = clz(v | 1u);\n"
             "  uint tz = ctz(v | 0x80000000u);\n"
             "  uint rv = reverse_bits(v);\n"
             "  uint ex = extract_bits(rv, 4u, 8u);\n"
             "  uint ins = insert_bits(ex, pc & 15u, 4u, 4u);\n"
             "  return float4(float(pc) / 32.0, float(lz + tz) / 32.0, float(ins) / 255.0, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_385_metal_bitops_popcount_clz_ctz_rev", rt, W, H);
    }

    // 386. Screen-space derivatives dfdx/dfdy/fwidth for analytical 2D SDF anti-aliasing
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) {\n"
             "  float2 q = in.uv - float2(0.5);\n"
             "  float sdf = abs(length(q) - 0.32) - 0.04;\n"
             "  float fw = max(fwidth(sdf), 0.001);\n"
             "  float cov = clamp(0.5 - sdf / fw, 0.0, 1.0);\n"
             "  float gx = clamp(abs(dfdx(sdf)) * 40.0, 0.0, 1.0);\n"
             "  float gy = clamp(abs(dfdy(sdf)) * 40.0, 0.0, 1.0);\n"
             "  float3 bg = float3(0.1 + 0.3 * gx, 0.1 + 0.3 * gy, 0.25);\n"
             "  float3 fg = float3(0.95, 0.80, 0.25);\n"
             "  return float4(mix(bg, fg, cov), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_386_metal_dfdx_dfdy_fwidth_aa", rt, W, H);
    }

    // 387. Texture query intrinsics: get_width, get_height, get_num_mip_levels, get_array_size
    {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:16 mipmapped:YES];
        ad.textureType = MTLTextureType2DArray;
        ad.arrayLength = 5;
        ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:ad];
        uint8_t px[32 * 16 * 4];
        for (NSUInteger s = 0; s < 5; ++s) {
            for (int y = 0; y < 16; ++y)
                for (int x = 0; x < 32; ++x) {
                    int i = (y * 32 + x) * 4;
                    px[i+0] = (uint8_t)(x * 8); px[i+1] = (uint8_t)(y * 16); px[i+2] = (uint8_t)(s * 50); px[i+3] = 255;
                }
            [arr replaceRegion:MTLRegionMake2D(0, 0, 32, 16) mipmapLevel:0 slice:s withBytes:px bytesPerRow:32 * 4 bytesPerImage:32 * 16 * 4];
        }
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d_array<float> a [[texture(0)]]) {\n"
             "  float w = float(a.get_width()) / 64.0;\n"
             "  float h = float(a.get_height()) / 64.0;\n"
             "  float m = float(a.get_num_mip_levels()) / 8.0;\n"
             "  float n = float(a.get_array_size()) / 8.0;\n"
             "  return float4(w * in.uv.x + m * 0.25, h * in.uv.y + n * 0.5, m, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:arr atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_387_metal_texture_query_dimensions", rt, W, H);
    }

    // 388. Blit tex->buf (padded stride & offset) -> compute invert -> Blit buf->tex roundtrip
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        const NSUInteger stride = 320, off = 128;
        id<MTLBuffer> tmpBuf = [dev newBufferWithLength:off + stride * H options:MTLResourceStorageModeShared];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void inv_buf(device uchar *buf [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
             "  uint idx = 128u + gid.y * 320u + gid.x * 4u;\n"
             "  buf[idx + 0] = uchar(255u - buf[idx + 0]);\n"
             "  buf[idx + 1] = buf[idx + 2];\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"inv_buf"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> b1 = [cb blitCommandEncoder];
        [b1 copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                   toBuffer:tmpBuf destinationOffset:off destinationBytesPerRow:stride destinationBytesPerImage:stride*H];
        [b1 endEncoding];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:tmpBuf offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        id<MTLBlitCommandEncoder> b2 = [cb blitCommandEncoder];
        [b2 copyFromBuffer:tmpBuf sourceOffset:off sourceBytesPerRow:stride sourceBytesPerImage:stride*H
                sourceSize:MTLSizeMake(W,H,1) toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [b2 endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_388_metal_blit_tex_to_buf_and_reupload", rt, W, H);
    }

    // 389. Cross-CommandBuffer MTLLoadActionLoad preservation (2 separate CBs drawing into same RT)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(const device float4 *r [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(r->xy, r->zw, c[vid]), 0, 1); o.uv = c[vid]; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) { return col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // CB 1: clear + draw red rect
        id<MTLCommandBuffer> cb1 = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd1.colorAttachments[0].texture = rt;
        rpd1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd1.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.14, 0.22, 1.0);
        rpd1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb1 renderCommandEncoderWithDescriptor:rpd1];
        [e1 setRenderPipelineState:pso];
        float r1[4] = {-0.8f, -0.8f, 0.3f, 0.3f}, c1[4] = {0.95f, 0.25f, 0.20f, 1.0f};
        [e1 setVertexBytes:r1 length:16 atIndex:0];
        [e1 setFragmentBytes:c1 length:16 atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e1 endEncoding];
        [cb1 commit];

        // CB 2: LoadActionLoad + alpha-blend cyan rect on top
        id<MTLCommandBuffer> cb2 = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd2.colorAttachments[0].texture = rt;
        rpd2.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpd2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb2 renderCommandEncoderWithDescriptor:rpd2];
        [e2 setRenderPipelineState:pso];
        float r2[4] = {-0.3f, -0.3f, 0.8f, 0.8f}, c2[4] = {0.15f, 0.85f, 0.95f, 0.60f};
        [e2 setVertexBytes:r2 length:16 atIndex:0];
        [e2 setFragmentBytes:c2 length:16 atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [e2 endEncoding];
        [cb2 commit]; [cb2 waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_389_metal_render_pass_load_preserve_multi_cb", rt, W, H);
    }

    // 390. QuartzCore CAShapeLayer dashed stroke + round caps/joins + strokeStart/strokeEnd
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.09 green:0.11 blue:0.16 alpha:1.0].CGColor;
        CAShapeLayer *sh = [CAShapeLayer layer];
        sh.frame = CGRectMake(0, 0, 128, 128);
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathAddRoundedRect(path, NULL, CGRectMake(18, 18, 92, 92), 20, 20);
        sh.path = path;
        CGPathRelease(path);
        sh.fillColor = [NSColor colorWithSRGBRed:0.18 green:0.28 blue:0.45 alpha:1.0].CGColor;
        sh.strokeColor = [NSColor colorWithSRGBRed:1.0 green:0.75 blue:0.20 alpha:1.0].CGColor;
        sh.lineWidth = 6.0;
        sh.lineCap = kCALineCapRound;
        sh.lineJoin = kCALineJoinRound;
        sh.lineDashPattern = @[@14, @10];
        sh.lineDashPhase = 4.0;
        sh.strokeStart = 0.08;
        sh.strokeEnd = 0.92;
        [root addSublayer:sh];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_390_ca_shape_dashed_stroke_caps_joins", caRT, 128, 128);
    }

    // 391. MPSImageAreaMin(3x3) + MPSImageAreaMax(3x3) -> MPSImageAdd
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> tMin = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLTexture> tMax = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        MPSImageAreaMin *amin = [[MPSImageAreaMin alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3];
        MPSImageAreaMax *amax = [[MPSImageAreaMax alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3];
        MPSImageAdd *add = [[MPSImageAdd alloc] initWithDevice:dev];
        add.primaryScale = 0.5f;
        add.secondaryScale = 0.5f;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [amin encodeToCommandBuffer:cb sourceTexture:src destinationTexture:tMin];
        [amax encodeToCommandBuffer:cb sourceTexture:src destinationTexture:tMax];
        [add encodeToCommandBuffer:cb primaryTexture:tMin secondaryTexture:tMax destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_391_mps_area_min_max_add", rt, W, H);
    }

    // 392. CoreImage CISunbeamsGenerator + CIScreenBlendMode over test pattern
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *sun = [CIFilter filterWithName:@"CISunbeamsGenerator"];
        [sun setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [sun setValue:[CIColor colorWithRed:1.0 green:0.75 blue:0.25] forKey:@"inputColor"];
        [sun setValue:@14.0 forKey:@"inputSunRadius"];
        [sun setValue:@1.8 forKey:@"inputMaxStriationRadius"];
        [sun setValue:@0.6 forKey:@"inputStriationStrength"];
        [sun setValue:@1.2 forKey:@"inputStriationContrast"];
        [sun setValue:@0.25 forKey:@"inputTime"];
        CIFilter *scr = [CIFilter filterWithName:@"CIScreenBlendMode"];
        [scr setValue:[sun.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [scr setValue:ciIn forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[scr.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_392_ci_sunbeams_screen_blend", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave30_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ad: 2D D32S8, RGB10A2/RG11B10F, TexSwizzle, AtomicMinMaxXor, Flat/NoPersp, Lines, BC7, CA/MPS/CI Wave 30 (10 cases: app2d_393..402) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 393. Combined Depth32Float_Stencil8 attachment (depth test + stencil mask in 1 pass)
    {
        MTLTextureDescriptor *dsdTex = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:W height:H mipmapped:NO];
        dsdTex.usage = MTLTextureUsageRenderTarget;
        dsdTex.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dsTex = [dev newTextureWithDescriptor:dsdTex];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct Params { float4 rect; float4 col; float z; float p0, p1, p2; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(constant Params &p [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(p.rect.xy, p.rect.zw, c[vid]), p.z, 1.0); o.col = p.col; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        pd.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        MTLDepthStencilDescriptor *d1 = [MTLDepthStencilDescriptor new];
        d1.depthCompareFunction = MTLCompareFunctionLess;
        d1.depthWriteEnabled = YES;
        d1.frontFaceStencil = [MTLStencilDescriptor new];
        d1.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        d1.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        d1.backFaceStencil = d1.frontFaceStencil;
        id<MTLDepthStencilState> dssWrite = [dev newDepthStencilStateWithDescriptor:d1];

        MTLDepthStencilDescriptor *d2 = [MTLDepthStencilDescriptor new];
        d2.depthCompareFunction = MTLCompareFunctionLess;
        d2.depthWriteEnabled = YES;
        d2.frontFaceStencil = [MTLStencilDescriptor new];
        d2.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        d2.backFaceStencil = d2.frontFaceStencil;
        id<MTLDepthStencilState> dssTest = [dev newDepthStencilStateWithDescriptor:d2];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.14, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.depthAttachment.texture = dsTex;
        rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.clearDepth = 1.0;
        rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        rpd.stencilAttachment.texture = dsTex;
        rpd.stencilAttachment.loadAction = MTLLoadActionClear;
        rpd.stencilAttachment.clearStencil = 0;
        rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        struct { float r[4]; float c[4]; float z, p0, p1, p2; } p;
        // Draw 1: writes z=0.6 and stencil=1
        [enc setDepthStencilState:dssWrite];
        [enc setStencilReferenceValue:1];
        p = (typeof(p)){ {-0.8f,-0.8f, 0.6f,0.6f}, {0.2f,0.5f,0.9f,1}, 0.6f, 0,0,0 };
        [enc setVertexBytes:&p length:sizeof(p) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Draw 2: requires stencil==1 AND z<0.6 (z=0.3 passes inside Draw 1, clipped outside)
        [enc setDepthStencilState:dssTest];
        [enc setStencilReferenceValue:1];
        p = (typeof(p)){ {-0.3f,-0.3f, 0.9f,0.9f}, {0.95f,0.65f,0.15f,1}, 0.3f, 0,0,0 };
        [enc setVertexBytes:&p length:sizeof(p) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Draw 3: requires stencil==1 AND z<0.3 (z=0.5 fails over Draw 2, passes over Draw 1!)
        p = (typeof(p)){ {-0.7f,-0.7f, 0.4f,0.4f}, {0.2f,0.9f,0.45f,1}, 0.5f, 0,0,0 };
        [enc setVertexBytes:&p length:sizeof(p) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_393_metal_depth_stencil_combined_d32s8", rt, W, H);
    }

    // 394. Wide-color / HDR packed render targets: RGB10A2Unorm + RG11B10Float
    {
        MTLTextureUsage u = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d10 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm width:W height:H mipmapped:NO]; d10.usage = u;
        MTLTextureDescriptor *d11 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG11B10Float width:W height:H mipmapped:NO]; d11.usage = u;
        id<MTLTexture> t10 = [dev newTextureWithDescriptor:d10];
        id<MTLTexture> t11 = [dev newTextureWithDescriptor:d11];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_10(VOut in [[stage_in]]) {\n"
             "  return float4(in.uv.x, in.uv.y, 0.75 * (1.0 - in.uv.x), 0.6667);\n"
             "}\n"
             "fragment float4 fs_11(VOut in [[stage_in]]) {\n"
             "  return float4(in.uv.x * 2.0, in.uv.y * 1.5, 0.5 + in.uv.x, 1.0);\n"
             "}\n"
             "fragment float4 fs_vis(VOut in [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  if (in.uv.x < 0.5) { float4 c = a.sample(s, in.uv); return float4(c.rgb * c.a, 1.0); }\n"
             "  float4 h = b.sample(s, in.uv);\n"
             "  return float4(h.rgb / (1.0 + h.rgb), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_10"];
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGB10A2Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_11"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRG11B10Float;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        MTLRenderPipelineDescriptor *p3 = [MTLRenderPipelineDescriptor new];
        p3.vertexFunction = [lib newFunctionWithName:@"vs"]; p3.fragmentFunction = [lib newFunctionWithName:@"fs_vis"];
        p3.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso3 = [dev newRenderPipelineStateWithDescriptor:p3 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        for (int pass = 0; pass < 2; ++pass) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = pass == 0 ? t10 : t11;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pass == 0 ? pso1 : pso2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt;
            rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso3];
            [enc setFragmentTexture:t10 atIndex:0];
            [enc setFragmentTexture:t11 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_394_metal_rgb10a2_and_rg11b10f_render", rt, W, H);
    }

    // 395. MTLTextureSwizzleChannels view (BGR1 + RRR1 swizzle views of RGBA8Unorm)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
        fill_test_pattern(src, W, H);
        id<MTLTexture> swzBGR = [src newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                       textureType:MTLTextureType2D
                                                            levels:NSMakeRange(0, 1)
                                                            slices:NSMakeRange(0, 1)
                                                           swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed, MTLTextureSwizzleOne)];
        id<MTLTexture> swzZeroG = [src newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                         textureType:MTLTextureType2D
                                                              levels:NSMakeRange(0, 1)
                                                              slices:NSMakeRange(0, 1)
                                                             swizzle:MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleOne)];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  return (in.uv.x < 0.5) ? a.sample(s, in.uv) : b.sample(s, in.uv);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:swzBGR atIndex:0];
        [enc setFragmentTexture:swzZeroG atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_395_metal_texture_swizzle_channels", rt, W, H);
    }

    // 396. Compute device atomic_uint: min, max, xor, or, and per row
    {
        id<MTLBuffer> res = [dev newBufferWithLength:64 * 4 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        uint32_t *init = (uint32_t *)res.contents;
        for (int y = 0; y < 64; ++y) {
            init[y*4+0] = 0xFFFFFFFFu; // min
            init[y*4+1] = 0u;          // max
            init[y*4+2] = 0u;          // xor
            init[y*4+3] = 0xFFu;       // and
        }
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void atomic_row(device atomic_uint *out [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
             "  uint v = ((gid.x * 7u + gid.y * 13u + 19u) & 0xFFu);\n"
             "  uint base = gid.y * 4u;\n"
             "  atomic_fetch_min_explicit(&out[base + 0], v, memory_order_relaxed);\n"
             "  atomic_fetch_max_explicit(&out[base + 1], v, memory_order_relaxed);\n"
             "  atomic_fetch_xor_explicit(&out[base + 2], v, memory_order_relaxed);\n"
             "  atomic_fetch_and_explicit(&out[base + 3], (v | 0xA5u), memory_order_relaxed);\n"
             "}\n"
             "kernel void atomic_vis(device const uint *in [[buffer(0)]], texture2d<float, access::write> dst [[texture(0)]],\n"
             "                       uint2 gid [[thread_position_in_grid]]) {\n"
             "  uint base = gid.y * 4u;\n"
             "  float r = float(in[base + 0]) / 255.0;\n"
             "  float g = float(in[base + 1]) / 255.0;\n"
             "  float b = float((gid.x < 32) ? in[base + 2] : in[base + 3]) / 255.0;\n"
             "  dst.write(float4(r, g, b, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> c1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"atomic_row"] error:&err];
        id<MTLComputePipelineState> c2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"atomic_vis"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:c1];
        [ce setBuffer:res offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; // 32x64
        [ce setComputePipelineState:c2];
        [ce setBuffer:res offset:0 atIndex:0];
        [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_396_metal_compute_buffer_atomic_minmax_xor", rt, W, H);
    }

    // 397. Interpolation qualifiers: [[flat]] vs [[center_no_perspective]] vs default perspective
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut {\n"
             "  float4 pos [[position]];\n"
             "  float  flatVal [[flat]];\n"
             "  float  nopersp [[center_no_perspective]];\n"
             "  float  persp;\n"
             "};\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  // Quad with strongly varying clip-space w (left w=1, right w=4)\n"
             "  float4 p[6] = {\n"
             "    float4(-0.9, -0.9, 0, 1.0), float4(3.6, -3.6, 0, 4.0), float4(3.6, 3.6, 0, 4.0),\n"
             "    float4(-0.9, -0.9, 0, 1.0), float4(3.6,  3.6, 0, 4.0), float4(-0.9, 0.9, 0, 1.0)\n"
             "  };\n"
             "  float u[6] = { 0.0, 1.0, 1.0, 0.0, 1.0, 0.0 };\n"
             "  float f[6] = { 0.25, 0.85, 0.85, 0.25, 0.85, 0.65 };\n"
             "  VOut o; o.pos = p[vid]; o.flatVal = f[vid]; o.nopersp = u[vid]; o.persp = u[vid]; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) {\n"
             "  return float4(in.flatVal, in.nopersp, in.persp, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.08, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_397_metal_interpolation_flat_and_nopersp", rt, W, H);
    }

    // 398. MTLPrimitiveTypeLine + MTLPrimitiveTypeLineStrip (2D axis-aligned grid + step polyline)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(const device float2 *p [[buffer(0)]], constant float4 &col [[buffer(1)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.col = col; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // Pixel-center-aligned horizontal & vertical lines (exact on both rasterizers!)
        float lines[8][2] = {
            {-0.875f, -0.5f + 1.0f/64.0f}, { 0.875f, -0.5f + 1.0f/64.0f},
            {-0.875f,  0.5f + 1.0f/64.0f}, { 0.875f,  0.5f + 1.0f/64.0f},
            {-0.5f + 1.0f/64.0f, -0.875f}, {-0.5f + 1.0f/64.0f,  0.875f},
            { 0.5f + 1.0f/64.0f, -0.875f}, { 0.5f + 1.0f/64.0f,  0.875f},
        };
        // Closed axis-aligned loop offset 0.1px past diamond center so all 4 corners are unambiguous
        float strip[5][2] = {
            {-0.75f + 0.8f/64.0f, -0.75f + 0.8f/64.0f},
            { 0.75f - 0.8f/64.0f, -0.75f + 0.8f/64.0f},
            { 0.75f - 0.8f/64.0f,  0.75f - 0.8f/64.0f},
            {-0.75f + 0.8f/64.0f,  0.75f - 0.8f/64.0f},
            {-0.75f + 0.8f/64.0f, -0.75f + 0.8f/64.0f},
        };
        id<MTLBuffer> vbL = [dev newBufferWithBytes:lines length:sizeof(lines) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbS = [dev newBufferWithBytes:strip length:sizeof(strip) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.14, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        float c1[4] = {0.30f, 0.70f, 0.95f, 1.0f};
        float c2[4] = {1.00f, 0.75f, 0.20f, 1.0f};
        [enc setVertexBuffer:vbL offset:0 atIndex:0];
        [enc setVertexBytes:c1 length:16 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:8];
        [enc setVertexBuffer:vbS offset:0 atIndex:0];
        [enc setVertexBytes:c2 length:16 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:0 vertexCount:5];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_398_metal_line_strip_and_line_list", rt, W, H);
    }

    // 399. BC7_RGBAUnorm compressed texture (Mode 6: 7-bit RGBA endpoints + p-bits + 4-bit indices)
    {
        MTLTextureDescriptor *td7 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm width:16 height:16 mipmapped:NO];
        td7.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc7 = [dev newTextureWithDescriptor:td7];
        uint8_t d7[4 * 4 * 16];
        memset(d7, 0, sizeof(d7));
        for (int by = 0; by < 4; ++by) {
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *blk = d7 + (by * 4 + bx) * 16;
                // BC7 Mode 6: bit 6 = 1 (0x40), then 7-bit R0,R1,G0,G1,B0,B1,A0,A1, P0, P1, 63 index bits
                uint64_t lo = (1ULL << 6); // mode 6
                uint64_t r0 = (uint64_t)(20 + bx * 30), r1 = 120;
                uint64_t g0 = (uint64_t)(20 + by * 30), g1 = 110;
                uint64_t b0 = 30, b1 = 125;
                uint64_t a0 = 127, a1 = 127;
                int bit = 7;
                uint64_t hi = 0;
                uint64_t vals[8] = {r0, r1, g0, g1, b0, b1, a0, a1};
                for (int k = 0; k < 8; ++k) {
                    if (bit < 64) {
                        lo |= (vals[k] << bit);
                        if (bit + 7 > 64) hi |= (vals[k] >> (64 - bit));
                    } else {
                        hi |= (vals[k] << (bit - 64));
                    }
                    bit += 7;
                }
                // P0=1, P1=0, plus deterministic index pattern in remaining upper bits
                hi |= (1ULL << (63 - 64 + 1)); // p-bit
                hi |= (0xFEDCBA9876543210ULL & ~0x7ULL);
                memcpy(blk, &lo, 8);
                memcpy(blk + 8, &hi, 8);
            }
        }
        [bc7 replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:d7 bytesPerRow:4 * 16];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  return t.sample(s, in.uv);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:bc7 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_399_metal_bc7_rgba_compressed", rt, W, H);
    }

    // 400. QuartzCore allowsGroupOpacity + nested translucent sublayers
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.12 green:0.16 blue:0.24 alpha:1.0].CGColor;
        CALayer *grp = [CALayer layer];
        grp.frame = CGRectMake(12, 12, 104, 104);
        grp.opacity = 0.65f;
        grp.allowsGroupOpacity = YES;
        CALayer *a = [CALayer layer];
        a.frame = CGRectMake(6, 6, 64, 64);
        a.cornerRadius = 12.0;
        a.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.30 blue:0.20 alpha:1.0].CGColor;
        CALayer *b = [CALayer layer];
        b.frame = CGRectMake(34, 34, 64, 64);
        b.cornerRadius = 12.0;
        b.backgroundColor = [NSColor colorWithSRGBRed:0.20 green:0.85 blue:0.55 alpha:1.0].CGColor;
        [grp addSublayer:a];
        [grp addSublayer:b];
        [root addSublayer:grp];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_400_ca_group_opacity_nested", caRT, 128, 128);
    }

    // 401. MPSImageBilinearScale (64->32) -> MPSImageLanczosScale (32->64)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> halfTex = make_rgba8_tex(dev, 32, 32, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        MPSImageBilinearScale *down = [[MPSImageBilinearScale alloc] initWithDevice:dev];
        MPSImageLanczosScale *up = [[MPSImageLanczosScale alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [down encodeToCommandBuffer:cb sourceTexture:src destinationTexture:halfTex];
        [up encodeToCommandBuffer:cb sourceTexture:halfTex destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_401_mps_bilinear_and_lanczos_scale", rt, W, H);
    }

    // 402. CoreImage CILinearGradient -> CIHueAdjust -> CIVibrance
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CIFilter *lg = [CIFilter filterWithName:@"CILinearGradient"];
        [lg setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputPoint0"];
        [lg setValue:[CIVector vectorWithX:64 Y:64] forKey:@"inputPoint1"];
        [lg setValue:[CIColor colorWithRed:0.95 green:0.25 blue:0.15] forKey:@"inputColor0"];
        [lg setValue:[CIColor colorWithRed:0.15 green:0.55 blue:0.95] forKey:@"inputColor1"];
        CIFilter *hue = [CIFilter filterWithName:@"CIHueAdjust"];
        [hue setValue:[lg.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [hue setValue:@1.1 forKey:kCIInputAngleKey];
        CIFilter *vib = [CIFilter filterWithName:@"CIVibrance"];
        [vib setValue:hue.outputImage forKey:kCIInputImageKey];
        [vib setValue:@0.8 forKey:@"inputAmount"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:vib.outputImage toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_402_ci_linear_gradient_hue_vibrance", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave31_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ae: 2D TexBuf, ArgBuf Mixed, SNORM RT, 2-Pass Compute, VTF, Blit Subrect, DirtyRect, CA/MPS/CI Wave 31 (10 cases: app2d_403..412) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 403. Buffer-backed texture_buffer<float> (MTLTextureTypeTextureBuffer)
    {
        id<MTLBuffer> tbuf = [dev newBufferWithLength:64 * 4 options:MTLResourceStorageModeShared];
        uint8_t *p = (uint8_t *)tbuf.contents;
        for (int i = 0; i < 64; ++i) {
            p[i*4+0] = (uint8_t)(i * 4);
            p[i*4+1] = (uint8_t)(255 - i * 4);
            p[i*4+2] = (uint8_t)((i < 32 ? i * 8 : (63 - i) * 8));
            p[i*4+3] = 255;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 resourceOptions:MTLResourceStorageModeShared usage:MTLTextureUsageShaderRead];
        id<MTLTexture> tb = [tbuf newTextureWithDescriptor:td offset:0 bytesPerRow:64 * 4];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture_buffer<float> tb [[texture(0)]]) {\n"
             "  uint x = min(63u, uint(in.pos.x));\n"
             "  uint y = min(63u, uint(in.pos.y));\n"
             "  float4 a = tb.read(x);\n"
             "  float4 b = tb.read((x + y) & 63u);\n"
             "  return float4(mix(a.rgb, b.rgb, 0.5), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:tb atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_403_metal_texture_buffer_1d_lookup", rt, W, H);
    }

    // 404. Argument buffer containing mixed device buffer pointer + texture2d + runtime sampler
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        float tint[4] = {1.0f, 0.75f, 0.55f, 1.0f};
        id<MTLBuffer> tintBuf = [dev newBufferWithBytes:tint length:sizeof(tint) options:MTLResourceStorageModeShared];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeMirrorRepeat;
        sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> samp = [dev newSamplerStateWithDescriptor:sd];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct Args {\n"
             "  const device float4 *tint [[id(0)]];\n"
             "  texture2d<float> tex      [[id(1)]];\n"
             "  sampler samp              [[id(2)]];\n"
             "};\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant Args &args [[buffer(0)]]) {\n"
             "  float4 c = args.tex.sample(args.samp, in.uv * 1.5 - 0.25);\n"
             "  return float4(c.rgb * args.tint[0].rgb, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLFunction> ffn = [lib newFunctionWithName:@"fs"];
        id<MTLArgumentEncoder> argEnc = [ffn newArgumentEncoderWithBufferIndex:0];
        id<MTLBuffer> argBuf = [dev newBufferWithLength:argEnc.encodedLength options:MTLResourceStorageModeShared];
        [argEnc setArgumentBuffer:argBuf offset:0];
        [argEnc setBuffer:tintBuf offset:0 atIndex:0];
        [argEnc setTexture:src atIndex:1];
        [argEnc setSamplerState:samp atIndex:2];

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = ffn;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc useResource:tintBuf usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [enc useResource:src usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [enc setFragmentBuffer:argBuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_404_metal_argbuf_mixed_buf_tex_sampler", rt, W, H);
    }

    // 405. Signed normalized textures: R8Snorm + RG8Snorm upload & linear sampling -> decode [-1,1] to [0,1]
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Snorm width:W height:H mipmapped:NO]; d1.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Snorm width:W height:H mipmapped:NO]; d2.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tR = [dev newTextureWithDescriptor:d1];
        id<MTLTexture> tRG = [dev newTextureWithDescriptor:d2];
        int8_t rData[64 * 64], rgData[64 * 64 * 2];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                rData[y * 64 + x] = (int8_t)((x * 4) - 127);
                rgData[(y * 64 + x) * 2 + 0] = (int8_t)((y * 4) - 127);
                rgData[(y * 64 + x) * 2 + 1] = (int8_t)(sinf(x * 0.1f) * 120.0f);
            }
        [tR  replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:rData  bytesPerRow:W];
        [tRG replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:rgData bytesPerRow:W * 2];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_r(VOut in [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
             "  float r = a.sample(s, in.uv).r * 0.5 + 0.5;\n"
             "  float2 rg = b.sample(s, in.uv).rg * 0.5 + 0.5;\n"
             "  return float4(r, rg.x, rg.y, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_r"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso2];
        [enc setFragmentTexture:tR atIndex:0];
        [enc setFragmentTexture:tRG atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_405_metal_r8_rg8_snorm_sample", rt, W, H);
    }

    // 406. Two-pass separable 7-tap Gaussian blur in single ComputeCommandEncoder
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "constant float kW[7] = { 0.06, 0.12, 0.20, 0.24, 0.20, 0.12, 0.06 };\n"
             "kernel void blur_h(texture2d<float, access::read> s [[texture(0)]],\n"
             "                   texture2d<float, access::write> d [[texture(1)]],\n"
             "                   uint2 gid [[thread_position_in_grid]]) {\n"
             "  float4 acc = float4(0);\n"
             "  for (int i = -3; i <= 3; ++i)\n"
             "    acc += s.read(uint2(clamp(int(gid.x) + i, 0, 63), gid.y)) * kW[i + 3];\n"
             "  d.write(float4(acc.rgb, 1.0), gid);\n"
             "}\n"
             "kernel void blur_v(texture2d<float, access::read> s [[texture(0)]],\n"
             "                   texture2d<float, access::write> d [[texture(1)]],\n"
             "                   uint2 gid [[thread_position_in_grid]]) {\n"
             "  float4 acc = float4(0);\n"
             "  for (int i = -3; i <= 3; ++i)\n"
             "    acc += s.read(uint2(gid.x, clamp(int(gid.y) + i, 0, 63))) * kW[i + 3];\n"
             "  d.write(float4(acc.rgb, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> ch = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"blur_h"] error:&err];
        id<MTLComputePipelineState> cv = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"blur_v"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:ch];
        [ce setTexture:src atIndex:0]; [ce setTexture:mid atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce setComputePipelineState:cv];
        [ce setTexture:mid atIndex:0]; [ce setTexture:rt atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_406_metal_compute_2d_separable_gaussian", rt, W, H);
    }

    // 407. Vertex Texture Fetch (VTF) displacing a 2D quad mesh
    {
        id<MTLTexture> disp = make_rgba8_tex(dev, 16, 16, MTLTextureUsageShaderRead);
        uint8_t px[16 * 16 * 4];
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                int i = (y * 16 + x) * 4;
                px[i+0] = (uint8_t)(128 + (int)(50.0f * sinf(x * 0.6f)));
                px[i+1] = (uint8_t)(128 + (int)(50.0f * cosf(y * 0.6f)));
                px[i+2] = (uint8_t)(x * 16);
                px[i+3] = 255;
            }
        [disp replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 withBytes:px bytesPerRow:16 * 4];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float3 col; };\n"
             "vertex VOut vs(const device float2 *uvs [[buffer(0)]], texture2d<float> dtex [[texture(0)]], uint vid [[vertex_id]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
             "  float2 uv = uvs[vid];\n"
             "  float4 d = dtex.sample(s, uv, level(0));\n"
             "  float2 p = (uv * 1.4 - 0.7) + (d.rg - 0.5) * 0.35;\n"
             "  VOut o; o.pos = float4(p, 0, 1); o.col = float3(uv.x, uv.y, d.b); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return float4(in.col, 1.0); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        // 4x4 grid of quads = 16 quads = 96 vertices
        float uvs[96][2];
        int n = 0;
        for (int gy = 0; gy < 4; ++gy)
            for (int gx = 0; gx < 4; ++gx) {
                float u0 = gx / 4.0f, u1 = (gx + 1) / 4.0f, v0 = gy / 4.0f, v1 = (gy + 1) / 4.0f;
                uvs[n][0]=u0; uvs[n][1]=v0; n++; uvs[n][0]=u1; uvs[n][1]=v0; n++; uvs[n][0]=u1; uvs[n][1]=v1; n++;
                uvs[n][0]=u0; uvs[n][1]=v0; n++; uvs[n][0]=u1; uvs[n][1]=v1; n++; uvs[n][0]=u0; uvs[n][1]=v1; n++;
            }
        id<MTLBuffer> vb = [dev newBufferWithBytes:uvs length:sizeof(uvs) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.14, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setVertexTexture:disp atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:96];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_407_metal_vertex_texture_fetch_displacement", rt, W, H);
    }

    // 408. Blit 2D sub-region atlas copies (4 tiles copied with non-zero source & dest origins)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        uint8_t bg[64 * 64 * 4];
        for (int i = 0; i < 64 * 64; ++i) { bg[i*4+0]=20; bg[i*4+1]=24; bg[i*4+2]=36; bg[i*4+3]=255; }
        [rt replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:bg bytesPerRow:W * 4];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4, 4, 0)   sourceSize:MTLSizeMake(24, 24, 1) toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(36, 36, 0)];
        [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(36, 4, 0)  sourceSize:MTLSizeMake(24, 24, 1) toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4, 36, 0)];
        [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(4, 36, 0)  sourceSize:MTLSizeMake(24, 24, 1) toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(36, 4, 0)];
        [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(36, 36, 0) sourceSize:MTLSizeMake(24, 24, 1) toTexture:rt destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(4, 4, 0)];
        [blit endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_408_metal_blit_subregion_copy_2d_atlas", rt, W, H);
    }

    // 409. Partial dirty-rect repaint (LoadActionLoad + setScissorRect over preserved frame)
    {
        fill_test_pattern(rt, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) {\n"
             "  return float4(0.95, 0.35 + 0.5 * in.uv.x, 0.15, 0.75);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionLoad;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setScissorRect:(MTLScissorRect){16, 16, 32, 32}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_409_metal_dirty_rect_load_scissor", rt, W, H);
    }

    // 410. QuartzCore explicit CGPath shadowPath + CAShapeLayer mask on CAGradientLayer
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.92 green:0.94 blue:0.97 alpha:1.0].CGColor;

        CALayer *shadowHost = [CALayer layer];
        shadowHost.frame = CGRectMake(20, 24, 88, 80);
        shadowHost.shadowColor = [NSColor colorWithSRGBRed:0.05 green:0.10 blue:0.25 alpha:1.0].CGColor;
        shadowHost.shadowOpacity = 0.65f;
        shadowHost.shadowRadius = 7.0;
        shadowHost.shadowOffset = CGSizeMake(0, -6);
        CGPathRef sp = CGPathCreateWithEllipseInRect(CGRectMake(6, 4, 76, 72), NULL);
        shadowHost.shadowPath = sp;
        CGPathRelease(sp);

        CAGradientLayer *grad = [CAGradientLayer layer];
        grad.frame = shadowHost.bounds;
        grad.colors = @[
            (__bridge id)[NSColor colorWithSRGBRed:0.15 green:0.50 blue:0.95 alpha:1.0].CGColor,
            (__bridge id)[NSColor colorWithSRGBRed:0.65 green:0.20 blue:0.90 alpha:1.0].CGColor,
        ];
        CAShapeLayer *mask = [CAShapeLayer layer];
        mask.frame = grad.bounds;
        CGPathRef mp = CGPathCreateWithEllipseInRect(CGRectMake(4, 4, 80, 72), NULL);
        mask.path = mp;
        CGPathRelease(mp);
        grad.mask = mask;
        [shadowHost addSublayer:grad];
        [root addSublayer:shadowHost];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_410_ca_shadow_path_and_shape_mask", caRT, 128, 128);
    }

    // 411. MPSImageGaussianBlur(sigma=1.5) -> MPSImageSobel
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        MPSImageGaussianBlur *gb = [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:1.5f];
        MPSImageSobel *sob = [[MPSImageSobel alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [gb encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [sob encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_411_mps_gaussian_blur_and_sobel", rt, W, H);
    }

    // 412. CoreImage CIRadialGradient + CIMultiplyBlendMode + CIColorControls
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *rg = [CIFilter filterWithName:@"CIRadialGradient"];
        [rg setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [rg setValue:@6.0 forKey:@"inputRadius0"];
        [rg setValue:@38.0 forKey:@"inputRadius1"];
        [rg setValue:[CIColor colorWithRed:1.0 green:0.95 blue:0.85] forKey:@"inputColor0"];
        [rg setValue:[CIColor colorWithRed:0.25 green:0.35 blue:0.55] forKey:@"inputColor1"];
        CIFilter *mul = [CIFilter filterWithName:@"CIMultiplyBlendMode"];
        [mul setValue:[rg.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [mul setValue:ciIn forKey:kCIInputBackgroundImageKey];
        CIFilter *cc = [CIFilter filterWithName:@"CIColorControls"];
        [cc setValue:mul.outputImage forKey:kCIInputImageKey];
        [cc setValue:@1.25 forKey:kCIInputContrastKey];
        [cc setValue:@1.35 forKey:kCIInputSaturationKey];
        [cc setValue:@0.05 forKey:kCIInputBrightnessKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[cc.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_412_ci_radial_gradient_multiply_controls", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave32_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5af: 2D StepRate2, Bias/Grad2D, FragAtomics, 3DComputeVol, StencilMasks, RTArrayIdx, SpecialMath, CA 9-Slice, MPS HistEq, CI Wave 32 (10 cases: app2d_413..422) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 413. Per-instance vertex stepRate = 2 (paired shadow+card instances sharing color)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VIn {\n"
             "  float2 pos [[attribute(0)]];\n"
             "  float4 col [[attribute(1)]];\n"
             "};\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(VIn in [[stage_in]], uint iid [[instance_id]]) {\n"
             "  uint pair = iid / 2u;\n"
             "  uint sub  = iid % 2u;\n"
             "  float2 base = float2((pair % 2u) ? 0.4375 : -0.4375, (pair / 2u) ? 0.4375 : -0.4375);\n"
             "  float2 off  = (sub == 0u) ? float2(0.0625, -0.0625) : float2(0.0, 0.0);\n"
             "  VOut o;\n"
             "  o.pos = float4(in.pos * 0.25 + base + off, 0, 1);\n"
             "  o.col = (sub == 0u) ? float4(in.col.rgb * 0.3, 1.0) : in.col;\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2; vd.attributes[0].offset = 0; vd.attributes[0].bufferIndex = 0;
        vd.layouts[0].stride = 8; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        vd.attributes[1].format = MTLVertexFormatFloat4; vd.attributes[1].offset = 0; vd.attributes[1].bufferIndex = 1;
        vd.layouts[1].stride = 16; vd.layouts[1].stepFunction = MTLVertexStepFunctionPerInstance;
        vd.layouts[1].stepRate = 2;

        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.vertexDescriptor = vd;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        float quad[6][2] = { {-1,-1},{1,-1},{1,1}, {-1,-1},{1,1},{-1,1} };
        float cols[4][4] = {
            {0.95f,0.30f,0.20f,1}, {0.20f,0.85f,0.40f,1},
            {0.25f,0.55f,0.95f,1}, {0.95f,0.80f,0.15f,1},
        };
        id<MTLBuffer> vb0 = [dev newBufferWithBytes:quad length:sizeof(quad) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vb1 = [dev newBufferWithBytes:cols length:sizeof(cols) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.14, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb0 offset:0 atIndex:0];
        [enc setVertexBuffer:vb1 offset:0 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:8];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_413_metal_vertex_step_rate_2", rt, W, H);
    }

    // 414. Explicit bias(1.5) and gradient2d() mipmapped sampling
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        md.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> mip = [dev newTextureWithDescriptor:md];
        fill_test_pattern(mip, 64, 64);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, mip_filter::linear);\n"
             "  if (in.uv.x < 0.5) return t.sample(s, in.uv, bias(1.5));\n"
             "  return t.sample(s, in.uv, gradient2d(float2(0.06, 0.0), float2(0.0, 0.06)));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit generateMipmapsForTexture:mip];
        [blit endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:mip atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_414_metal_texture_bias_and_gradient2d", rt, W, H);
    }

    // 415. Fragment buffer atomics (fragmentStoresAndAtomics) 8x8 tile overdraw heatmap
    {
        id<MTLBuffer> tiles = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
        memset(tiles.contents, 0, 64 * sizeof(uint32_t));
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs_rect(constant float4 &r [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(r.xy, r.zw, c[vid]), 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs_count(VOut in [[stage_in]], device atomic_uint *tiles [[buffer(0)]]) {\n"
             "  uint tx = min(7u, uint(in.pos.x) >> 3);\n"
             "  uint ty = min(7u, uint(in.pos.y) >> 3);\n"
             "  atomic_fetch_add_explicit(&tiles[ty * 8u + tx], 1u, memory_order_relaxed);\n"
             "  return float4(0, 0, 0, 1);\n"
             "}\n"
             "vertex VOut vs_fs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs_vis(VOut in [[stage_in]], device const uint *tiles [[buffer(0)]]) {\n"
             "  uint tx = min(7u, uint(in.pos.x) >> 3);\n"
             "  uint ty = min(7u, uint(in.pos.y) >> 3);\n"
             "  float n = clamp(float(tiles[ty * 8u + tx]) / 192.0, 0.0, 1.0);\n"
             "  return float4(n, 0.3 + 0.6 * n, 1.0 - n, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_rect"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_count"];
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_fs"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_vis"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionDontCare;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso1];
            [enc setFragmentBuffer:tiles offset:0 atIndex:0];
            float rects[3][4] = { {-0.75f,-0.75f, 0.5f,0.5f}, {-0.5f,-0.5f, 0.75f,0.75f}, {-0.25f,-0.75f, 0.25f,0.75f} };
            for (int i = 0; i < 3; ++i) {
                [enc setVertexBytes:rects[i] length:16 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            }
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso2];
            [enc setFragmentBuffer:tiles offset:0 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_415_metal_frag_buffer_store_atomics", rt, W, H);
    }

    // 416. 3D Compute dispatch writing 16x16x16 texture3d + fragment slice sampling
    {
        MTLTextureDescriptor *td3 = [MTLTextureDescriptor new];
        td3.textureType = MTLTextureType3D;
        td3.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td3.width = 16; td3.height = 16; td3.depth = 16;
        td3.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> vol = [dev newTextureWithDescriptor:td3];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void fill_vol(texture3d<float, access::write> vol [[texture(0)]], uint3 gid [[thread_position_in_grid]]) {\n"
             "  float3 u = float3(gid) / 15.0;\n"
             "  vol.write(float4(u.x, u.y, u.z, 1.0), gid);\n"
             "}\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture3d<float> vol [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
             "  float z = 0.25 + 0.5 * sin(in.uv.x * 3.14159) * cos(in.uv.y * 3.14159);\n"
             "  return vol.sample(s, float3(in.uv.x, in.uv.y, z));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_vol"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setTexture:vol atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(4, 4, 4) threadsPerThreadgroup:MTLSizeMake(4, 4, 4)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:vol atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_416_metal_compute_3d_dispatch_volume", rt, W, H);
    }

    // 417. Split 8-bit stencil readMask (0x0F / 0xF0) & writeMask (0x0F / 0xF0) bitplanes
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:W height:H mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> sten = [dev newTextureWithDescriptor:sd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(constant float4 &r [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(r.xy, r.zw, c[vid]), 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &col [[buffer(0)]]) { return col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pm = [MTLRenderPipelineDescriptor new];
        pm.vertexFunction = [lib newFunctionWithName:@"vs"]; pm.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pm.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pm.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        pm.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> psoMask = [dev newRenderPipelineStateWithDescriptor:pm error:&err];
        MTLRenderPipelineDescriptor *pf = [MTLRenderPipelineDescriptor new];
        pf.vertexFunction = [lib newFunctionWithName:@"vs"]; pf.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pf.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pf.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> psoFill = [dev newRenderPipelineStateWithDescriptor:pf error:&err];

        MTLDepthStencilDescriptor *dLo = [MTLDepthStencilDescriptor new];
        dLo.frontFaceStencil = [MTLStencilDescriptor new];
        dLo.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dLo.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dLo.frontFaceStencil.writeMask = 0x0F; dLo.backFaceStencil = dLo.frontFaceStencil;
        id<MTLDepthStencilState> dssWLo = [dev newDepthStencilStateWithDescriptor:dLo];

        MTLDepthStencilDescriptor *dHi = [MTLDepthStencilDescriptor new];
        dHi.frontFaceStencil = [MTLStencilDescriptor new];
        dHi.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dHi.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dHi.frontFaceStencil.writeMask = 0xF0; dHi.backFaceStencil = dHi.frontFaceStencil;
        id<MTLDepthStencilState> dssWHi = [dev newDepthStencilStateWithDescriptor:dHi];

        MTLDepthStencilDescriptor *dBoth = [MTLDepthStencilDescriptor new];
        dBoth.frontFaceStencil = [MTLStencilDescriptor new];
        dBoth.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dBoth.frontFaceStencil.readMask = 0xFF; dBoth.backFaceStencil = dBoth.frontFaceStencil;
        id<MTLDepthStencilState> dssTestBoth = [dev newDepthStencilStateWithDescriptor:dBoth];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.10, 0.16, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.stencilAttachment.texture = sten; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.clearStencil = 0; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        float rA[4] = {-0.8f,-0.8f, 0.3f,0.3f}, rB[4] = {-0.3f,-0.3f, 0.8f,0.8f}, rFull[4] = {-1,-1, 1,1};
        float dum[4] = {1,1,1,1}, cA[4] = {0.9f,0.3f,0.2f,1}, cB[4] = {0.2f,0.8f,0.4f,1}, cAB[4] = {0.95f,0.85f,0.2f,1};
        // Write 0x05 to low nibble in rA
        [enc setRenderPipelineState:psoMask]; [enc setDepthStencilState:dssWLo]; [enc setStencilReferenceValue:0x05];
        [enc setVertexBytes:rA length:16 atIndex:0]; [enc setFragmentBytes:dum length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Write 0xA0 to high nibble in rB (preserves 0x05 in overlap -> 0xA5!)
        [enc setDepthStencilState:dssWHi]; [enc setStencilReferenceValue:0xA0];
        [enc setVertexBytes:rB length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        // Fill regions: 0x05 (red), 0xA0 (green), 0xA5 (gold overlap!)
        [enc setRenderPipelineState:psoFill]; [enc setDepthStencilState:dssTestBoth];
        [enc setVertexBytes:rFull length:16 atIndex:0];
        [enc setStencilReferenceValue:0x05]; [enc setFragmentBytes:cA length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:0xA0]; [enc setFragmentBytes:cB length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:0xA5]; [enc setFragmentBytes:cAB length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_417_metal_stencil_read_write_mask", rt, W, H);
    }

    // 418. Single-pass layered rendering via [[render_target_array_index]] into 3 slices of 2DArray
    {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 3;
        ad.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:ad];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; uint layer [[render_target_array_index]]; uint slice [[flat]]; };\n"
             "struct FIn { float4 pos [[position]]; float2 uv; uint slice [[flat]]; };\n"
             "vertex VOut vs_layer(uint vid [[vertex_id]], uint iid [[instance_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; o.layer = iid; o.slice = iid; return o;\n"
             "}\n"
             "fragment float4 fs_layer(FIn in [[stage_in]]) {\n"
             "  if (in.slice == 0u) return float4(in.uv.x, 0.0, 0.0, 1.0);\n"
             "  if (in.slice == 1u) return float4(0.0, in.uv.y, 0.0, 1.0);\n"
             "  return float4(0.0, 0.0, 1.0 - in.uv.x * in.uv.y, 1.0);\n"
             "}\n"
             "struct V2 { float4 pos [[position]]; float2 uv; };\n"
             "vertex V2 vs_fs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  V2 o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_comp(V2 in [[stage_in]], texture2d_array<float> a [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  return float4(a.sample(s, in.uv, 0).r, a.sample(s, in.uv, 1).g, a.sample(s, in.uv, 2).b, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_layer"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_layer"];
        p1.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_fs"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_comp"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = arr; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            rpd.renderTargetArrayLength = 3;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:3];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso2];
            [enc setFragmentTexture:arr atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_418_metal_layered_rt_array_index", rt, W, H);
    }

    // 419. Special math intrinsics: atan2, asin, acos, sinh, cosh, tanh, fract, sign, smoothstep, ldexp
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) {\n"
             "  float2 q = in.uv * 2.0 - 1.0;\n"
             "  float a = atan2(q.y, q.x) / 6.2831853 + 0.5;\n"
             "  float b = (asin(clamp(q.x * 0.9, -0.9, 0.9)) + acos(clamp(q.y * 0.9, -0.9, 0.9))) / 3.1415926;\n"
             "  float h = tanh(sinh(q.x) / cosh(q.y)) * 0.5 + 0.5;\n"
             "  float s = smoothstep(-0.5, 0.5, ldexp(q.x, -1) + 0.1 * sign(q.y));\n"
             "  return float4(clamp(a, 0.0, 1.0), clamp(b * 0.5 + h * 0.5, 0.0, 1.0), clamp(s, 0.0, 1.0), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_419_metal_special_math_intrinsics", rt, W, H);
    }

    // 420. QuartzCore CALayer contentsCenter 9-slice stretchable UI button
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        uint8_t imgPx[24 * 24 * 4];
        for (int y = 0; y < 24; ++y)
            for (int x = 0; x < 24; ++x) {
                int i = (y * 24 + x) * 4;
                bool border = (x < 4 || x >= 20 || y < 4 || y >= 20);
                imgPx[i+0] = border ? 240 : 60;
                imgPx[i+1] = border ? 180 : 140;
                imgPx[i+2] = border ? 40  : 235;
                imgPx[i+3] = 255;
            }
        CGContextRef cg = CGBitmapContextCreate(imgPx, 24, 24, 8, 24 * 4, srgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        CGImageRef btnImg = CGBitmapContextCreateImage(cg);
        CGContextRelease(cg);
        CGColorSpaceRelease(srgb);

        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.12 blue:0.18 alpha:1.0].CGColor;
        CALayer *btn = [CALayer layer];
        btn.frame = CGRectMake(12, 36, 104, 56);
        btn.contents = (__bridge id)btnImg;
        btn.contentsCenter = CGRectMake(0.25, 0.25, 0.5, 0.5);
        btn.contentsGravity = kCAGravityResize;
        [root addSublayer:btn];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root;
        ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render];
        [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        CGImageRelease(btnImg);
        dump_tex_rgba8(out_dir, "app2d_420_ca_contents_center_9slice", caRT, 128, 128);
    }

    // 421. MPSImageHistogram -> MPSImageHistogramEqualization (2-stage auto-contrast)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        MPSImageHistogramInfo info = { .numberOfHistogramEntries = 256, .histogramForAlpha = NO, .minPixelValue = {0,0,0,0}, .maxPixelValue = {1,1,1,1} };
        MPSImageHistogram *hist = [[MPSImageHistogram alloc] initWithDevice:dev histogramInfo:&info];
        MPSImageHistogramEqualization *eq = [[MPSImageHistogramEqualization alloc] initWithDevice:dev histogramInfo:&info];
        size_t hBytes = [hist histogramSizeForSourceFormat:MTLPixelFormatRGBA8Unorm];
        id<MTLBuffer> hBuf = [dev newBufferWithLength:hBytes options:MTLResourceStorageModePrivate];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [hist encodeToCommandBuffer:cb sourceTexture:src histogram:hBuf histogramOffset:0];
        [eq encodeTransformToCommandBuffer:cb sourceTexture:src histogram:hBuf histogramOffset:0];
        [eq encodeToCommandBuffer:cb sourceTexture:src destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_421_mps_histogram_equalization", rt, W, H);
    }

    // 422. CoreImage CIStripesGenerator -> CIAffineTransform -> CIGammaAdjust
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CIFilter *st = [CIFilter filterWithName:@"CIStripesGenerator"];
        [st setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [st setValue:[CIColor colorWithRed:0.95 green:0.55 blue:0.15] forKey:@"inputColor0"];
        [st setValue:[CIColor colorWithRed:0.15 green:0.35 blue:0.85] forKey:@"inputColor1"];
        [st setValue:@10.0 forKey:@"inputWidth"];
        [st setValue:@0.6 forKey:@"inputSharpness"];
        NSAffineTransform *xf = [NSAffineTransform transform];
        [xf translateXBy:32 yBy:32];
        [xf rotateByDegrees:35.0];
        [xf translateXBy:-32 yBy:-32];
        CIFilter *af = [CIFilter filterWithName:@"CIAffineTransform"];
        [af setValue:st.outputImage forKey:kCIInputImageKey];
        [af setValue:xf forKey:kCIInputTransformKey];
        CIFilter *gm = [CIFilter filterWithName:@"CIGammaAdjust"];
        [gm setValue:[af.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [gm setValue:@1.4 forKey:@"inputPower"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:gm.outputImage toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_422_ci_stripes_affine_gamma", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave33_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ag: 2D Reverse-Z, Tiled GEMM, ArrayMips, Packed1010102, Bitcast, StateThrash, CA Squircle, MPS GEMM, CI, SK Wave 33 (10 cases: app2d_423..431 + sk_15) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 423. Reverse-Z depth buffering (clearDepth = 0.0, MTLCompareFunctionGreaterEqual)
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> dtex = [dev newTextureWithDescriptor:dd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct P { float4 rect; float4 col; float z, p0, p1, p2; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(constant P &p [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(p.rect.xy, p.rect.zw, c[vid]), p.z, 1.0); o.col = p.col; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionGreaterEqual;
        dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.depthAttachment.texture = dtex; rpd.depthAttachment.loadAction = MTLLoadActionClear;
        rpd.depthAttachment.clearDepth = 0.0; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        struct { float r[4]; float c[4]; float z, p0, p1, p2; } layers[3] = {
            {{-0.875f,-0.875f, 0.50f,0.50f}, {0.9f,0.25f,0.2f,1}, 0.50f, 0,0,0},
            {{-0.500f,-0.500f, 0.875f,0.875f}, {0.2f,0.85f,0.4f,1}, 0.25f, 0,0,0}, // behind layer 0 in Reverse-Z!
            {{-0.375f,-0.375f, 0.375f,0.375f}, {0.25f,0.6f,0.98f,1}, 0.80f, 0,0,0}, // in front of both!
        };
        for (int i = 0; i < 3; ++i) {
            [enc setVertexBytes:&layers[i] length:sizeof(layers[i]) atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        }
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_423_metal_depth_reverse_z_greater_equal", rt, W, H);
    }

    // 424. Shared-memory tiled 16x16 FP32 GEMM in Compute + visualization
    {
        float A[16*16], B[16*16];
        for (int i = 0; i < 256; ++i) {
            A[i] = 0.05f + 0.04f * (float)(i % 13);
            B[i] = 0.04f + 0.03f * (float)((i * 5) % 11);
        }
        id<MTLBuffer> bA = [dev newBufferWithBytes:A length:sizeof(A) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithBytes:B length:sizeof(B) options:MTLResourceStorageModeShared];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void tiled_gemm(device const float *A [[buffer(0)]], device const float *B [[buffer(1)]],\n"
             "                       texture2d<float, access::write> dst [[texture(0)]],\n"
             "                       uint2 gid [[thread_position_in_grid]], uint2 tid [[thread_position_in_threadgroup]]) {\n"
             "  threadgroup float As[8][8], Bs[8][8];\n"
             "  float acc = 0.0;\n"
             "  for (uint t = 0; t < 2; ++t) {\n"
             "    As[tid.y][tid.x] = A[gid.y * 16 + t * 8 + tid.x];\n"
             "    Bs[tid.y][tid.x] = B[(t * 8 + tid.y) * 16 + gid.x];\n"
             "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "    for (uint k = 0; k < 8; ++k) acc += As[tid.y][k] * Bs[k][tid.x];\n"
             "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "  }\n"
             "  float v = clamp(acc / 3.0, 0.0, 1.0);\n"
             "  for (uint dy = 0; dy < 4; ++dy)\n"
             "    for (uint dx = 0; dx < 4; ++dx)\n"
             "      dst.write(float4(v, 0.5 * v + 0.2, 1.0 - v, 1.0), gid * 4 + uint2(dx, dy));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"tiled_gemm"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps];
        [ce setBuffer:bA offset:0 atIndex:0]; [ce setBuffer:bB offset:0 atIndex:1];
        [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_424_metal_compute_tiled_gemm_fp32", rt, W, H);
    }

    // 425. Mipmapped 2DArray + generateMipmapsForTexture + explicit (slice, level) sampling
    {
        MTLTextureDescriptor *ad = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        ad.textureType = MTLTextureType2DArray; ad.arrayLength = 2; ad.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> arr = [dev newTextureWithDescriptor:ad];
        uint8_t s0[64*64*4], s1[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                int i = (y * 64 + x) * 4;
                s0[i+0] = (uint8_t)(x * 4); s0[i+1] = (uint8_t)(y * 4); s0[i+2] = 60; s0[i+3] = 255;
                s1[i+0] = 60; s1[i+1] = (uint8_t)(255 - x * 4); s1[i+2] = (uint8_t)(255 - y * 4); s1[i+3] = 255;
            }
        [arr replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 slice:0 withBytes:s0 bytesPerRow:64*4 bytesPerImage:64*64*4];
        [arr replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0 slice:1 withBytes:s1 bytesPerRow:64*4 bytesPerImage:64*64*4];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d_array<float> a [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, mip_filter::nearest);\n"
             "  if (in.uv.x < 0.5) return a.sample(s, in.uv, 0, level(1.0));\n"
             "  return a.sample(s, in.uv, 1, level(2.0));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit generateMipmapsForTexture:arr];
        [blit endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:arr atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_425_metal_2darray_genmips_sample", rt, W, H);
    }

    // 426. Packed vertex attributes: UInt1010102Normalized + Int1010102Normalized
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VIn {\n"
             "  float2 pos [[attribute(0)]];\n"
             "  float4 u10 [[attribute(1)]];\n"
             "  float4 s10 [[attribute(2)]];\n"
             "};\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(VIn in [[stage_in]]) {\n"
             "  VOut o; o.pos = float4(in.pos, 0, 1);\n"
             "  o.col = float4(in.u10.rgb * 0.6 + (in.s10.rgb * 0.5 + 0.5) * 0.4, 1.0);\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat2;                vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatUInt1010102Normalized; vd.attributes[1].offset = 8;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatInt1010102Normalized;  vd.attributes[2].offset = 12; vd.attributes[2].bufferIndex = 0;
        vd.layouts[0].stride = 16; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.vertexDescriptor = vd; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];

        uint32_t (^pack_u10)(uint32_t, uint32_t, uint32_t, uint32_t) = ^(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
            return (r & 0x3FFu) | ((g & 0x3FFu) << 10) | ((b & 0x3FFu) << 20) | ((a & 3u) << 30);
        };
        uint32_t (^pack_s10)(int32_t, int32_t, int32_t, int32_t) = ^(int32_t r, int32_t g, int32_t b, int32_t a) {
            return ((uint32_t)r & 0x3FFu) | (((uint32_t)g & 0x3FFu) << 10) | (((uint32_t)b & 0x3FFu) << 20) | (((uint32_t)a & 3u) << 30);
        };
        struct { float x, y; uint32_t u10, s10; } verts[6] = {
            {-0.875f,-0.875f, pack_u10(1023, 100, 200, 3), pack_s10( 500, -400,  200, 1)},
            { 0.875f,-0.875f, pack_u10( 100,1023, 300, 3), pack_s10(-400,  500, -200, 1)},
            { 0.875f, 0.875f, pack_u10( 200, 300,1023, 3), pack_s10( 200, -200,  500, 1)},
            {-0.875f,-0.875f, pack_u10(1023, 100, 200, 3), pack_s10( 500, -400,  200, 1)},
            { 0.875f, 0.875f, pack_u10( 200, 300,1023, 3), pack_s10( 200, -200,  500, 1)},
            {-0.875f, 0.875f, pack_u10( 900, 900, 100, 3), pack_s10( 400,  400, -400, 1)},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_426_metal_vertex_packed_1010102_norm", rt, W, H);
    }

    // 427. Compute as_type bitcasts + packed 8/16-bit struct loads/stores
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct Packed { uchar r; uchar g; ushort b16; };\n"
             "kernel void bitcast_pack(device Packed *buf [[buffer(0)]], texture2d<float, access::write> dst [[texture(0)]],\n"
             "                         uint2 gid [[thread_position_in_grid]]) {\n"
             "  uint idx = gid.y * 64u + gid.x;\n"
             "  float f = 1.0 + float(gid.x) / 64.0;\n"
             "  uint bits = as_type<uint>(f);\n"
             "  float f2 = as_type<float>((bits & 0xFFFF0000u) | ((gid.y & 0x3Fu) << 10));\n"
             "  buf[idx].r = uchar(clamp((f2 - 1.0) * 255.0, 0.0, 255.0));\n"
             "  buf[idx].g = uchar(gid.y * 4u);\n"
             "  buf[idx].b16 = ushort((gid.x ^ gid.y) * 1024u);\n"
             "  Packed p = buf[idx];\n"
             "  dst.write(float4(float(p.r)/255.0, float(p.g)/255.0, float(p.b16)/65535.0, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"bitcast_pack"] error:&err];
        id<MTLBuffer> pb = [dev newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setBuffer:pb offset:0 atIndex:0]; [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_427_metal_compute_bitcast_packed_struct", rt, W, H);
    }

    // 428. Single-encoder state thrashing (3 PSOs + 2 Viewports + 2 BlendColors)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_a(VOut in [[stage_in]]) { return float4(in.uv.x, 0.25, 0.85 - in.uv.y * 0.5, 1.0); }\n"
             "fragment float4 fs_b(VOut in [[stage_in]]) { return float4(0.95, in.uv.y, 0.2, 0.6); }\n"
             "fragment float4 fs_c(VOut in [[stage_in]]) { return float4(0.2, 0.9, 0.7, 1.0); }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pa = [MTLRenderPipelineDescriptor new];
        pa.vertexFunction = [lib newFunctionWithName:@"vs"]; pa.fragmentFunction = [lib newFunctionWithName:@"fs_a"]; pa.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoA = [dev newRenderPipelineStateWithDescriptor:pa error:&err];
        MTLRenderPipelineDescriptor *pb = [MTLRenderPipelineDescriptor new];
        pb.vertexFunction = [lib newFunctionWithName:@"vs"]; pb.fragmentFunction = [lib newFunctionWithName:@"fs_b"]; pb.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pb.colorAttachments[0].blendingEnabled = YES; pb.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha; pb.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        id<MTLRenderPipelineState> psoB = [dev newRenderPipelineStateWithDescriptor:pb error:&err];
        MTLRenderPipelineDescriptor *pc = [MTLRenderPipelineDescriptor new];
        pc.vertexFunction = [lib newFunctionWithName:@"vs"]; pc.fragmentFunction = [lib newFunctionWithName:@"fs_c"]; pc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pc.colorAttachments[0].blendingEnabled = YES; pc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorBlendColor; pc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusBlendColor;
        id<MTLRenderPipelineState> psoC = [dev newRenderPipelineStateWithDescriptor:pc error:&err];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:psoA]; [enc setViewport:(MTLViewport){0,0,64,64,0,1}]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:psoB]; [enc setViewport:(MTLViewport){8,8,48,48,0,1}]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:psoC]; [enc setBlendColorRed:0.5f green:0.25f blue:0.75f alpha:1.0f]; [enc setViewport:(MTLViewport){16,16,32,32,0,1}]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setRenderPipelineState:psoC]; [enc setBlendColorRed:0.8f green:0.7f blue:0.2f alpha:1.0f]; [enc setViewport:(MTLViewport){24,24,16,16,0,1}]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_428_metal_single_encoder_state_thrash", rt, W, H);
    }

    // 429. QuartzCore asymmetric maskedCorners + continuous squircle cornerCurve + shadow
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.94 green:0.95 blue:0.98 alpha:1.0].CGColor;
        CALayer *sq = [CALayer layer];
        sq.frame = CGRectMake(20, 20, 88, 88);
        sq.backgroundColor = [NSColor colorWithSRGBRed:0.18 green:0.48 blue:0.95 alpha:1.0].CGColor;
        sq.cornerRadius = 26.0;
        sq.cornerCurve = kCACornerCurveContinuous;
        sq.maskedCorners = kCALayerMinXMinYCorner | kCALayerMaxXMaxYCorner;
        sq.borderWidth = 3.0;
        sq.borderColor = [NSColor colorWithSRGBRed:0.95 green:0.75 blue:0.20 alpha:1.0].CGColor;
        sq.shadowColor = [NSColor blackColor].CGColor;
        sq.shadowOpacity = 0.45f;
        sq.shadowRadius = 6.0;
        sq.shadowOffset = CGSizeMake(0, -4);
        [root addSublayer:sq];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL];
        [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_429_ca_squircle_masked_corners", caRT, 128, 128);
    }

    // 430. Real Apple MPSMatrixMultiplication (64x64 FP32 GEMM)
    {
        const NSUInteger N = 64;
        MPSMatrixDescriptor *md = [MPSMatrixDescriptor matrixDescriptorWithRows:N columns:N rowBytes:N * sizeof(float) dataType:MPSDataTypeFloat32];
        id<MTLBuffer> bA = [dev newBufferWithLength:N*N*sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [dev newBufferWithLength:N*N*sizeof(float) options:MTLResourceStorageModeShared];
        id<MTLBuffer> bC = [dev newBufferWithLength:N*N*sizeof(float) options:MTLResourceStorageModeShared];
        float *pA = (float *)bA.contents, *pB = (float *)bB.contents;
        for (NSUInteger r = 0; r < N; ++r)
            for (NSUInteger c = 0; c < N; ++c) {
                pA[r*N+c] = 0.02f * sinf((float)(r + c) * 0.2f) + 0.02f;
                pB[r*N+c] = 0.02f * cosf((float)(r * 2 + c) * 0.15f) + 0.02f;
            }
        MPSMatrix *mA = [[MPSMatrix alloc] initWithBuffer:bA descriptor:md];
        MPSMatrix *mB = [[MPSMatrix alloc] initWithBuffer:bB descriptor:md];
        MPSMatrix *mC = [[MPSMatrix alloc] initWithBuffer:bC descriptor:md];
        MPSMatrixMultiplication *mm = [[MPSMatrixMultiplication alloc] initWithDevice:dev transposeLeft:NO transposeRight:NO resultRows:N resultColumns:N interiorColumns:N alpha:1.0 beta:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [mm encodeToCommandBuffer:cb leftMatrix:mA rightMatrix:mB resultMatrix:mC];
        [cb commit]; [cb waitUntilCompleted];
        float *pC = (float *)bC.contents;
        uint8_t out[64 * 64 * 4];
        for (NSUInteger i = 0; i < N * N; ++i) {
            float v = fminf(1.0f, fmaxf(0.0f, pC[i] * 8.0f));
            out[i*4+0] = (uint8_t)(v * 255.0f + 0.5f);
            out[i*4+1] = (uint8_t)(fminf(1.0f, v * 0.6f + 0.2f) * 255.0f + 0.5f);
            out[i*4+2] = (uint8_t)((1.0f - v) * 255.0f + 0.5f);
            out[i*4+3] = 255;
        }
        write_raw(out_dir, "app2d_430_mps_matrix_mul_fp32", out, sizeof(out), "u8x4");
    }

    // 431. CoreImage CIUnsharpMask -> CIFalseColor
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *usm = [CIFilter filterWithName:@"CIUnsharpMask"];
        [usm setValue:ciIn forKey:kCIInputImageKey];
        [usm setValue:@2.5 forKey:kCIInputRadiusKey];
        [usm setValue:@0.9 forKey:kCIInputIntensityKey];
        CIFilter *fc = [CIFilter filterWithName:@"CIFalseColor"];
        [fc setValue:usm.outputImage forKey:kCIInputImageKey];
        [fc setValue:[CIColor colorWithRed:0.08 green:0.12 blue:0.35] forKey:@"inputColor0"];
        [fc setValue:[CIColor colorWithRed:1.00 green:0.85 blue:0.25] forKey:@"inputColor1"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[fc.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_431_ci_unsharp_mask_false_color", rt, W, H);
        CGColorSpaceRelease(srgb);
    }

    // 432. SpriteKit SKRenderer with SKBlendModeAdd + SKBlendModeMultiply + custom SKShader
    {
        id<MTLTexture> skRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(128, 128)];
        scene.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.14 blue:0.22 alpha:1.0];
        SKSpriteNode *sp1 = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.85 green:0.35 blue:0.20 alpha:1.0] size:CGSizeMake(72, 72)];
        sp1.position = CGPointMake(48, 56);
        [scene addChild:sp1];
        SKSpriteNode *sp2 = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.20 green:0.75 blue:0.90 alpha:1.0] size:CGSizeMake(68, 68)];
        sp2.position = CGPointMake(80, 72);
        sp2.blendMode = SKBlendModeAdd;
        [scene addChild:sp2];
        SKSpriteNode *sp3 = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.95 green:0.90 blue:0.40 alpha:1.0] size:CGSizeMake(56, 56)];
        sp3.position = CGPointMake(64, 40);
        sp3.blendMode = SKBlendModeMultiply;
        [scene addChild:sp3];

        SKRenderer *ren = [SKRenderer rendererWithDevice:dev];
        ren.scene = scene;
        [ren updateAtTime:0.0];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = skRT; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        [ren renderWithViewport:CGRectMake(0, 0, 128, 128) commandBuffer:cb renderPassDescriptor:rpd];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "sk_15_spritekit_blend_add_multiply", skRT, 128, 128);
    }
}

static void run_2d_app_wave34_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ah: 2D 16-bit/Int Fmts, BitcastView, MipWrite, MultiVP, SepStencilRef, SIMDPrefix, CA Rasterize, MPS Conv, CI QR Wave 34 (10 cases: app2d_433..442) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 433. R16Unorm + RG16Float + RGBA16Unorm texture uploads & sampling
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Unorm width:W height:H mipmapped:NO]; d1.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG16Float width:W height:H mipmapped:NO]; d2.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Unorm width:W height:H mipmapped:NO]; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:d2];
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        uint16_t b1[64*64], b2[64*64*2], b3[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                int i = y * 64 + x;
                b1[i] = (uint16_t)((x * 1024 + y * 16) & 0xFFFF);
                // Simple exact fp16 values: 0.25 (0x3400), 0.5 (0x3800), 0.75 (0x3A00), 1.0 (0x3C00)
                static const uint16_t hvals[4] = {0x3400, 0x3800, 0x3A00, 0x3C00};
                b2[i*2+0] = hvals[(x / 16) & 3];
                b2[i*2+1] = hvals[(y / 16) & 3];
                b3[i*4+0] = (uint16_t)(x * 1024);
                b3[i*4+1] = (uint16_t)(y * 1024);
                b3[i*4+2] = (uint16_t)(65535 - x * 1024);
                b3[i*4+3] = 65535;
            }
        [t1 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b1 bytesPerRow:W*2];
        [t2 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b2 bytesPerRow:W*4];
        [t3 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b3 bytesPerRow:W*8];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]], texture2d<float> c [[texture(2)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  if (in.uv.x < 0.333) { float v = a.sample(s, in.uv).r; return float4(v, v * 0.5, 1.0 - v, 1.0); }\n"
             "  if (in.uv.x < 0.666) { float2 rg = b.sample(s, in.uv).rg; return float4(rg.x, rg.y, 0.35, 1.0); }\n"
             "  return c.sample(s, in.uv);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:t1 atIndex:0]; [enc setFragmentTexture:t2 atIndex:1]; [enc setFragmentTexture:t3 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_433_metal_r16_rg16f_rgba16_unorm", rt, W, H);
    }

    // 434. Integer textures: R16Sint + RG8Uint + RGBA8Sint
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR16Sint width:W height:H mipmapped:NO]; d1.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRG8Uint width:W height:H mipmapped:NO]; d2.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Sint width:W height:H mipmapped:NO]; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:d2];
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        int16_t b1[64*64]; uint8_t b2[64*64*2]; int8_t b3[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                int i = y * 64 + x;
                b1[i] = (int16_t)((x - 32) * 300);
                b2[i*2+0] = (uint8_t)(x * 4); b2[i*2+1] = (uint8_t)(y * 4);
                b3[i*4+0] = (int8_t)((x - 32) * 3); b3[i*4+1] = (int8_t)((y - 32) * 3); b3[i*4+2] = (int8_t)((x - y) * 2); b3[i*4+3] = 100;
            }
        [t1 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b1 bytesPerRow:W*2];
        [t2 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b2 bytesPerRow:W*2];
        [t3 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b3 bytesPerRow:W*4];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<int> a [[texture(0)]], texture2d<uint> b [[texture(1)]], texture2d<int> c [[texture(2)]]) {\n"
             "  uint2 p = uint2(in.pos.xy);\n"
             "  float r = clamp(float(a.read(p).r) / 19200.0 + 0.5, 0.0, 1.0);\n"
             "  uint2 uv = b.read(p).rg;\n"
             "  int4 s = c.read(p);\n"
             "  float g = float(uv.x) / 255.0 * 0.5 + clamp(float(s.y) / 192.0 + 0.5, 0.0, 1.0) * 0.5;\n"
             "  float bl = clamp(float(s.z) / 256.0 + 0.5, 0.0, 1.0);\n"
             "  return float4(r, g, bl, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc setFragmentTexture:t1 atIndex:0]; [enc setFragmentTexture:t2 atIndex:1]; [enc setFragmentTexture:t3 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_434_metal_int_tex_r16s_rg8u_rgba8s", rt, W, H);
    }

    // 435. Bitcast texture view: RGBA8Unorm viewed as R32Uint
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView);
        fill_test_pattern(src, W, H);
        id<MTLTexture> u32View = [src newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<uint> u [[texture(0)]]) {\n"
             "  uint packed = u.read(uint2(in.pos.xy)).r;\n"
             "  float r = float((packed >> 16) & 0xFFu) / 255.0;\n"
             "  float g = float((packed >>  8) & 0xFFu) / 255.0;\n"
             "  float b = float((packed >>  0) & 0xFFu) / 255.0;\n"
             "  return float4(r, g, b, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:u32View atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_435_metal_bitcast_view_rgba8_to_r32u", rt, W, H);
    }

    // 436. Compute writing directly to mip level 1 & mip level 2 via mip-slice texture views
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        md.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> mipTex = [dev newTextureWithDescriptor:md];
        id<MTLTexture> mip1 = [mipTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 1) slices:NSMakeRange(0, 1)];
        id<MTLTexture> mip2 = [mipTex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(2, 1) slices:NSMakeRange(0, 1)];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void fill_m1(texture2d<float, access::write> d [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
             "  d.write(float4(float(gid.x)/31.0, float(gid.y)/31.0, 0.25, 1.0), gid);\n"
             "}\n"
             "kernel void fill_m2(texture2d<float, access::write> d [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
             "  d.write(float4(0.9, float(gid.x)/15.0, float(gid.y)/15.0, 1.0), gid);\n"
             "}\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest, mip_filter::nearest);\n"
             "  return (in.uv.x < 0.5) ? t.sample(s, in.uv, level(1.0)) : t.sample(s, in.uv, level(2.0));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> c1 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_m1"] error:&err];
        id<MTLComputePipelineState> c2 = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_m2"] error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:c1]; [ce setTexture:mip1 atIndex:0]; [ce dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce setComputePipelineState:c2]; [ce setTexture:mip2 atIndex:0]; [ce dispatchThreadgroups:MTLSizeMake(2,2,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
        [ce endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:mipTex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_436_metal_compute_write_mip_views", rt, W, H);
    }

    // 437. Multi-viewport + multi-scissor array via [[viewport_array_index]]
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; uint vp [[viewport_array_index]]; uint id [[flat]]; };\n"
             "struct FIn  { float4 pos [[position]]; float2 uv; uint id [[flat]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]], uint iid [[instance_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; o.vp = iid; o.id = iid; return o;\n"
             "}\n"
             "fragment float4 fs(FIn in [[stage_in]]) {\n"
             "  return (in.id == 0u) ? float4(in.uv.x, 0.2, 0.8, 1.0) : float4(0.9, in.uv.y, 0.2, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.12, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        MTLViewport vps[2] = { {2, 2, 28, 60, 0, 1}, {34, 2, 28, 60, 0, 1} };
        MTLScissorRect scs[2] = { {4, 6, 24, 52}, {36, 6, 24, 52} };
        [enc setViewports:vps count:2];
        [enc setScissorRects:scs count:2];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_437_metal_multi_viewport_scissor_array", rt, W, H);
    }

    // 438. Separate front/back stencil reference values (setStencilFrontReferenceValue:backReferenceValue:)
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8 width:W height:H mipmapped:NO];
        sd.usage = MTLTextureUsageRenderTarget; sd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> sten = [dev newTextureWithDescriptor:sd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(const device float2 *p [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) { return c; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pm = [MTLRenderPipelineDescriptor new];
        pm.vertexFunction = [lib newFunctionWithName:@"vs"]; pm.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pm.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pm.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        pm.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> psoMask = [dev newRenderPipelineStateWithDescriptor:pm error:&err];
        MTLRenderPipelineDescriptor *pf = [MTLRenderPipelineDescriptor new];
        pf.vertexFunction = [lib newFunctionWithName:@"vs"]; pf.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pf.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pf.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> psoFill = [dev newRenderPipelineStateWithDescriptor:pf error:&err];

        MTLDepthStencilDescriptor *dw = [MTLDepthStencilDescriptor new];
        dw.frontFaceStencil = [MTLStencilDescriptor new];
        dw.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        dw.backFaceStencil = [MTLStencilDescriptor new];
        dw.backFaceStencil.stencilCompareFunction = MTLCompareFunctionAlways;
        dw.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> dssW = [dev newDepthStencilStateWithDescriptor:dw];

        MTLDepthStencilDescriptor *dt = [MTLDepthStencilDescriptor new];
        dt.frontFaceStencil = [MTLStencilDescriptor new];
        dt.frontFaceStencil.stencilCompareFunction = MTLCompareFunctionEqual;
        dt.backFaceStencil = dt.frontFaceStencil;
        id<MTLDepthStencilState> dssT = [dev newDepthStencilStateWithDescriptor:dt];

        // Left quad CCW (front -> writes 0x33), right quad CW (back -> writes 0xCC)
        float quads[12][2] = {
            {-0.875f,-0.75f}, {-0.125f,-0.75f}, {-0.125f, 0.75f},
            {-0.875f,-0.75f}, {-0.125f, 0.75f}, {-0.875f, 0.75f},
            { 0.125f,-0.75f}, { 0.875f, 0.75f}, { 0.875f,-0.75f},
            { 0.125f,-0.75f}, { 0.125f, 0.75f}, { 0.875f, 0.75f},
        };
        float full[6][2] = { {-1,-1},{1,-1},{1,1}, {-1,-1},{1,1},{-1,1} };
        id<MTLBuffer> vbQ = [dev newBufferWithBytes:quads length:sizeof(quads) options:MTLResourceStorageModeShared];
        id<MTLBuffer> vbF = [dev newBufferWithBytes:full  length:sizeof(full)  options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.14, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.stencilAttachment.texture = sten; rpd.stencilAttachment.loadAction = MTLLoadActionClear; rpd.stencilAttachment.clearStencil = 0; rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setFrontFacingWinding:MTLWindingCounterClockwise]; [enc setCullMode:MTLCullModeNone];
        [enc setRenderPipelineState:psoMask]; [enc setDepthStencilState:dssW];
        [enc setStencilFrontReferenceValue:0x33 backReferenceValue:0xCC];
        float d[4] = {1,1,1,1}, c1[4] = {0.2f,0.9f,0.45f,1}, c2[4] = {0.95f,0.35f,0.25f,1};
        [enc setVertexBuffer:vbQ offset:0 atIndex:0]; [enc setFragmentBytes:d length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
        [enc setRenderPipelineState:psoFill]; [enc setDepthStencilState:dssT];
        [enc setVertexBuffer:vbF offset:0 atIndex:0];
        [enc setStencilReferenceValue:0x33]; [enc setFragmentBytes:c1 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setStencilReferenceValue:0xCC]; [enc setFragmentBytes:c2 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_438_metal_stencil_sep_front_back_ref", rt, W, H);
    }

    // 439. SIMD prefix inclusive/exclusive sum + broadcast_first + shuffle_down (4x1 TG)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void simd_prefix(texture2d<float, access::read> src [[texture(0)]],\n"
             "                        texture2d<float, access::write> dst [[texture(1)]],\n"
             "                        uint2 gid [[thread_position_in_grid]],\n"
             "                        uint tid [[thread_index_in_threadgroup]]) {\n"
             "  threadgroup uint tg_fence[4];\n"
             "  tg_fence[tid] = tid;\n"
             "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "  float4 c = src.read(gid);\n"
             "  float inc = simd_prefix_inclusive_sum(c.r) * 0.25;\n"
             "  float exc = simd_prefix_exclusive_sum(c.g) * 0.25;\n"
             "  float b0  = simd_broadcast_first(c.b) + float(tg_fence[0]) * 0.0;\n"
             "  dst.write(float4(clamp(inc,0.0,1.0), clamp(exc,0.0,1.0), b0, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"simd_prefix"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:rt atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(16, 64, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_439_metal_simd_prefix_and_broadcast", rt, W, H);
    }

    // 440. QuartzCore CALayer shouldRasterize + contentsRect sprite-sheet crop + anchorPoint rotation
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        uint8_t sheet[32 * 32 * 4];
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                int i = (y * 32 + x) * 4;
                bool r = (x >= 16), b = (y >= 16);
                sheet[i+0] = r ? 240 : 40;
                sheet[i+1] = b ? 210 : 70;
                sheet[i+2] = (r ^ b) ? 230 : 50;
                sheet[i+3] = 255;
            }
        CGContextRef cg = CGBitmapContextCreate(sheet, 32, 32, 8, 32 * 4, srgb, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
        CGImageRef img = CGBitmapContextCreateImage(cg);
        CGContextRelease(cg); CGColorSpaceRelease(srgb);

        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.12 blue:0.18 alpha:1.0].CGColor;
        CALayer *rast = [CALayer layer];
        rast.frame = CGRectMake(24, 24, 80, 80);
        rast.shouldRasterize = YES;
        rast.rasterizationScale = 2.0;
        rast.cornerRadius = 14.0;
        rast.masksToBounds = YES;
        rast.contents = (__bridge id)img;
        rast.contentsRect = CGRectMake(0.25, 0.25, 0.5, 0.5);
        rast.anchorPoint = CGPointMake(0.5, 0.5);
        rast.transform = CATransform3DMakeRotation(0.35, 0, 0, 1);
        [root addSublayer:rast];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL]; [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        CGImageRelease(img);
        dump_tex_rgba8(out_dir, "app2d_440_ca_should_rasterize_contents_rect", caRT, 128, 128);
    }

    // 441. MPSImageConvolution (custom 3x3 sharpen) -> MPSImageThresholdToZero
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> mid = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        float w3[9] = { 0,-1,0, -1,5,-1, 0,-1,0 };
        MPSImageConvolution *conv = [[MPSImageConvolution alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 weights:w3];
        MPSImageThresholdToZero *t0 = [[MPSImageThresholdToZero alloc] initWithDevice:dev thresholdValue:0.35f linearGrayColorTransform:NULL];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [conv encodeToCommandBuffer:cb sourceTexture:src destinationTexture:mid];
        [t0 encodeToCommandBuffer:cb sourceTexture:mid destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_441_mps_conv3x3_threshold_to_zero", rt, W, H);
    }

    // 442. CoreImage CIQRCodeGenerator -> CIColorMatrix
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CIFilter *qr = [CIFilter filterWithName:@"CIQRCodeGenerator"];
        [qr setValue:[@"VMIA-METAL-DIFF" dataUsingEncoding:NSUTF8StringEncoding] forKey:@"inputMessage"];
        [qr setValue:@"M" forKey:@"inputCorrectionLevel"];
        CIImage *qrImg = [qr.outputImage imageByApplyingTransform:CGAffineTransformMakeScale(2.0, 2.0)];
        CIFilter *cm = [CIFilter filterWithName:@"CIColorMatrix"];
        [cm setValue:qrImg forKey:kCIInputImageKey];
        [cm setValue:[CIVector vectorWithX:0.9 Y:0 Z:0 W:0] forKey:@"inputRVector"];
        [cm setValue:[CIVector vectorWithX:0 Y:0.75 Z:0 W:0] forKey:@"inputGVector"];
        [cm setValue:[CIVector vectorWithX:0 Y:0 Z:0.4 W:0] forKey:@"inputBVector"];
        [cm setValue:[CIVector vectorWithX:0.08 Y:0.12 Z:0.25 W:0] forKey:@"inputBiasVector"];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[cm.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_442_ci_qr_code_color_matrix", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave35_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ai: 2D Depth16, MSAA DirectRead, Depth2DArray, BC2/BC1sRGB, IndirectDraw, TG Atomics, Int64, CA Bezier/zPos, MPS Sub/Mul, CI Blends Wave 35 (10 cases: app2d_443..452) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 443. Depth16Unorm attachment + depth bias with clamp
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth16Unorm width:W height:H mipmapped:NO];
        dd.usage = MTLTextureUsageRenderTarget; dd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> d16 = [dev newTextureWithDescriptor:dd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct P { float4 rect; float4 col; float z, p0, p1, p2; };\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(constant P &p [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(p.rect.xy, p.rect.zw, c[vid]), p.z, 1.0); o.col = p.col; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = MTLCompareFunctionLessEqual; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.14, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        rpd.depthAttachment.texture = d16; rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0; rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setDepthStencilState:dss];
        struct { float r[4]; float c[4]; float z, p0, p1, p2; } p1 = {{-0.875f,-0.875f, 0.875f,0.875f}, {0.2f,0.45f,0.85f,1}, 0.5f, 0,0,0};
        struct { float r[4]; float c[4]; float z, p0, p1, p2; } p2 = {{-0.5f,-0.5f, 0.5f,0.5f}, {0.95f,0.65f,0.15f,1}, 0.5f, 0,0,0};
        [enc setDepthBias:0.0f slopeScale:0.0f clamp:0.0f]; [enc setVertexBytes:&p1 length:sizeof(p1) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc setDepthBias:-8.0f slopeScale:0.0f clamp:-0.01f]; [enc setVertexBytes:&p2 length:sizeof(p2) atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_443_metal_depth16unorm_bias_clamp", rt, W, H);
    }

    // 444. Custom MSAA resolve via texture2d_ms<float>::read(coord, sample)
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4;
        md.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> msTex = [dev newTextureWithDescriptor:md];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs_q(const device float2 *p [[buffer(0)]], constant float4 &c [[buffer(1)]], uint vid [[vertex_id]]) {\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.col = c; return o;\n"
             "}\n"
             "fragment float4 fs_q(VOut in [[stage_in]]) { return in.col; }\n"
             "vertex VOut vs_fs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.col = float4(0); return o;\n"
             "}\n"
             "fragment float4 fs_resolve(VOut in [[stage_in]], texture2d_ms<float> ms [[texture(0)]]) {\n"
             "  uint2 xy = uint2(in.pos.xy);\n"
             "  float4 acc = float4(0.0);\n"
             "  for (uint s = 0; s < 4; ++s) acc += ms.read(xy, s);\n"
             "  return float4((acc * 0.25).rgb, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *p1 = [MTLRenderPipelineDescriptor new];
        p1.vertexFunction = [lib newFunctionWithName:@"vs_q"]; p1.fragmentFunction = [lib newFunctionWithName:@"fs_q"];
        p1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; p1.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso1 = [dev newRenderPipelineStateWithDescriptor:p1 error:&err];
        MTLRenderPipelineDescriptor *p2 = [MTLRenderPipelineDescriptor new];
        p2.vertexFunction = [lib newFunctionWithName:@"vs_fs"]; p2.fragmentFunction = [lib newFunctionWithName:@"fs_resolve"];
        p2.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso2 = [dev newRenderPipelineStateWithDescriptor:p2 error:&err];

        // Half-pixel shifted axis-aligned quad -> exact 2/4 coverage on edges on all 4x MSAA grids!
        float q[6][2] = {
            {-0.5f + 1.0f/64.0f, -0.5f + 1.0f/64.0f}, {0.5f - 1.0f/64.0f, -0.5f + 1.0f/64.0f}, {0.5f - 1.0f/64.0f, 0.5f - 1.0f/64.0f},
            {-0.5f + 1.0f/64.0f, -0.5f + 1.0f/64.0f}, {0.5f - 1.0f/64.0f,  0.5f - 1.0f/64.0f}, {-0.5f + 1.0f/64.0f, 0.5f - 1.0f/64.0f},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:q length:sizeof(q) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = msTex; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
            rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.12, 0.20, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            float col[4] = {0.95f, 0.55f, 0.15f, 1.0f};
            [enc setRenderPipelineState:pso1]; [enc setVertexBuffer:vb offset:0 atIndex:0]; [enc setVertexBytes:col length:16 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:pso2]; [enc setFragmentTexture:msTex atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_444_metal_texture2d_ms_direct_read", rt, W, H);
    }

    // 445. depth2d_array<float> (2 slices) + sample_compare (CSM shadow array)
    {
        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:W height:H mipmapped:NO];
        dd.textureType = MTLTextureType2DArray; dd.arrayLength = 2;
        dd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dArr = [dev newTextureWithDescriptor:dd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs_occ(constant float4 &r [[buffer(0)]], constant float &z [[buffer(1)]], uint vid [[vertex_id]]) {\n"
             "  float2 c[6] = { {0,0},{1,0},{1,1}, {0,0},{1,1},{0,1} };\n"
             "  VOut o; o.pos = float4(mix(r.xy, r.zw, c[vid]), z, 1.0); o.uv = c[vid]; return o;\n"
             "}\n"
             "vertex VOut vs_fs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_cmp(VOut in [[stage_in]], depth2d_array<float> da [[texture(0)]], sampler s [[sampler(0)]]) {\n"
             "  float2 uv = float2(in.uv.x, 1.0 - in.uv.y);\n"
             "  float c0 = da.sample_compare(s, uv, 0, 0.50);\n"
             "  float c1 = da.sample_compare(s, uv, 1, 0.50);\n"
             "  return float4(0.15 + 0.8 * c0, 0.15 + 0.8 * c1, 0.35, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pD = [MTLRenderPipelineDescriptor new];
        pD.vertexFunction = [lib newFunctionWithName:@"vs_occ"]; pD.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoD = [dev newRenderPipelineStateWithDescriptor:pD error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionLess; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPipelineDescriptor *pC = [MTLRenderPipelineDescriptor new];
        pC.vertexFunction = [lib newFunctionWithName:@"vs_fs"]; pC.fragmentFunction = [lib newFunctionWithName:@"fs_cmp"];
        pC.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoC = [dev newRenderPipelineStateWithDescriptor:pC error:&err];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cmpS = [dev newSamplerStateWithDescriptor:sd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        float rects[2][4] = { {-0.75f,-0.75f, 0.25f,0.25f}, {-0.25f,-0.25f, 0.75f,0.75f} };
        float zval = 0.30f;
        for (NSUInteger s = 0; s < 2; ++s) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.depthAttachment.texture = dArr; rpd.depthAttachment.slice = s;
            rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0; rpd.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoD]; [enc setDepthStencilState:dss];
            [enc setVertexBytes:rects[s] length:16 atIndex:0]; [enc setVertexBytes:&zval length:4 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoC]; [enc setFragmentTexture:dArr atIndex:0]; [enc setFragmentSamplerState:cmpS atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_445_metal_depth2d_array_sample_compare", rt, W, H);
    }

    // 446. BC2_RGBA + BC1_RGBA_sRGB compressed textures
    {
        MTLTextureDescriptor *td2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC2_RGBA width:16 height:16 mipmapped:NO];
        td2.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc2 = [dev newTextureWithDescriptor:td2];
        uint8_t d2[4*4*16];
        for (int by = 0; by < 4; ++by)
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *blk = d2 + (by * 4 + bx) * 16;
                // Explicit 4-bit alpha block (8 bytes)
                for (int k = 0; k < 8; ++k) blk[k] = (uint8_t)(0x4C + ((bx + by + k) & 3) * 0x11);
                uint16_t c0 = (uint16_t)((28 << 11) | ((by * 16 + 12) << 5) | 24);
                uint16_t c1 = (uint16_t)((4 << 11) | (8 << 5) | 6);
                blk[8] = c0 & 0xFF; blk[9] = c0 >> 8; blk[10] = c1 & 0xFF; blk[11] = c1 >> 8;
                blk[12] = 0xE4; blk[13] = 0xB1; blk[14] = 0x4E; blk[15] = 0x1B;
            }
        [bc2 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d2 bytesPerRow:4*16];

        MTLTextureDescriptor *td1s = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC1_RGBA_sRGB width:16 height:16 mipmapped:NO];
        td1s.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc1s = [dev newTextureWithDescriptor:td1s];
        uint8_t d1[4*4*8];
        for (int by = 0; by < 4; ++by)
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *blk = d1 + (by * 4 + bx) * 8;
                uint16_t c0 = (uint16_t)(((bx * 8 + 7) << 11) | (50 << 5) | (by * 8 + 7));
                uint16_t c1 = (uint16_t)((5 << 11) | (10 << 5) | 4);
                if (c0 <= c1) c0 = c1 + 1;
                blk[0] = c0 & 0xFF; blk[1] = c0 >> 8; blk[2] = c1 & 0xFF; blk[3] = c1 >> 8;
                blk[4] = 0x1B; blk[5] = 0x4E; blk[6] = 0xB1; blk[7] = 0xE4;
            }
        [bc1s replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d1 bytesPerRow:4*8];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t2 [[texture(0)]], texture2d<float> t1s [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  if (in.uv.x < 0.5) { float4 c = t2.sample(s, float2(in.uv.x*2.0, in.uv.y)); return float4(c.rgb * c.a, 1.0); }\n"
             "  return t1s.sample(s, float2((in.uv.x-0.5)*2.0, in.uv.y));\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:bc2 atIndex:0]; [enc setFragmentTexture:bc1s atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_446_metal_bc2_and_bc1_srgb_compressed", rt, W, H);
    }

    // 447. Non-indexed indirect draw (MTLDrawPrimitivesIndirectArguments with offset, vertexStart, baseInstance)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(const device float2 *p [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]]) {\n"
             "  float2 off = float2((float(iid) - 2.0) * 0.5, (iid % 2 == 0) ? 0.25 : -0.25);\n"
             "  VOut o; o.pos = float4(p[vid] * 0.1875 + off, 0, 1);\n"
             "  o.col = float4(0.15 + 0.25 * iid, 0.9 - 0.2 * iid, 0.5, 1.0); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        // 3 dummy vertices + 6 quad vertices -> vertexStart = 3
        float verts[9][2] = { {0,0},{0,0},{0,0}, {-1,-1},{1,-1},{1,1}, {-1,-1},{1,1},{-1,1} };
        MTLDrawPrimitivesIndirectArguments args[2] = {};
        args[1].vertexCount = 6; args[1].instanceCount = 3; args[1].vertexStart = 3; args[1].baseInstance = 1;
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.14, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:ib indirectBufferOffset:sizeof(MTLDrawPrimitivesIndirectArguments)];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_447_metal_non_indexed_indirect_draw", rt, W, H);
    }

    // 448. Compute threadgroup atomic_uint local tile histogram + threadgroup_barrier
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void tg_atomic_hist(texture2d<float, access::read> src [[texture(0)]],\n"
             "                           texture2d<float, access::write> dst [[texture(1)]],\n"
             "                           uint2 gid [[thread_position_in_grid]],\n"
             "                           uint2 tid [[thread_position_in_threadgroup]]) {\n"
             "  threadgroup atomic_uint bins[8];\n"
             "  if (tid.y == 0) atomic_store_explicit(&bins[tid.x], 0u, memory_order_relaxed);\n"
             "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "  float4 c = src.read(gid);\n"
             "  uint b = min(7u, uint(c.r * 8.0));\n"
             "  atomic_fetch_add_explicit(&bins[b], 1u, memory_order_relaxed);\n"
             "  threadgroup_barrier(mem_flags::mem_threadgroup);\n"
             "  uint cnt = atomic_load_explicit(&bins[tid.x], memory_order_relaxed);\n"
             "  float v = clamp(float(cnt) / 32.0, 0.0, 1.0);\n"
             "  dst.write(float4(v, float(tid.x) / 7.0 * 0.5, 1.0 - v, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"tg_atomic_hist"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:rt atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_448_metal_threadgroup_atomics_hist", rt, W, H);
    }

    // 449. 64-bit integer compute arithmetic (SplitMix64 hash)
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void hash64(texture2d<float, access::write> dst [[texture(0)]], uint2 gid [[thread_position_in_grid]]) {\n"
             "  ulong z = (ulong(gid.y) * 64ULL + ulong(gid.x) + 1ULL) * 0x9E3779B97F4A7C15ULL;\n"
             "  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;\n"
             "  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;\n"
             "  z = z ^ (z >> 31);\n"
             "  float r = float((z >>  0) & 0xFFULL) / 255.0;\n"
             "  float g = float((z >>  8) & 0xFFULL) / 255.0;\n"
             "  float b = float((z >> 16) & 0xFFULL) / 255.0;\n"
             "  dst.write(float4(r, g, b, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"hash64"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_449_metal_compute_int64_splitmix64", rt, W, H);
    }

    // 450. QuartzCore CAShapeLayer cubic+quad Bezier + CALayer zPosition ordering
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.09 green:0.11 blue:0.17 alpha:1.0].CGColor;
        // Added first but zPosition = 10 -> renders ON TOP!
        CALayer *topCard = [CALayer layer];
        topCard.frame = CGRectMake(18, 18, 60, 60);
        topCard.cornerRadius = 10.0;
        topCard.zPosition = 10.0;
        topCard.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.40 blue:0.20 alpha:0.9].CGColor;
        // Added second with zPosition = 2 -> renders UNDER topCard!
        CAShapeLayer *bez = [CAShapeLayer layer];
        bez.frame = CGRectMake(0, 0, 128, 128);
        bez.zPosition = 2.0;
        CGMutablePathRef path = CGPathCreateMutable();
        CGPathMoveToPoint(path, NULL, 16, 108);
        CGPathAddCurveToPoint(path, NULL, 40, 16, 88, 16, 112, 108);
        CGPathAddQuadCurveToPoint(path, NULL, 64, 72, 16, 108);
        CGPathCloseSubpath(path);
        bez.path = path; CGPathRelease(path);
        bez.fillColor = [NSColor colorWithSRGBRed:0.20 green:0.75 blue:0.95 alpha:1.0].CGColor;
        bez.strokeColor = [NSColor colorWithSRGBRed:1.0 green:0.90 blue:0.30 alpha:1.0].CGColor;
        bez.lineWidth = 4.0;
        [root addSublayer:topCard];
        [root addSublayer:bez];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL]; [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_450_ca_bezier_and_zposition", caRT, 128, 128);
    }

    // 451. MPSImageSubtract + MPSImageMultiply
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        id<MTLTexture> blur = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLTexture> diff = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        fill_test_pattern(src, W, H);
        MPSImageBox *box = [[MPSImageBox alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
        MPSImageSubtract *sub = [[MPSImageSubtract alloc] initWithDevice:dev];
        sub.bias = 0.5f;
        MPSImageMultiply *mul = [[MPSImageMultiply alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [box encodeToCommandBuffer:cb sourceTexture:src destinationTexture:blur];
        [sub encodeToCommandBuffer:cb primaryTexture:src secondaryTexture:blur destinationTexture:diff];
        [mul encodeToCommandBuffer:cb primaryTexture:diff secondaryTexture:src destinationTexture:rt];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_451_mps_subtract_and_multiply", rt, W, H);
    }

    // 452. CoreImage CIDifferenceBlendMode + CIExclusionBlendMode
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *lg = [CIFilter filterWithName:@"CILinearGradient"];
        [lg setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputPoint0"];
        [lg setValue:[CIVector vectorWithX:64 Y:64] forKey:@"inputPoint1"];
        [lg setValue:[CIColor colorWithRed:0.9 green:0.3 blue:0.7] forKey:@"inputColor0"];
        [lg setValue:[CIColor colorWithRed:0.2 green:0.8 blue:0.4] forKey:@"inputColor1"];
        CIFilter *df = [CIFilter filterWithName:@"CIDifferenceBlendMode"];
        [df setValue:[lg.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [df setValue:ciIn forKey:kCIInputBackgroundImageKey];
        CIFilter *ex = [CIFilter filterWithName:@"CIExclusionBlendMode"];
        [ex setValue:df.outputImage forKey:kCIInputImageKey];
        [ex setValue:ciIn forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[ex.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_452_ci_difference_exclusion_blends", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave36_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5aj: 2D CubeArray, RGB9E5/BGR10A2, BC6H, SampleID/Mask, BaseVtx/Inst, QuadOps, BlitMipSlice, CA Filters, MPSCNN, CI Wave 36 (10 cases: app2d_453..462) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 453. CubeMap Array (MTLTextureTypeCubeArray, 2 cubes = 12 faces)
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm size:8 mipmapped:NO];
        cd.textureType = MTLTextureTypeCubeArray; cd.arrayLength = 2; cd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> carr = [dev newTextureWithDescriptor:cd];
        for (NSUInteger s = 0; s < 12; ++s) {
            uint8_t px[8*8*4];
            uint8_t r = (uint8_t)(((s * 53 + 40) % 210) + 30);
            uint8_t g = (uint8_t)(((s * 97 + 60) % 210) + 30);
            uint8_t b = (uint8_t)(((s * 131 + 20) % 210) + 30);
            for (int i = 0; i < 64; ++i) { px[i*4+0]=r; px[i*4+1]=g; px[i*4+2]=b; px[i*4+3]=255; }
            [carr replaceRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0 slice:s withBytes:px bytesPerRow:8*4 bytesPerImage:8*8*4];
        }
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texturecube_array<float> ca [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  uint idx = (in.uv.y < 0.5) ? 0u : 1u;\n"
             "  float phi = (in.uv.x - 0.5) * 6.0;\n"
             "  float th  = (fract(in.uv.y * 2.0) - 0.5) * 2.8;\n"
             "  float3 dir = float3(cos(th)*cos(phi), sin(th), cos(th)*sin(phi));\n"
             "  return float4(ca.sample(s, dir, idx).rgb, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:carr atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_453_metal_cubemap_array_sample", rt, W, H);
    }

    // 454. RGB9E5Float (shared exponent HDR) + BGR10A2Unorm (macOS Display P3) textures
    {
        MTLTextureDescriptor *d9 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB9E5Float width:W height:H mipmapped:NO]; d9.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *db = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10A2Unorm width:W height:H mipmapped:NO]; db.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t9 = [dev newTextureWithDescriptor:d9];
        id<MTLTexture> tb = [dev newTextureWithDescriptor:db];
        uint32_t p9[64*64], pb[64*64];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                int i = y * 64 + x;
                // RGB9E5: exponent bias 15, mantissa 9 bits -> exp=15 means scale 2^(15-15-9) = 1/512; exp=16 -> 1/256
                uint32_t r9 = (uint32_t)(x * 7 + 32), g9 = (uint32_t)(y * 7 + 32), b9 = 256u, e5 = 15u;
                p9[i] = (r9 & 0x1FFu) | ((g9 & 0x1FFu) << 9) | ((b9 & 0x1FFu) << 18) | ((e5 & 0x1Fu) << 27);
                // BGR10A2: B[9:0], G[19:10], R[29:20], A[31:30]
                uint32_t b10 = (uint32_t)(x * 16), g10 = (uint32_t)(y * 16), r10 = (uint32_t)((63 - x) * 16);
                pb[i] = (b10 & 0x3FFu) | ((g10 & 0x3FFu) << 10) | ((r10 & 0x3FFu) << 20) | (3u << 30);
            }
        [t9 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:p9 bytesPerRow:W*4];
        [tb replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:pb bytesPerRow:W*4];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  return (in.uv.x < 0.5) ? float4(clamp(a.sample(s, in.uv).rgb, 0.0, 1.0), 1.0) : b.sample(s, in.uv);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t9 atIndex:0]; [enc setFragmentTexture:tb atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_454_metal_rgb9e5_and_bgr10a2_formats", rt, W, H);
    }

    // 455. BC6H_RGBUfloat compressed HDR texture (Mode 11: 5-bit mode 0b00011, 10-bit RGB endpoints, 4-bit indices)
    {
        MTLTextureDescriptor *td6 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBC6H_RGBUfloat width:16 height:16 mipmapped:NO];
        td6.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> bc6 = [dev newTextureWithDescriptor:td6];
        uint8_t d6[4*4*16];
        memset(d6, 0, sizeof(d6));
        for (int by = 0; by < 4; ++by)
            for (int bx = 0; bx < 4; ++bx) {
                uint8_t *blk = d6 + (by * 4 + bx) * 16;
                // BC6H Mode 11: mode bits [4:0] = 0b00011 (3), rw[9:0]@5, gw[9:0]@15, bw[9:0]@25, rx[9:0]@35, gx[9:0]@45, bx[9:0]@55
                uint64_t lo = 3ULL;
                uint64_t r0 = (uint64_t)(200 + bx * 120), g0 = (uint64_t)(200 + by * 120), b0 = 300ULL;
                uint64_t r1 = 480ULL, g1 = 450ULL, b1 = 420ULL;
                lo |= (r0 << 5) | (g0 << 15) | (b0 << 25) | (r1 << 35) | (g1 << 45) | ((b1 & 0x1FFULL) << 55);
                uint64_t hi = (b1 >> 9) | (0xFEDCBA9876543210ULL & ~1ULL);
                memcpy(blk, &lo, 8); memcpy(blk + 8, &hi, 8);
            }
        [bc6 replaceRegion:MTLRegionMake2D(0,0,16,16) mipmapLevel:0 withBytes:d6 bytesPerRow:4*16];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  float3 hdr = t.sample(s, in.uv).rgb;\n"
             "  return float4(hdr / (1.0 + hdr), 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:bc6 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_455_metal_bc6h_rgbufloat_hdr", rt, W, H);
    }

    // 456. 4x MSAA per-sample shading [[sample_id]] + output [[sample_mask]]
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        md.textureType = MTLTextureType2DMultisample; md.sampleCount = 4; md.usage = MTLTextureUsageRenderTarget; md.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [dev newTextureWithDescriptor:md];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "struct FOut { float4 col [[color(0)]]; uint mask [[sample_mask]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment FOut fs(VOut in [[stage_in]], uint sid [[sample_id]]) {\n"
             "  FOut o;\n"
             "  o.col = (sid < 2u) ? float4(0.95, 0.30, 0.20, 1.0) : float4(0.20, 0.80, 0.95, 1.0);\n"
             "  // Left half writes all 4 samples, right half masks to samples 0 & 2 only (0x5)\n"
             "  o.mask = (in.uv.x < 0.5) ? 0xFu : 0x5u;\n"
             "  return o;\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm; pd.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = ms; rpd.colorAttachments[0].resolveTexture = rt;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.10, 0.10, 0.18, 1.0);
        rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_456_metal_msaa_sample_id_and_mask", rt, W, H);
    }

    // 457. [[base_vertex]] and [[base_instance]] vertex builtins with drawIndexedPrimitives
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(const device float2 *p [[buffer(0)]], uint vid [[vertex_id]], uint iid [[instance_id]],\n"
             "               uint bv [[base_vertex]], uint bi [[base_instance]]) {\n"
             "  uint localInst = iid - bi;\n"
             "  float2 off = float2((float(localInst) - 0.5) * 0.875, 0.0);\n"
             "  VOut o; o.pos = float4(p[vid] * 0.375 + off, 0, 1);\n"
             "  o.col = float4(float(bv) / 8.0, float(bi) / 8.0, float(localInst) * 0.5 + 0.25, 1.0);\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        float verts[8][2] = { {0,0},{0,0},{0,0},{0,0}, {-1,-1},{1,-1},{1,1},{-1,1} };
        uint16_t idx[6] = { 0,1,2, 0,2,3 };
        id<MTLBuffer> vb = [dev newBufferWithBytes:verts length:sizeof(verts) options:MTLResourceStorageModeShared];
        id<MTLBuffer> ib = [dev newBufferWithBytes:idx   length:sizeof(idx)   options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.06, 0.08, 0.14, 1.0); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16
                       indexBuffer:ib indexBufferOffset:0 instanceCount:2 baseVertex:4 baseInstance:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_457_metal_base_vertex_base_instance", rt, W, H);
    }

    // 458. Quad-group intrinsics: quad_shuffle_xor + quad_broadcast (always 4-lane per Metal spec!)
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void quad_ops(texture2d<float, access::read> src [[texture(0)]],\n"
             "                     texture2d<float, access::write> dst [[texture(1)]],\n"
             "                     uint2 gid [[thread_position_in_grid]]) {\n"
             "  float4 c = src.read(gid);\n"
             "  float r = quad_shuffle_xor(c.r, 1u);\n"
             "  float g = quad_shuffle_xor(c.g, 2u);\n"
             "  float b = quad_broadcast(c.b, 0u);\n"
             "  dst.write(float4(r, g, b, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"quad_ops"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:src atIndex:0]; [ce setTexture:rt atIndex:1];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_458_metal_quad_shuffle_and_broadcast", rt, W, H);
    }

    // 459. Cross-mip & cross-slice Blit copyFromTexture between 2DArray textures
    {
        MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        sd.textureType = MTLTextureType2DArray; sd.arrayLength = 2; sd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> srcArr = [dev newTextureWithDescriptor:sd];
        uint8_t px[64*64*4];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x) {
                int i = (y*64+x)*4;
                px[i+0] = (uint8_t)(x * 4); px[i+1] = (uint8_t)(y * 4); px[i+2] = 200; px[i+3] = 255;
            }
        [srcArr replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0 slice:0 withBytes:px bytesPerRow:64*4 bytesPerImage:64*64*4];

        MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:32 height:32 mipmapped:NO];
        dd.textureType = MTLTextureType2DArray; dd.arrayLength = 2; dd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> dstArr = [dev newTextureWithDescriptor:dd];

        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d_array<float> a [[texture(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  return a.sample(s, in.uv, 1);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit generateMipmapsForTexture:srcArr];
        [blit copyFromTexture:srcArr sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(32,32,1)
                    toTexture:dstArr destinationSlice:1 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [blit endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:dstArr atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_459_metal_blit_cross_mip_slice", rt, W, H);
    }

    // 460. QuartzCore CALayer.filters (live CIGaussianBlur + CIColorControls attached to CALayer)
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.10 green:0.12 blue:0.18 alpha:1.0].CGColor;
        CALayer *box = [CALayer layer];
        box.frame = CGRectMake(24, 24, 80, 80);
        box.cornerRadius = 16.0;
        box.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.45 blue:0.15 alpha:1.0].CGColor;
        CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"];
        [blur setDefaults]; [blur setValue:@3.0 forKey:kCIInputRadiusKey];
        CIFilter *cc = [CIFilter filterWithName:@"CIColorControls"];
        [cc setDefaults]; [cc setValue:@1.4 forKey:kCIInputSaturationKey];
        box.filters = @[blur, cc];
        [root addSublayer:box];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL]; [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_460_ca_layer_ci_filters", caRT, 128, 128);
    }

    // 461. MPSCNNNeuronSigmoid + MPSCNNNeuronTanH on MPSImage
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        MPSImageDescriptor *idsc = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatUnorm8 width:W height:H featureChannels:4];
        idsc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MPSImage *mIn  = [[MPSImage alloc] initWithTexture:src featureChannels:4];
        MPSImage *mMid = [[MPSImage alloc] initWithDevice:dev imageDescriptor:idsc];
        MPSImage *mOut = [[MPSImage alloc] initWithTexture:rt featureChannels:4];
        MPSCNNNeuronSigmoid *sig = [[MPSCNNNeuronSigmoid alloc] initWithDevice:dev];
        MPSCNNNeuronTanH *tanhN = [[MPSCNNNeuronTanH alloc] initWithDevice:dev a:1.5f b:1.0f];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [sig encodeToCommandBuffer:cb sourceImage:mIn destinationImage:mMid];
        [tanhN encodeToCommandBuffer:cb sourceImage:mMid destinationImage:mOut];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_461_mpscnn_sigmoid_tanh", rt, W, H);
    }

    // 462. CoreImage CIPinchDistortion -> CIVortexDistortion
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *pin = [CIFilter filterWithName:@"CIPinchDistortion"];
        [pin setValue:ciIn forKey:kCIInputImageKey];
        [pin setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [pin setValue:@28.0 forKey:kCIInputRadiusKey];
        [pin setValue:@0.5 forKey:kCIInputScaleKey];
        CIFilter *vor = [CIFilter filterWithName:@"CIVortexDistortion"];
        [vor setValue:[pin.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] forKey:kCIInputImageKey];
        [vor setValue:[CIVector vectorWithX:32 Y:32] forKey:kCIInputCenterKey];
        [vor setValue:@26.0 forKey:kCIInputRadiusKey];
        [vor setValue:@3.5 forKey:kCIInputAngleKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[vor.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_462_ci_pinch_and_vortex_distortion", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

static void run_2d_app_wave37_suite(id<MTLDevice> dev, id<MTLCommandQueue> queue, const char *out_dir) {
    fprintf(stderr, "[real_diff] === Suite 5ak: 2D DepthCube, 32-bit Fmts, SamplerLOD, PrimID, SrcAlphaSat, VDescInt, MTLHeap, CATransformLayer, MPSCNNPool, CI Wave 37 (10 cases: app2d_463..472) ===\n");
    const NSUInteger W = 64, H = 64;
    id<MTLTexture> rt = make_rgba8_tex(dev, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);

    // 463. depthcube<float> 6-face depth render + sample_compare
    {
        MTLTextureDescriptor *cd = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatDepth32Float size:16 mipmapped:NO];
        cd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> dCube = [dev newTextureWithDescriptor:cd];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs_z(constant float &z [[buffer(0)]], uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], z, 1.0); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs_cmp(VOut in [[stage_in]], depthcube<float> dc [[texture(0)]], sampler s [[sampler(0)]]) {\n"
             "  float phi = (in.uv.x - 0.5) * 6.0;\n"
             "  float th  = (in.uv.y - 0.5) * 2.8;\n"
             "  float3 dir = float3(cos(th)*cos(phi), sin(th), cos(th)*sin(phi));\n"
             "  float c1 = dc.sample_compare(s, dir, 0.35);\n"
             "  float c2 = dc.sample_compare(s, dir, 0.65);\n"
             "  return float4(0.15 + 0.8 * c1, 0.15 + 0.8 * c2, 0.4, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pD = [MTLRenderPipelineDescriptor new];
        pD.vertexFunction = [lib newFunctionWithName:@"vs_z"]; pD.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> psoD = [dev newRenderPipelineStateWithDescriptor:pD error:&err];
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new]; dsd.depthCompareFunction = MTLCompareFunctionAlways; dsd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [dev newDepthStencilStateWithDescriptor:dsd];
        MTLRenderPipelineDescriptor *pC = [MTLRenderPipelineDescriptor new];
        pC.vertexFunction = [lib newFunctionWithName:@"vs_z"]; pC.fragmentFunction = [lib newFunctionWithName:@"fs_cmp"];
        pC.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> psoC = [dev newRenderPipelineStateWithDescriptor:pC error:&err];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest; sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.compareFunction = MTLCompareFunctionLess;
        id<MTLSamplerState> cmpS = [dev newSamplerStateWithDescriptor:sd];

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        float faceZ[6] = { 0.2f, 0.5f, 0.8f, 0.2f, 0.5f, 0.8f };
        for (NSUInteger f = 0; f < 6; ++f) {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.depthAttachment.texture = dCube; rpd.depthAttachment.slice = f;
            rpd.depthAttachment.loadAction = MTLLoadActionClear; rpd.depthAttachment.clearDepth = 1.0; rpd.depthAttachment.storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            [enc setRenderPipelineState:psoD]; [enc setDepthStencilState:dss];
            [enc setVertexBytes:&faceZ[f] length:4 atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        {
            MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
            rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
            float z0 = 0.0f;
            [enc setRenderPipelineState:psoC]; [enc setVertexBytes:&z0 length:4 atIndex:0];
            [enc setFragmentTexture:dCube atIndex:0]; [enc setFragmentSamplerState:cmpS atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_463_metal_depthcube_sample_compare", rt, W, H);
    }

    // 464. 128-bit & 64-bit textures: RGBA32Float + RG32Float + RGBA32Uint + RGBA32Sint
    {
        MTLTextureDescriptor *d1 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:W height:H mipmapped:NO]; d1.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d2 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Uint  width:W height:H mipmapped:NO]; d2.usage = MTLTextureUsageShaderRead;
        MTLTextureDescriptor *d3 = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Sint  width:W height:H mipmapped:NO]; d3.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t1 = [dev newTextureWithDescriptor:d1];
        id<MTLTexture> t2 = [dev newTextureWithDescriptor:d2];
        id<MTLTexture> t3 = [dev newTextureWithDescriptor:d3];
        float *b1 = (float *)malloc(W*H*16); uint32_t *b2 = (uint32_t *)malloc(W*H*16); int32_t *b3 = (int32_t *)malloc(W*H*16);
        for (NSUInteger y = 0; y < H; ++y)
            for (NSUInteger x = 0; x < W; ++x) {
                NSUInteger i = (y*W+x)*4;
                b1[i+0] = x/63.0f; b1[i+1] = y/63.0f; b1[i+2] = 0.5f; b1[i+3] = 1.0f;
                b2[i+0] = (uint32_t)(x*4); b2[i+1] = (uint32_t)(y*4); b2[i+2] = (uint32_t)((x^y)*4); b2[i+3] = 255;
                b3[i+0] = (int32_t)((int)x-32)*4; b3[i+1] = (int32_t)((int)y-32)*4; b3[i+2] = 64; b3[i+3] = 127;
            }
        [t1 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b1 bytesPerRow:W*16];
        [t2 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b2 bytesPerRow:W*16];
        [t3 replaceRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0 withBytes:b3 bytesPerRow:W*16];
        free(b1); free(b2); free(b3);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> f [[texture(0)]], texture2d<uint> u [[texture(1)]], texture2d<int> s [[texture(2)]]) {\n"
             "  uint2 xy = uint2(in.pos.xy);\n"
             "  float r = f.read(xy).r;\n"
             "  float g = float(u.read(xy).b) / 255.0;\n"
             "  float b = clamp(float(s.read(xy).g) / 256.0 + 0.5, 0.0, 1.0);\n"
             "  return float4(r, g, b, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:t1 atIndex:0]; [enc setFragmentTexture:t2 atIndex:1]; [enc setFragmentTexture:t3 atIndex:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_464_metal_128bit_rgba32_f_u_s", rt, W, H);
    }

    // 465. Sampler lodMinClamp / lodMaxClamp + maxAnisotropy
    {
        MTLTextureDescriptor *md = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
        md.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> mip = [dev newTextureWithDescriptor:md];
        fill_test_pattern(mip, 64, 64);
        MTLSamplerDescriptor *sd1 = [MTLSamplerDescriptor new];
        sd1.minFilter = sd1.magFilter = MTLSamplerMinMagFilterLinear; sd1.mipFilter = MTLSamplerMipFilterNearest;
        sd1.lodMinClamp = 2.0f; sd1.lodMaxClamp = 2.0f;
        MTLSamplerDescriptor *sd2 = [MTLSamplerDescriptor new];
        sd2.minFilter = sd2.magFilter = MTLSamplerMinMagFilterLinear; sd2.mipFilter = MTLSamplerMipFilterNearest;
        sd2.lodMinClamp = 1.0f; sd2.lodMaxClamp = 1.0f; sd2.maxAnisotropy = 4;
        id<MTLSamplerState> s1 = [dev newSamplerStateWithDescriptor:sd1];
        id<MTLSamplerState> s2 = [dev newSamplerStateWithDescriptor:sd2];
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s1 [[sampler(0)]], sampler s2 [[sampler(1)]]) {\n"
             "  return (in.uv.x < 0.5) ? t.sample(s1, in.uv) : t.sample(s2, in.uv);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder]; [bl generateMipmapsForTexture:mip]; [bl endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:mip atIndex:0];
        [enc setFragmentSamplerState:s1 atIndex:0]; [enc setFragmentSamplerState:s2 atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_465_metal_sampler_lod_clamp_aniso", rt, W, H);
    }

    // 466. Compute grid & threadgroup builtins: [[threadgroups_per_grid]], [[threads_per_threadgroup]], [[thread_index_in_threadgroup]]
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "kernel void grid_builtins(texture2d<float, access::write> dst [[texture(0)]],\n"
             "                          uint2 gid [[thread_position_in_grid]],\n"
             "                          uint2 tgid [[threadgroup_position_in_grid]],\n"
             "                          uint2 ntg [[threadgroups_per_grid]],\n"
             "                          uint2 tgsz [[threads_per_threadgroup]],\n"
             "                          uint tidx [[thread_index_in_threadgroup]]) {\n"
             "  float r = float(tgid.x) / float(ntg.x);\n"
             "  float g = float(tgid.y) / float(ntg.y);\n"
             "  float b = float(tidx) / float(tgsz.x * tgsz.y);\n"
             "  dst.write(float4(r, g, b, 1.0), gid);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        id<MTLComputePipelineState> cps = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"grid_builtins"] error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:cps]; [ce setTexture:rt atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(8, 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [ce endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_466_metal_compute_grid_tg_builtins", rt, W, H);
    }

    // 467. MTLBlendFactorSourceAlphaSaturated front-to-back compositing
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], constant float4 &c [[buffer(0)]]) {\n"
             "  return float4(c.rgb * in.uv.x, c.a * in.uv.y);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.colorAttachments[0].blendingEnabled = YES;
        pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlphaSaturated;
        pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 0.4); rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        float c1[4] = {0.9f, 0.4f, 0.2f, 0.7f}, c2[4] = {0.2f, 0.8f, 0.9f, 0.8f};
        [enc setFragmentBytes:c1 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setFragmentBytes:c2 length:16 atIndex:0]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_467_metal_blend_src_alpha_saturated", rt, W, H);
    }

    // 468. Vertex formats: UChar2Normalized, Char4Normalized, UShort2Normalized, Int2, UInt2
    {
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VIn {\n"
             "  float2 pos  [[attribute(0)]];\n"
             "  float4 s8   [[attribute(1)]];\n"
             "  float2 u16  [[attribute(2)]];\n"
             "  int2   i32  [[attribute(3)]];\n"
             "  uint2  u32  [[attribute(4)]];\n"
             "};\n"
             "struct VOut { float4 pos [[position]]; float4 col; };\n"
             "vertex VOut vs(VIn in [[stage_in]]) {\n"
             "  VOut o; o.pos = float4(in.pos * 1.75 - 0.875, 0, 1);\n"
             "  float r = clamp(in.s8.x * 0.5 + 0.5, 0.0, 1.0);\n"
             "  float g = in.u16.x * 0.5 + float(in.i32.x + 10) / 40.0;\n"
             "  float b = float(in.u32.x) / 100.0;\n"
             "  o.col = float4(r, clamp(g, 0.0, 1.0), clamp(b, 0.0, 1.0), 1.0);\n"
             "  return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]]) { return in.col; }\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatUChar2Normalized;  vd.attributes[0].offset = 0;  vd.attributes[0].bufferIndex = 0;
        vd.attributes[1].format = MTLVertexFormatChar4Normalized;   vd.attributes[1].offset = 4;  vd.attributes[1].bufferIndex = 0;
        vd.attributes[2].format = MTLVertexFormatUShort2Normalized; vd.attributes[2].offset = 8;  vd.attributes[2].bufferIndex = 0;
        vd.attributes[3].format = MTLVertexFormatInt2;              vd.attributes[3].offset = 12; vd.attributes[3].bufferIndex = 0;
        vd.attributes[4].format = MTLVertexFormatUInt2;             vd.attributes[4].offset = 20; vd.attributes[4].bufferIndex = 0;
        vd.layouts[0].stride = 28; vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.vertexDescriptor = vd; pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        struct { uint8_t px, py, pad0, pad1; int8_t sx, sy, sz, sw; uint16_t ux, uy; int32_t ix, iy; uint32_t ux32, uy32; } v[6] = {
            {  0,  0,0,0, -120,  60, 0,127,  5000,10000, -5, 0, 15, 0},
            {255,  0,0,0,  120, -60, 0,127, 60000,20000, 10, 0, 90, 0},
            {255,255,0,0,   80, 120, 0,127, 40000,55000,  5, 0, 50, 0},
            {  0,  0,0,0, -120,  60, 0,127,  5000,10000, -5, 0, 15, 0},
            {255,255,0,0,   80, 120, 0,127, 40000,55000,  5, 0, 50, 0},
            {  0,255,0,0,  -60, 100, 0,127, 25000,60000,  2, 0, 80, 0},
        };
        id<MTLBuffer> vb = [dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso]; [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_468_metal_vertex_fmts_uchar_short_int", rt, W, H);
    }

    // 469. MTLHeap placed buffer + placed texture
    {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 1024 * 1024;
        hd.storageMode = MTLStorageModePrivate;
        hd.hazardTrackingMode = MTLHazardTrackingModeTracked;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModePrivate; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> heapTex = [heap newTextureWithDescriptor:td];
        id<MTLBuffer> heapBuf = [heap newBufferWithLength:64 options:MTLResourceStorageModePrivate];
        float tint[4] = {0.85f, 0.95f, 0.70f, 1.0f};
        id<MTLBuffer> stageBuf = [dev newBufferWithBytes:tint length:16 options:MTLResourceStorageModeShared];
        id<MTLTexture> stageTex = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(stageTex, W, H);
        NSString *msl =
            @"#include <metal_stdlib>\n"
             "using namespace metal;\n"
             "struct VOut { float4 pos [[position]]; float2 uv; };\n"
             "vertex VOut vs(uint vid [[vertex_id]]) {\n"
             "  float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };\n"
             "  VOut o; o.pos = float4(p[vid], 0, 1); o.uv = p[vid] * 0.5 + 0.5; return o;\n"
             "}\n"
             "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], constant float4 &tint [[buffer(0)]]) {\n"
             "  constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
             "  return float4(t.sample(s, in.uv).rgb * tint.rgb, 1.0);\n"
             "}\n";
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromBuffer:stageBuf sourceOffset:0 toBuffer:heapBuf destinationOffset:0 size:16];
        [bl copyFromTexture:stageTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                  toTexture:heapTex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [bl endEncoding];
        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = rt; rpd.colorAttachments[0].loadAction = MTLLoadActionClear; rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc useHeap:heap stages:MTLRenderStageFragment];
        [enc setRenderPipelineState:pso]; [enc setFragmentTexture:heapTex atIndex:0]; [enc setFragmentBuffer:heapBuf offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_469_metal_heap_placed_buf_tex", rt, W, H);
    }

    // 470. QuartzCore CATransformLayer (true 3D child hierarchy)
    {
        id<MTLTexture> caRT = make_rgba8_tex(dev, 128, 128, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        CALayer *root = [CALayer layer];
        root.frame = CGRectMake(0, 0, 128, 128);
        root.backgroundColor = [NSColor colorWithSRGBRed:0.08 green:0.10 blue:0.16 alpha:1.0].CGColor;
        CATransformLayer *xf = [CATransformLayer layer];
        xf.frame = CGRectMake(0, 0, 128, 128);
        CATransform3D t = CATransform3DIdentity; t.m34 = -1.0 / 280.0;
        t = CATransform3DRotate(t, 0.4, 0, 1, 0);
        xf.transform = t;
        CALayer *back = [CALayer layer];
        back.frame = CGRectMake(24, 24, 80, 80); back.zPosition = -15.0; back.cornerRadius = 10.0;
        back.backgroundColor = [NSColor colorWithSRGBRed:0.20 green:0.55 blue:0.95 alpha:1.0].CGColor;
        CALayer *front = [CALayer layer];
        front.frame = CGRectMake(36, 36, 56, 56); front.zPosition = 20.0; front.cornerRadius = 8.0;
        front.backgroundColor = [NSColor colorWithSRGBRed:0.95 green:0.65 blue:0.15 alpha:1.0].CGColor;
        [xf addSublayer:back]; [xf addSublayer:front];
        [root addSublayer:xf];

        CARenderer *ren = [CARenderer rendererWithMTLTexture:caRT options:@{kCARendererMetalCommandQueue: queue}];
        ren.layer = root; ren.bounds = CGRectMake(0, 0, 128, 128);
        [CATransaction flush];
        [ren beginFrameAtTime:0.0 timeStamp:NULL]; [ren addUpdateRect:CGRectMake(0, 0, 128, 128)];
        [ren render]; [ren endFrame];
        id<MTLCommandBuffer> cb = [queue commandBuffer]; [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_470_ca_transform_layer_3d", caRT, 128, 128);
    }

    // 471. MPSCNNPoolingMax (2x2 stride 2) + MPSCNNSoftMax
    {
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        MPSImageDescriptor *d32 = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatUnorm8 width:32 height:32 featureChannels:4];
        d32.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        MPSImage *mIn  = [[MPSImage alloc] initWithTexture:src featureChannels:4];
        MPSImage *mPool = [[MPSImage alloc] initWithDevice:dev imageDescriptor:d32];
        MPSImage *mSoft = [[MPSImage alloc] initWithDevice:dev imageDescriptor:d32];
        MPSCNNPoolingMax *pmax = [[MPSCNNPoolingMax alloc] initWithDevice:dev kernelWidth:2 kernelHeight:2 strideInPixelsX:2 strideInPixelsY:2];
        pmax.offset = (MPSOffset){1, 1, 0};
        MPSCNNSoftMax *smax = [[MPSCNNSoftMax alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [pmax encodeToCommandBuffer:cb sourceImage:mIn destinationImage:mPool];
        [smax encodeToCommandBuffer:cb sourceImage:mPool destinationImage:mSoft];
        [cb commit]; [cb waitUntilCompleted];
        uint8_t p32[32*32*4], vis[64*64*4];
        [mSoft.texture getBytes:p32 bytesPerRow:32*4 fromRegion:MTLRegionMake2D(0,0,32,32) mipmapLevel:0];
        for (int y = 0; y < 64; ++y)
            for (int x = 0; x < 64; ++x)
                memcpy(vis + (y*64+x)*4, p32 + ((y/2)*32 + (x/2))*4, 4);
        write_raw(out_dir, "app2d_471_mpscnn_poolmax_softmax", vis, sizeof(vis), "u8x4");
    }

    // 472. CoreImage CIOverlayBlendMode -> CISoftLightBlendMode -> CIHardLightBlendMode
    {
        CIContext *ciCtx = [CIContext contextWithMTLDevice:dev];
        CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLTexture> src = make_rgba8_tex(dev, W, H, MTLTextureUsageShaderRead);
        fill_test_pattern(src, W, H);
        CIImage *ciIn = [[CIImage alloc] initWithMTLTexture:src options:@{kCIImageColorSpace: (__bridge id)srgb}];
        CIFilter *lg = [CIFilter filterWithName:@"CILinearGradient"];
        [lg setValue:[CIVector vectorWithX:0 Y:0] forKey:@"inputPoint0"];
        [lg setValue:[CIVector vectorWithX:64 Y:64] forKey:@"inputPoint1"];
        [lg setValue:[CIColor colorWithRed:0.95 green:0.75 blue:0.2] forKey:@"inputColor0"];
        [lg setValue:[CIColor colorWithRed:0.2 green:0.3 blue:0.9] forKey:@"inputColor1"];
        CIImage *gImg = [lg.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)];
        CIFilter *ov = [CIFilter filterWithName:@"CIOverlayBlendMode"];
        [ov setValue:gImg forKey:kCIInputImageKey]; [ov setValue:ciIn forKey:kCIInputBackgroundImageKey];
        CIFilter *sl = [CIFilter filterWithName:@"CISoftLightBlendMode"];
        [sl setValue:ov.outputImage forKey:kCIInputImageKey]; [sl setValue:gImg forKey:kCIInputBackgroundImageKey];
        CIFilter *hl = [CIFilter filterWithName:@"CIHardLightBlendMode"];
        [hl setValue:sl.outputImage forKey:kCIInputImageKey]; [hl setValue:ciIn forKey:kCIInputBackgroundImageKey];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [ciCtx render:[hl.outputImage imageByCroppingToRect:CGRectMake(0,0,64,64)] toMTLTexture:rt commandBuffer:cb bounds:CGRectMake(0,0,64,64) colorSpace:srgb];
        [cb commit]; [cb waitUntilCompleted];
        dump_tex_rgba8(out_dir, "app2d_472_ci_overlay_soft_hard_blends", rt, W, H);
        CGColorSpaceRelease(srgb);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "Usage: %s <out_dir> [ci|mps|scn|ca|2d|2d2|sk|all]\n", argv[0]);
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
        if (strcmp(which, "all") == 0 || strcmp(which, "2d") == 0)  run_2d_app_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d2") == 0) run_2d_app_wave2_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d3") == 0) run_2d_app_wave3_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d4") == 0) run_2d_app_wave4_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d5") == 0) run_2d_app_wave5_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d6") == 0) run_2d_app_wave6_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d7") == 0) run_2d_app_wave7_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d8") == 0) run_2d_app_wave8_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d9") == 0) run_2d_app_wave9_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d10") == 0) run_2d_app_wave10_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d11") == 0) run_2d_app_wave11_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d12") == 0) run_2d_app_wave12_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d13") == 0) run_2d_app_wave13_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d14") == 0) run_2d_app_wave14_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d15") == 0) run_2d_app_wave15_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d16") == 0) run_2d_app_wave16_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d17") == 0) run_2d_app_wave17_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d18") == 0) run_2d_app_wave18_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d19") == 0) run_2d_app_wave19_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d20") == 0) run_2d_app_wave20_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d21") == 0) run_2d_app_wave21_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d22") == 0) run_2d_app_wave22_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d23") == 0) run_2d_app_wave23_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d24") == 0) run_2d_app_wave24_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d25") == 0) run_2d_app_wave25_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d26") == 0) run_2d_app_wave26_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d27") == 0) run_2d_app_wave27_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d28") == 0) run_2d_app_wave28_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d29") == 0) run_2d_app_wave29_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d30") == 0) run_2d_app_wave30_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d31") == 0) run_2d_app_wave31_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d32") == 0) run_2d_app_wave32_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d33") == 0) run_2d_app_wave33_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d34") == 0) run_2d_app_wave34_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d35") == 0) run_2d_app_wave35_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d36") == 0) run_2d_app_wave36_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "2d37") == 0) run_2d_app_wave37_suite(dev, queue, out_dir);
        if (strcmp(which, "all") == 0 || strcmp(which, "sk") == 0)  run_spritekit_suite(dev, queue, out_dir);

        if (g_manifest) fclose(g_manifest);
        fprintf(stderr, "[real_diff] DONE -> %s\n", out_dir);
    }
    return 0;
}
