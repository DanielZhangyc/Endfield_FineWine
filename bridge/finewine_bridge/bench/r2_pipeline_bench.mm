#import "finewine_bridge.h"

#import <Accelerate/Accelerate.h>
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreImage/CoreImage.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <libproc.h>
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <vector>

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* ---- Responsible process inspection (zero private headers required) ---- */
typedef pid_t (*resp_fn_t)(pid_t);

static void get_process_identity(pid_t pid, char *path_buf, size_t path_sz) {
    path_buf[0] = '\0';
    int n = proc_pidpath(pid, path_buf, (uint32_t)path_sz);
    if (n <= 0) {
        snprintf(path_buf, path_sz, "<unknown>");
    }
}

static void query_responsible_process(pid_t *resp_pid_out, char *resp_path, size_t resp_sz) {
    pid_t self_pid = getpid();
    pid_t rpid = self_pid;
    resp_fn_t fn = (resp_fn_t)dlsym(RTLD_DEFAULT, "responsibility_get_pid_responsible_for_pid");
    if (fn) {
        pid_t candidate = fn(self_pid);
        if (candidate > 0) rpid = candidate;
    }
    *resp_pid_out = rpid;
    get_process_identity(rpid, resp_path, resp_sz);
}

/* ---- AGXAccelerator IOKit telemetry (zero sudo) ---- */
struct AgxStats {
    bool valid;
    int64_t device_util_pct;
    int64_t renderer_util_pct;
    int64_t tiler_util_pct;
    int64_t in_use_sys_mem;
    int64_t alloc_sys_mem;
};

static AgxStats read_agx_stats(void) {
    AgxStats s{};
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AGXAccelerator"));
    if (!svc) return s;

    CFMutableDictionaryRef props = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
        NSDictionary *dict = (__bridge NSDictionary *)props;
        NSDictionary *perf = dict[@"PerformanceStatistics"];
        if ([perf isKindOfClass:[NSDictionary class]]) {
            s.valid = true;
            s.device_util_pct = [perf[@"Device Utilization %"] longLongValue];
            s.renderer_util_pct = [perf[@"Renderer Utilization %"] longLongValue];
            s.tiler_util_pct = [perf[@"Tiler Utilization %"] longLongValue];
            s.in_use_sys_mem = [perf[@"In use system memory"] longLongValue];
            s.alloc_sys_mem = [perf[@"Alloc system memory"] longLongValue];
        }
        CFRelease(props);
    }
    IOObjectRelease(svc);
    return s;
}

/* ---- Stats summary helpers ---- */
struct SummaryStats {
    double mean_ms;
    double p50_ms;
    double p95_ms;
    double min_ms;
    double max_ms;
};

static SummaryStats summarize_ms(std::vector<double> vals) {
    SummaryStats out{};
    if (vals.empty()) return out;
    std::sort(vals.begin(), vals.end());
    double sum = 0.0;
    for (double v : vals) sum += v;
    out.mean_ms = sum / (double)vals.size();
    out.min_ms = vals.front();
    out.max_ms = vals.back();
    out.p50_ms = vals[(vals.size() - 1) / 2];
    size_t p95_idx = (size_t)llround(0.95 * (double)(vals.size() - 1));
    out.p95_ms = vals[p95_idx];
    return out;
}

static void pump_main_runloop_ms(int ms) {
    @autoreleasepool {
        NSDate *until = [NSDate dateWithTimeIntervalSinceNow:(double)ms / 1000.0];
        [[NSRunLoop mainRunLoop] runUntilDate:until];
    }
}

/* ---- Reusable SCStream collector for P1/P2/P3/P4 ---- */
@interface R2StreamCollector : NSObject <SCStreamDelegate, SCStreamOutput>
@property (nonatomic, assign) pthread_mutex_t *lock;
@property (nonatomic, assign) pthread_cond_t *cond;
@property (nonatomic, assign) CMSampleBufferRef *latest;
@property (nonatomic, assign) uint64_t *seq;
@property (nonatomic, assign) bool *stopped;
@property (nonatomic, assign) NSInteger *errCode;
@end

@implementation R2StreamCollector
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !sampleBuffer || !CMSampleBufferIsValid(sampleBuffer)) return;
    if (!CMSampleBufferGetImageBuffer(sampleBuffer)) return;

    CFRetain(sampleBuffer);
    pthread_mutex_lock(self.lock);
    if (*self.latest) CFRelease(*self.latest);
    *self.latest = sampleBuffer;
    (*self.seq)++;
    pthread_cond_broadcast(self.cond);
    pthread_mutex_unlock(self.lock);
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    pthread_mutex_lock(self.lock);
    *self.stopped = true;
    if (error) *self.errCode = error.code;
    pthread_cond_broadcast(self.cond);
    pthread_mutex_unlock(self.lock);
}
@end

struct BenchStream {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    CMSampleBufferRef latest;
    uint64_t seq;
    bool stopped;
    NSInteger err_code;
    SCStream *stream;
    R2StreamCollector *delegate;
    dispatch_queue_t queue;
    SCContentFilter *filter;
};

