#import "bridge_internal.h"

#import <Accelerate/Accelerate.h>
#import <CoreGraphics/CoreGraphics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

@interface FWStreamDelegate : NSObject <SCStreamDelegate, SCStreamOutput>
@property (nonatomic, assign) fw_sck_ctx_t *ctx;
@end

struct fw_sck_ctx {
    pthread_mutex_t  frame_lock;
    pthread_cond_t   frame_cond;
    CMSampleBufferRef latest_sample;
    uint64_t         frame_seq;
    uint64_t         latest_ts_ns;
    bool             stopped;
    int              stream_err;
    char             stream_err_msg[256];

    uint32_t         cg_wid;
    uint32_t         flags;
    double           frame_w;
    double           frame_h;
    double           backing_scale;
    bool             retina_on;

    SCStream         *stream;
    SCContentFilter  *filter;
    FWStreamDelegate *delegate;
    dispatch_queue_t  queue;
};

static uint64_t now_ns(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void sck_set_err(char *err_buf, size_t err_sz, const char *msg) {
    if (err_buf && err_sz > 0) {
        snprintf(err_buf, err_sz, "%s", msg ? msg : "");
    }
}

static int map_nserror_to_status(NSError *err, char *err_buf, size_t err_sz) {
    if (!err) return FW_ERR_SCK_FAILED;
    snprintf(err_buf, err_sz, "SCK error (%s:%ld): %s",
             err.domain.UTF8String ?: "unknown",
             (long)err.code,
             err.localizedDescription.UTF8String ?: "");
    if ([err.domain isEqualToString:SCStreamErrorDomain] && err.code == -3801) {
        return FW_ERR_TCC_DENIED;
    }
    return FW_ERR_SCK_FAILED;
}

@implementation FWStreamDelegate
- (void)stream:(SCStream *)stream didOutputSampleBuffer:(CMSampleBufferRef)sampleBuffer ofType:(SCStreamOutputType)type {
    (void)stream;
    if (type != SCStreamOutputTypeScreen || !sampleBuffer || !CMSampleBufferIsValid(sampleBuffer)) {
        return;
    }
    CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sampleBuffer);
    if (!pb) {
        return;
    }

    fw_sck_ctx_t *ctx = self.ctx;
    if (!ctx) return;

    CFRetain(sampleBuffer);
    pthread_mutex_lock(&ctx->frame_lock);
    if (ctx->latest_sample) {
        CFRelease(ctx->latest_sample);
    }
    ctx->latest_sample = sampleBuffer;
    ctx->frame_seq++;
    ctx->latest_ts_ns = now_ns();
    pthread_cond_broadcast(&ctx->frame_cond);
    pthread_mutex_unlock(&ctx->frame_lock);
}

- (void)stream:(SCStream *)stream didStopWithError:(NSError *)error {
    (void)stream;
    fw_sck_ctx_t *ctx = self.ctx;
    if (!ctx) return;

    pthread_mutex_lock(&ctx->frame_lock);
    ctx->stopped = true;
    if (error) {
        ctx->stream_err = map_nserror_to_status(error, ctx->stream_err_msg, sizeof(ctx->stream_err_msg));
    } else {
        ctx->stream_err = FW_ERR_SCK_FAILED;
        snprintf(ctx->stream_err_msg, sizeof(ctx->stream_err_msg), "SCStream stopped");
    }
    pthread_cond_broadcast(&ctx->frame_cond);
    pthread_mutex_unlock(&ctx->frame_lock);
}
@end

bool fw_sck_has_permission(void) {
    return CGPreflightScreenCaptureAccess();
}

bool fw_sck_request_permission(void) {
    return CGRequestScreenCaptureAccess();
}

int fw_sck_probe_shareable(char *err_buf, size_t err_sz) {
    @autoreleasepool {
        (void)CGMainDisplayID();
        __block NSError *cap_err = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);

        [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                  onScreenWindowsOnly:NO
                                                    completionHandler:^(SCShareableContent *content, NSError *error) {
            (void)content;
            cap_err = error;
            dispatch_semaphore_signal(sem);
        }];

        dispatch_time_t t = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC));
        if (dispatch_semaphore_wait(sem, t) != 0) {
            sck_set_err(err_buf, err_sz, "SCShareableContent timed out");
            return FW_ERR_TIMEOUT;
        }
        if (cap_err) {
            return map_nserror_to_status(cap_err, err_buf, err_sz);
        }
        sck_set_err(err_buf, err_sz, "ok");
        return FW_OK;
    }
}

