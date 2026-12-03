#include "bridge_internal.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void bridge_set_err(fw_bridge_t *b, int status, const char *msg) {
    if (!b) return;
    b->last_status = status;
    if (msg) {
        snprintf(b->last_error, sizeof(b->last_error), "%s", msg);
    } else {
        snprintf(b->last_error, sizeof(b->last_error), "%s", fw_strerror(status));
    }
}

FW_BRIDGE_API uint32_t fw_abi_version(void) {
    return FW_BRIDGE_ABI_VERSION;
}

FW_BRIDGE_API const char *fw_strerror(int status) {
    switch ((fw_status_t)status) {
        case FW_OK:                   return "ok";
        case FW_ERR_INVALID_ARG:      return "invalid argument";
        case FW_ERR_DIR_INVALID:      return "invalid directory (missing, symlink, owner, or mode != 0700)";
        case FW_ERR_PATH_TOO_LONG:    return "socket path exceeds AF_UNIX 104-byte limit";
        case FW_ERR_NOT_FOUND:        return "socket or window not found";
        case FW_ERR_SOCKET_IO:        return "unix domain socket I/O error";
        case FW_ERR_SOCKET_BUSY:      return "unix domain socket is busy (another client attached)";
        case FW_ERR_PROTOCOL:         return "UDS protocol or JSON error";
        case FW_ERR_NOT_CONNECTED:    return "bridge is not connected";
        case FW_ERR_TCC_DENIED:       return "macOS Screen Recording TCC permission denied";
        case FW_ERR_SCK_FAILED:       return "ScreenCaptureKit stream or capture error";
        case FW_ERR_WINDOW_MINIMIZED: return "target window is minimized or off-Space";
        case FW_ERR_CONVERT_FAILED:   return "BGRA-to-BGR conversion or crop failed";
        case FW_ERR_TIMEOUT:          return "operation timed out";
        case FW_ERR_NOMEM:            return "out of memory";
    }
    return "unknown status";
}

FW_BRIDGE_API bool fw_has_screen_capture_permission(void) {
    return fw_sck_has_permission();
}

FW_BRIDGE_API bool fw_request_screen_capture_permission(void) {
    return fw_sck_request_permission();
}

FW_BRIDGE_API int fw_discover_windows(const char *dir, fw_window_info_t *out, int max_count) {
    char err_buf[512] = {0};
    int rc = fw_uds_validate_dir(dir, err_buf, sizeof(err_buf));
    if (rc != FW_OK) {
        return rc;
    }
    if (max_count < 0 || (max_count > 0 && !out)) {
        return FW_ERR_INVALID_ARG;
    }

    DIR *dp = opendir(dir);
    if (!dp) {
        return FW_ERR_DIR_INVALID;
    }

    int written = 0;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        pid_t pid = 0;
        if (!fw_uds_parse_winemac_pid(ent->d_name, &pid)) {
            continue;
        }
        char sock_path[FW_MAX_PATH_LEN];
        int n = snprintf(sock_path, sizeof(sock_path), "%s/%s", dir, ent->d_name);
        if (n < 0 || n >= FW_SUN_PATH_LIMIT) {
            continue;
        }

        struct stat st;
        if (lstat(sock_path, &st) != 0) {
            continue;
        }
        if (S_ISLNK(st.st_mode) || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
            continue;
        }

        int conn_errno = 0;
        int fd = fw_uds_connect_sock(sock_path, &conn_errno, err_buf, sizeof(err_buf));
        if (fd < 0) {
            if (conn_errno == ECONNREFUSED || conn_errno == ENOENT) {
                if (kill(pid, 0) == -1 && errno == ESRCH) {
                    (void)unlink(sock_path);
                }
            }
            continue;
        }

        char *resp = NULL;
        int prc = fw_uds_request(fd, "{\"cmd\":\"ping\"}\n", &resp, err_buf, sizeof(err_buf));
        if (prc == FW_OK) {
            prc = fw_uds_parse_ping_response(resp, NULL, NULL, 0, err_buf, sizeof(err_buf));
        }
        free(resp);
        resp = NULL;
        if (prc != FW_OK) {
            /* e.g. FW_ERR_SOCKET_BUSY: leave active client untouched */
            close(fd);
            continue;
        }

        int lrc = fw_uds_request(fd, "{\"cmd\":\"list_windows\"}\n", &resp, err_buf, sizeof(err_buf));
        fw_window_info_t *wins = NULL;
        int count = 0;
        if (lrc == FW_OK) {
            lrc = fw_uds_parse_windows_response(resp, sock_path, &wins, &count, err_buf, sizeof(err_buf));
        }
        free(resp);
        close(fd);

        if (lrc == FW_OK && wins) {
            for (int i = 0; i < count && written < max_count; i++) {
                out[written++] = wins[i];
            }
        }
        free(wins);
    }

    closedir(dp);
    return written;
}

