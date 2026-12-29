//
//  uma_frame_probe.m
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>
#import <sys/sysctl.h>
#import <errno.h>
#import <time.h>

enum { width = 3840, height = 2160, clipLength = 30, frames = 120 };
typedef enum { churn, reuse, overlay, serial, pipeline, stack, mixed } Mode;
static const char *modeNames[] = {"churn", "reuse", "overlay", "serial", "pipeline", "stack", "mixed"};

// The source remains 4K60. A display-paced stress run can request another cadence.
static double targetHz = 60;

static void check(OSStatus status, const char *stage) {
    if (status) {
        fprintf(stderr, "%s failed (%d)\n", stage, (int)status);
        exit(1);
    }
}

static double nowMS(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-6;
}

// Global driver counters. Older versions do not expose every field.
static void sampleUMA(bool finish) {
    static const char *names[] = {"textures", "pool_large_requests", "hot_cache_hits", "hot_cache_mapped_hits",
                                  "hot_cache_medium_mapped_hits", "mapping_orphaned", "unmap_va_managed_calls", "map_va_ns", "unmap_va_ns",
                                  "allocation_failures", "mapping_tracking_failures", "mapping_va_changes",
                                  "scanout_denials", "pte_fallbacks", "pte_map_batches", "pte_map_entries",
                                  "mapping_tracked_total", "mapping_inline", "map_va_count", "unmap_va_count",
                                  "pool_requests", "pool_misses", "hot_cache_misses", "hot_cache_stores",
                                  "native_small_reservations", "native_small_fallback_budget",
                                  "native_small_tracking_failures", "unwire_count", "rewire_count"};
    static uint64_t initial[sizeof(names) / sizeof(names[0])];
    static bool seenUMA[sizeof(names) / sizeof(names[0])];
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        char key[96];
        snprintf(key, sizeof(key), "debug.turboapu_uma.%s", names[i]);
        uint64_t value;
        size_t size = sizeof(value);
        int rc = sysctlbyname(key, &value, &size, NULL, 0);
        if ((rc && errno != ENOENT) || (!rc && size != sizeof(value))) { check(-1, key); }
        bool present = rc == 0;
        if (!finish) { seenUMA[i] = present; }
        if (seenUMA[i] != present) { check(-1, "counter availability changed"); }
        if (!present) { continue; }
        if (!finish) { initial[i] = value; }
        else if (value < initial[i]) { check(-1, "counter decreased"); }
        else { printf("UMA delta  %s  %llu\n", names[i], value - initial[i]); }
    }
    static const char *vcn[] = {"engine_resets", "group_resets", "fence_replays", "faults_cleared"};
    static uint32_t before[sizeof(vcn) / sizeof(vcn[0])];
    static bool seenVCN[sizeof(vcn) / sizeof(vcn[0])];
    for (size_t i = 0; i < sizeof(vcn) / sizeof(vcn[0]); ++i) {
        char key[80];
        snprintf(key, sizeof(key), "debug.turboapu_vcn.%s", vcn[i]);
        uint32_t value;
        size_t size = sizeof(value);
        int rc = sysctlbyname(key, &value, &size, NULL, 0);
        if ((rc && errno != ENOENT) || (!rc && size != sizeof(value))) { check(-1, key); }
        bool present = rc == 0;
        if (!finish) { seenVCN[i] = present; }
        if (seenVCN[i] != present) { check(-1, "counter availability changed"); }
        if (!present) { continue; }
        if (!finish) { before[i] = value; }
        else if (value < before[i]) { check(-1, "counter decreased"); }
        else { printf("VCN delta  %s  %u\n", vcn[i], value - before[i]); }
    }
}

