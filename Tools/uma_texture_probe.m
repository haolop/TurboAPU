//
//  uma_texture_probe.m
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <sys/sysctl.h>
#import <time.h>

// Isolate private texture lifetimes from decoding and the display clock.
enum { warm = 30, frames = 120, rounds = 5 };
static const int sizes[][2] = {{1280,720}, {1920,1080}, {2560,1440}, {3200,1800}, {3840,2160}};
static const char *counters[] = {
    "native_small_reservations", "native_small_fallback_budget", "hot_cache_mapped_hits",
    "hot_cache_misses", "hot_cache_skip_retain", "hot_cache_evictions", "pool_requests", "pool_large_requests",
    "uma_texture_request_bytes", "hot_cache_skip_slots", "map_va_ns", "unmap_va_ns", "pte_map_entries", "allocation_failures", "mapping_tracking_failures",
    "native_small_tracking_failures", "mapping_va_changes", "pte_fallbacks", "scanout_denials"
};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static void require(bool ok, const char *name) {
    if (!ok) { fprintf(stderr, "Failed: %s\n", name); exit(1); }
}

static bool hasMediumCounter;

static uint64_t counter(const char *name) {
    char key[128];
    snprintf(key, sizeof(key), "debug.turboapu_uma.%s", name);
    uint64_t value = 0;
    size_t len = sizeof(value);
    require(sysctlbyname(key, &value, &len, NULL, 0) == 0 && len == sizeof(value), key);
    return value;
}

static MTLTextureDescriptor *descriptor(int w, int h) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:w height:h mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    return desc;
}

static double draw(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipe, id<MTLTexture> target, uint32_t seed,
                   id<MTLBuffer> pixel) {
    require(target != nil, "private texture");
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    require(enc != nil, "compute encoder");
    [enc setComputePipelineState:pipe];
    [enc setTexture:target atIndex:0];
    [enc setBytes:&seed length:sizeof(seed) atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake((target.width + 15) / 16, (target.height + 7) / 8, 1)
        threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
    [enc endEncoding];
    if (pixel) {
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                   sourceSize:MTLSizeMake(1, 1, 1) toBuffer:pixel destinationOffset:0
       destinationBytesPerRow:256 destinationBytesPerImage:256];
        [blit endEncoding];
    }
    [cmd commit];
    [cmd waitUntilCompleted];
    require(cmd.status == MTLCommandBufferStatusCompleted, "GPU completion");
    if (pixel) {
        uint8_t *bytes = pixel.contents;
        require(bytes[0] == 0 && bytes[1] == 0 && bytes[2] == seed && bytes[3] == 255, "pixel check");
    }
    return (cmd.GPUEndTime - cmd.GPUStartTime) * 1000;
}

