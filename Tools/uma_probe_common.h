//
//  uma_probe_common.h
//  TurboAPU
//
//  Copyright (c) 2026 weachy.
//  SPDX-License-Identifier: BSD-3-Clause
//

#pragma once

#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#import <sys/sysctl.h>
#import <errno.h>

static void require(BOOL success, NSString *label) {
    if (!success) {
        fprintf(stderr, "Failed: %s\n", label.UTF8String);
        exit(1);
    }
}

static int roundNumber;

static void onUI(dispatch_block_t block) { dispatch_sync(dispatch_get_main_queue(), block); }
static void pauseMS(int ms) { [NSThread sleepForTimeInterval:ms * 0.001]; }
static double clockMS(void) { return CACurrentMediaTime() * 1000; }
static void waitFor(dispatch_semaphore_t s, NSString *name) {
    require(dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 12*NSEC_PER_SEC)) == 0, name);
}

static long long field(NSString *key) {
    uint64_t value = 0;
    size_t size = sizeof(value);
    int status = sysctlbyname(key.UTF8String, &value, &size, NULL, 0);
    require(status == 0 && (size == 8 || size == 4) && value <= INT64_MAX, key);
    return (long long)value;
}

static NSDictionary *sample(void) {
    require(NSProcessInfo.processInfo.thermalState < NSProcessInfoThermalStateSerious, @"Thermal state");
    require(field(@"debug.turboapu_uma.active") == 1, @"UMA inactive");
    NSMutableDictionary *state = [NSMutableDictionary dictionary];
    for (NSString *k in @[@"hot_cache_medium_mapped_hits", @"hot_cache_mapped_hits", @"pool_requests",
                           @"native_small_fallback_budget", @"textures", @"surfaces", @"hot_cache_evictions",
                           @"map_va_ns", @"unmap_va_ns", @"pte_map_entries",
                           @"hot_cache_misses", @"hot_cache_miss_bytes", @"hot_cache_hits", @"hot_cache_hit_bytes",
                           @"hot_cache_skip_slots", @"hot_cache_skip_budget", @"hot_cache_skip_retain",
                           @"hot_cache_skip_events", @"hot_cache_stores", @"hot_cache_flushes",
                           @"backing_create_ns", @"backing_free_ns", @"mapping_commit_ns", @"mapping_release_ns",
                           @"hot_cache_entries", @"hot_cache_bytes", @"allocation_failures", @"mapping_tracking_failures",
                           @"native_small_tracking_failures", @"mapping_va_changes", @"pte_fallbacks", @"scanout_denials"]) {
        state[k] = @(field([@"debug.turboapu_uma." stringByAppendingString:k]));
    }
    NSArray *video = @[@"engine_resets", @"group_resets", @"faults_cleared", @"fence_replays"];
    NSUInteger videoFields = 0;
    for (NSString *k in video) {
        NSString *key = [@"debug.turboapu_vcn." stringByAppendingString:k];
        size_t size = 0;
        if (sysctlbyname(key.UTF8String, NULL, &size, NULL, 0) < 0 && errno == ENOENT) { continue; }
        state[k] = @(field(key));
        ++videoFields;
    }
    require(videoFields == 0 || videoFields == video.count, @"Incomplete VCN counters");
    return state;
}

static void logTrial(NSString *name, NSDictionary *before, NSDictionary *fields) {
    NSDictionary *after = sample();
    require(before.count == after.count, @"Changed counter set");
    NSMutableDictionary *delta = [NSMutableDictionary dictionary];
    for (NSString *k in before) {
        if ([k isEqualToString:@"hot_cache_entries"] || [k isEqualToString:@"hot_cache_bytes"]) { continue; }
        require(after[k] != nil, @"Missing counter");
        delta[k] = @([after[k] longLongValue] - [before[k] longLongValue]);
    }
    NSDictionary *row = @{@"case":name, @"round":@(roundNumber), @"metrics":fields, @"counters":delta,
                          @"slots_before":before[@"hot_cache_entries"], @"slots_after":after[@"hot_cache_entries"],
                          @"cache_before":before[@"hot_cache_bytes"], @"cache_after":after[@"hot_cache_bytes"],
                          @"thermal":@(NSProcessInfo.processInfo.thermalState)};
    NSData *json = [NSJSONSerialization dataWithJSONObject:row options:0 error:nil];
    require(json != nil, @"Metric serialization");
    fwrite(json.bytes, 1, json.length, stdout);
    puts("");
    for (NSString *k in @[@"engine_resets", @"group_resets", @"faults_cleared", @"fence_replays",
                           @"allocation_failures", @"mapping_tracking_failures", @"native_small_tracking_failures",
                           @"mapping_va_changes", @"pte_fallbacks", @"scanout_denials"]) {
        require([delta[k] longLongValue] == 0, k);
    }
}

// Poll only our own view, off the UI thread. First frame readiness is not scanout.
static double observed(NSString *event, BOOL (^predicate)(void)) {
    double limit = clockMS() + 12000;
    while (clockMS() < limit) {
        __block double time = 0;
        onUI(^{ if (predicate()) { time = clockMS(); } });
        if (time) { return time; }
        pauseMS(2);
    }
    require(NO, [@"Timed out waiting for " stringByAppendingString:event]);
    return 0;
}