static int compareMS(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void report(const char *label, double *times) {
    qsort(times, frames, sizeof(double), compareMS);
    int slow = 0;
    for (int i = 0; i < frames; ++i) { slow += times[i] > 1000.0 / targetHz; }
    printf("%-14s p50 %.2f  p95 %.2f  p99 %.2f  max %.2f ms  over %.2f ms %d/%d\n", label,
           times[frames / 2 - 1], times[(frames * 95 + 99) / 100 - 1], times[(frames * 99 + 99) / 100 - 1],
           times[frames - 1], 1000.0 / targetHz, slow, frames);
}

// Generate a short IP sequence in memory. Encoding is outside the timed loop.
static NSArray *makeClip(CMVideoCodecType codec, NSDictionary *attributes) {
    VTCompressionSessionRef encoder = NULL;
    NSDictionary *spec = @{(__bridge id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @NO};
    check(VTCompressionSessionCreate(NULL, width, height, codec, (__bridge CFDictionaryRef)spec,
                                     (__bridge CFDictionaryRef)attributes, NULL, NULL, NULL, &encoder), "encoder");
    check(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse), "IP mode");
    check(VTSessionSetProperty(encoder, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue), "real-time");
    check(VTCompressionSessionPrepareToEncodeFrames(encoder), "encoder prepare");
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(encoder);
    if (!pool) { check(-1, "pixel buffer pool"); }
    NSMutableArray *clip = [NSMutableArray array];
    for (int i = 0; i < clipLength; ++i) {
        CVPixelBufferRef buffer = NULL;
        check(CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &buffer), "pixel buffer");
        if (CVPixelBufferGetPixelFormatType(buffer) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
            || CVPixelBufferGetWidth(buffer) != width || CVPixelBufferGetHeight(buffer) != height) {
            check(-1, "encoder input layout");
        }
        check(CVPixelBufferLockBaseAddress(buffer, 0), "pixel lock");
        uint8_t *pixels = CVPixelBufferGetBaseAddressOfPlane(buffer, 0);
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(buffer, 0);
        for (int y = 0; y < height; ++y) {
            memset(pixels + stride * y, 32 + ((y / 16 + i) % 160), width);
            memset(pixels + stride * y + i * 64, 216, 320);
        }
        memset(CVPixelBufferGetBaseAddressOfPlane(buffer, 1), 128,
               CVPixelBufferGetBytesPerRowOfPlane(buffer, 1) * height / 2);
        check(CVPixelBufferUnlockBaseAddress(buffer, 0), "pixel unlock");
        check(VTCompressionSessionEncodeFrameWithOutputHandler(encoder, buffer, CMTimeMake(i, 60), CMTimeMake(1, 60),
            NULL, NULL, ^(OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
                check(status, "encode callback");
                if (!sample || (flags & kVTEncodeInfo_FrameDropped)) { check(-1, "encode dropped"); }
                @synchronized(clip) { [clip addObject:(__bridge id)sample]; }
            }), "encode");
        CVPixelBufferRelease(buffer);
    }
    check(VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid), "finish clip");
    VTCompressionSessionInvalidate(encoder);
    CFRelease(encoder);
    if (clip.count != clipLength) { check(-1, "clip length"); }
    return clip;
}

static CVMetalTextureRef plane(CVMetalTextureCacheRef cache, CVPixelBufferRef image, size_t index) {
    CVMetalTextureRef texture = NULL;
    check(CVMetalTextureCacheCreateTextureFromImage(NULL, cache, image, NULL,
           index ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm, CVPixelBufferGetWidthOfPlane(image, index),
           CVPixelBufferGetHeightOfPlane(image, index), index, &texture), "Metal plane");
    return texture;
}