static SCStreamConfiguration *make_stream_config(const fw_window_info_t *win, uint32_t flags) {
    SCStreamConfiguration *cfg = [[SCStreamConfiguration alloc] init];
    double cap_scale = ((flags & FW_CONNECT_CAPTURE_1X_NON_RETINA) && !win->retina_on)
                           ? 1.0
                           : (win->backing_scale > 0.0 ? win->backing_scale : 1.0);
    size_t w = (size_t)llround(win->frame_w * cap_scale);
    size_t h = (size_t)llround(win->frame_h * cap_scale);
    if (w < 1) w = 1;
    if (h < 1) h = 1;

    cfg.width = w;
    cfg.height = h;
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

fw_sck_ctx_t *fw_sck_create(
    const fw_window_info_t *win,
    uint32_t flags,
    int *out_status,
    char *err_buf,
    size_t err_sz) {
    @autoreleasepool {
        (void)CGMainDisplayID();
        if (!win || win->cg_wid == 0) {
            sck_set_err(err_buf, err_sz, "invalid cg_wid for ScreenCaptureKit");
            if (out_status) *out_status = FW_ERR_INVALID_ARG;
            return NULL;
        }
        if (!CGPreflightScreenCaptureAccess()) {
            sck_set_err(err_buf, err_sz, "CGPreflightScreenCaptureAccess() == false");
            if (out_status) *out_status = FW_ERR_TCC_DENIED;
            return NULL;
        }

        __block SCWindow *target_win = nil;
        __block NSError *share_err = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);

        [SCShareableContent getShareableContentExcludingDesktopWindows:NO
                                                  onScreenWindowsOnly:NO
                                                    completionHandler:^(SCShareableContent *content, NSError *error) {
            if (error) {
                share_err = error;
            } else {
                for (SCWindow *w in content.windows) {
                    if (w.windowID == win->cg_wid) {
                        target_win = w;
                        break;
                    }
                }
            }
            dispatch_semaphore_signal(sem);
        }];

        dispatch_time_t t = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC));
        if (dispatch_semaphore_wait(sem, t) != 0) {
            sck_set_err(err_buf, err_sz, "SCShareableContent timed out");
            if (out_status) *out_status = FW_ERR_TIMEOUT;
            return NULL;
        }
        if (share_err) {
            int st = map_nserror_to_status(share_err, err_buf, err_sz);
            if (out_status) *out_status = st;
            return NULL;
        }
        if (!target_win) {
            snprintf(err_buf, err_sz, "SCWindow cg_wid=%u not found in SCShareableContent", win->cg_wid);
            if (out_status) *out_status = FW_ERR_NOT_FOUND;
            return NULL;
        }

        fw_sck_ctx_t *ctx = (fw_sck_ctx_t *)calloc(1, sizeof(*ctx));
        if (!ctx) {
            sck_set_err(err_buf, err_sz, "out of memory allocating fw_sck_ctx_t");
            if (out_status) *out_status = FW_ERR_NOMEM;
            return NULL;
        }
        pthread_mutex_init(&ctx->frame_lock, NULL);
        pthread_cond_init(&ctx->frame_cond, NULL);
        ctx->cg_wid = win->cg_wid;
        ctx->flags = flags;
        ctx->frame_w = win->frame_w;
        ctx->frame_h = win->frame_h;
        ctx->backing_scale = win->backing_scale;
        ctx->retina_on = win->retina_on;

        ctx->filter = [[SCContentFilter alloc] initWithDesktopIndependentWindow:target_win];
        SCStreamConfiguration *cfg = make_stream_config(win, flags);
        ctx->delegate = [[FWStreamDelegate alloc] init];
        ctx->delegate.ctx = ctx;
        ctx->queue = dispatch_queue_create("com.finewine.bridge.sck", DISPATCH_QUEUE_SERIAL);
        ctx->stream = [[SCStream alloc] initWithFilter:ctx->filter configuration:cfg delegate:ctx->delegate];

        NSError *add_err = nil;
        if (![ctx->stream addStreamOutput:ctx->delegate
                                     type:SCStreamOutputTypeScreen
                       sampleHandlerQueue:ctx->queue
                                    error:&add_err]) {
            int st = map_nserror_to_status(add_err, err_buf, err_sz);
            fw_sck_destroy(ctx);
            if (out_status) *out_status = st;
            return NULL;
        }

        __block NSError *start_err = nil;
        dispatch_semaphore_t start_sem = dispatch_semaphore_create(0);
        [ctx->stream startCaptureWithCompletionHandler:^(NSError *error) {
            start_err = error;
            dispatch_semaphore_signal(start_sem);
        }];

        dispatch_time_t st_t = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(5 * NSEC_PER_SEC));
        if (dispatch_semaphore_wait(start_sem, st_t) != 0) {
            sck_set_err(err_buf, err_sz, "SCStream startCapture timed out");
            fw_sck_destroy(ctx);
            if (out_status) *out_status = FW_ERR_TIMEOUT;
            return NULL;
        }
        if (start_err) {
            int st = map_nserror_to_status(start_err, err_buf, err_sz);
            fw_sck_destroy(ctx);
            if (out_status) *out_status = st;
            return NULL;
        }

        if (out_status) *out_status = FW_OK;
        return ctx;
    }
}