static int uds_simple_cmd(fw_bridge_t *b, const char *req_json) {
    if (!b) return FW_ERR_INVALID_ARG;
    pthread_mutex_lock(&b->uds_lock);
    if (b->sock_fd < 0) {
        bridge_set_err(b, FW_ERR_NOT_CONNECTED, "bridge is disconnected");
        pthread_mutex_unlock(&b->uds_lock);
        return FW_ERR_NOT_CONNECTED;
    }

    char err_buf[512] = {0};
    char *resp = NULL;
    int rc = fw_uds_request(b->sock_fd, req_json, &resp, err_buf, sizeof(err_buf));
    if (rc == FW_OK) {
        rc = fw_uds_parse_ok_response(resp, err_buf, sizeof(err_buf));
    }
    free(resp);
    bridge_set_err(b, rc, rc == FW_OK ? "ok" : err_buf);
    pthread_mutex_unlock(&b->uds_lock);
    return rc;
}

FW_BRIDGE_API fw_bridge_t *fw_connect(const char *sock_path, uint64_t wid, uint32_t flags) {
    return fw_connect_ex(sock_path, wid, flags, NULL);
}

static void sync_expected_out_dims_locked(fw_bridge_t *b) {
    if (!b || (b->connect_flags & FW_CONNECT_NO_SCREENCAP) ||
        b->win.client_w <= 0.0 || b->win.client_h <= 0.0) {
        return;
    }
    double cap_scale = ((b->connect_flags & FW_CONNECT_CAPTURE_1X_NON_RETINA) && !b->win.retina_on)
                           ? 1.0
                           : (b->win.backing_scale > 0.0 ? b->win.backing_scale : 1.0);
    int32_t exp_w = (int32_t)llround(b->win.client_w * cap_scale);
    int32_t exp_h = (int32_t)llround(b->win.client_h * cap_scale);
    b->last_out_w = (exp_w > 0) ? exp_w : 1;
    b->last_out_h = (exp_h > 0) ? exp_h : 1;
}

