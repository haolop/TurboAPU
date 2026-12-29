//
//  uma_experience.m
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

// Use only windows and local, silent media owned by this probe.
#import <AppKit/AppKit.h>
#import <AVKit/AVKit.h>
#import <VideoToolbox/VideoToolbox.h>
#import <WebKit/WebKit.h>
#import "uma_probe_common.h"

static void checkStatus(OSStatus code, NSString *label) {
    if (code) { require(NO, [NSString stringWithFormat:@"%@ (%d)", label, (int)code]); }
}

static NSURL *localFile(NSString *path) {
    return [NSURL fileURLWithPath:path];
}

// One independent second of IP frames repeated with continuous timestamps.
// Make local MP4 files before measuring, avoiding a dependency on the user's library.
static void createMovie(BOOL hevc) {
    const int w = hevc ? 3840 : 1920, h = hevc ? 2160 : 1080;
    const int fps = 60;
    NSURL *file = localFile(hevc ? @"hevc.mp4" : @"h264.mp4");
    require(![NSFileManager.defaultManager fileExistsAtPath:file.path], @"Use an empty media directory");
    NSDictionary *attrs = @{(__bridge id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                            (__bridge id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    NSDictionary *spec = @{(__bridge id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @NO};
    VTCompressionSessionRef enc = NULL;
    checkStatus(VTCompressionSessionCreate(NULL, w, h, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)attrs, NULL, NULL, NULL, &enc), @"Encoder");
    checkStatus(VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse), @"IP");
    checkStatus(VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue), @"Realtime");
    checkStatus(VTSessionSetProperty(enc, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(fps)), @"FPS");
    checkStatus(VTCompressionSessionPrepareToEncodeFrames(enc), @"Prepare");
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(enc);
    require(pool != NULL, @"Pixel pool");
    NSMutableArray *clip = [NSMutableArray array];
    for (int i = 0; i < fps; ++i) {
        @autoreleasepool {
            CVPixelBufferRef pb = NULL;
            checkStatus(CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb), @"Pixel buffer");
            require(CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
                    CVPixelBufferGetWidth(pb) == (size_t)w && CVPixelBufferGetHeight(pb) == (size_t)h, @"Input layout");
            checkStatus(CVPixelBufferLockBaseAddress(pb, 0), @"Lock");
            uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
            uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
            size_t sy = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), suv = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
            double phase = 2*M_PI*i/fps;
            for (int r = 0; r < h; ++r) {
                uint8_t *row = y + r*sy;
                memset(row, 42 + r*102/h, w);
                int center = w/2 + (int)(w*0.21*cos(phase + 2.8*r/h));
                int radius = w/9;
                for (int x = center-radius; x < center+radius; ++x) {
                    row[x] += (uint8_t)(66*(radius-abs(x-center))/radius);
                }
                if (r%2) { continue; }
                uint8_t *color = uv + (r/2)*suv;
                for (int x = 0; x < w; x += 2) {
                    color[x] = 165 - 46*r/h;
                    color[x+1] = 94 + x*43/w;
                }
            }
            checkStatus(CVPixelBufferUnlockBaseAddress(pb, 0), @"Unlock");
            checkStatus(VTCompressionSessionEncodeFrameWithOutputHandler(enc, pb, CMTimeMake(i,fps), CMTimeMake(1,fps),
                NULL, NULL, ^(OSStatus result, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
                    checkStatus(result, @"Encode callback");
                    require(sample && !(flags & kVTEncodeInfo_FrameDropped), @"Encoded frame");
                    @synchronized (clip) { [clip addObject:(__bridge id)sample]; }
                }), @"Encode");
            CVPixelBufferRelease(pb);
        }
    }
    checkStatus(VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid), @"Flush");
    VTCompressionSessionInvalidate(enc);
    CFRelease(enc);
    require(clip.count == fps, @"Clip length");
    NSError *error = nil;
    AVAssetWriter *writer = [[AVAssetWriter alloc] initWithURL:file fileType:AVFileTypeMPEG4 error:&error];
    require(writer != nil, error.localizedDescription ?: @"AVAssetWriter");
    AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil
        sourceFormatHint:CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)clip[0])];
    require([writer canAddInput:input], @"MP4 input");
    [writer addInput:input];
    require([writer startWriting], writer.error.localizedDescription ?: @"MP4 start");
    [writer startSessionAtSourceTime:kCMTimeZero];
    for (int i = 0; i < 8*fps; i++) {
        double limit = CACurrentMediaTime() + 15;
        while (!input.readyForMoreMediaData && CACurrentMediaTime() < limit && writer.status == AVAssetWriterStatusWriting) {
            [NSThread sleepForTimeInterval:0.002];
        }
        require(input.readyForMoreMediaData, writer.error.localizedDescription ?: @"MP4 timeout");
        CMSampleBufferRef sample = (__bridge CMSampleBufferRef)clip[i%fps], timed = NULL;
        CMTime stamp = CMTimeMake(i,fps);
        CMSampleTimingInfo timing = {CMTimeMake(1,fps), stamp, stamp};
        checkStatus(CMSampleBufferCreateCopyWithNewTiming(NULL, sample, 1, &timing, &timed), @"Retiming");
        BOOL ok = [input appendSampleBuffer:timed];
        CFRelease(timed);
        require(ok, writer.error.localizedDescription ?: @"MP4 sample");
    }
    [input markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    require(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 30*NSEC_PER_SEC)) == 0 &&
            writer.status == AVAssetWriterStatusCompleted, writer.error.localizedDescription ?: @"MP4 finish");
    printf("Created %s %dx%d at %d fps\n", file.lastPathComponent.UTF8String,w,h,fps);
}

