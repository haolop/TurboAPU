//
//  uma_present.m
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#import "uma_probe_common.h"
#import <AVKit/AVKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <mach/mach_time.h>

@interface FrameLog : NSObject <SCStreamOutput,SCStreamDelegate>
@property (nonatomic, strong) SCStream *stream;
@property (nonatomic, strong) NSMutableArray *frames;
@property (nonatomic, strong) dispatch_queue_t queue;
@end

@implementation FrameLog {
    int _area, _x, _y;
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    require(NO, error.localizedDescription);
}
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)buffer ofType:(SCStreamOutputType)type {
    if (type != SCStreamOutputTypeScreen) return;
    NSArray *info = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(buffer, false);
    NSDictionary *item = info.firstObject;
    if (!item[SCStreamFrameInfoStatus] || !item[SCStreamFrameInfoDisplayTime]) return;
    NSInteger status = [item[SCStreamFrameInfoStatus] integerValue];
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double time = [item[SCStreamFrameInfoDisplayTime] unsignedLongLongValue]*(1e-6*tb.numer/tb.denom);
    // Inspect only our own solid window. Retain no pixels, coordinates or screenshots.
    CVPixelBufferRef im=CMSampleBufferGetImageBuffer(buffer);
    int count=0, sum=0, height=0;
    if (im && status==SCFrameStatusComplete) {
        require(CVPixelBufferGetPixelFormatType(im) == kCVPixelFormatType_32BGRA,@"type");
        require(CVPixelBufferLockBaseAddress(im,kCVPixelBufferLock_ReadOnly)==kCVReturnSuccess,@"lock");
        const UInt8 *bytes=CVPixelBufferGetBaseAddress(im);
        for(size_t y=0;y<CVPixelBufferGetHeight(im);y++) {
            const UInt8 *p=bytes+y*CVPixelBufferGetBytesPerRow(im);
            for(size_t x=0;x<CVPixelBufferGetWidth(im);x++,p+=4) {
                if (p[3]>128 && p[0]>p[2]+28 && p[1]>p[2]+20) { count++;sum+=(int)x; height+=(int)y; }
            }
        }
        CVPixelBufferUnlockBaseAddress(im,kCVPixelBufferLock_ReadOnly);
    }
    BOOL changed = NO;
    if (status == SCFrameStatusComplete && im) {
        changed = count != _area || sum != _x || height != _y;
        _area = count;
        _x = sum;
        _y = height;
    }
    [self.frames addObject:@[@(time), @(status), @(_area), @(changed)]];
}

- (NSArray *)since:(double)start {
    NSMutableArray *rows = [NSMutableArray array];
    dispatch_sync(self.queue, ^{
        for (NSArray *row in self.frames) {
            double t = [row[0] doubleValue] - start;
            if (t >= 0) [rows addObject:@[@(t),row[1],row[2],row[3]]];
        }
        [self.frames removeAllObjects];
    });
    return rows;
}
- (void)begin:(CGWindowID)win {
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    __block SCContentFilter *filter;
    [SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:^(SCShareableContent *list,NSError *error) {
        require(!error,error.localizedDescription);
        SCDisplay *display = nil;
        SCWindow *own = nil;
        for(SCDisplay *d in list.displays) if (d.displayID == CGMainDisplayID()) display=d;
        for(SCWindow *w in list.windows) if(w.windowID==win && w.owningApplication.processID == getpid()) own=w;
        require(display && own,@"No matching display or test window");
        filter = [[SCContentFilter alloc] initWithDisplay:display includingWindows:@[own]];
        dispatch_semaphore_signal(s);
    }];
    waitFor(s,@"Window filter");
    SCStreamConfiguration *c = [SCStreamConfiguration new];
    c.showsCursor = NO;
    c.capturesAudio = NO;
    c.queueDepth = 4;
    c.minimumFrameInterval = kCMTimeZero;
    c.pixelFormat=kCVPixelFormatType_32BGRA;
    c.width = 384;
    c.height = 216;
    c.streamName = @"TurboAPU · 仅测试窗口的帧时间";
    self.stream = [[SCStream alloc] initWithFilter:filter configuration:c delegate:self];
    self.queue = dispatch_queue_create("uma.frames",DISPATCH_QUEUE_SERIAL);
    self.frames = [NSMutableArray array];
    NSError *error = nil;
    BOOL ok = [self.stream addStreamOutput:self type:SCStreamOutputTypeScreen sampleHandlerQueue:self.queue error:&error];
    require(ok, error.localizedDescription);
    [self.stream startCaptureWithCompletionHandler:^(NSError *err) {
        require(!err,err.localizedDescription);
        dispatch_semaphore_signal(s);
    }];
    waitFor(s,@"Start");
}
- (void)end {
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    [self.stream stopCaptureWithCompletionHandler:^(NSError *error) {
        require(!error,error.localizedDescription);
        dispatch_semaphore_signal(s);
    }];
    waitFor(s,@"Stop");
    dispatch_sync(self.queue,^{});
    self.stream = nil;
}
@end