static bool start_bench_stream(
    BenchStream *bs,
    SCWindow *win,
    SCStreamConfiguration *cfg,
    NSInteger *out_err) {
    pthread_mutex_init(&bs->lock, NULL);
    pthread_cond_init(&bs->cond, NULL);
    bs->latest = NULL;
    bs->seq = 0;
    bs->stopped = false;
    bs->err_code = 0;

    bs->filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:win];
    bs->delegate = [[R2StreamCollector alloc] init];
    bs->delegate.lock = &bs->lock;
    bs->delegate.cond = &bs->cond;
    bs->delegate.latest = &bs->latest;
    bs->delegate.seq = &bs->seq;
    bs->delegate.stopped = &bs->stopped;
    bs->delegate.errCode = &bs->err_code;

    bs->queue = dispatch_queue_create("com.finewine.r2bench.sck", DISPATCH_QUEUE_SERIAL);
    bs->stream = [[SCStream alloc] initWithFilter:bs->filter configuration:cfg delegate:bs->delegate];

    NSError *err = nil;
    if (![bs->stream addStreamOutput:bs->delegate
                                type:SCStreamOutputTypeScreen
                  sampleHandlerQueue:bs->queue
                               error:&err]) {
        if (out_err) *out_err = err ? err.code : -1;
        return false;
    }

    __block bool ok = false;
    __block NSInteger code = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [bs->stream startCaptureWithCompletionHandler:^(NSError *startErr) {
        if (startErr) {
            ok = false;
            code = startErr.code;
        } else {
            ok = true;
        }
        dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)));
    if (out_err) *out_err = code;
    return ok;
}

static void stop_bench_stream(BenchStream *bs) {
    if (bs->stream) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [bs->stream stopCaptureWithCompletionHandler:^(NSError *err) {
            (void)err;
            dispatch_semaphore_signal(sem);
        }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)));
        bs->stream = nil;
        bs->filter = nil;
        bs->delegate = nil;
        bs->queue = nil;
    }
    pthread_mutex_lock(&bs->lock);
    if (bs->latest) {
        CFRelease(bs->latest);
        bs->latest = NULL;
    }
    pthread_mutex_unlock(&bs->lock);
    pthread_cond_destroy(&bs->cond);
    pthread_mutex_destroy(&bs->lock);
}

static CMSampleBufferRef wait_latest_sample(BenchStream *bs, uint64_t *last_seq, bool wait_new) {
    CMSampleBufferRef out = NULL;
    pthread_mutex_lock(&bs->lock);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    while (!bs->stopped && (!bs->latest || (wait_new && bs->seq == *last_seq))) {
        if (pthread_cond_timedwait(&bs->cond, &bs->lock, &ts) == ETIMEDOUT) {
            break;
        }
    }
    if (bs->latest) {
        out = bs->latest;
        CFRetain(out);
        *last_seq = bs->seq;
    }
    pthread_mutex_unlock(&bs->lock);
    return out;
}

static void compute_crop(
    const fw_window_info_t *win,
    size_t cap_w,
    size_t cap_h,
    int *crop_x,
    int *crop_y,
    int *crop_w,
    int *crop_h) {
    double inset_x_pt = (win->client_x > win->frame_x && (win->client_x - win->frame_x) + win->client_w <= win->frame_w)
                            ? (win->client_x - win->frame_x) : 0.0;
    double inset_y_pt = (win->client_y > win->frame_y && (win->client_y - win->frame_y) + win->client_h <= win->frame_h)
                            ? (win->client_y - win->frame_y) : (win->frame_h - win->client_h);
    double sx = (double)cap_w / win->frame_w;
    double sy = (double)cap_h / win->frame_h;
    *crop_x = (int)llround(inset_x_pt * sx);
    *crop_y = (int)llround(inset_y_pt * sy);
    *crop_w = (int)llround(win->client_w * sx);
    *crop_h = (int)llround(win->client_h * sy);
    if (*crop_x < 0) *crop_x = 0;
    if (*crop_y < 0) *crop_y = 0;
    if (*crop_x + *crop_w > (int)cap_w) *crop_w = (int)cap_w - *crop_x;
    if (*crop_y + *crop_h > (int)cap_h) *crop_h = (int)cap_h - *crop_y;
}

static const char *kMetalKernelSource = R"(
#include <metal_stdlib>
using namespace metal;

struct CropParams {
    uint crop_x;
    uint crop_y;
    uint out_w;
    uint out_h;
};

kernel void bgra_crop_to_bgr888(
    texture2d<float, access::read> inTex [[texture(0)]],
    device uchar *outBgr [[buffer(0)]],
    constant CropParams &p [[buffer(1)]],
    uint2 gid [[thread_position_in_grid]])
{
    if (gid.x >= p.out_w || gid.y >= p.out_h) return;
    float4 c = inTex.read(uint2(gid.x + p.crop_x, gid.y + p.crop_y));
    // Metal BGRA8Unorm reads .r=R, .g=G, .b=B, .a=A
    uint idx = (gid.y * p.out_w + gid.x) * 3u;
    outBgr[idx + 0] = uchar(clamp(c.b * 255.0f + 0.5f, 0.0f, 255.0f));
    outBgr[idx + 1] = uchar(clamp(c.g * 255.0f + 0.5f, 0.0f, 255.0f));
    outBgr[idx + 2] = uchar(clamp(c.r * 255.0f + 0.5f, 0.0f, 255.0f));
}
)";

struct PipelineResult {
    const char *name;
    bool ran;
    int frames;
    int raw_w;
    int raw_h;
    int crop_x;
    int crop_y;
    int out_w;
    int out_h;
    int copy_count;
    double first_frame_ms;
    SummaryStats t_capture;
    SummaryStats t_convert;
    SummaryStats t_total;
    double mean_gpu_ms;
    double cpu_ms_total;
    double max_rss_mb;
    int64_t agx_util_before_pct;
    int64_t agx_util_after_pct;
    int64_t agx_util_delta_pct;
    int64_t agx_rend_after_pct;
    int64_t agx_tiler_after_pct;
    int64_t agx_mem_delta_bytes;
    char notes[256];
};

