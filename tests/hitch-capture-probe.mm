#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <os/signpost.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <vector>

static volatile sig_atomic_t interrupted = 0;
static std::atomic<bool> stopping{false};
static pthread_mutex_t workerMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t workerCondition = PTHREAD_COND_INITIALIZER;

static double monotonicSeconds() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec + now.tv_nsec * 1e-9;
}

static void printTimestamp(const char *event) {
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    tm utc;
    gmtime_r(&now.tv_sec, &utc);
    char text[32];
    strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &utc);
    printf("%s PID=%d utc=%s.%03ldZ monotonic=%.9f\n", event, getpid(),
           text, now.tv_nsec / 1000000, monotonicSeconds());
    fflush(stdout);
}

static void signalHandler(int) {
    interrupted = 1;
}

static void sleepSeconds(double seconds) {
    timespec remaining{static_cast<time_t>(seconds),
                       static_cast<long>((seconds - floor(seconds)) * 1e9)};
    while (nanosleep(&remaining, &remaining) != 0) {
        if (errno != EINTR) {
            perror("nanosleep");
            std::abort();
        }
        if (interrupted || stopping.load()) return;
    }
}

struct Probe {
    CAMetalLayer *layer;
    id<MTLCommandQueue> queue;
    double seconds = 20;
    double hitchAfter = 10;
    double hitchMilliseconds = 180;
    bool alwaysOnTop = false;
    double start = 0;
    std::mutex presentationMutex;
    std::vector<double> presentedTimes;
    size_t unpresented = 0;
    size_t submitted = 0;
    std::atomic<bool> renderDone{false};
    std::atomic<bool> failed{false};
};

static void *conditionWorker(void *) {
    pthread_setname_np("hitch-condwait");
    pthread_mutex_lock(&workerMutex);
    while (!stopping.load()) {
        timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_nsec += 250000000;
        if (deadline.tv_nsec >= 1000000000) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000;
        }
        const int result = pthread_cond_timedwait(&workerCondition, &workerMutex, &deadline);
        if (result != 0 && result != ETIMEDOUT) {
            fprintf(stderr, "pthread_cond_timedwait: %s\n", strerror(result));
            std::abort();
        }
    }
    pthread_mutex_unlock(&workerMutex);
    return nullptr;
}

static void *renderWorker(void *context) {
    pthread_setname_np("hitch-render");
    Probe *probe = static_cast<Probe *>(context);
    const os_log_t hitchLog = os_log_create("dev.yuchenzhang.hitch-capture-probe",
                                            OS_LOG_CATEGORY_POINTS_OF_INTEREST);
    bool hitched = false;
    @autoreleasepool {
        id<MTLCommandBuffer> lastBuffer = nil;
        while (!stopping.load() && !interrupted) {
            @autoreleasepool {
                const double elapsed = monotonicSeconds() - probe->start;
                if (elapsed >= probe->seconds) break;
                if (!hitched && probe->hitchMilliseconds > 0 && elapsed >= probe->hitchAfter) {
                    hitched = true;
                    os_signpost_event_emit(hitchLog, OS_SIGNPOST_ID_EXCLUSIVE, "HITCH_BEGIN",
                                           "monotonic=%{public}.9f", monotonicSeconds());
                    printTimestamp("HITCH_BEGIN");
                    sleepSeconds(probe->hitchMilliseconds / 1000);
                    os_signpost_event_emit(hitchLog, OS_SIGNPOST_ID_EXCLUSIVE, "HITCH_END",
                                           "monotonic=%{public}.9f", monotonicSeconds());
                    printTimestamp("HITCH_END");
                    if (stopping.load() || interrupted) break;
                }
                id<CAMetalDrawable> drawable = [probe->layer nextDrawable];
                if (!drawable) {
                    fprintf(stderr, "Metal nextDrawable returned nil\n");
                    probe->failed.store(true);
                    break;
                }
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = drawable.texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(
                    0.15 + 0.1 * sin(elapsed * 2), 0.25, 0.45 + 0.1 * cos(elapsed * 2), 1);
                id<MTLCommandBuffer> buffer = [probe->queue commandBuffer];
                id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
                if (!buffer || !encoder) {
                    fprintf(stderr, "Metal command buffer / render encoder creation failed\n");
                    probe->failed.store(true);
                    break;
                }
                [encoder endEncoding];
                [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
                    std::lock_guard<std::mutex> lock(probe->presentationMutex);
                    if (presented.presentedTime > 0) {
                        probe->presentedTimes.push_back(presented.presentedTime);
                    } else {
                        ++probe->unpresented;
                    }
                }];
                [buffer presentDrawable:drawable];
                [buffer commit];
                ++probe->submitted;
                lastBuffer = buffer;
                if (probe->submitted == 1) printTimestamp("READY");
                // Limit diagnostic load to approximately 60 submissions per second.
                sleepSeconds(1.0 / 60.0);
            }
        }
        [lastBuffer waitUntilCompleted];
        if (lastBuffer.status == MTLCommandBufferStatusError) {
            fprintf(stderr, "Metal command failed: %s\n", lastBuffer.error.description.UTF8String);
            probe->failed.store(true);
        }
    }
    probe->renderDone.store(true);
    return nullptr;
}

static double parseNumber(const char *option, const char *value) {
    char *end = nullptr;
    errno = 0;
    const double result = strtod(value, &end);
    if (errno || end == value || *end || !std::isfinite(result) || result < 0) {
        fprintf(stderr, "Invalid value for %s: %s\n", option, value);
        exit(2);
    }
    return result;
}

