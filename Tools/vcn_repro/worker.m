// Copyright (c) 2026 cwr31
// SPDX-License-Identifier: BSD-3-Clause
// Synthetic 25G450 regression trial. Use trial.py on an isolated test boot only.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <time.h>
#import <stdatomic.h>

static void check(int status, const char *what) {
    if (status) { fprintf(stderr, "%s (%d)\n", what, status); exit(1); }
}
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }
static void pauseUntil(double deadline) {
    double delay = deadline - now();
    if (delay > 0) [NSThread sleepForTimeInterval:delay];
}
static void guard(void) {
    check(NSProcessInfo.processInfo.thermalState >= NSProcessInfoThermalStateSerious, "thermal limit");
}
static void hardware(VTSessionRef session, CFStringRef key) {
    CFTypeRef active = NULL;
    check(VTSessionCopyProperty(session, key, NULL, &active), "read hardware state");
    check(!active || !CFEqual(active,kCFBooleanTrue), "software path");
    CFRelease(active);
}
static VTCompressionSessionRef encoder(int width, int height, CMVideoCodecType codec, BOOL hw, BOOL tenBit) {
    NSDictionary *attrs = @{(__bridge id)kCVPixelBufferPixelFormatTypeKey: @(tenBit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                           (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    NSDictionary *spec=hw ? @{(__bridge id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES}
                          : @{(__bridge id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @NO};
    VTCompressionSessionRef s=NULL;
    check(VTCompressionSessionCreate(NULL,width,height,codec,(__bridge CFDictionaryRef)spec,
                (__bridge CFDictionaryRef)attrs,NULL,NULL,NULL,&s),"create encoder");
    check(VTSessionSetProperty(s,kVTCompressionPropertyKey_RealTime,kCFBooleanTrue),"real time");
    check(VTSessionSetProperty(s,kVTCompressionPropertyKey_AllowFrameReordering,kCFBooleanFalse),"IP only");
    if (tenBit)
        check(VTSessionSetProperty(s,kVTCompressionPropertyKey_ProfileLevel,kVTProfileLevel_HEVC_Main10_AutoLevel),"Main10");
    if (hw) {
        check(VTSessionSetProperty(s,kVTCompressionPropertyKey_ProfileLevel,kVTProfileLevel_H264_High_AutoLevel),"profile");
        check(VTSessionSetProperty(s,kVTCompressionPropertyKey_ExpectedFrameRate,(__bridge CFNumberRef)@47),"fps");
        check(VTSessionSetProperty(s,kVTCompressionPropertyKey_AverageBitRate,(__bridge CFNumberRef)@6500000),"bitrate");
    }
    check(VTCompressionSessionPrepareToEncodeFrames(s),"prepare encoder");
    if (hw) hardware(s,kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder);
    return s;
}
static CVPixelBufferRef picture(VTCompressionSessionRef s, int index) {
    CVPixelBufferRef b=NULL;
    CVPixelBufferPoolRef pool=VTCompressionSessionGetPixelBufferPool(s);
    check(!pool,"pixel pool");
    check(CVPixelBufferPoolCreatePixelBuffer(NULL,pool,&b),"pixel");
    check(CVPixelBufferGetPlaneCount(b)!=2,"expected NV12");
    check(CVPixelBufferLockBaseAddress(b,0),"lock");
    size_t w=CVPixelBufferGetWidth(b), h=CVPixelBufferGetHeight(b), stride=CVPixelBufferGetBytesPerRowOfPlane(b,0);
    uint8_t *y=CVPixelBufferGetBaseAddressOfPlane(b,0);
    for (size_t row=0;row<h;row++) {
        memset(y+stride*row,32+(row/24)%140,stride);
        memset(y+stride*row+(index*32)%(w-256),202,256);
    }
    memset(CVPixelBufferGetBaseAddressOfPlane(b,1),128,
           CVPixelBufferGetBytesPerRowOfPlane(b,1)*CVPixelBufferGetHeightOfPlane(b,1));
    check(CVPixelBufferUnlockBaseAddress(b,0),"unlock");
    return b;
}
static void finish(VTCompressionSessionRef s) {
    check(VTCompressionSessionCompleteFrames(s,kCMTimeInvalid),"drain");
    VTCompressionSessionInvalidate(s);
    CFRelease(s);
}
static void runEncoder(void) {
    const int count=260, rate=13;
    long long pts[261]={0};
    for (int i=0;i<=count;i++) pts[i]=1000000LL*i/rate;
    VTCompressionSessionRef s=encoder(3024,1964,kCMVideoCodecType_H264,YES,NO);
    __block atomic_int seen=0;
    double start=now();
    printf("encoder ready %.6f 3024x1964 hardware H264\n",start);
    for (int i=0;i<count;i++) @autoreleasepool {
        pauseUntil(start+pts[i]*1e-6);
        guard();
        check(i-atomic_load(&seen)>3,"delayed output");
        CVPixelBufferRef b=picture(s,i);
        check(VTCompressionSessionEncodeFrameWithOutputHandler(s,b,CMTimeMake(pts[i],1000000),
            CMTimeMake(pts[i+1]-pts[i],1000000),NULL,NULL,^(OSStatus err, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
                check(err,"encode callback");
                check(!sample || (flags&kVTEncodeInfo_FrameDropped),"encoder drop");
                atomic_fetch_add(&seen,1);
            }),"encode");
        CFRelease(b);
        if (!(i%rate)) printf("encoder submitted %d %.6f\n",i+1,now());
    }
    finish(s);
    check(atomic_load(&seen)!=count,"encoder output count");
    printf("encoder done %d %.6f\n",count,now());
}
// Get one sync sample without warming either hardware queue.
static CMSampleBufferRef makeSample(CMVideoCodecType codec, BOOL tenBit) {
    VTCompressionSessionRef s=encoder(1920,1080,codec,NO,tenBit);
    CVPixelBufferRef b=picture(s,0);
    __block CMSampleBufferRef frame=NULL;
    check(VTCompressionSessionEncodeFrameWithOutputHandler(s,b,kCMTimeZero,CMTimeMake(1,60),
        NULL,NULL,^(OSStatus err, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
            check(err,"software callback");
            check(!sample || (flags&kVTEncodeInfo_FrameDropped),"missing sync frame");
            frame=(CMSampleBufferRef)CFRetain(sample);
        }),"make sample");
    CFRelease(b);
    finish(s);
    check(!frame,"missing sample");
    if (codec==kCMVideoCodecType_HEVC) {
        CFDictionaryRef atoms=CMFormatDescriptionGetExtension(CMSampleBufferGetFormatDescription(frame),
            kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
        CFDataRef hvcc=atoms ? CFDictionaryGetValue(atoms,CFSTR("hvcC")) : NULL;
        check(!hvcc || CFDataGetLength(hvcc)<19,"missing HEVC configuration");
        const UInt8 *header=CFDataGetBytePtr(hvcc);
        int depth=8+(header[17]&7);
        printf("HEVC profile %u depth %d\n",header[1]&31,depth);
        check(depth!=(tenBit ? 10 : 8),"HEVC sample depth");
    }
    return frame;
}
static int sessionNumber;
static void tracePhase(const char *phase) {
    printf("session %d %s uptime=%.6f wall=%llu\n",sessionNumber,phase,now(),(unsigned long long)clock_gettime_nsec_np(CLOCK_REALTIME));
}
static void openClose(CMSampleBufferRef frame, BOOL decode, const char *profile) {
    ++sessionNumber;
    printf("session %d input=%s picture=%d\n",sessionNumber,profile,(int)decode);
    tracePhase("opening");
    guard();
    double start=now();
    VTDecompressionSessionRef s=NULL;
    NSDictionary *spec=@{(__bridge id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder:@YES};
    check(VTDecompressionSessionCreate(NULL,CMSampleBufferGetFormatDescription(frame),
        (__bridge CFDictionaryRef)spec,NULL,NULL,&s),"create decoder");
    hardware(s,kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder);
    tracePhase("created");
    if (decode) {
            __block atomic_int images=0;
        check(VTDecompressionSessionDecodeFrameWithOutputHandler(s,frame,0,NULL,
            ^(OSStatus err, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime duration) {
                (void)pts; (void)duration;
                check(err,"decode callback");
                check(!image || (flags&kVTDecodeInfo_FrameDropped),"missing output");
                check(CVPixelBufferGetWidth(image)!=1920 || CVPixelBufferGetHeight(image)!=1080,"size");
                atomic_fetch_add(&images,1);
            }),"decode");
        check(VTDecompressionSessionWaitForAsynchronousFrames(s),"wait");
        check(atomic_load(&images)!=1,"decoder output count");
    }
    tracePhase("closing");
    VTDecompressionSessionInvalidate(s);
    CFRelease(s);
    tracePhase("closed");
    check(now()-start>0.3,"delayed decoder session");
}
static void startup(void) {
    const int rounds=45;
    CMSampleBufferRef avc=makeSample(kCMVideoCodecType_H264,NO);
    CMSampleBufferRef hevc=makeSample(kCMVideoCodecType_HEVC,NO);
    CMSampleBufferRef deep=makeSample(kCMVideoCodecType_HEVC,YES);
    printf("samples ready %.6f\n",now());
    for (int i=0;i<rounds;i++) @autoreleasepool {
        openClose(i%2 ? deep : hevc,YES,i%2 ? "HEVC10" : "HEVC8");
        [NSThread sleepForTimeInterval:0.010];
        openClose(avc,NO,"AVC");
        [NSThread sleepForTimeInterval:0.008];
        openClose(hevc,NO,"HEVC8");
        [NSThread sleepForTimeInterval:0.001 + (i%8)*0.001];
        openClose(deep,NO,"HEVC10");
        printf("round %d %.6f\n",i+1,now());
        if (i+1<rounds) [NSThread sleepForTimeInterval:0.140 + (i%5)*0.007];
    }
    CFRelease(avc);
    CFRelease(hevc);
    if (deep) CFRelease(deep);
}
int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout,NULL);
        guard();
        if (argc != 3 || strcmp(argv[1],"--isolated-test")) return 2;
        if (!strcmp(argv[2],"encode")) runEncoder();
        else if (!strcmp(argv[2],"hevc")) startup();
        else return 2;
        guard();
    }
    return 0;
}