FW_BRIDGE_API fw_bridge_t *fw_connect_ex(const char *sock_path, uint64_t wid, uint32_t flags, int *out_status) {
    char err_buf[512] = {0};
    int status = fw_uds_validate_sock_path(sock_path, err_buf, sizeof(err_buf));
    if (status != FW_OK) {
        if (out_status) *out_status = status;
        return NULL;
    }

    uint32_t eff_flags = (flags == 0) ? (uint32_t)FW_CONNECT_DEFAULT : flags;

    if (!(eff_flags & FW_CONNECT_NO_SCREENCAP) && !fw_sck_has_permission()) {
        if (out_status) *out_status = FW_ERR_TCC_DENIED;
        return NULL;
    }

    int conn_errno = 0;
    int fd = fw_uds_connect_sock(sock_path, &conn_errno, err_buf, sizeof(err_buf));
    if (fd < 0) {
        if (out_status) {
            *out_status = (conn_errno == ECONNREFUSED || conn_errno == ENOENT) ? FW_ERR_NOT_FOUND : FW_ERR_SOCKET_IO;
        }
        return NULL;
    }

    char *resp = NULL;
    status = fw_uds_request(fd, "{\"cmd\":\"ping\"}\n", &resp, err_buf, sizeof(err_buf));
    if (status == FW_OK) {
        status = fw_uds_parse_ping_response(resp, NULL, NULL, 0, err_buf, sizeof(err_buf));
    }
    free(resp);
    resp = NULL;
    if (status != FW_OK) {
        close(fd);
        if (out_status) *out_status = status;
        return NULL;
    }

    status = fw_uds_request(fd, "{\"cmd\":\"list_windows\"}\n", &resp, err_buf, sizeof(err_buf));
    fw_window_info_t *wins = NULL;
    int win_count = 0;
    if (status == FW_OK) {
        status = fw_uds_parse_windows_response(resp, sock_path, &wins, &win_count, err_buf, sizeof(err_buf));
    }
    free(resp);
    resp = NULL;
    if (status != FW_OK) {
        free(wins);
        close(fd);
        if (out_status) *out_status = status;
        return NULL;
    }

    int chosen = -1;
    if (wid == 0) {
        double best_area = -1.0;
        for (int i = 0; i < win_count; i++) {
            if (wins[i].visible && wins[i].cg_wid != 0) {
                double area = wins[i].client_w * wins[i].client_h;
                if (chosen < 0 || area > best_area) {
                    chosen = i;
                    best_area = area;
                }
            }
        }
        if (chosen < 0) {
            for (int i = 0; i < win_count; i++) {
                if (wins[i].visible) {
                    chosen = i;
                    break;
                }
            }
        }
        if (chosen < 0 && win_count > 0) {
            chosen = 0;
        }
    } else {
        for (int i = 0; i < win_count; i++) {
            if (wins[i].wid == wid) {
                chosen = i;
                break;
            }
        }
    }

    if (chosen < 0) {
        free(wins);
        close(fd);
        if (out_status) *out_status = FW_ERR_NOT_FOUND;
        return NULL;
    }

    fw_window_info_t target = wins[chosen];
    free(wins);

    char attach_req[256];
    snprintf(attach_req, sizeof(attach_req),
             "{\"cmd\":\"attach\",\"wid\":%llu,\"virtual_focus\":%s,\"virtual_cursor\":%s,\"block_physical_input\":%s}\n",
             (unsigned long long)target.wid,
             (eff_flags & FW_CONNECT_VIRTUAL_FOCUS) ? "true" : "false",
             (eff_flags & FW_CONNECT_VIRTUAL_CURSOR) ? "true" : "false",
             (eff_flags & FW_CONNECT_BLOCK_PHYSICAL) ? "true" : "false");

    status = fw_uds_request(fd, attach_req, &resp, err_buf, sizeof(err_buf));
    if (status == FW_OK) {
        status = fw_uds_parse_ok_response(resp, err_buf, sizeof(err_buf));
    }
    free(resp);
    resp = NULL;
    if (status != FW_OK) {
        close(fd);
        if (out_status) *out_status = status;
        return NULL;
    }

    fw_sck_ctx_t *sck = NULL;
    if (!(eff_flags & FW_CONNECT_NO_SCREENCAP)) {
        int sck_status = FW_OK;
        sck = fw_sck_create(&target, eff_flags, &sck_status, err_buf, sizeof(err_buf));
        if (!sck) {
            char *dresp = NULL;
            (void)fw_uds_request(fd, "{\"cmd\":\"detach\"}\n", &dresp, err_buf, sizeof(err_buf));
            free(dresp);
            close(fd);
            if (out_status) *out_status = (sck_status != FW_OK) ? sck_status : FW_ERR_SCK_FAILED;
            return NULL;
        }
    }

    fw_bridge_t *b = (fw_bridge_t *)calloc(1, sizeof(*b));
    if (!b) {
        if (sck) fw_sck_destroy(sck);
        char *dresp = NULL;
        (void)fw_uds_request(fd, "{\"cmd\":\"detach\"}\n", &dresp, err_buf, sizeof(err_buf));
        free(dresp);
        close(fd);
        if (out_status) *out_status = FW_ERR_NOMEM;
        return NULL;
    }

    pthread_mutex_init(&b->uds_lock, NULL);
    b->sock_fd = fd;
    snprintf(b->sock_path, sizeof(b->sock_path), "%s", sock_path);
    b->attached_wid = target.wid;
    b->connect_flags = eff_flags;
    b->win = target;
    b->sck = sck;
    sync_expected_out_dims_locked(b);
    bridge_set_err(b, FW_OK, "ok");

    if (out_status) *out_status = FW_OK;
    return b;
}

FW_BRIDGE_API void fw_disconnect(fw_bridge_t *bridge) {
    if (!bridge) return;

    if (bridge->sck) {
        fw_sck_destroy(bridge->sck);
        bridge->sck = NULL;
    }

    pthread_mutex_lock(&bridge->uds_lock);
    if (bridge->sock_fd >= 0) {
        char err_buf[256];
        char *resp = NULL;
        (void)fw_uds_request(bridge->sock_fd, "{\"cmd\":\"detach\"}\n", &resp, err_buf, sizeof(err_buf));
        free(resp);
        close(bridge->sock_fd);
        bridge->sock_fd = -1;
    }
    pthread_mutex_unlock(&bridge->uds_lock);
    pthread_mutex_destroy(&bridge->uds_lock);
    free(bridge);
}