// Check a gray pixel outside the moving window. Leave readback out of the timings.
static void checkOutput(id<MTLCommandQueue> queue, id<MTLTexture> target, int frame) {
    id<MTLBuffer> result = [queue.device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    if (!result) { check(-1, "pixel readback allocation"); }
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> copy = [command blitCommandEncoder];
    [copy copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(width - 16, height / 2, 0)
               sourceSize:MTLSizeMake(1, 1, 1) toBuffer:result destinationOffset:0
    destinationBytesPerRow:256 destinationBytesPerImage:256];
    [copy endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) { check(-1, "pixel readback"); }
    const uint8_t *bgra = result.contents;
    const int expected = (int)((16 + ((height / 32 + frame) % 160)) * 1.16438);
    for (int channel = 0; channel < 3; ++channel) {
        if (abs(bgra[channel] - expected) > 12 || bgra[3] != 255) { check(-1, "unexpected pixel"); }
    }
}

// Consume at most one frame per display tick. Keep only the latest
// target, so a late producer cannot build up a queue of stale targets.
@interface FrameClock : NSObject {
    NSCondition *_condition;
    double _target;
}
- (double)takeTarget;
- (void)tick:(CADisplayLink *)link API_AVAILABLE(macos(14.0));
@end

@implementation FrameClock
- (instancetype)init {
    if ((self = [super init])) { _condition = [NSCondition new]; }
    return self;
}
- (void)tick:(CADisplayLink *)link {
    [_condition lock];
    _target = link.targetTimestamp;
    [_condition signal];
    [_condition unlock];
}
- (double)takeTarget {
    NSDate *timeout = [NSDate dateWithTimeIntervalSinceNow:2];
    [_condition lock];
    while (!_target) {
        if (![_condition waitUntilDate:timeout]) { check(-1, "display link timeout"); }
    }
    double target = _target;
    _target = 0;
    [_condition unlock];
    return target;
}
@end

// Keep the test out of the user's way. WindowServer composites a scaled
// 4K layer. The window never becomes key and never handles mouse clicks.
static NSPanel *showLayer(CAMetalLayer *layer) {
    NSScreen *screen = NSScreen.screens.firstObject;
    if (!screen) { check(-1, "no display"); }
    NSRect area = screen.visibleFrame;
    NSRect rect = NSMakeRect(NSMaxX(area) - 400, NSMinY(area) + 16, 384, 216);
    NSPanel *panel = [[NSPanel alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskNonactivatingPanel
                        backing:NSBackingStoreBuffered defer:NO screen:screen];
    panel.hidesOnDeactivate = NO;
    panel.ignoresMouseEvents = YES;
    panel.level = NSFloatingWindowLevel;
    panel.contentView.layer = layer;
    panel.contentView.wantsLayer = YES;
    [panel orderFrontRegardless];
    layer.drawableSize = CGSizeMake(width, height);
    [CATransaction flush];
    printf("display %s  maximum %ld Hz\n", screen.localizedName.UTF8String, (long)screen.maximumFramesPerSecond);
    return panel;
}

static void reportPresentation(const double *stamps) {
    double gaps[frames - 1], previous = 0;
    int count = 0, longGaps = 0, missing = 0;
    for (int i = 0; i < frames; ++i) {
        if (stamps[i] == 0) { ++missing; continue; }
        if (previous != 0) {
            const double dt = stamps[i] - previous;
            if (dt <= 0) { check(-1, "unordered presentation timestamps"); }
            gaps[count++] = dt;
            longGaps += dt > 1500.0 / targetHz;
        }
        previous = stamps[i];
    }
    if (!count) {
        printf("presented      timestamps unavailable (%d zero timestamps)\n", missing);
        return;
    }
    qsort(gaps, count, sizeof(double), compareMS);
    printf("presented      p50 %.2f  p95 %.2f  p99 %.2f  max %.2f ms  over %.4g ms %d/%d  skipped %d/%d\n",
           gaps[(count - 1) / 2], gaps[(count * 95 + 99) / 100 - 1], gaps[(count * 99 + 99) / 100 - 1],
           gaps[count - 1], 1500.0 / targetHz, longGaps, count, missing, frames);
}

static CVPixelBufferRef decodeFrame(VTDecompressionSessionRef decoder, CMSampleBufferRef sample) {
    __block CVPixelBufferRef image = NULL;
    check(VTDecompressionSessionDecodeFrameWithOutputHandler(decoder, sample, 0, NULL,
        ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef pixel, CMTime pts, CMTime duration) {
            check(status, "decode callback");
            if (!pixel || (flags & kVTDecodeInfo_FrameDropped)) { check(-1, "decode dropped"); }
            image = CVPixelBufferRetain(pixel);
        }), "decode");
    check(VTDecompressionSessionWaitForAsynchronousFrames(decoder), "decode wait");
    if (!image || CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        || CVPixelBufferGetWidth(image) != width || CVPixelBufferGetHeight(image) != height) {
        check(-1, "NV12 output");
    }
    return image;
}

// Six persistent, independently sampled window surfaces. Upload before warm-up.
static id<MTLTexture> windowSurfaces(id<MTLDevice> device) {
    const int w = 1536, h = 960;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    desc.textureType = MTLTextureType2DArray;
    desc.arrayLength = 6;
    desc.usage = MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeManaged;
    id<MTLTexture> textures = [device newTextureWithDescriptor:desc];
    uint8_t *pixels = malloc(w * h * 4);
    if (!textures || !pixels) { check(-1, "window surfaces"); }
    for (int n = 0; n < 6; ++n) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint8_t *p = pixels + 4 * (y * w + x);
                const int line = y > 100 && y % 52 < 10 && x > 112 && x < 960 + ((y / 52 * 83) % 420);
                p[0] = 26 + n * 12 + x / 32 + 48 * line;
                p[1] = 65 + n * 11 + y / 16 + 48 * line;
                p[2] = 105 + (5 - n) * 8 + x / 30 + 48 * line;
                p[3] = y < 84 ? 244 : 192;
            }
        }
        [textures replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 slice:n withBytes:pixels
                    bytesPerRow:w * 4 bytesPerImage:w * h * 4];
    }
    free(pixels);
    return textures;
}