static NSWindow *window;
static NSView *container;
static AVPlayerView *playerView;
static WKWebView *web;

// Optional independent decoder check. Keep it out of the measured AVKit runs
// so decoder setup and first-frame cache state are not warmed by verification.
static void checkHardwareDecoder(VTDecompressionSessionRef decoder) {
    CFTypeRef enabled = NULL;
    checkStatus(VTSessionCopyProperty(decoder, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                     NULL, &enabled), @"Read hardware decoder state");
    require(enabled && CFEqual(enabled, kCFBooleanTrue), @"Software decoder selected");
    CFRelease(enabled);
}

static void verifyDecodedFrame(VTDecompressionSessionRef decoder, CMSampleBufferRef buffer, CGSize size) {
    __block unsigned images = 0;
    CMTime expected = CMSampleBufferGetPresentationTimeStamp(buffer);
    checkStatus(VTDecompressionSessionDecodeFrameWithOutputHandler(decoder, buffer, 0, NULL,
        ^(OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime pts, CMTime duration) {
            (void)duration;
            checkStatus(status, @"Hardware decoder callback");
            require(image && !(flags & kVTDecodeInfo_FrameDropped), @"Missing decoded frame");
            require(CVPixelBufferGetWidth(image) == size.width && CVPixelBufferGetHeight(image) == size.height &&
                    CMTimeCompare(pts, expected) == 0, @"Decoded size or timestamp changed");
            ++images;
        }), @"Decode frame");
    checkStatus(VTDecompressionSessionWaitForAsynchronousFrames(decoder), @"Wait for decoder");
    require(images == 1, @"Expected one output per IP sample");
}