static void print_result(const PipelineResult &r) {
    printf("PIPELINE %-24s | raw=%dx%d crop=(%d,%d) out=%dx%d | N=%d | first=%.3f ms | "
           "cap p50=%.3f p95=%.3f | conv p50=%.3f p95=%.3f | "
           "total mean=%.3f p50=%.3f p95=%.3f min=%.3f max=%.3f ms | gpu=%.3f ms | cpu=%.2f ms | "
           "rss=%.1f MB | agx_util=%lld->%lld%% (d=%+lld%%, rend=%lld%%, tiler=%lld%%, dmem=%+lld KB) | "
           "copies=%d | %s\n",
           r.name, r.raw_w, r.raw_h, r.crop_x, r.crop_y, r.out_w, r.out_h, r.frames,
           r.first_frame_ms,
           r.t_capture.p50_ms, r.t_capture.p95_ms,
           r.t_convert.p50_ms, r.t_convert.p95_ms,
           r.t_total.mean_ms, r.t_total.p50_ms, r.t_total.p95_ms,
           r.t_total.min_ms, r.t_total.max_ms,
           r.mean_gpu_ms, r.cpu_ms_total, r.max_rss_mb,
           r.agx_util_before_pct, r.agx_util_after_pct, r.agx_util_delta_pct,
           r.agx_rend_after_pct, r.agx_tiler_after_pct, r.agx_mem_delta_bytes / 1024,
           r.copy_count, r.notes);
}

static SCStreamConfiguration *base_config(const fw_window_info_t *win, bool force_1x) {
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    double scale = force_1x ? 1.0 : (win->backing_scale > 0.0 ? win->backing_scale : 1.0);
    cfg.width = (size_t)llround(win->frame_w * scale);
    cfg.height = (size_t)llround(win->frame_h * scale);
    cfg.pixelFormat = kCVPixelFormatType_32BGRA;
    cfg.colorSpaceName = kCGColorSpaceSRGB;
    cfg.showsCursor = NO;
    cfg.scalesToFit = YES;
    cfg.queueDepth = 3;
    cfg.minimumFrameInterval = CMTimeMake(1, 120);
    if (@available(macOS 14.0, *)) {
        cfg.ignoreShadowsSingleWindow = YES;
    }
    return cfg;
}

static double rusage_cpu_ms(const struct rusage &a, const struct rusage &b) {
    double ua = (double)a.ru_utime.tv_sec * 1000.0 + (double)a.ru_utime.tv_usec / 1000.0;
    double sa = (double)a.ru_stime.tv_sec * 1000.0 + (double)a.ru_stime.tv_usec / 1000.0;
    double ub = (double)b.ru_utime.tv_sec * 1000.0 + (double)b.ru_utime.tv_usec / 1000.0;
    double sb = (double)b.ru_stime.tv_sec * 1000.0 + (double)b.ru_stime.tv_usec / 1000.0;
    return (ub - ua) + (sb - sa);
}