// Record unsorted samples after all GPU callbacks. No file I/O in the measured loop.
static void writeFrames(const double *decode, const double *total, const double *gpu, const double *acquire,
                        const double *targets, const double *late, const double *lead, const double *presented,
                        bool display, bool fixed) {
    const char *path = getenv("TA_FRAME_CSV");
    if (!path) { return; }
    FILE *out = fopen(path, "wx");
    if (!out) { perror("TA_FRAME_CSV"); exit(1); }
    fprintf(out, "frame,decode_ms,total_ms,gpu_ms,acquire_ms,gpu_minus_target_ms,lead_ms,target_gap_ms,present_ms\n");
    for (int i = 0; i < frames; ++i) {
        fprintf(out, "%d,", i);
        if (!fixed) { fprintf(out, "%.8f", decode[i]); }
        fprintf(out, ",");
        if (!display) { fprintf(out, "%.8f", total[i]); }
        fprintf(out, ",%.8f,%.8f,", gpu[i], acquire[i]);
        if (display) {
            fprintf(out, "%.8f,", late[i]);
            if (!fixed) { fprintf(out, "%.8f", lead[i]); }
            fprintf(out, ",");
            if (i) { fprintf(out, "%.8f", (targets[i] - targets[i - 1]) * 1000); }
            fprintf(out, ",");
            if (presented[i] > 0) { fprintf(out, "%.8f", presented[i]); }
        } else { fprintf(out, ",,,"); }
        fprintf(out, "\n");
    }
    if (ferror(out) || fclose(out)) { perror("frame log"); exit(1); }
}