// Validate actual sample times and sync markers independently of the encoder.
static void verifyMovie(BOOL hevc, BOOL hardware) {
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:localFile(hevc ? @"hevc.mp4" : @"h264.mp4") options:nil];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block AVAssetTrack *track;
    [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray<AVAssetTrack *> *ts, NSError *e) {
        require(ts.count == 1, e.localizedDescription ?: @"Expected one video track");
        track = ts.firstObject;
        dispatch_semaphore_signal(done);
    }];
    waitFor(done, @"Read file");
    NSError *error = nil;
    AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
    AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    require(reader && [reader canAddOutput:out],error.localizedDescription ?: @"MP4 reader");
    [reader addOutput:out];
    require([reader startReading], @"Inspect file");
    int n = 0, lastSync = -1;
    VTDecompressionSessionRef decoder = NULL;
    double start = 0;
    CMSampleBufferRef buffer;
    while ((buffer = [out copyNextSampleBuffer])) {
        // An edit boundary can carry no media samples.
        if (!CMSampleBufferGetNumSamples(buffer)) { CFRelease(buffer); continue; }
        CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(buffer);
        require(format && CMSampleBufferGetNumSamples(buffer) == 1, @"Unexpected video access unit");
        CGSize d = CMVideoFormatDescriptionGetPresentationDimensions(format, true, true);
        if (!n) { printf("Presentation %.0fx%.0f\n", d.width, d.height); }
        require(d.width == (hevc ? 3840 : 1920) && d.height == (hevc ? 2160 : 1080), @"Video dimensions");
        require(CMFormatDescriptionGetMediaSubType(format) == (hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264),
                @"Unexpected video codec");
        require(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(buffer),CMTimeMake(n,60)) == 0, @"Time stamp");
        NSArray *attrs = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(buffer, true);
        if (![attrs.firstObject[(__bridge NSString *)kCMSampleAttachmentKey_NotSync] boolValue]) { lastSync = n; }
        if (n >= 120 && n < (hevc ? 420 : 300) && (n%120 == 0 || n%120 == 15 || (hevc && n%120 == 30))) {
            require(n-lastSync == n%120, @"Seek points");
        }
        if (hardware) {
            if (!decoder) {
                NSDictionary *spec = @{(__bridge id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES};
                checkStatus(VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec,
                                                        NULL, NULL, &decoder), @"Create hardware decoder");
                checkHardwareDecoder(decoder);
                start = clockMS();
            }
            if (!(n % 60)) {
                require(NSProcessInfo.processInfo.thermalState < NSProcessInfoThermalStateSerious, @"Thermal state");
            }
            double wait = start + n * (1000.0 / 60) - clockMS();
            if (wait > 0) { [NSThread sleepForTimeInterval:wait / 1000]; }
            verifyDecodedFrame(decoder, buffer, d);
        }
        CFRelease(buffer);
        ++n;
    }
    require(reader.status == AVAssetReaderStatusCompleted && n == 480, @"MP4 sample count");
    if (decoder) {
        checkHardwareDecoder(decoder);
        VTDecompressionSessionInvalidate(decoder);
        CFRelease(decoder);
        printf("%s hardware decoder confirmed, %d output frames, %.2f seconds\n",
               hevc ? "HEVC" : "H.264", n, (clockMS()-start)/1000);
    }
    printf("Verified %s, %d frames at 60 fps, sync and offset seek points validated\n", hevc ? "HEVC" : "H.264", n);
}

static void nativeVideo(BOOL hevc) {
    NSURL *url = localFile(hevc ? @"hevc.mp4" : @"h264.mp4");
    require([NSFileManager.defaultManager fileExistsAtPath:url.path], @"Missing sample movie");
    onUI(^{
        playerView = [[AVPlayerView alloc] initWithFrame:container.bounds];
        playerView.controlsStyle = AVPlayerViewControlsStyleNone;
        [container addSubview:playerView];
    });
    pauseMS(100);
    __block AVPlayer *player;
    __block double start = 0;
    NSDictionary *before = sample();
    onUI(^{
        start = clockMS();
        player = [AVPlayer playerWithURL:url];
        player.muted = YES;
        playerView.player = player;
        [player play];
    });
    double ready = observed(@"AVPlayerView first frame", ^BOOL{
        require(player.currentItem.status != AVPlayerItemStatusFailed, player.currentItem.error.localizedDescription ?: @"Player");
        return playerView.isReadyForDisplay;
    });
    NSString *suffix = hevc ? @"hevc" : @"h264";
    logTrial([@"open-" stringByAppendingString:suffix], before, @{@"ms":@(ready-start)});
    observed(@"playback advance", ^BOOL{ return CMTimeGetSeconds(player.currentTime) >= 0.45; });

    // Forward, exact seeks. Vary the offset from the preceding sync frame.
    const int count = hevc ? 3 : 2;
    for (int j = 0; j < count; ++j) {
        int offset = 15*((roundNumber + j) % count);
        int frame = 120 + 120*j + offset;
        dispatch_semaphore_t seek = dispatch_semaphore_create(0);
        __block double completed = 0;
        before = sample();
        onUI(^{
            require(CMTimeGetSeconds(player.currentTime) < frame/60.0, @"Expected a forward seek");
            start = clockMS();
            [player seekToTime:CMTimeMake(frame,60) toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero
             completionHandler:^(BOOL ok) {
                require(ok, @"Seek canceled");
                completed = clockMS();
                dispatch_semaphore_signal(seek);
            }];
        });
        waitFor(seek, @"Seek callback");
        double advanced = observed(@"playback after seek", ^BOOL{
            double seconds = CMTimeGetSeconds(player.currentTime);
            return seconds >= frame/60.0 + 0.05 && seconds < 7.9;
        });
        NSString *key = [NSString stringWithFormat:@"seek-%d-%@", offset, suffix];
        logTrial(key, before, @{@"ms":@(completed-start), @"advance_ms":@(advanced-start), @"target":@(frame)});
        pauseMS(200);
    }
    onUI(^{
        [player pause];
        playerView.player = nil;
        [playerView removeFromSuperview];
        playerView = nil;
        player = nil;
    });
    pauseMS(220);
}