void fw_sck_destroy(fw_sck_ctx_t *ctx) {
    if (!ctx) return;
    @autoreleasepool {
        if (ctx->stream) {
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            [ctx->stream stopCaptureWithCompletionHandler:^(NSError *error) {
                (void)error;
                dispatch_semaphore_signal(sem);
            }];
            dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)));
            ctx->delegate.ctx = NULL;
            ctx->stream = nil;
            ctx->filter = nil;
            ctx->delegate = nil;
            ctx->queue = nil;
        }
        pthread_mutex_lock(&ctx->frame_lock);
        if (ctx->latest_sample) {
            CFRelease(ctx->latest_sample);
            ctx->latest_sample = NULL;
        }
        pthread_mutex_unlock(&ctx->frame_lock);
        pthread_cond_destroy(&ctx->frame_cond);
        pthread_mutex_destroy(&ctx->frame_lock);
        free(ctx);
    }
}

int fw_sck_update_geometry(fw_sck_ctx_t *ctx, const fw_window_info_t *win, char *err_buf, size_t err_sz) {
    if (!ctx || !win) return FW_ERR_INVALID_ARG;
    @autoreleasepool {
        SCStreamConfiguration *cfg = make_stream_config(win, ctx->flags);
        __block NSError *upd_err = nil;
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        [ctx->stream updateConfiguration:cfg completionHandler:^(NSError *error) {
            upd_err = error;
            dispatch_semaphore_signal(sem);
        }];
        if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC))) != 0) {
            sck_set_err(err_buf, err_sz, "updateConfiguration timed out");
            return FW_ERR_TIMEOUT;
        }
        if (!upd_err) {
            ctx->frame_w = win->frame_w;
            ctx->frame_h = win->frame_h;
            ctx->backing_scale = win->backing_scale;
            ctx->retina_on = win->retina_on;
            return FW_OK;
        }
        return map_nserror_to_status(upd_err, err_buf, err_sz);
    }
}

