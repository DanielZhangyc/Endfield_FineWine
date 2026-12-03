#ifndef FINEWINE_BRIDGE_H
#define FINEWINE_BRIDGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__GNUC__) || defined(__clang__)
#  define FW_BRIDGE_API __attribute__((visibility("default")))
#else
#  define FW_BRIDGE_API
#endif

#define FW_BRIDGE_ABI_VERSION 1u
#define FW_MAX_PATH_LEN       256
#define FW_MAX_TITLE_LEN      512
#define FW_MAX_NAME_LEN       256

typedef struct fw_bridge fw_bridge_t;

typedef enum fw_status {
    FW_OK                       = 0,
    FW_ERR_INVALID_ARG          = -1,
    FW_ERR_DIR_INVALID          = -2,   /* missing / symlink / non-0700 / bad uid */
    FW_ERR_PATH_TOO_LONG        = -3,   /* sockaddr_un.sun_path >= 104 bytes */
    FW_ERR_NOT_FOUND            = -4,   /* no matching socket or window */
    FW_ERR_SOCKET_IO            = -5,   /* connect/read/write/EOF failure */
    FW_ERR_SOCKET_BUSY          = -6,   /* another client attached to this PID */
    FW_ERR_PROTOCOL             = -7,   /* malformed JSON or remote error */
    FW_ERR_NOT_CONNECTED        = -8,
    FW_ERR_TCC_DENIED           = -9,   /* CGPreflightScreenCaptureAccess() == false */
    FW_ERR_SCK_FAILED           = -10,  /* ScreenCaptureKit stream/capture error */
    FW_ERR_WINDOW_MINIMIZED     = -11,  /* window minimized or off-Space (no valid frame) */
    FW_ERR_CONVERT_FAILED       = -12,  /* IOSurface/vImage/Metal/CI crop+BGR failed */
    FW_ERR_TIMEOUT              = -13,
    FW_ERR_NOMEM                = -14
} fw_status_t;

typedef enum fw_connect_flags {
    FW_CONNECT_NONE                  = 0,
    FW_CONNECT_VIRTUAL_FOCUS         = 1u << 0, /* default when flags == 0: use FW_CONNECT_DEFAULT */
    FW_CONNECT_VIRTUAL_CURSOR        = 1u << 1,
    FW_CONNECT_BLOCK_PHYSICAL        = 1u << 2,
    FW_CONNECT_NO_SCREENCAP          = 1u << 3, /* skip SCStream init (input/IPC-only clients) */
    FW_CONNECT_CAPTURE_1X_NON_RETINA = 1u << 4, /* capture 1x when retina_on==false */
    FW_CONNECT_DEFAULT               = FW_CONNECT_VIRTUAL_FOCUS |
                                       FW_CONNECT_VIRTUAL_CURSOR |
                                       FW_CONNECT_BLOCK_PHYSICAL
} fw_connect_flags_t;

typedef enum fw_mouse_button {
    FW_MOUSE_LEFT   = 0,
    FW_MOUSE_RIGHT  = 1,
    FW_MOUSE_MIDDLE = 2,
    FW_MOUSE_X1     = 3,
    FW_MOUSE_X2     = 4
} fw_mouse_button_t;

typedef struct fw_window_info {
    uint64_t wid;
    uint32_t cg_wid;
    int32_t  pid;
    char     sock_path[FW_MAX_PATH_LEN];
    char     title[FW_MAX_TITLE_LEN];
    char     process_name[FW_MAX_NAME_LEN];
    double   frame_x;
    double   frame_y;
    double   frame_w;
    double   frame_h;
    double   client_x;
    double   client_y;
    double   client_w;
    double   client_h;
    double   backing_scale;
    bool     retina_on;
    bool     visible;
    bool     focused;
    /* Derived Wine client coordinate space dimensions: client_{w,h} * (retina_on ? 2.0 : 1.0) */
    int32_t  wine_client_w;
    int32_t  wine_client_h;
} fw_window_info_t;

typedef struct fw_frame_stats {
    uint64_t timestamp_ns;
    uint64_t frame_seq;
    double   capture_wait_ms;   /* time waiting for latest SCStream sample / pull */
    double   convert_crop_ms;   /* time for IOSurface lock + crop + BGRA->BGR888 */
    double   total_ms;
    int32_t  raw_width;         /* uncropped SCK buffer width in pixels */
    int32_t  raw_height;        /* uncropped SCK buffer height in pixels */
    int32_t  crop_x;
    int32_t  crop_y;
    int32_t  out_width;
    int32_t  out_height;
    int32_t  out_stride;
    char     pipeline[32];      /* e.g. "P1_SCStream_vImage" */
} fw_frame_stats_t;

