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
    CGColorSpaceRelease(cs);
}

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