int fw_sck_capture_bgr(
    fw_sck_ctx_t *ctx,
    const fw_window_info_t *win,
    uint8_t **out_buf,
    int *out_w,
    int *out_h,
    int *out_stride,
    fw_frame_stats_t *stats,
    char *err_buf,
    size_t err_sz) {
    if (!ctx || !win || !out_buf || !out_w || !out_h || !out_stride) {
        return FW_ERR_INVALID_ARG;
    }

    uint64_t t_start = now_ns();
    CMSampleBufferRef sample = NULL;
    uint64_t seq = 0;
    uint64_t frame_ts = 0;

    pthread_mutex_lock(&ctx->frame_lock);
    if (!ctx->latest_sample && !ctx->stopped) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 2;
        while (!ctx->latest_sample && !ctx->stopped) {
            int wrc = pthread_cond_timedwait(&ctx->frame_cond, &ctx->frame_lock, &ts);
            if (wrc == ETIMEDOUT) {
                break;
            }
        }
    }
    if (ctx->stopped && !ctx->latest_sample) {
        int err_code = ctx->stream_err != 0 ? ctx->stream_err : FW_ERR_SCK_FAILED;
        sck_set_err(err_buf, err_sz, ctx->stream_err_msg[0] ? ctx->stream_err_msg : "SCStream stopped");
        pthread_mutex_unlock(&ctx->frame_lock);
        return err_code;
    }
    if (!ctx->latest_sample) {
        pthread_mutex_unlock(&ctx->frame_lock);
        if (!win->visible) {
            sck_set_err(err_buf, err_sz, "target window is minimized or off-Space");
            return FW_ERR_WINDOW_MINIMIZED;
        }
        sck_set_err(err_buf, err_sz, "timed out waiting for first SCStream frame");
        return FW_ERR_TIMEOUT;
    }

    sample = ctx->latest_sample;
    CFRetain(sample);
    seq = ctx->frame_seq;
    frame_ts = ctx->latest_ts_ns;
    pthread_mutex_unlock(&ctx->frame_lock);

    uint64_t t_after_wait = now_ns();

    CVImageBufferRef pb = CMSampleBufferGetImageBuffer(sample);
    if (!pb) {
        CFRelease(sample);
        sck_set_err(err_buf, err_sz, "CMSampleBuffer had NULL CVImageBuffer");
        return FW_ERR_CONVERT_FAILED;
    }

    CVReturn lock_rc = CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    if (lock_rc != kCVReturnSuccess) {
        CFRelease(sample);
        sck_set_err(err_buf, err_sz, "CVPixelBufferLockBaseAddress failed");
        return FW_ERR_CONVERT_FAILED;
    }

    size_t cap_w = CVPixelBufferGetWidth(pb);
    size_t cap_h = CVPixelBufferGetHeight(pb);
    size_t row_bytes = CVPixelBufferGetBytesPerRow(pb);
    uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);

    if (!base || cap_w == 0 || cap_h == 0 || win->frame_w <= 0.0 || win->frame_h <= 0.0) {
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        CFRelease(sample);
        sck_set_err(err_buf, err_sz, "invalid captured pixel buffer dimensions");
        return FW_ERR_CONVERT_FAILED;
    }

    double inset_x_pt = (win->client_x > win->frame_x && (win->client_x - win->frame_x) + win->client_w <= win->frame_w)
                            ? (win->client_x - win->frame_x) : 0.0;
    double inset_y_pt = (win->client_y > win->frame_y && (win->client_y - win->frame_y) + win->client_h <= win->frame_h)
                            ? (win->client_y - win->frame_y) : (win->frame_h - win->client_h);
    double sx = (double)cap_w / win->frame_w;
    double sy = (double)cap_h / win->frame_h;
    int crop_x = (int)llround(inset_x_pt * sx);
    int crop_y = (int)llround(inset_y_pt * sy);
    int crop_w = (int)llround(win->client_w * sx);
    int crop_h = (int)llround(win->client_h * sy);

    if (crop_x < 0) crop_x = 0;
    if (crop_y < 0) crop_y = 0;
    if (crop_x + crop_w > (int)cap_w) crop_w = (int)cap_w - crop_x;
    if (crop_y + crop_h > (int)cap_h) crop_h = (int)cap_h - crop_y;

    if (crop_w <= 0 || crop_h <= 0) {
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        CFRelease(sample);
        sck_set_err(err_buf, err_sz, "computed crop region is empty");
        return FW_ERR_CONVERT_FAILED;
    }

    int dst_stride = crop_w * 3;
    uint8_t *dst_buf = (uint8_t *)malloc((size_t)crop_h * (size_t)dst_stride);
    if (!dst_buf) {
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        CFRelease(sample);
        sck_set_err(err_buf, err_sz, "out of memory allocating BGR888 frame");
        return FW_ERR_NOMEM;
    }

    vImage_Buffer src_v = {
        .data = base + (size_t)crop_y * row_bytes + (size_t)crop_x * 4,
        .height = (vImagePixelCount)crop_h,
        .width = (vImagePixelCount)crop_w,
        .rowBytes = row_bytes
    };
    vImage_Buffer dst_v = {
        .data = dst_buf,
        .height = (vImagePixelCount)crop_h,
        .width = (vImagePixelCount)crop_w,
        .rowBytes = (size_t)dst_stride
    };

    vImage_Error verr = vImageConvert_BGRA8888toBGR888(&src_v, &dst_v, kvImageNoFlags);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    CFRelease(sample);

    if (verr != kvImageNoError) {
        free(dst_buf);
        snprintf(err_buf, err_sz, "vImageConvert_BGRA8888toBGR888 failed: %ld", (long)verr);
        return FW_ERR_CONVERT_FAILED;
    }

    uint64_t t_end = now_ns();

    *out_buf = dst_buf;
    *out_w = crop_w;
    *out_h = crop_h;
    *out_stride = dst_stride;

    if (stats) {
        memset(stats, 0, sizeof(*stats));
        stats->timestamp_ns = frame_ts;
        stats->frame_seq = seq;
        stats->capture_wait_ms = (double)(t_after_wait - t_start) / 1e6;
        stats->convert_crop_ms = (double)(t_end - t_after_wait) / 1e6;
        stats->total_ms = (double)(t_end - t_start) / 1e6;
        stats->raw_width = (int32_t)cap_w;
        stats->raw_height = (int32_t)cap_h;
        stats->crop_x = crop_x;
        stats->crop_y = crop_y;
        stats->out_width = crop_w;
        stats->out_height = crop_h;
        stats->out_stride = dst_stride;
        snprintf(stats->pipeline, sizeof(stats->pipeline), "P1_SCStream_vImage");
    }
    return FW_OK;
}

void fw_sck_free_buf(uint8_t *buf) {
    free(buf);
}