FW_BRIDGE_API int fw_last_status(const fw_bridge_t *bridge) {
    if (!bridge) return FW_ERR_INVALID_ARG;
    return bridge->last_status;
}

FW_BRIDGE_API const char *fw_last_error(const fw_bridge_t *bridge) {
    if (!bridge) return "null bridge handle";
    return bridge->last_error;
}

static void map_out_to_wine(fw_bridge_t *b, int out_x, int out_y, double *wine_x, double *wine_y) {
    double wine_w = b->win.client_w * (b->win.retina_on ? 2.0 : 1.0);
    double wine_h = b->win.client_h * (b->win.retina_on ? 2.0 : 1.0);
    double out_w = (b->last_out_w > 0) ? (double)b->last_out_w : wine_w;
    double out_h = (b->last_out_h > 0) ? (double)b->last_out_h : wine_h;
    if (out_w <= 0.0) out_w = 1.0;
    if (out_h <= 0.0) out_h = 1.0;
    double wx = (double)out_x * (wine_w / out_w);
    double wy = (double)out_y * (wine_h / out_h);
    double max_wx = (wine_w >= 1.0) ? (wine_w - 1.0) : 0.0;
    double max_wy = (wine_h >= 1.0) ? (wine_h - 1.0) : 0.0;
    if (wx < 0.0) wx = 0.0;
    else if (wx > max_wx) wx = max_wx;
    if (wy < 0.0) wy = 0.0;
    else if (wy > max_wy) wy = max_wy;
    *wine_x = wx;
    *wine_y = wy;
}

FW_BRIDGE_API int fw_screencap_bgr(
    fw_bridge_t *bridge,
    uint8_t **out_buf,
    int *out_w,
    int *out_h,
    int *out_stride,
    fw_frame_stats_t *stats) {
    if (!bridge || !out_buf || !out_w || !out_h || !out_stride) {
        return FW_ERR_INVALID_ARG;
    }
    *out_buf = NULL;
    *out_w = 0;
    *out_h = 0;
    *out_stride = 0;

    if (!bridge->sck) {
        pthread_mutex_lock(&bridge->uds_lock);
        bridge_set_err(bridge, FW_ERR_SCK_FAILED, "screencap disabled (FW_CONNECT_NO_SCREENCAP)");
        pthread_mutex_unlock(&bridge->uds_lock);
        return FW_ERR_SCK_FAILED;
    }

    pthread_mutex_lock(&bridge->uds_lock);
    fw_window_info_t win_snap = bridge->win;
    pthread_mutex_unlock(&bridge->uds_lock);

    char err_buf[512] = {0};
    int rc = fw_sck_capture_bgr(
        bridge->sck, &win_snap, out_buf, out_w, out_h, out_stride, stats, err_buf, sizeof(err_buf));

    pthread_mutex_lock(&bridge->uds_lock);
    if (rc == FW_OK) {
        bridge->last_out_w = *out_w;
        bridge->last_out_h = *out_h;
        bridge_set_err(bridge, FW_OK, "ok");
    } else {
        bridge_set_err(bridge, rc, err_buf);
    }
    pthread_mutex_unlock(&bridge->uds_lock);
    return rc;
}

FW_BRIDGE_API void fw_free_frame(uint8_t *buf) {
    fw_sck_free_buf(buf);
}

FW_BRIDGE_API int fw_mouse_move(fw_bridge_t *bridge, int x, int y) {
    if (!bridge) return FW_ERR_INVALID_ARG;
    double wx = 0.0, wy = 0.0;
    pthread_mutex_lock(&bridge->uds_lock);
    map_out_to_wine(bridge, x, y, &wx, &wy);
    pthread_mutex_unlock(&bridge->uds_lock);

    char req[160];
    snprintf(req, sizeof(req), "{\"cmd\":\"mouse_move\",\"x\":%.3f,\"y\":%.3f}\n", wx, wy);
    return uds_simple_cmd(bridge, req);
}