static int compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void trial(id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipe, int n, int index, bool reuse) {
    const int w = sizes[index][0], h = sizes[index][1];
    MTLTextureDescriptor *desc = descriptor(w, h);
    id<MTLTexture> fixed = reuse ? [queue.device newTextureWithDescriptor:desc] : nil;
    require(!reuse || fixed != nil, "persistent texture");
    id<MTLBuffer> pixel = [queue.device newBufferWithLength:256 options:MTLResourceStorageModeShared];
    require(pixel != nil, "readback");
    uint64_t before[COUNT(counters)] = {};
    uint64_t medium = 0;
    double ms[frames], gpu[frames];
    require(NSProcessInfo.processInfo.thermalState < NSProcessInfoThermalStateSerious, "thermal state");
    for (int frame = -warm; frame < frames; frame++) {
        if (frame == 0) {
            if (hasMediumCounter) { medium = counter("hot_cache_medium_mapped_hits"); }
            for (size_t i = 0; i < COUNT(counters); ++i) { before[i] = counter(counters[i]); }
        }
        uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        @autoreleasepool {
            id<MTLTexture> texture = fixed ?: [queue.device newTextureWithDescriptor:desc];
            double work = draw(queue, pipe, texture, frame + warm + n, frame == -1 ? pixel : nil);
            if (frame >= 0) { gpu[frame] = work; }
        }
        if (frame >= 0) { ms[frame] = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) * 1e-6; }
    }
    for (size_t i = 0; i < COUNT(counters); ++i) { before[i] = counter(counters[i]) - before[i]; }
    if (hasMediumCounter) { medium = counter("hot_cache_medium_mapped_hits") - medium; }
    require(NSProcessInfo.processInfo.thermalState < NSProcessInfoThermalStateSerious, "thermal state");
    qsort(ms, frames, sizeof(double), compare);
    qsort(gpu, frames, sizeof(double), compare);
    require(gpu[0] > 0, "GPU timing");
    printf("%d,%d,%d,%s,%.6f,%.6f,%.6f,%.6f,%.6f", n+1, w, h, reuse ? "reuse" : "churn",
           ms[frames/2-1], ms[(frames*95+99)/100-1], ms[(frames*99+99)/100-1], ms[frames-1],
           gpu[(frames*95+99)/100-1]);
    for (size_t i = 0; i < COUNT(counters); ++i) { printf(",%llu", before[i]); }
    if (hasMediumCounter) { printf(",%llu", medium); }
    else { printf(","); }
    puts("");
}

int main(int argc, char **argv) {
    if (argc != 2 || (strcmp(argv[1],"normal") && strcmp(argv[1],"reserve"))) {
        fprintf(stderr,"Usage  %s normal|reserve\n", argv[0]);
        return 2;
    }
    @autoreleasepool {
        setbuf(stdout, NULL);
        int active = 0;
        size_t bytes = sizeof(active);
        require(sysctlbyname("debug.turboapu_uma.active", &active, &bytes, NULL, 0) == 0 && active == 1,
                "active UMA");
        hasMediumCounter = sysctlbyname("debug.turboapu_uma.hot_cache_medium_mapped_hits", NULL, &bytes, NULL, 0) == 0;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void fill(texture2d<float, access::write> dst [[texture(0)]],"
            "constant uint &seed [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {"
            "if (p.x<dst.get_width() && p.y<dst.get_height())"
            "dst.write(float4(float(seed),float(p.x&255),float(p.y&255),255)/255.0f,p);}";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        if (!lib) { require(false, error ? error.localizedDescription.UTF8String : "Metal device"); }
        id<MTLComputePipelineState> pipe =
            [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:&error];
        require(queue && pipe, "compute pipeline");
        // Hold at most 96 MiB of ordinary Metal resources for the reserve run.
        // Stop when even a 4 MiB texture would exceed the native-small budget.
        __attribute__((objc_precise_lifetime)) NSMutableArray *held = [NSMutableArray array];
        uint64_t limit = counter("native_small_budget_bytes");
        if (!strcmp(argv[1],"reserve")) {
            for (int i = 0; i < 24 && counter("native_small_live_bytes") + (4ULL<<20) <= limit; ++i) {
                id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor(1024, 1024)];
                draw(queue, pipe, texture, i, nil);
                [held addObject:texture];
            }
        }
        fprintf(stderr, "%s %s held=%lu native=%llu/%llu\n", device.name.UTF8String, argv[1],
                (unsigned long)held.count, counter("native_small_live_bytes"),limit);
        printf("round,width,height,mode,p50_ms,p95_ms,p99_ms,max_ms,gpu_p95_ms");
        for (size_t i = 0; i < COUNT(counters); ++i) { printf(",%s",counters[i]); }
        puts(",hot_cache_medium_mapped_hits");
        for (int n = 0; n < rounds; ++n) {
            for (size_t i = 0; i < COUNT(sizes); ++i) {
                for (int j = 0; j < 2; ++j) {
                    @autoreleasepool { trial(queue, pipe, n, (i + n) % COUNT(sizes), (n + j) % 2); }
                }
            }
        }
    }
    return 0;
}
