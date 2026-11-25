/* SPDX-License-Identifier: MIT */
/* Out-of-Wine display snapshot/restore for the isolated GUI experiment.
 * capture/compare only read CG state. restore changes session configuration.
 */
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <stdlib.h>

static void fail(NSString *message)
{
    fprintf(stderr, "FAIL native guard: %s\n", message.UTF8String);
    exit(1);
}

static NSDictionary *modeInfo(CGDisplayModeRef mode)
{
    if (!mode) fail(@"display has no current mode");
    return @{
        @"mode_id": @(CGDisplayModeGetIODisplayModeID(mode)),
        @"width": @(CGDisplayModeGetWidth(mode)), @"height": @(CGDisplayModeGetHeight(mode)),
        @"pixel_width": @(CGDisplayModeGetPixelWidth(mode)), @"pixel_height": @(CGDisplayModeGetPixelHeight(mode)),
        @"refresh": @(CGDisplayModeGetRefreshRate(mode)), @"flags": @(CGDisplayModeGetIOFlags(mode))
    };
}

static NSDictionary *snapshot(void)
{
    uint32_t capacity = 0, count = 0;
    CGDirectDisplayID *ids;
    NSMutableDictionary *displays = [NSMutableDictionary dictionary];
    if (CGGetActiveDisplayList(0, NULL, &capacity) != kCGErrorSuccess || !capacity)
        fail(@"cannot enumerate active displays");
    ids = calloc(capacity, sizeof(*ids));
    if (!ids) fail(@"display allocation");
    if (CGGetActiveDisplayList(capacity, ids, &count) != kCGErrorSuccess || count > capacity)
        fail(@"active display topology changed during enumeration");
    for (uint32_t i = 0; i < count; ++i) {
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(ids[i]);
        CGRect bounds = CGDisplayBounds(ids[i]);
        NSString *key = [NSString stringWithFormat:@"%u", ids[i]];
        displays[key] = @{
            @"mode": modeInfo(mode), @"x": @(bounds.origin.x), @"y": @(bounds.origin.y),
            @"mirror": @(CGDisplayMirrorsDisplay(ids[i]))
        };
        CGDisplayModeRelease(mode);
    }
    free(ids);
    return @{@"schema": @1, @"main": @(CGMainDisplayID()), @"displays": displays};
}

static NSDictionary *readBaseline(NSString *path)
{
    NSError *error = nil;
    NSData *data = [NSData dataWithContentsOfFile:path options:0 error:&error];
    if (!data) fail(error.localizedDescription);
    id value = [NSJSONSerialization JSONObjectWithData:data options:0 error:&error];
    if (![value isKindOfClass:[NSDictionary class]] || ![value[@"schema"] isEqual:@1] ||
        ![value[@"main"] isKindOfClass:[NSNumber class]] ||
        ![value[@"displays"] isKindOfClass:[NSDictionary class]] || ![value[@"displays"] count])
        fail(@"invalid baseline JSON");
    for (id key in value[@"displays"]) {
        id display = value[@"displays"][key];
        if (![key isKindOfClass:[NSString class]] || ![display isKindOfClass:[NSDictionary class]] ||
            ![display[@"mode"] isKindOfClass:[NSDictionary class]]) fail(@"invalid display record");
        for (NSString *field in @[@"x", @"y", @"mirror"])
            if (![display[field] isKindOfClass:[NSNumber class]]) fail(@"invalid display geometry");
        for (NSString *field in @[@"mode_id", @"width", @"height", @"pixel_width", @"pixel_height", @"refresh", @"flags"])
            if (![display[@"mode"][field] isKindOfClass:[NSNumber class]]) fail(@"invalid mode record");
    }
    return value;
}

static void requireSameTopology(NSDictionary *baseline, NSDictionary *current)
{
    if (![baseline[@"main"] isEqual:current[@"main"]] ||
        ![[NSSet setWithArray:[baseline[@"displays"] allKeys]]
          isEqual:[NSSet setWithArray:[current[@"displays"] allKeys]]])
        fail(@"main display or active display membership changed; automatic restore refused");
    for (NSString *key in baseline[@"displays"])
        if (![baseline[@"displays"][key][@"mirror"] isEqual:current[@"displays"][key][@"mirror"]])
            fail(@"mirroring topology changed; automatic restore refused");
}