FW_BRIDGE_API int fw_mouse_down(fw_bridge_t *bridge, int x, int y, int button) {
    if (!bridge || button < 0 || button > 4) return FW_ERR_INVALID_ARG;
    double wx = 0.0, wy = 0.0;
    pthread_mutex_lock(&bridge->uds_lock);
    map_out_to_wine(bridge, x, y, &wx, &wy);
    pthread_mutex_unlock(&bridge->uds_lock);

    char req[192];
    snprintf(req, sizeof(req),
             "{\"cmd\":\"mouse_down\",\"button\":%d,\"x\":%.3f,\"y\":%.3f}\n",
             button, wx, wy);
    return uds_simple_cmd(bridge, req);
}

FW_BRIDGE_API int fw_mouse_up(fw_bridge_t *bridge, int x, int y, int button) {
    if (!bridge || button < 0 || button > 4) return FW_ERR_INVALID_ARG;
    double wx = 0.0, wy = 0.0;
    pthread_mutex_lock(&bridge->uds_lock);
    map_out_to_wine(bridge, x, y, &wx, &wy);
    pthread_mutex_unlock(&bridge->uds_lock);

    char req[192];
    snprintf(req, sizeof(req),
             "{\"cmd\":\"mouse_up\",\"button\":%d,\"x\":%.3f,\"y\":%.3f}\n",
             button, wx, wy);
    return uds_simple_cmd(bridge, req);
}

FW_BRIDGE_API int fw_click(fw_bridge_t *bridge, int x, int y, int button) {
    if (!bridge || button < 0 || button > 4) return FW_ERR_INVALID_ARG;
    int rc = fw_mouse_move(bridge, x, y);
    if (rc != FW_OK) return rc;
    rc = fw_mouse_down(bridge, x, y, button);
    if (rc != FW_OK) return rc;
    usleep(20000);
    return fw_mouse_up(bridge, x, y, button);
}

FW_BRIDGE_API int fw_mouse_move_rel(fw_bridge_t *bridge, int dx, int dy) {
    if (!bridge) return FW_ERR_INVALID_ARG;
    char req[160];
    snprintf(req, sizeof(req), "{\"cmd\":\"mouse_move_rel\",\"dx\":%d,\"dy\":%d}\n", dx, dy);
    return uds_simple_cmd(bridge, req);
}

FW_BRIDGE_API int fw_drag_interpolated(
    fw_bridge_t *bridge,
    int x1, int y1,
    int x2, int y2,
    int duration_ms,
    int step_ms,
    int button) {
    if (!bridge || button < 0 || button > 4 || duration_ms < 0) {
        return FW_ERR_INVALID_ARG;
    }
    if (step_ms <= 0) {
        step_ms = 2;
    }
    int steps = (duration_ms > 0) ? ((duration_ms + step_ms - 1) / step_ms) : 1;
    if (steps < 1) steps = 1;

    int rc = fw_mouse_move(bridge, x1, y1);
    if (rc != FW_OK) return rc;
    rc = fw_mouse_down(bridge, x1, y1, button);
    if (rc != FW_OK) return rc;

    for (int i = 1; i <= steps; i++) {
        usleep((useconds_t)step_ms * 1000u);
        double t = (double)i / (double)steps;
        int ix = (int)llround((double)x1 + ((double)x2 - (double)x1) * t);
        int iy = (int)llround((double)y1 + ((double)y2 - (double)y1) * t);
        rc = fw_mouse_move(bridge, ix, iy);
        if (rc != FW_OK) {
            (void)fw_mouse_up(bridge, ix, iy, button);
            return rc;
        }
    }
    return fw_mouse_up(bridge, x2, y2, button);
}

FW_BRIDGE_API int fw_scroll(fw_bridge_t *bridge, int dx, int dy) {
    if (!bridge) return FW_ERR_INVALID_ARG;
    char req[160];
    snprintf(req, sizeof(req), "{\"cmd\":\"mouse_scroll\",\"dx\":%d,\"dy\":%d}\n", dx, dy);
    return uds_simple_cmd(bridge, req);
}

FW_BRIDGE_API int fw_key_down(fw_bridge_t *bridge, int vk) {
    if (!bridge || vk < 1 || vk > 254) return FW_ERR_INVALID_ARG;
    char req[96];
    snprintf(req, sizeof(req), "{\"cmd\":\"key_down\",\"vk\":%d}\n", vk);
    return uds_simple_cmd(bridge, req);
}

FW_BRIDGE_API int fw_key_up(fw_bridge_t *bridge, int vk) {
    if (!bridge || vk < 1 || vk > 254) return FW_ERR_INVALID_ARG;
    char req[96];
    snprintf(req, sizeof(req), "{\"cmd\":\"key_up\",\"vk\":%d}\n", vk);
    return uds_simple_cmd(bridge, req);
}