static NSWindow *panel, *movie;
static FrameLog *logbook;
static AVPlayer *player;
static NSRect home;
static CGFloat motionScale;
static BOOL playing;

static double position(void) {
    __block double t;
    onUI(^{ t = CMTimeGetSeconds(player.currentTime); });
    return t;
}

static void prepareVideo(BOOL play) {
    playing = play;
    dispatch_semaphore_t s = dispatch_semaphore_create(0);
    onUI(^{
        [player pause];
        [player seekToTime:kCMTimeZero toleranceBefore:kCMTimeZero toleranceAfter:kCMTimeZero
            completionHandler:^(BOOL ok) {
                require(ok, @"Initial seek");
                if (play) [player play];
                dispatch_semaphore_signal(s);
            }];
    });
    waitFor(s, @"Prepare movie");
    if (play) observed(@"Playing", ^BOOL{ return CMTimeGetSeconds(player.currentTime) > .25; });
    pauseMS(320);
}

// Drive window requests from the main display. Retain actual request times as a separate clock.
@interface Motion : NSObject
@property (nonatomic) NSRect from;
@property (nonatomic) NSRect to;
@property (nonatomic, strong) NSMutableArray *requests;
@property (nonatomic, strong) NSMutableArray *costs;
@property (nonatomic, strong) dispatch_semaphore_t done;
@end

@implementation Motion
- (void)tick:(CADisplayLink *)link {
    double now = clockMS();
    [self.requests addObject:@(now)];
    double u = fmin(1, (now - [self.requests.firstObject doubleValue])/1000.);
    NSRect a = self.from, b = self.to;
    NSRect rect = NSMakeRect(round(a.origin.x + (b.origin.x - a.origin.x)*u),
                            round(a.origin.y + (b.origin.y - a.origin.y)*u),
                            round(a.size.width + (b.size.width - a.size.width)*u),
                            round(a.size.height + (b.size.height - a.size.height)*u));
    if (NSEqualSizes(a.size,b.size)) [panel setFrameOrigin:rect.origin];
    else [panel setFrame:rect display:YES];
    [self.costs addObject:@(clockMS()-now)];
    if (u >= 1) {
        [link invalidate];
        dispatch_semaphore_signal(self.done);
    }
}
@end

static void moveWindow(BOOL resize, NSMutableDictionary *metrics) {
    Motion *m = [Motion new];
    m.requests = [NSMutableArray array];
    m.costs = [NSMutableArray array];
    m.done = dispatch_semaphore_create(0);
    onUI(^{
        m.from = panel.frame;
        m.to = resize ? NSInsetRect(home, -190*motionScale, -105*motionScale)
                      : NSOffsetRect(home, -560*motionScale, 200*motionScale);
        CADisplayLink *link = [panel.screen displayLinkWithTarget:m selector:@selector(tick:)];
        [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    });
    waitFor(m.done,@"Window motion");
    NSMutableArray *intervals = [NSMutableArray array];
    for (NSUInteger i=1; i<m.requests.count; ++i) {
        [intervals addObject:@([m.requests[i] doubleValue] - [m.requests[i-1] doubleValue])];
    }
    metrics[@"requests_ms"] = intervals;
    metrics[@"cost_ms"] = m.costs;
    pauseMS(240);
}

static void dock(BOOL shrink, NSMutableDictionary *metrics) {
    __block double start = 0;
    onUI(^{
        start = clockMS();
        if (shrink) [panel miniaturize:nil];
        else [panel deminiaturize:nil];
    });
    double done = observed(@"Dock transition", ^BOOL{
        return panel.miniaturized == shrink && (shrink || (panel.occlusionState & NSWindowOcclusionStateVisible));
    });
    metrics[@"state_ms"] = @(done-start);
    pauseMS(330);
}

static BOOL idle(double seconds) {
    for (NSNumber *kind in @[@(kCGEventLeftMouseDown),@(kCGEventKeyDown),@(kCGEventScrollWheel)]) {
        if (CGEventSourceSecondsSinceLastEventType(kCGEventSourceStateCombinedSessionState,kind.intValue) < seconds)
            return NO;
    }
    return YES;
}

// Launch Mission Control only for the explicit paired test, never inject keystrokes.
static void overview(void) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/open"];
    task.arguments = @[@"-g", @"-b", @"com.apple.exposelauncher"];
    NSError *error = nil;
    BOOL ok = [task launchAndReturnError:&error];
    require(ok, error.localizedDescription ?: @"Mission Control");
    [task waitUntilExit];
    require(task.terminationStatus == 0, @"Mission Control launch");
    pauseMS(770);
}