static void dockAction(BOOL minimize) {
    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
    NSNotificationName note = minimize ? NSWindowDidMiniaturizeNotification : NSWindowDidDeminiaturizeNotification;
    __block double start = 0, end = 0;
    __block id observer;
    NSDictionary *before = sample();
    onUI(^{
        require(window.miniaturized != minimize, @"Unexpected Dock state");
        observer = [NSNotificationCenter.defaultCenter addObserverForName:note object:window queue:nil
            usingBlock:^(__unused NSNotification *n) { end = clockMS(); dispatch_semaphore_signal(finished); }];
        start = clockMS();
        if (minimize) { [window miniaturize:nil]; }
        else { [window deminiaturize:nil]; }
    });
    waitFor(finished, note);
    onUI(^{ [NSNotificationCenter.defaultCenter removeObserver:observer]; });
    double observedEnd = observed(@"window state", ^BOOL{
        return window.miniaturized == minimize && (minimize || (window.occlusionState & NSWindowOcclusionStateVisible));
    });
    logTrial(minimize ? @"minimize" : @"restore", before, @{@"ms":@(end-start), @"state_ms":@(observedEnd-start)});
    pauseMS(360);
}

static void idleWindow(BOOL hidden) {
    onUI(^{ require(window.miniaturized == hidden, @"Unexpected idle window state"); });
    NSDictionary *before = sample();
    double start = clockMS();
    pauseMS(hidden ? 525 : 550);
    logTrial(hidden ? @"idle-hidden" : @"idle-visible", before, @{@"ms":@(clockMS()-start)});
}

static void prepareWeb(void) {
    NSURL *url = localFile(@"uma_experience.html");
    require([NSFileManager.defaultManager fileExistsAtPath:url.path], @"Missing test page");
    onUI(^{
        WKWebViewConfiguration *cfg = [WKWebViewConfiguration new];
        cfg.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
        cfg.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
        web = [[WKWebView alloc] initWithFrame:container.bounds configuration:cfg];
        [container addSubview:web];
        [web loadFileURL:url allowingReadAccessToURL:url.URLByDeletingLastPathComponent];
    });
    observed(@"WebKit load", ^BOOL{ return !web.isLoading && web.URL != nil && web.estimatedProgress >= 1; });
    pauseMS(400);
}

static void scrollPage(BOOL playing) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSDictionary *out;
    NSDictionary *before = sample();
    onUI(^{
        [web callAsyncJavaScript:@"return await testScroll(play)" arguments:@{@"play":@(playing)}
            inFrame:nil inContentWorld:WKContentWorld.pageWorld completionHandler:^(id value, NSError *error) {
                require(!error && [value isKindOfClass:NSDictionary.class], error.localizedDescription ?: @"WebKit");
                out = value;
                dispatch_semaphore_signal(done);
            }];
    });
    waitFor(done, @"WebKit scrolling");
    if ([out[@"distance"] doubleValue] != 3200 || [out[@"gaps_ms"] count] < 2 ||
        (playing && !([out[@"video_seconds"] doubleValue] > 0))) {
        require(NO, [NSString stringWithFormat:
            @"WebKit round %d (%@), distance %@ of 3200, %lu intervals, video %@ s",
            roundNumber, playing ? @"video" : @"static", out[@"distance"],
            (unsigned long)[out[@"gaps_ms"] count], out[@"video_seconds"]]);
    }
    logTrial(playing ? @"scroll-video" : @"scroll", before, out);
    pauseMS(250);
}