static CGDisplayModeRef findOriginal(CGDirectDisplayID display, NSDictionary *wanted)
{
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(display,
        (__bridge CFDictionaryRef)@{(__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes: @YES});
    CGDisplayModeRef found = NULL;
    if (!modes) fail(@"cannot enumerate original native mode");
    for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
        CGDisplayModeRef mode = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if ([modeInfo(mode) isEqual:wanted]) {
            found = CGDisplayModeRetain(mode);
            break;
        }
    }
    CFRelease(modes);
    if (!found) fail(@"original native mode ID and attributes no longer available; no fallback selected");
    return found;
}

static void restore(NSDictionary *baseline, NSDictionary *current)
{
    CGDisplayConfigRef config;
    CGError error;
    NSMutableDictionary *selected = [NSMutableDictionary dictionary];
    requireSameTopology(baseline, current);
    /* Resolve every original mode before beginning any configuration change. */
    for (NSString *key in baseline[@"displays"]) {
        CGDisplayModeRef mode = findOriginal((CGDirectDisplayID)key.longLongValue,
                                             baseline[@"displays"][key][@"mode"]);
        selected[key] = (__bridge id)mode;
        CGDisplayModeRelease(mode);
    }
    error = CGBeginDisplayConfiguration(&config);
    if (error) fail([NSString stringWithFormat:@"begin display configuration: %d", error]);
    for (NSString *key in baseline[@"displays"]) {
        CGDirectDisplayID display = (CGDirectDisplayID)key.longLongValue;
        NSDictionary *wanted = baseline[@"displays"][key], *now = current[@"displays"][key];
        if (![wanted[@"mode"] isEqual:now[@"mode"]]) {
            error = CGConfigureDisplayWithDisplayMode(config, display,
                (__bridge CGDisplayModeRef)selected[key], NULL);
            if (error) { CGCancelDisplayConfiguration(config); fail(@"configure original native mode"); }
        }
        if (![wanted[@"x"] isEqual:now[@"x"]] || ![wanted[@"y"] isEqual:now[@"y"]]) {
            error = CGConfigureDisplayOrigin(config, display, [wanted[@"x"] intValue], [wanted[@"y"] intValue]);
            if (error) { CGCancelDisplayConfiguration(config); fail(@"configure original display origin"); }
        }
    }
    error = CGCompleteDisplayConfiguration(config, kCGConfigureForSession);
    if (error) fail([NSString stringWithFormat:@"complete temporary display configuration: %d", error]);
    if (![baseline isEqual:snapshot()]) fail(@"restore returned but exact native snapshot differs");
}

int main(int argc, const char **argv)
{
    @autoreleasepool {
        if (argc != 3) {
            fprintf(stderr, "Usage: display-query-native-guard capture|compare|restore baseline.json\n");
            return 1;
        }
        NSString *action = [NSString stringWithUTF8String:argv[1]];
        NSString *path = [NSString stringWithUTF8String:argv[2]];
        if ([action isEqual:@"capture"]) {
            NSError *error = nil;
            NSData *data = [NSJSONSerialization dataWithJSONObject:snapshot() options:NSJSONWritingPrettyPrinted error:&error];
            if (!data || ![data writeToFile:path options:NSDataWritingWithoutOverwriting error:&error])
                fail(error.localizedDescription);
            puts("PASS native baseline captured; mode IDs, pixel sizes, refresh, flags, origins and mirroring");
            return 0;
        }
        if (![action isEqual:@"compare"] && ![action isEqual:@"restore"]) fail(@"unknown operation");
        NSDictionary *baseline = readBaseline(path), *current = snapshot();
        if ([baseline isEqual:current]) { puts("PASS exact native baseline unchanged"); return 0; }
        if ([action isEqual:@"compare"]) { puts("CHANGED native display snapshot; inspect before continuing"); return 2; }
        restore(baseline, current);
        puts("PASS exact native baseline restored for this login session");
        return 0;
    }
}