static void action(NSString *name) {
    NSMutableDictionary *metrics = [NSMutableDictionary dictionary];
    metrics[@"playing"] = @(playing);
    double beforeVideo = position();
    NSDictionary *before = sample();
    double start = clockMS();
    if ([name isEqualToString:@"idle"]) pauseMS(740);
    else if ([name isEqualToString:@"move"]) moveWindow(NO,metrics);
    else if ([name isEqualToString:@"resize"]) moveWindow(YES,metrics);
    else if ([name isEqualToString:@"minimize"]) dock(YES,metrics);
    else if ([name isEqualToString:@"restore"]) dock(NO,metrics);
    else if ([name hasPrefix:@"overview-"]) overview();
    else require(NO,@"Unknown action");
    metrics[@"ms"] = @(clockMS()-start);
    metrics[@"video_s"] = @(position()-beforeVideo);
    if (logbook) metrics[@"events"] = [logbook since:start];
    logTrial(name,before,metrics);
}

static void resetWindow(void) {
    onUI(^{ [panel setFrame:home display:YES]; });
    pauseMS(330);
}

static void runWindows(NSString *group, int count) {
    __block CGWindowID target;
    onUI(^{
        NSScreen *screen = NSScreen.screens.firstObject;
        require(screen != nil, @"Missing main display");
        NSRect rect = screen.visibleFrame;
        // Preserve the reference geometry where possible. Reserve space for title bars.
        motionScale = fmin(1.0, fmin(NSWidth(rect)/1640.0, (NSHeight(rect)-36.0)/774.0));
        require(motionScale >= .4, @"Not enough visible space for two test windows");
        const CGFloat s = motionScale;
        NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
        panel = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMaxX(rect)-865*s,NSMinY(rect)+185*s,620*s,390*s)
            styleMask:style backing:NSBackingStoreBuffered defer:NO screen:screen];
        panel.title = @"TurboAPU · 测试窗口";
        panel.ignoresMouseEvents = YES;
        panel.releasedWhenClosed = NO;
        panel.backgroundColor = [NSColor colorWithRed:.05 green:.22 blue:.27 alpha:1];
        home = panel.frame;
        movie = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMinX(rect)+18*s,NSMaxY(rect)-284*s-36,448*s,252*s)
            styleMask:style backing:NSBackingStoreBuffered defer:NO screen:screen];
        movie.title = @"TurboAPU · 4K HEVC";
        movie.ignoresMouseEvents = YES;
        movie.releasedWhenClosed = NO;
        AVPlayerView *view = [[AVPlayerView alloc] initWithFrame:movie.contentView.bounds];
        view.controlsStyle = AVPlayerViewControlsStyleNone;
        player = [AVPlayer playerWithURL:[NSURL fileURLWithPath:@"hevc.mp4"]];
        player.muted = YES;
        view.player = player;
        movie.contentView = view;
        [movie orderFrontRegardless];
        [panel orderFrontRegardless];
        target = (CGWindowID)panel.windowNumber;
    });
    observed(@"Waiting for paused clip", ^BOOL{ return [(AVPlayerView *)movie.contentView isReadyForDisplay]; });
    BOOL control = [group isEqualToString:@"control"];
    if (!control) {
        logbook = [FrameLog new];
        [logbook begin:target];
    }
    pauseMS(950);
    for (roundNumber=1; roundNumber<=count; ++roundNumber) {
        @autoreleasepool {
            for (int j=0; j<2; ++j) {
                prepareVideo((roundNumber%2==0) != (j!=0));
                if ([group isEqualToString:@"overview"]) {
                    require(idle(3),@"User active, skipping Mission Control");
                    action(@"overview-in");
                    require(idle(.85),@"User took control");
                    action(@"overview-out");
                    pauseMS(300);
                } else {
                    action(@"idle");
                    action(@"move");
                    resetWindow();
                    action(@"resize");
                    resetWindow();
                    if (!control) {
                        action(@"minimize");
                        action(@"restore");
                    }
                }
            }
        }
    }
    [logbook end];
    onUI(^{ [player pause]; [movie close]; [panel close]; });
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setbuf(stdout,NULL);
        if (argc != 3 || (strcmp(argv[1],"windows") && strcmp(argv[1],"overview") && strcmp(argv[1],"control"))
            || atoi(argv[2])<1 || atoi(argv[2])>8) {
            fprintf(stderr,"Usage: uma_present windows|overview|control rounds (1..8)\n");
            return 2;
        }
        NSString *name = [NSString stringWithUTF8String:argv[1]];
        int rounds = atoi(argv[2]);
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
            @autoreleasepool { runWindows(name,rounds); }
            dispatch_async(dispatch_get_main_queue(), ^{ [NSApp terminate:nil]; });
        });
        [NSApp run];
    }
}