static int run_preflight(void) {
    bool preflight = CGPreflightScreenCaptureAccess();
    pid_t rpid = 0;
    char rpath[PROC_PIDPATHINFO_MAXSIZE] = {0};
    char spath[PROC_PIDPATHINFO_MAXSIZE] = {0};
    query_responsible_process(&rpid, rpath, sizeof(rpath));
    get_process_identity(getpid(), spath, sizeof(spath));

    NSString *bundle_id = [[NSBundle mainBundle] bundleIdentifier];
    id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
    AgxStats agx = read_agx_stats();

    __block int sc_code = 0;
    __block NSError *sc_err = nil;
    __block int sc_win_count = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                              onScreenWindowsOnly:NO
                                                completionHandler:^(SCShareableContent *content, NSError *error) {
        if (error) {
            sc_code = (int)error.code;
            sc_err = error;
        } else {
            sc_win_count = (int)content.windows.count;
        }
        dispatch_semaphore_signal(sem);
    }];
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)));
    const char *sc_domain = sc_err ? (sc_err.domain.UTF8String ?: "") : "";
    const char *sc_desc = sc_err ? (sc_err.localizedDescription.UTF8String ?: "") : "";

    printf("{\n"
           "  \"cg_preflight\": %s,\n"
           "  \"self_pid\": %d,\n"
           "  \"self_exe\": \"%s\",\n"
           "  \"responsible_pid\": %d,\n"
           "  \"responsible_exe\": \"%s\",\n"
           "  \"bundle_id\": \"%s\",\n"
           "  \"sc_shareable_code\": %d,\n"
           "  \"sc_shareable_domain\": \"%s\",\n"
           "  \"sc_shareable_desc\": \"%s\",\n"
           "  \"sc_window_count\": %d,\n"
           "  \"metal_device\": \"%s\",\n"
           "  \"metal_uma\": %s,\n"
           "  \"agx_valid\": %s,\n"
           "  \"agx_device_util_pct\": %lld,\n"
           "  \"agx_in_use_sys_mem\": %lld\n"
           "}\n",
           preflight ? "true" : "false",
           (int)getpid(), spath,
           (int)rpid, rpath,
           bundle_id ? bundle_id.UTF8String : "(nil)",
           sc_code, sc_domain, sc_desc, sc_win_count,
           mtl ? mtl.name.UTF8String : "(none)",
           (mtl && mtl.hasUnifiedMemory) ? "true" : "false",
           agx.valid ? "true" : "false",
           agx.device_util_pct,
           agx.in_use_sys_mem);

    return (preflight && sc_code == 0) ? 0 : 2;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        bool preflight_only = false;
        bool use_occluder = false;
        bool force_1x = false;
        const char *dir = NULL;
        int32_t pid_filter = 0;
        uint64_t wid_filter = 0;
        int warmup = 10;
        int frames = 200;

        for (int i = 1; i < argc; i++) {
            const char *a = argv[i];
            if (strcmp(a, "--preflight-only") == 0) preflight_only = true;
            else if (strcmp(a, "--occluder") == 0) use_occluder = true;
            else if (strcmp(a, "--1x") == 0) force_1x = true;
            else if (strcmp(a, "--dir") == 0 && i + 1 < argc) dir = argv[++i];
            else if (strcmp(a, "--pid") == 0 && i + 1 < argc) pid_filter = atoi(argv[++i]);
            else if (strcmp(a, "--wid") == 0 && i + 1 < argc) wid_filter = strtoull(argv[++i], NULL, 0);
            else if (strcmp(a, "--warmup") == 0 && i + 1 < argc) warmup = atoi(argv[++i]);
            else if (strcmp(a, "--frames") == 0 && i + 1 < argc) frames = atoi(argv[++i]);
        }

        if (preflight_only) {
            return run_preflight();
        }

        if (!CGPreflightScreenCaptureAccess()) {
            fprintf(stderr, "ERROR: Screen Recording TCC is denied; running preflight diagnostic:\n");
            (void)run_preflight();
            return 2;
        }

        if (!dir) {
            fprintf(stderr, "Usage: %s [--preflight-only] | --dir <sock_dir> [--pid <pid>] [--wid <wid>] [--frames 200] [--warmup 10] [--occluder] [--1x]\n", argv[0]);
            return 1;
        }

        fw_window_info_t wins[64];
        int n = fw_discover_windows(dir, wins, 64);
        if (n <= 0) {
            fprintf(stderr, "No FineWine windows discovered in '%s' (rc=%d)\n", dir, n);
            return 1;
        }
        fw_window_info_t target = wins[0];
        bool matched = false;
        if (wid_filter > 0) {
            for (int i = 0; i < n; i++) {
                if (pid_filter > 0 && wins[i].pid != pid_filter) continue;
                if (wins[i].wid == wid_filter) {
                    target = wins[i];
                    matched = true;
                    break;
                }
            }
        } else {
            double best_area = -1.0;
            for (int i = 0; i < n; i++) {
                if (pid_filter > 0 && wins[i].pid != pid_filter) continue;
                if (wins[i].visible && wins[i].cg_wid != 0) {
                    double area = wins[i].client_w * wins[i].client_h;
                    if (!matched || area > best_area) {
                        target = wins[i];
                        best_area = area;
                        matched = true;
                    }
                }
            }
        }
        if (!matched) {
            fprintf(stderr, "No matching window found for pid=%d wid=%llu\n",
                    pid_filter, (unsigned long long)wid_filter);
            return 1;
        }

        __block SCWindow *sc_win = nil;
        __block NSInteger sc_err = 0;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                  onScreenWindowsOnly:NO
                                                    completionHandler:^(SCShareableContent *content, NSError *error) {
            if (error) {
                sc_err = error.code;
            } else {
                for (SCWindow *w in content.windows) {
                    if (w.windowID == target.cg_wid) {
                        sc_win = w;
                        break;
                    }
                }
            }
            dispatch_semaphore_signal(sem);
        }];
        dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC)));
        if (sc_err == -3801 || !sc_win) {
            fprintf(stderr, "SCShareableContent failed (err=%ld, cg_wid=%u)\n",
                    (long)sc_err, target.cg_wid);
            return (sc_err == -3801) ? 2 : 1;
        }

        NSWindow *occluder = nil;
        if (use_occluder) {
            [NSApplication sharedApplication];
            [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
            NSScreen *mainScreen = [NSScreen mainScreen];
            CGFloat screenH = mainScreen ? mainScreen.frame.size.height : 1080.0;
            NSRect occRect = NSMakeRect(
                target.frame_x - 20.0,
                screenH - (target.frame_y + target.frame_h) - 20.0,
                target.frame_w + 40.0,
                target.frame_h + 40.0);
            occluder = [[NSWindow alloc] initWithContentRect:occRect
                                                   styleMask:NSWindowStyleMaskTitled
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
            [occluder setReleasedWhenClosed:NO];
            [occluder setTitle:@"R2 Benchmark Same-Space Occluder"];
            [occluder setBackgroundColor:[NSColor colorWithRed:0.1 green:0.1 blue:0.1 alpha:1.0]];
            [occluder makeKeyAndOrderFront:nil];
            [NSApp activateIgnoringOtherApps:YES];
            pump_main_runloop_ms(200);

            fw_window_info_t chk[64];
            int cn = fw_discover_windows(dir, chk, 64);
            bool wine_focused_now = true;
            for (int i = 0; i < cn; i++) {
                if (chk[i].wid == target.wid && chk[i].pid == target.pid) {
                    wine_focused_now = chk[i].focused;
                    break;
                }
            }
            NSRunningApplication *frontApp = [[NSWorkspace sharedWorkspace] frontmostApplication];
            printf("OCCLUDER active: occ_wid=%ld occ_frame=[%.1f,%.1f,%.1f,%.1f] "
                   "wine_pid=%d wine_wid=%llu wine_cg_wid=%u wine_focused=%s frontmost_pid=%d\n",
                   (long)[occluder windowNumber],
                   target.frame_x - 20.0, target.frame_y - 20.0, target.frame_w + 40.0, target.frame_h + 40.0,
                   target.pid, (unsigned long long)target.wid, target.cg_wid,
                   wine_focused_now ? "true" : "false",
                   frontApp ? (int)frontApp.processIdentifier : -1);
        }

        printf("TARGET wid=%llu cg_wid=%u pid=%d frame=[%.2f,%.2f,%.2f,%.2f] "
               "client=[%.2f,%.2f,%.2f,%.2f] backing_scale=%.2f retina_on=%s force_1x=%s\n",
               (unsigned long long)target.wid, target.cg_wid, target.pid,
               target.frame_x, target.frame_y, target.frame_w, target.frame_h,
               target.client_x, target.client_y, target.client_w, target.client_h,
               target.backing_scale, target.retina_on ? "true" : "false",
               force_1x ? "true" : "false");

        id<MTLDevice> mtl = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> cmdQueue = [mtl newCommandQueue];
        NSError *libErr = nil;
        id<MTLLibrary> lib = [mtl newLibraryWithSource:[NSString stringWithUTF8String:kMetalKernelSource]
                                               options:nil
                                                 error:&libErr];
        id<MTLFunction> fn = [lib newFunctionWithName:@"bgra_crop_to_bgr888"];
        id<MTLComputePipelineState> pso = [mtl newComputePipelineStateWithFunction:fn error:&libErr];
        CVMetalTextureCacheRef texCache = NULL;
        CVMetalTextureCacheCreate(kCFAllocatorDefault, NULL, mtl, NULL, &texCache);
        CIContext *ciCtx = [CIContext contextWithMTLDevice:mtl];

        std::vector<uint8_t> p1_ref_sample;
        int p1_ref_w = 0, p1_ref_h = 0;

        auto fill_agx = [](PipelineResult &r, const AgxStats &a0, const AgxStats &a1) {
            r.agx_util_before_pct = a0.device_util_pct;
            r.agx_util_after_pct = a1.device_util_pct;
            r.agx_util_delta_pct = a1.device_util_pct - a0.device_util_pct;
            r.agx_rend_after_pct = a1.renderer_util_pct;
            r.agx_tiler_after_pct = a1.tiler_util_pct;
            r.agx_mem_delta_bytes = a1.in_use_sys_mem - a0.in_use_sys_mem;
        };

        /* P1: SCStream + IOSurface + vImage */
        {
            BenchStream bs{};
            SCStreamConfiguration *cfg = base_config(&target, force_1x);
            NSInteger err = 0;
            if (start_bench_stream(&bs, sc_win, cfg, &err)) {
                PipelineResult res{};
                res.name = "P1_SCStream_vImage";
                res.copy_count = 1;
                uint64_t seq = 0;
                struct rusage ru_start{}, ru_end{};
                AgxStats agx0 = read_agx_stats();
                std::vector<double> caps, convs, tots;
                uint8_t *dst = NULL;
                size_t dst_cap = 0;

                for (int i = 0; i < warmup + frames; i++) {
                    @autoreleasepool {
                        if (i == warmup) getrusage(RUSAGE_SELF, &ru_start);
                        uint64_t t0 = now_ns();
                        CMSampleBufferRef s = wait_latest_sample(&bs, &seq, i == 0);
                        uint64_t t1 = now_ns();
                        if (!s) continue;
                        CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(s);
                        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                        size_t cw = CVPixelBufferGetWidth(pb), ch = CVPixelBufferGetHeight(pb);
                        size_t rb = CVPixelBufferGetBytesPerRow(pb);
                        uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                        int cx = 0, cy = 0, out_w = 0, out_h = 0;
                        compute_crop(&target, cw, ch, &cx, &cy, &out_w, &out_h);
                        size_t need = (size_t)out_w * (size_t)out_h * 3;
                        if (need > dst_cap) {
                            free(dst);
                            dst = (uint8_t *)malloc(need);
                            dst_cap = need;
                        }
                        vImage_Buffer sv = { base + (size_t)cy * rb + (size_t)cx * 4, (vImagePixelCount)out_h, (vImagePixelCount)out_w, rb };
                        vImage_Buffer dv = { dst, (vImagePixelCount)out_h, (vImagePixelCount)out_w, (size_t)out_w * 3 };
                        vImageConvert_BGRA8888toBGR888(&sv, &dv, kvImageNoFlags);
                        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                        CFRelease(s);
                        uint64_t t2 = now_ns();

                        if (i == 0) {
                            res.first_frame_ms = (double)(t2 - t0) / 1e6;
                        }
                        if (i == warmup) {
                            p1_ref_w = out_w;
                            p1_ref_h = out_h;
                            p1_ref_sample.assign(dst, dst + need);
                            const uint8_t *tl = dst;
                            const uint8_t *tc = dst + (size_t)(out_w / 2) * 3;
                            const uint8_t *ct = dst + ((size_t)(out_h / 2) * (size_t)out_w + (size_t)(out_w / 2)) * 3;
                            const uint8_t *br = dst + ((size_t)(out_h - 1) * (size_t)out_w + (size_t)(out_w - 1)) * 3;
                            printf("PIXEL P1_SCStream_vImage | raw=%zux%zu crop=(%d,%d) out=%dx%d | "
                                   "TL=(%u,%u,%u) TC=(%u,%u,%u) CTR=(%u,%u,%u) BR=(%u,%u,%u)\n",
                                   cw, ch, cx, cy, out_w, out_h,
                                   tl[0], tl[1], tl[2], tc[0], tc[1], tc[2],
                                   ct[0], ct[1], ct[2], br[0], br[1], br[2]);
                        }
                        if (i >= warmup) {
                            res.raw_w = (int)cw;
                            res.raw_h = (int)ch;
                            res.crop_x = cx;
                            res.crop_y = cy;
                            res.out_w = out_w;
                            res.out_h = out_h;
                            double cm = (double)(t1 - t0) / 1e6;
                            double vm = (double)(t2 - t1) / 1e6;
                            caps.push_back(cm);
                            convs.push_back(vm);
                            tots.push_back(cm + vm);
                        }
                    }
                }
                getrusage(RUSAGE_SELF, &ru_end);
                AgxStats agx1 = read_agx_stats();
                free(dst);
                stop_bench_stream(&bs);
                res.ran = true;
                res.frames = (int)tots.size();
                res.t_capture = summarize_ms(caps);
                res.t_convert = summarize_ms(convs);
                res.t_total = summarize_ms(tots);
                res.cpu_ms_total = rusage_cpu_ms(ru_start, ru_end);
                res.max_rss_mb = (double)ru_end.ru_maxrss / (1024.0 * 1024.0);
                fill_agx(res, agx0, agx1);
                snprintf(res.notes, sizeof(res.notes), "baseline 0-intermediate copy");
                print_result(res);
            }
        }

        /* P2a & P2b: SCStreamConfiguration.sourceRect verification */
        for (int mode = 0; mode < 2; mode++) {
            @autoreleasepool {
                BenchStream bs{};
                SCStreamConfiguration *cfg = base_config(&target, force_1x);
                double scale = force_1x ? 1.0 : (target.backing_scale > 0.0 ? target.backing_scale : 1.0);
                cfg.width = (size_t)llround(target.client_w * scale);
                cfg.height = (size_t)llround(target.client_h * scale);
                if (mode == 0) {
                    cfg.sourceRect = CGRectMake(target.client_x - target.frame_x,
                                                target.client_y - target.frame_y,
                                                target.client_w, target.client_h);
                } else {
                    cfg.sourceRect = CGRectMake(target.client_x, target.client_y,
                                                target.client_w, target.client_h);
                }
                NSInteger err = 0;
                if (start_bench_stream(&bs, sc_win, cfg, &err)) {
                    uint64_t seq = 0;
                    CMSampleBufferRef s = wait_latest_sample(&bs, &seq, true);
                    if (s) {
                        CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(s);
                        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                        size_t cw = CVPixelBufferGetWidth(pb), ch = CVPixelBufferGetHeight(pb);
                        size_t rb = CVPixelBufferGetBytesPerRow(pb);
                        uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                        double mad = -1.0;
                        if ((int)cw == p1_ref_w && (int)ch == p1_ref_h && !p1_ref_sample.empty()) {
                            double acc = 0.0;
                            for (int y = 0; y < (int)ch; y++) {
                                const uint8_t *sr = base + (size_t)y * rb;
                                const uint8_t *rr = p1_ref_sample.data() + (size_t)y * (size_t)cw * 3;
                                for (int x = 0; x < (int)cw; x++) {
                                    acc += abs((int)sr[x * 4 + 0] - (int)rr[x * 3 + 0]);
                                    acc += abs((int)sr[x * 4 + 1] - (int)rr[x * 3 + 1]);
                                    acc += abs((int)sr[x * 4 + 2] - (int)rr[x * 3 + 2]);
                                }
                            }
                            mad = acc / (double)(cw * ch * 3);
                        }
                        const uint8_t *tl = base;
                        const uint8_t *tc = base + (size_t)(cw / 2) * 4;
                        const uint8_t *ct = base + (size_t)(ch / 2) * rb + (size_t)(cw / 2) * 4;
                        const uint8_t *br = base + (size_t)(ch - 1) * rb + (size_t)(cw - 1) * 4;
                        printf("PIPELINE %-24s | out=%zux%zu (ref=%dx%d) | MAD_vs_P1=%.3f | "
                               "TL=(%u,%u,%u) TC=(%u,%u,%u) CTR=(%u,%u,%u) BR=(%u,%u,%u)\n",
                               mode == 0 ? "P2a_sourceRect_win" : "P2b_sourceRect_disp",
                               cw, ch, p1_ref_w, p1_ref_h, mad,
                               tl[0], tl[1], tl[2], tc[0], tc[1], tc[2],
                               ct[0], ct[1], ct[2], br[0], br[1], br[2]);
                        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                        CFRelease(s);
                    }
                    stop_bench_stream(&bs);
                }
            }
        }

        /* P3a & P3b: SCStream + Metal compute shader (with memcpy vs zero-copy shared MTLBuffer) */
        if (mtl && cmdQueue && pso && texCache) {
            for (int zc = 0; zc < 2; zc++) {
                BenchStream bs{};
                SCStreamConfiguration *cfg = base_config(&target, force_1x);
                NSInteger err = 0;
                if (start_bench_stream(&bs, sc_win, cfg, &err)) {
                    PipelineResult res{};
                    res.name = (zc == 0) ? "P3a_SCStream_Metal_cpy" : "P3b_SCStream_Metal_uma";
                    res.copy_count = (zc == 0) ? 2 : 1;
                    uint64_t seq = 0;
                    struct rusage ru_start{}, ru_end{};
                    AgxStats agx0 = read_agx_stats();
                    std::vector<double> caps, convs, tots, gpus;
                    id<MTLBuffer> outBuf = nil;
                    size_t outBufSize = 0;
                    uint8_t *hostCopy = NULL;

                    for (int i = 0; i < warmup + frames; i++) {
                        @autoreleasepool {
                            if (i == warmup) getrusage(RUSAGE_SELF, &ru_start);
                            uint64_t t0 = now_ns();
                            CMSampleBufferRef s = wait_latest_sample(&bs, &seq, i == 0);
                            uint64_t t1 = now_ns();
                            if (!s) continue;
                            CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(s);
                            size_t cw = CVPixelBufferGetWidth(pb), ch = CVPixelBufferGetHeight(pb);
                            int cx = 0, cy = 0, out_w = 0, out_h = 0;
                            compute_crop(&target, cw, ch, &cx, &cy, &out_w, &out_h);
                            size_t need = (size_t)out_w * (size_t)out_h * 3;
                            if (need > outBufSize) {
                                outBuf = [mtl newBufferWithLength:need options:MTLResourceStorageModeShared];
                                if (zc == 0) {
                                    free(hostCopy);
                                    hostCopy = (uint8_t *)malloc(need);
                                }
                                outBufSize = need;
                            }
                            CVMetalTextureRef cvTex = NULL;
                            CVMetalTextureCacheCreateTextureFromImage(
                                kCFAllocatorDefault, texCache, pb, NULL, MTLPixelFormatBGRA8Unorm, cw, ch, 0, &cvTex);
                            id<MTLTexture> tex = CVMetalTextureGetTexture(cvTex);
                            id<MTLCommandBuffer> cb = [cmdQueue commandBuffer];
                            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                            [enc setComputePipelineState:pso];
                            [enc setTexture:tex atIndex:0];
                            [enc setBuffer:outBuf offset:0 atIndex:0];
                            struct { uint32_t cx, cy, ow, oh; } params = { (uint32_t)cx, (uint32_t)cy, (uint32_t)out_w, (uint32_t)out_h };
                            [enc setBytes:&params length:sizeof(params) atIndex:1];
                            MTLSize tg = MTLSizeMake(16, 16, 1);
                            MTLSize grid = MTLSizeMake(((size_t)out_w + 15) / 16 * 16, ((size_t)out_h + 15) / 16 * 16, 1);
                            [enc dispatchThreads:grid threadsPerThreadgroup:tg];
                            [enc endEncoding];
                            [cb commit];
                            [cb waitUntilCompleted];
                            if (zc == 0) {
                                memcpy(hostCopy, outBuf.contents, need);
                            } else {
                                volatile uint8_t touch = ((const uint8_t *)outBuf.contents)[0];
                                (void)touch;
                            }
                            if (cvTex) CFRelease(cvTex);
                            CFRelease(s);
                            uint64_t t2 = now_ns();

                            if (i == 0) {
                                res.first_frame_ms = (double)(t2 - t0) / 1e6;
                            }
                            if (i >= warmup) {
                                res.raw_w = (int)cw;
                                res.raw_h = (int)ch;
                                res.crop_x = cx;
                                res.crop_y = cy;
                                res.out_w = out_w;
                                res.out_h = out_h;
                                double cm = (double)(t1 - t0) / 1e6;
                                double vm = (double)(t2 - t1) / 1e6;
                                caps.push_back(cm);
                                convs.push_back(vm);
                                tots.push_back(cm + vm);
                                gpus.push_back((cb.GPUEndTime - cb.GPUStartTime) * 1000.0);
                            }
                        }
                    }
                    getrusage(RUSAGE_SELF, &ru_end);
                    AgxStats agx1 = read_agx_stats();
                    free(hostCopy);
                    stop_bench_stream(&bs);
                    res.ran = true;
                    res.frames = (int)tots.size();
                    res.t_capture = summarize_ms(caps);
                    res.t_convert = summarize_ms(convs);
                    res.t_total = summarize_ms(tots);
                    if (!gpus.empty()) res.mean_gpu_ms = summarize_ms(gpus).mean_ms;
                    res.cpu_ms_total = rusage_cpu_ms(ru_start, ru_end);
                    res.max_rss_mb = (double)ru_end.ru_maxrss / (1024.0 * 1024.0);
                    fill_agx(res, agx0, agx1);
                    snprintf(res.notes, sizeof(res.notes),
                             zc == 0 ? "IOSurface->MTLTexture->BGR888+memcpy"
                                     : "IOSurface->MTLTexture->BGR888 shared zero-copy");
                    print_result(res);
                }
            }
        }

        /* P4: SCStream + CoreImage CIContext */
        if (ciCtx) {
            BenchStream bs{};
            SCStreamConfiguration *cfg = base_config(&target, force_1x);
            NSInteger err = 0;
            if (start_bench_stream(&bs, sc_win, cfg, &err)) {
                PipelineResult res{};
                res.name = "P4_SCStream_CoreImage";
                res.copy_count = 2;
                uint64_t seq = 0;
                struct rusage ru_start{}, ru_end{};
                AgxStats agx0 = read_agx_stats();
                std::vector<double> caps, convs, tots;
                uint8_t *rgbaTmp = NULL, *bgrDst = NULL;
                size_t tmpCap = 0;
                CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);

                for (int i = 0; i < warmup + frames; i++) {
                    @autoreleasepool {
                        if (i == warmup) getrusage(RUSAGE_SELF, &ru_start);
                        uint64_t t0 = now_ns();
                        CMSampleBufferRef s = wait_latest_sample(&bs, &seq, i == 0);
                        uint64_t t1 = now_ns();
                        if (!s) continue;
                        CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(s);
                        IOSurfaceRef surf = CVPixelBufferGetIOSurface(pb);
                        size_t cw = CVPixelBufferGetWidth(pb), ch = CVPixelBufferGetHeight(pb);
                        int cx = 0, cy = 0, out_w = 0, out_h = 0;
                        compute_crop(&target, cw, ch, &cx, &cy, &out_w, &out_h);
                        size_t need4 = (size_t)out_w * (size_t)out_h * 4;
                        if (need4 > tmpCap) {
                            free(rgbaTmp);
                            free(bgrDst);
                            rgbaTmp = (uint8_t *)malloc(need4);
                            bgrDst = (uint8_t *)malloc((size_t)out_w * (size_t)out_h * 3);
                            tmpCap = need4;
                        }
                        CIImage *img = surf ? [CIImage imageWithIOSurface:surf] : [CIImage imageWithCVPixelBuffer:pb];
                        CGRect ciRect = CGRectMake((CGFloat)cx, (CGFloat)((int)ch - cy - out_h), (CGFloat)out_w, (CGFloat)out_h);
                        CIImage *cropped = [img imageByCroppingToRect:ciRect];
                        [ciCtx render:cropped
                             toBitmap:rgbaTmp
                             rowBytes:(size_t)out_w * 4
                               bounds:ciRect
                               format:kCIFormatBGRA8
                           colorSpace:srgb];
                        vImage_Buffer sv = { rgbaTmp, (vImagePixelCount)out_h, (vImagePixelCount)out_w, (size_t)out_w * 4 };
                        vImage_Buffer dv = { bgrDst, (vImagePixelCount)out_h, (vImagePixelCount)out_w, (size_t)out_w * 3 };
                        vImageConvert_BGRA8888toBGR888(&sv, &dv, kvImageNoFlags);
                        CFRelease(s);
                        uint64_t t2 = now_ns();

                        if (i == 0) {
                            res.first_frame_ms = (double)(t2 - t0) / 1e6;
                        }
                        if (i >= warmup) {
                            res.raw_w = (int)cw;
                            res.raw_h = (int)ch;
                            res.crop_x = cx;
                            res.crop_y = cy;
                            res.out_w = out_w;
                            res.out_h = out_h;
                            double cm = (double)(t1 - t0) / 1e6;
                            double vm = (double)(t2 - t1) / 1e6;
                            caps.push_back(cm);
                            convs.push_back(vm);
                            tots.push_back(cm + vm);
                        }
                    }
                }
                CGColorSpaceRelease(srgb);
                getrusage(RUSAGE_SELF, &ru_end);
                AgxStats agx1 = read_agx_stats();
                free(rgbaTmp);
                free(bgrDst);
                stop_bench_stream(&bs);
                res.ran = true;
                res.frames = (int)tots.size();
                res.t_capture = summarize_ms(caps);
                res.t_convert = summarize_ms(convs);
                res.t_total = summarize_ms(tots);
                res.cpu_ms_total = rusage_cpu_ms(ru_start, ru_end);
                res.max_rss_mb = (double)ru_end.ru_maxrss / (1024.0 * 1024.0);
                fill_agx(res, agx0, agx1);
                snprintf(res.notes, sizeof(res.notes), "CIContext BGRA8 + vImage pack");
                print_result(res);
            }
        }

        /* P5a & P5b: SCScreenshotManager pull */
        if (@available(macOS 14.0, *)) {
            for (int variant = 0; variant < 2; variant++) {
                PipelineResult res{};
                res.name = (variant == 0) ? "P5a_Screenshot_uncached" : "P5b_Screenshot_cached";
                res.copy_count = 1;
                SCContentFilter *cachedFilter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:sc_win];
                SCStreamConfiguration *cfg = base_config(&target, force_1x);
                struct rusage ru_start{}, ru_end{};
                AgxStats agx0 = read_agx_stats();
                std::vector<double> caps, convs, tots;
                uint8_t *dst = NULL;
                size_t dst_cap = 0;

                for (int i = 0; i < warmup + frames; i++) {
                    @autoreleasepool {
                        if (i == warmup) getrusage(RUSAGE_SELF, &ru_start);
                        uint64_t t0 = now_ns();
                        SCContentFilter *useFilter = cachedFilter;
                        if (variant == 0) {
                            __block SCWindow *found = nil;
                            dispatch_semaphore_t fsem = dispatch_semaphore_create(0);
                            [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                                      onScreenWindowsOnly:NO
                                                                        completionHandler:^(SCShareableContent *content, NSError *error) {
                                (void)error;
                                for (SCWindow *w in content.windows) {
                                    if (w.windowID == target.cg_wid) { found = w; break; }
                                }
                                dispatch_semaphore_signal(fsem);
                            }];
                            dispatch_semaphore_wait(fsem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)));
                            if (found) useFilter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:found];
                        }
                        __block CMSampleBufferRef sbuf = NULL;
                        dispatch_semaphore_t ssem = dispatch_semaphore_create(0);
                        [SCScreenshotManager captureSampleBufferWithFilter:useFilter
                                                             configuration:cfg
                                                         completionHandler:^(CMSampleBufferRef sampleBuffer, NSError *error) {
                            (void)error;
                            if (sampleBuffer) {
                                CFRetain(sampleBuffer);
                                sbuf = sampleBuffer;
                            }
                            dispatch_semaphore_signal(ssem);
                        }];
                        dispatch_semaphore_wait(ssem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)));
                        uint64_t t1 = now_ns();
                        if (!sbuf) continue;
                        CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sbuf);
                        CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                        size_t cw = CVPixelBufferGetWidth(pb), ch = CVPixelBufferGetHeight(pb);
                        size_t rb = CVPixelBufferGetBytesPerRow(pb);
                        uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
                        int cx = 0, cy = 0, out_w = 0, out_h = 0;
                        compute_crop(&target, cw, ch, &cx, &cy, &out_w, &out_h);
                        size_t need = (size_t)out_w * (size_t)out_h * 3;
                        if (need > dst_cap) {
                            free(dst);
                            dst = (uint8_t *)malloc(need);
                            dst_cap = need;
                        }
                        vImage_Buffer sv = { base + (size_t)cy * rb + (size_t)cx * 4, (vImagePixelCount)out_h, (vImagePixelCount)out_w, rb };
                        vImage_Buffer dv = { dst, (vImagePixelCount)out_h, (vImagePixelCount)out_w, (size_t)out_w * 3 };
                        vImageConvert_BGRA8888toBGR888(&sv, &dv, kvImageNoFlags);
                        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                        CFRelease(sbuf);
                        uint64_t t2 = now_ns();

                        if (i == 0) {
                            res.first_frame_ms = (double)(t2 - t0) / 1e6;
                        }
                        if (i >= warmup) {
                            res.raw_w = (int)cw;
                            res.raw_h = (int)ch;
                            res.crop_x = cx;
                            res.crop_y = cy;
                            res.out_w = out_w;
                            res.out_h = out_h;
                            double cm = (double)(t1 - t0) / 1e6;
                            double vm = (double)(t2 - t1) / 1e6;
                            caps.push_back(cm);
                            convs.push_back(vm);
                            tots.push_back(cm + vm);
                        }
                    }
                }
                getrusage(RUSAGE_SELF, &ru_end);
                AgxStats agx1 = read_agx_stats();
                free(dst);
                res.ran = true;
                res.frames = (int)tots.size();
                res.t_capture = summarize_ms(caps);
                res.t_convert = summarize_ms(convs);
                res.t_total = summarize_ms(tots);
                res.cpu_ms_total = rusage_cpu_ms(ru_start, ru_end);
                res.max_rss_mb = (double)ru_end.ru_maxrss / (1024.0 * 1024.0);
                fill_agx(res, agx0, agx1);
                snprintf(res.notes, sizeof(res.notes),
                         variant == 0 ? "MaaFramework-style per-frame enum" : "cached filter + vImage");
                print_result(res);
            }
        }

        if (texCache) CFRelease(texCache);
        if (occluder) [occluder close];
        return 0;
    }
}
