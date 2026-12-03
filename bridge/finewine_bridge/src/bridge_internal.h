#ifndef FINEWINE_BRIDGE_INTERNAL_H
#define FINEWINE_BRIDGE_INTERNAL_H

#include "finewine_bridge.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define FW_UDS_MAX_LINE 65536
#define FW_SUN_PATH_LIMIT 104

typedef struct fw_sck_ctx fw_sck_ctx_t;

struct fw_bridge {
    pthread_mutex_t uds_lock;
    int             sock_fd;
    char            sock_path[FW_MAX_PATH_LEN];
    uint64_t        attached_wid;
    uint32_t        connect_flags;
    fw_window_info_t win;
    int32_t         last_out_w;
    int32_t         last_out_h;
    fw_sck_ctx_t   *sck;
    int             last_status;
    char            last_error[512];
};

/* UDS & JSON helpers (uds_client.c) */
int fw_uds_validate_dir(const char *dir, char *err_buf, size_t err_sz);
int fw_uds_validate_sock_path(const char *sock_path, char *err_buf, size_t err_sz);
int fw_uds_connect_sock(const char *sock_path, int *out_errno, char *err_buf, size_t err_sz);
int fw_uds_request(int fd, const char *req_json, char **resp_line_out, char *err_buf, size_t err_sz);
int fw_uds_parse_ok_response(const char *json, char *err_buf, size_t err_sz);
int fw_uds_parse_ping_response(
    const char *json,
    int32_t *pid_out,
    char *proc_name_out,
    size_t proc_name_sz,
    char *err_buf,
    size_t err_sz);
int fw_uds_parse_windows_response(
    const char *json,
    const char *sock_path,
    fw_window_info_t **wins_out,
    int *count_out,
    char *err_buf,
    size_t err_sz);
bool fw_uds_parse_winemac_pid(const char *filename, pid_t *pid_out);

/* ScreenCaptureKit capture helpers (sck_capture.m) */
bool fw_sck_has_permission(void);
bool fw_sck_request_permission(void);
int fw_sck_probe_shareable(char *err_buf, size_t err_sz);
fw_sck_ctx_t *fw_sck_create(
    const fw_window_info_t *win,
    uint32_t flags,
    int *out_status,
    char *err_buf,
    size_t err_sz);
void fw_sck_destroy(fw_sck_ctx_t *ctx);
int fw_sck_update_geometry(
    fw_sck_ctx_t *ctx,
    const fw_window_info_t *win,
    char *err_buf,
    size_t err_sz);
int fw_sck_capture_bgr(
    fw_sck_ctx_t *ctx,
    const fw_window_info_t *win,
    uint8_t **out_buf,
    int *out_w,
    int *out_h,
    int *out_stride,
    fw_frame_stats_t *stats,
    char *err_buf,
    size_t err_sz);
void fw_sck_free_buf(uint8_t *buf);

#endif /* FINEWINE_BRIDGE_INTERNAL_H */