static void runGroup(NSString *name, int rounds) {
    BOOL reverse = [name isEqualToString:@"player-hevc-first"];
    BOOL native = [name isEqualToString:@"player"] || reverse;
    BOOL browser = [name isEqualToString:@"web"];
    BOOL paired = [name isEqualToString:@"dock-control"];
    BOOL dock = [name isEqualToString:@"dock"] || paired;
    require(native || browser || dock, @"Use player, web or dock");
    onUI(^{
        NSScreen *screen = NSScreen.screens.firstObject;
        require(screen != nil, @"Screen");
        NSRect area = screen.visibleFrame;
        NSRect rect = NSMakeRect(NSMaxX(area)-658, NSMinY(area)+20, 640, 360);
        window = [[NSWindow alloc] initWithContentRect:rect
            styleMask:(NSWindowStyleMaskTitled | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable)
            backing:NSBackingStoreBuffered defer:NO screen:screen];
        window.releasedWhenClosed = NO;
        window.title = @"TurboAPU · 使用体验测试";
        window.ignoresMouseEvents = YES;
        window.level = NSFloatingWindowLevel;
        container = window.contentView;
        container.wantsLayer = YES;
        container.layer.backgroundColor = [NSColor colorWithRed:.04 green:.18 blue:.24 alpha:1].CGColor;
        if (dock) {
            NSTextField *title = [NSTextField labelWithString:@"TurboAPU　/　窗口最小化与恢复"];
            title.font = [NSFont systemFontOfSize:22 weight:NSFontWeightMedium];
            title.textColor = NSColor.whiteColor;
            [title sizeToFit];
            [title setFrameOrigin:NSMakePoint((640-title.frame.size.width)/2,168)];
            [container addSubview:title];
        }
        [window orderFrontRegardless];
    });
    observed(@"Window visible", ^BOOL{ return !!(window.occlusionState & NSWindowOcclusionStateVisible); });
    pauseMS(400);
    if (browser) { prepareWeb(); }
    roundNumber = 0;
    NSDictionary *baseline = sample();
    double idleStart = clockMS();
    pauseMS(1000);
    logTrial(@"idle", baseline, @{@"ms":@(clockMS()-idleStart)});
    for (roundNumber = 1; roundNumber <= rounds; ++roundNumber) {
        @autoreleasepool {
            if (native) {
                BOOL firstHEVC = (roundNumber%2 == 0) != reverse;
                nativeVideo(firstHEVC);
                nativeVideo(!firstHEVC);
            } else if (browser) {
                scrollPage(roundNumber%2 == 0);
                scrollPage(roundNumber%2 != 0);
            } else {
                if (paired && roundNumber%2) { idleWindow(NO); }
                dockAction(YES);
                if (paired) { idleWindow(YES); }
                dockAction(NO);
                if (paired && !(roundNumber%2)) { idleWindow(NO); }
            }
        }
    }
    onUI(^{
        [web stopLoading];
        [web removeFromSuperview];
        web = nil;
        [window close];
        window = nil;
        container = nil;
    });
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout,NULL);
        if (argc == 2 && (!strcmp(argv[1],"verify") || !strcmp(argv[1],"verify-hardware"))) {
            BOOL hardware = !strcmp(argv[1],"verify-hardware");
            verifyMovie(NO, hardware);
            verifyMovie(YES, hardware);
            return 0;
        }
        if (argc == 2 && !strcmp(argv[1],"media")) {
            createMovie(NO);
            createMovie(YES);
            return 0;
        }
        if (argc != 3 || atoi(argv[2]) < 1 || atoi(argv[2]) > 20) {
            fprintf(stderr,"Usage: uma_experience media|verify|verify-hardware | player|player-hevc-first|dock|dock-control|web 1..20\n");
            return 2;
        }
        NSString *name = [NSString stringWithUTF8String:argv[1]];
        int rounds = atoi(argv[2]);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:[name hasPrefix:@"dock"] ? NSApplicationActivationPolicyRegular :
                                                                   NSApplicationActivationPolicyAccessory];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
            @autoreleasepool { runGroup(name,rounds); }
            dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
        });
        [NSApp run];
    }
    return 0;
}