static void run(id<MTLDevice> device, CMVideoCodecType codec, Mode mode) {
    const bool fixed = mode == overlay || mode == stack;
    const bool layered = mode == stack || mode == mixed;
    NSDictionary *attributes = @{(__bridge id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                                 (__bridge id)kCVPixelBufferMetalCompatibilityKey: @YES,
                                 (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    NSArray *clip = makeClip(codec, attributes);
    NSDictionary *spec = @{(__bridge id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES};
    VTDecompressionSessionRef decoder = NULL;
    check(VTDecompressionSessionCreate(NULL, CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)clip[0]),
          (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attributes, NULL, &decoder), "hardware decoder");
    CFTypeRef hardware = NULL;
    check(VTSessionCopyProperty(decoder, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                NULL, &hardware), "hardware property");
    if (!hardware || !CFEqual(hardware, kCFBooleanTrue)) { check(-1, "hardware confirmation"); }
    CFRelease(hardware);
    printf("%s 3840x2160 hardware decode confirmed\n", codec == kCMVideoCodecType_HEVC ? "HEVC" : "H.264");
    CVMetalTextureCacheRef cache = NULL;
    check(CVMetalTextureCacheCreate(NULL, NULL, device, NULL, &cache), "texture cache");
    id<MTLCommandQueue> queue = [device newCommandQueue];
    if (!queue) { check(-1, "Metal queue"); }
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
      "kernel void compose(texture2d<float,access::read> luma [[texture(0)]], texture2d<float,access::read> chroma [[texture(1)]],"
      "texture2d<float,access::write> dst [[texture(2)]], constant uint& x [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {"
      "float y = (luma.read(p).r - 0.062745f) * 1.16438f; float2 uv = chroma.read(p/2).rg - 0.50196f;"
      "float3 rgb = y + float3(1.793f*uv.y,-0.213f*uv.x-0.533f*uv.y,2.112f*uv.x);"
      "if (p.x >= x && p.x < x+800 && p.y > 180 && p.y < 1600) rgb = mix(rgb,float3(0.1f,0.3f,0.7f),0.5f);"
      "dst.write(float4(rgb,1),p); }";
    id<MTLTexture> surfaces = layered ? windowSurfaces(device) : nil;
    if (layered) {
        source = [source stringByReplacingOccurrencesOfString:@"constant uint& x"
            withString:@"texture2d_array<float,access::sample> panes [[texture(3)]], constant uint& x"];
        source = [source stringByReplacingOccurrencesOfString:@"dst.write"
            withString:@"constexpr sampler s(coord::pixel, filter::linear, address::clamp_to_edge);"
            "for(uint j=0;j<6;j++){float t=float(x)*0.0020943951f+float(j)*1.04719755f;"
            "float2 o=float2(380+760*(j%3)+330*cos(t),320+560*(j/3)+290*sin(t));"
            "float2 q=float2(p)+0.5f-o;"
            "if(all(q>=0.0f)&&all(q<float2(1536,960))){float4 a=panes.sample(s,q,j);rgb=mix(rgb,a.rgb,a.a);}}"
            "dst.write"];
    }
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
    if (!lib) { check(-1, error.localizedDescription.UTF8String); }
    id<MTLComputePipelineState> pipe =
        [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"compose"] error:&error];
    if (!pipe) { check(-1, error.localizedDescription.UTF8String); }
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                        width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    id<MTLTexture> target = mode == reuse ? [device newTextureWithDescriptor:desc] : nil;
    if (mode == reuse && !target) { check(-1, "persistent target"); }
    printf("mode %s\n", modeNames[mode]);
    double decode[frames], compose[frames], total[frames], acquire[frames];
    double gpu[frames] = {}, presented[frames] = {};
    double targets[frames] = {}, late[frames] = {}, lead[frames] = {};
    double *gpuTimes = gpu, *stamps = presented, *lateness = late;
    FrameClock *clock = [FrameClock new];
    __block void (^stopClock)(void) = nil;
    dispatch_group_t callbacks = dispatch_group_create();
    CAMetalLayer *layer = nil;
    __block NSPanel *panel = nil;
    CVPixelBufferRef still = NULL;
    if (mode >= overlay) {
        layer = [CAMetalLayer layer];
        layer.device = device;
        layer.framebufferOnly = NO;
        layer.displaySyncEnabled = YES;
        layer.maximumDrawableCount = 3;
        if (fixed) {
            still = decodeFrame(decoder, (__bridge CMSampleBufferRef)clip[0]);
        }
        dispatch_sync(dispatch_get_main_queue(), ^{
            if (@available(macOS 14.0, *)) {
                panel = showLayer(layer);
                CADisplayLink *link = [panel.screen displayLinkWithTarget:clock selector:@selector(tick:)];
                link.preferredFrameRateRange = CAFrameRateRangeMake(targetHz, targetHz, targetHz);
                [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
                stopClock = ^{ [link invalidate]; };
            } else { check(-1, "display test requires macOS 14 or newer"); }
        });
    }
    printf("thermal before %ld\n", (long)NSProcessInfo.processInfo.thermalState);
    for (int i = -clipLength; i < frames; ++i) {
        if (i == 0) { sampleUMA(false); }
        double deadline = mode == serial ? [clock takeTarget] : 0;
        const double frameStart = layer ? CACurrentMediaTime() : 0;
        double start = nowMS(), decoded;
        @autoreleasepool {
            CMSampleBufferRef sample = (__bridge CMSampleBufferRef)clip[(i + clipLength) % clipLength];
            CVPixelBufferRef image = still ? CVPixelBufferRetain(still) : decodeFrame(decoder, sample);
            decoded = nowMS();
            if (layer && mode != serial) { deadline = [clock takeTarget]; }
            if (i >= 0 && layer) {
                targets[i] = deadline;
                lead[i] = (deadline - frameStart) * 1000;
            }
            CVMetalTextureRef y = plane(cache, image, 0), uv = plane(cache, image, 1);
            const double request = nowMS();
            id<CAMetalDrawable> drawable = [layer nextDrawable];
            id<MTLTexture> out = layer ? drawable.texture : target ?: [device newTextureWithDescriptor:desc];
            if (i >= 0) { acquire[i] = nowMS() - request; }
            if (!out || out.width != width || out.height != height) { check(-1, "4K render target"); }
            id<MTLCommandBuffer> command = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
            if (!encoder) { check(-1, "Metal encoder"); }
            [encoder setComputePipelineState:pipe];
            [encoder setTexture:CVMetalTextureGetTexture(y) atIndex:0];
            [encoder setTexture:CVMetalTextureGetTexture(uv) atIndex:1];
            [encoder setTexture:out atIndex:2];
            if (layered) { [encoder setTexture:surfaces atIndex:3]; }
            unsigned x = (unsigned)(i + clipLength) * 32 % 3000;
            [encoder setBytes:&x length:sizeof(x) atIndex:0];
            [encoder dispatchThreadgroups:MTLSizeMake(width / 16, height / 8, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
            [encoder endEncoding];
            if (layer) {
                if (i >= 0) {
                    dispatch_group_enter(callbacks);
                    [drawable addPresentedHandler:^(id<MTLDrawable> frame) {
                        stamps[i] = frame.presentedTime * 1000;
                        dispatch_group_leave(callbacks);
                    }];
                }
                // Keep each NV12 buffer and both plane views alive until the
                // GPU has finished, even when the next decode starts early.
                dispatch_group_enter(callbacks);
                [command addCompletedHandler:^(id<MTLCommandBuffer> cmd) {
                    if (cmd.status != MTLCommandBufferStatusCompleted) { check(-1, "Metal submit"); }
                    if (i >= 0) {
                        if (cmd.GPUStartTime <= 0 || cmd.GPUEndTime < cmd.GPUStartTime) { check(-1, "GPU timestamps"); }
                        gpuTimes[i] = (cmd.GPUEndTime - cmd.GPUStartTime) * 1000;
                        lateness[i] = (cmd.GPUEndTime - deadline) * 1000;
                    }
                    CFRelease(y);
                    CFRelease(uv);
                    CVPixelBufferRelease(image);
                    dispatch_group_leave(callbacks);
                }];
                [command presentDrawable:drawable atTime:deadline];
                [command commit];
                if (mode == serial) { [command waitUntilCompleted]; }
            } else {
                [command commit];
                [command waitUntilCompleted];
                if (command.status != MTLCommandBufferStatusCompleted) { check(-1, "Metal submit"); }
                if (i >= 0) { gpu[i] = (command.GPUEndTime - command.GPUStartTime) * 1000; }
                if (i == -1) { checkOutput(queue, out, clipLength - 1); }
                CFRelease(y);
                CFRelease(uv);
                CVPixelBufferRelease(image);
            }
        }
        if (i >= 0) {
            double end = nowMS();
            decode[i] = decoded - start;
            compose[i] = end - decoded;
            total[i] = end - start;
        }
    }
    if (layer && dispatch_group_wait(callbacks, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
        check(-1, "presentation timeout");
    }
    sampleUMA(true);
    printf("thermal after %ld\n", (long)NSProcessInfo.processInfo.thermalState);
    if (layer) {
        dispatch_sync(dispatch_get_main_queue(), ^{
            stopClock();
            [panel orderOut:nil];
            panel = nil;
        });
        if (still) { CVPixelBufferRelease(still); }
    }
    writeFrames(decode, total, gpu, acquire, targets, late, lead, presented, layer != nil, fixed);
    if (!fixed) { report("decode", decode); }
    if (layer) {
        report("GPU", gpu);
        int missed = 0, gaps = 0;
        for (int i = 0; i < frames; ++i) {
            missed += late[i] > 0;
            if (i > 0) { gaps += targets[i] - targets[i - 1] > 1.5 / targetHz; }
        }
        qsort(late, frames, sizeof(double), compareMS);
        qsort(lead, frames, sizeof(double), compareMS);
        if (!fixed) {
            printf("decode start to target  p50 %.2f  p95 %.2f ms\n", lead[frames / 2 - 1],
                   lead[(frames * 95 + 99) / 100 - 1]);
        }
        printf("GPU vs target  p50 %+.2f  p95 %+.2f  max %+.2f ms  late %d/%d  target gaps >%.4gms %d/%d\n",
               late[frames / 2 - 1], late[(frames * 95 + 99) / 100 - 1], late[frames - 1],
               missed, frames, 1500.0 / targetHz, gaps, frames - 1);
        reportPresentation(presented);
    } else {
        report("Metal + CPU", compose);
        report("serial total", total);
    }
    VTDecompressionSessionInvalidate(decoder);
    CFRelease(decoder);
    CFRelease(cache);
}

int main(int argc, char **argv) {
    Mode mode = churn;
    while (argc == 3 && mode <= mixed && strcmp(argv[2], modeNames[mode])) { ++mode; }
    if (argc != 3 || mode > mixed || (strcmp(argv[1], "h264") && strcmp(argv[1], "hevc"))) {
        fprintf(stderr, "Usage  %s h264|hevc churn|reuse|overlay|serial|pipeline|stack|mixed\n", argv[0]);
        return 2;
    }
    @autoreleasepool {
        setbuf(stdout, NULL);
        const char *rate = getenv("TA_TARGET_HZ");
        if (rate) {
            char *end;
            targetHz = strtod(rate, &end);
            if (*end || !isfinite(targetHz) || targetHz < 1 || targetHz > 1000) {
                check(-1, "invalid TA_TARGET_HZ");
            }
        }
        printf("target_hz %.12g\n", targetHz);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) { check(-1, "Metal device"); }
        printf("%s  recommended working set %.2f GiB\n", device.name.UTF8String,
               device.recommendedMaxWorkingSetSize / 1073741824.0);
        CMVideoCodecType codec = strcmp(argv[1], "hevc") == 0 ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
        if (mode < overlay) {
            run(device, codec, mode);
        } else {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                @autoreleasepool { run(device, codec, mode); }
                dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
            });
            [NSApp run];
        }
    }
    return 0;
}