int main(int argc, char **argv) {
    Probe probe;
    for (int index = 1; index < argc; index += 2) {
        if (index + 1 >= argc) {
            fprintf(stderr, "Usage: %s [--seconds N] [--hitch-after N] [--hitch-ms N] [--always-on-top 0|1]\n", argv[0]);
            return 2;
        }
        const double value = parseNumber(argv[index], argv[index + 1]);
        if (!strcmp(argv[index], "--seconds")) probe.seconds = value;
        else if (!strcmp(argv[index], "--hitch-after")) probe.hitchAfter = value;
        else if (!strcmp(argv[index], "--hitch-ms")) probe.hitchMilliseconds = value;
        else if (!strcmp(argv[index], "--always-on-top")) {
            if (value != 0 && value != 1) {
                fprintf(stderr, "--always-on-top must be 0 or 1\n");
                return 2;
            }
            probe.alwaysOnTop = value == 1;
        }
        else {
            fprintf(stderr, "Unknown option: %s\n", argv[index]);
            return 2;
        }
    }
    if (probe.seconds <= 0) {
        fprintf(stderr, "--seconds must be positive\n");
        return 2;
    }
    signal(SIGTERM, signalHandler);
    signal(SIGINT, signalHandler);
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "No Metal device\n");
            return 1;
        }
        probe.queue = [device newCommandQueue];
        if (!probe.queue) {
            fprintf(stderr, "Metal command queue creation failed\n");
            return 1;
        }
        NSWindow *window = [[NSWindow alloc]
            initWithContentRect:NSMakeRect(100, 100, 320, 180)
            styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.title = @"Metal hitch capture probe";
        window.releasedWhenClosed = NO;
        window.hidesOnDeactivate = NO;
        if (probe.alwaysOnTop) window.level = NSFloatingWindowLevel;
        window.contentView.wantsLayer = YES;
        probe.layer = [CAMetalLayer layer];
        probe.layer.device = device;
        probe.layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        probe.layer.framebufferOnly = YES;
        probe.layer.displaySyncEnabled = YES;
        probe.layer.presentsWithTransaction = NO;
        probe.layer.contentsScale = window.backingScaleFactor;
        probe.layer.drawableSize = CGSizeMake(320 * window.backingScaleFactor,
                                              180 * window.backingScaleFactor);
        window.contentView.layer = probe.layer;
        [window orderFrontRegardless];
        [NSApp finishLaunching];
        probe.start = monotonicSeconds();
        printTimestamp("START");
        pthread_t conditionThread, renderThread;
        int result = pthread_create(&conditionThread, nullptr, conditionWorker, nullptr);
        if (result) {
            fprintf(stderr, "pthread_create worker: %s\n", strerror(result));
            return 1;
        }
        result = pthread_create(&renderThread, nullptr, renderWorker, &probe);
        if (result) {
            fprintf(stderr, "pthread_create renderer: %s\n", strerror(result));
            stopping.store(true);
            pthread_cond_broadcast(&workerCondition);
            pthread_join(conditionThread, nullptr);
            return 1;
        }
        while (!interrupted && !probe.renderDone.load()) {
            @autoreleasepool {
                NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
                    untilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]
                    inMode:NSDefaultRunLoopMode dequeue:YES];
                if (event) [NSApp sendEvent:event];
                [NSApp updateWindows];
            }
        }
        stopping.store(true);
        pthread_join(renderThread, nullptr);
        pthread_mutex_lock(&workerMutex);
        pthread_cond_broadcast(&workerCondition);
        pthread_mutex_unlock(&workerMutex);
        pthread_join(conditionThread, nullptr);
        // Continue pumping until presentation callbacks have caught up, with a bounded wait.
        const double drainDeadline = monotonicSeconds() + 1;
        while (monotonicSeconds() < drainDeadline) {
            {
                std::lock_guard<std::mutex> lock(probe.presentationMutex);
                if (probe.presentedTimes.size() + probe.unpresented == probe.submitted) break;
            }
            [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
        }
        [window orderOut:nil];
        std::lock_guard<std::mutex> lock(probe.presentationMutex);
        std::sort(probe.presentedTimes.begin(), probe.presentedTimes.end());
        std::vector<double> intervals;
        double sum = 0;
        for (size_t index = 1; index < probe.presentedTimes.size(); ++index) {
            const double milliseconds = (probe.presentedTimes[index] - probe.presentedTimes[index - 1]) * 1000;
            intervals.push_back(milliseconds);
            sum += milliseconds;
        }
        std::sort(intervals.begin(), intervals.end());
        printf("SUMMARY submitted=%zu presented=%zu unpresented=%zu callbacks_pending=%zu "
               "intervals=%zu mean_ms=%.3f max_ms=%.3f over_50ms=%zu elapsed=%.3f interrupted=%d\n",
               probe.submitted, probe.presentedTimes.size(), probe.unpresented,
               probe.submitted - probe.presentedTimes.size() - probe.unpresented, intervals.size(),
               intervals.empty() ? 0 : sum / intervals.size(),
               intervals.empty() ? 0 : intervals.back(),
               std::count_if(intervals.begin(), intervals.end(), [](double ms) { return ms > 50; }),
               monotonicSeconds() - probe.start, interrupted ? 1 : 0);
        fflush(stdout);
        return probe.failed.load() || probe.presentedTimes.empty() ? 1 : 0;
    }
}