FW_BRIDGE_API int fw_key_press(fw_bridge_t *bridge, int vk, int hold_ms) {
    if (!bridge || vk < 1 || vk > 254 || hold_ms < 0) return FW_ERR_INVALID_ARG;
    int rc = fw_key_down(bridge, vk);
    if (rc != FW_OK) return rc;
    if (hold_ms > 0) {
        usleep((useconds_t)hold_ms * 1000u);
    }
    return fw_key_up(bridge, vk);
}

static int query_windows_locked(fw_bridge_t *b, fw_window_info_t **wins_out, int *count_out) {
    char err_buf[512] = {0};
    char *resp = NULL;
    int rc = fw_uds_request(b->sock_fd, "{\"cmd\":\"list_windows\"}\n", &resp, err_buf, sizeof(err_buf));
    if (rc == FW_OK) {
        rc = fw_uds_parse_windows_response(resp, b->sock_path, wins_out, count_out, err_buf, sizeof(err_buf));
    }
    free(resp);
    bridge_set_err(b, rc, rc == FW_OK ? "ok" : err_buf);
    return rc;
}

FW_BRIDGE_API int fw_get_window_info(fw_bridge_t *bridge, fw_window_info_t *out) {
    if (!bridge || !out) return FW_ERR_INVALID_ARG;
    pthread_mutex_lock(&bridge->uds_lock);
    if (bridge->sock_fd < 0) {
        bridge_set_err(bridge, FW_ERR_NOT_CONNECTED, "bridge is disconnected");
        pthread_mutex_unlock(&bridge->uds_lock);
        return FW_ERR_NOT_CONNECTED;
    }

    fw_window_info_t *wins = NULL;
    int count = 0;
    int rc = query_windows_locked(bridge, &wins, &count);
    if (rc != FW_OK) {
        pthread_mutex_unlock(&bridge->uds_lock);
        return rc;
    }

    int found = -1;
    for (int i = 0; i < count; i++) {
        if (wins[i].wid == bridge->attached_wid) {
            found = i;
            break;
        }
    }
    if (found < 0) {
        free(wins);
        bridge_set_err(bridge, FW_ERR_NOT_FOUND, "attached window no longer present");
        pthread_mutex_unlock(&bridge->uds_lock);
        return FW_ERR_NOT_FOUND;
    }

    bool geom_changed = (fabs(bridge->win.frame_w - wins[found].frame_w) > 0.5 ||
                         fabs(bridge->win.frame_h - wins[found].frame_h) > 0.5 ||
                         fabs(bridge->win.client_w - wins[found].client_w) > 0.5 ||
                         fabs(bridge->win.client_h - wins[found].client_h) > 0.5 ||
                         fabs(bridge->win.backing_scale - wins[found].backing_scale) > 0.01 ||
                         bridge->win.retina_on != wins[found].retina_on);
    bridge->win = wins[found];
    *out = bridge->win;
    free(wins);

    if (geom_changed && bridge->sck) {
        char err_buf[512] = {0};
        if (fw_sck_update_geometry(bridge->sck, &bridge->win, err_buf, sizeof(err_buf)) == FW_OK) {
            sync_expected_out_dims_locked(bridge);
        }
    }
    pthread_mutex_unlock(&bridge->uds_lock);
    return FW_OK;
}

FW_BRIDGE_API int fw_find_popup_windows(fw_bridge_t *bridge, fw_window_info_t *out, int max_count) {
    if (!bridge || max_count < 0 || (max_count > 0 && !out)) {
        return FW_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&bridge->uds_lock);
    if (bridge->sock_fd < 0) {
        bridge_set_err(bridge, FW_ERR_NOT_CONNECTED, "bridge is disconnected");
        pthread_mutex_unlock(&bridge->uds_lock);
        return FW_ERR_NOT_CONNECTED;
    }

    fw_window_info_t *wins = NULL;
    int count = 0;
    int rc = query_windows_locked(bridge, &wins, &count);
    if (rc != FW_OK) {
        pthread_mutex_unlock(&bridge->uds_lock);
        return rc;
    }

    int written = 0;
    for (int i = 0; i < count && written < max_count; i++) {
        if (wins[i].wid != bridge->attached_wid) {
            out[written++] = wins[i];
        }
    }
    free(wins);
    pthread_mutex_unlock(&bridge->uds_lock);
    return written;
}