/* Discovery & Diagnostics */
FW_BRIDGE_API uint32_t fw_abi_version(void);
FW_BRIDGE_API const char* fw_strerror(int status);
FW_BRIDGE_API bool fw_has_screen_capture_permission(void);
FW_BRIDGE_API bool fw_request_screen_capture_permission(void);

/* Scans `dir` (validating non-symlink 0700 owned dir, len(dir)+25 < 104), unlinks dead
 * stale winemac-<pid>.sock files (ECONNREFUSED + dead PID), queries ping+list_windows,
 * and returns number of windows written (>= 0) or negative fw_status_t on error. */
FW_BRIDGE_API int fw_discover_windows(const char* dir, fw_window_info_t* out, int max_count);

/* Lifecycle (`flags == 0` maps to `FW_CONNECT_DEFAULT`) */
FW_BRIDGE_API fw_bridge_t* fw_connect(const char* sock_path, uint64_t wid, uint32_t flags);
FW_BRIDGE_API fw_bridge_t* fw_connect_ex(const char* sock_path, uint64_t wid, uint32_t flags, int* out_status);
FW_BRIDGE_API void fw_disconnect(fw_bridge_t* bridge);
FW_BRIDGE_API int fw_last_status(const fw_bridge_t* bridge);
FW_BRIDGE_API const char* fw_last_error(const fw_bridge_t* bridge);

/* Screen Capture (allocates *out_buf owned by caller; free with fw_free_frame(*out_buf)).
 * Output is tightly packed BGR888 (out_stride == out_w * 3) or >= out_w * 3, ready for
 * cv::Mat(*out_h, *out_w, CV_8UC3, *out_buf, *out_stride). */
FW_BRIDGE_API int fw_screencap_bgr(
    fw_bridge_t* bridge,
    uint8_t** out_buf,
    int* out_w,
    int* out_h,
    int* out_stride,
    fw_frame_stats_t* stats);
FW_BRIDGE_API void fw_free_frame(uint8_t* buf);

/* Input Injection (x, y in captured output BGR image pixel coordinates [0..out_w, 0..out_h);
 * automatically mapped to Wine client coordinates using cached/current window geometry). */
FW_BRIDGE_API int fw_click(fw_bridge_t* bridge, int x, int y, int button);
FW_BRIDGE_API int fw_mouse_down(fw_bridge_t* bridge, int x, int y, int button);
FW_BRIDGE_API int fw_mouse_up(fw_bridge_t* bridge, int x, int y, int button);
FW_BRIDGE_API int fw_mouse_move(fw_bridge_t* bridge, int x, int y);

/* Raw unscaled 3D relative mouse delta (NOT multiplied by backing_scale or retina_on). */
FW_BRIDGE_API int fw_mouse_move_rel(fw_bridge_t* bridge, int dx, int dy);

/* Interpolated drag in output pixel coordinates over duration_ms (step_ms <= 0 defaults to 2ms). */
FW_BRIDGE_API int fw_drag_interpolated(
    fw_bridge_t* bridge,
    int x1, int y1,
    int x2, int y2,
    int duration_ms,
    int step_ms,
    int button);

/* Scroll in Win32 WHEEL_DELTA units (120 per notch: dy > 0 up, dx > 0 right). */
FW_BRIDGE_API int fw_scroll(fw_bridge_t* bridge, int dx, int dy);

/* Win32 virtual key codes (0x01..0xFE; 0x10/0x11/0x12 normalized by winemac.drv to VK_L*). */
FW_BRIDGE_API int fw_key_down(fw_bridge_t* bridge, int vk);
FW_BRIDGE_API int fw_key_up(fw_bridge_t* bridge, int vk);
FW_BRIDGE_API int fw_key_press(fw_bridge_t* bridge, int vk, int hold_ms);

/* Window Queries */
FW_BRIDGE_API int fw_get_window_info(fw_bridge_t* bridge, fw_window_info_t* out);
/* Returns non-attached sibling windows from the same process (e.g. Arknights announcement popups). */
FW_BRIDGE_API int fw_find_popup_windows(fw_bridge_t* bridge, fw_window_info_t* out, int max_count);

#ifdef __cplusplus
}
#endif

#endif /* FINEWINE_BRIDGE_H */
