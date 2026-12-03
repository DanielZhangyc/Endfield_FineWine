#include "finewine_bridge.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void print_usage(const char *argv0) {
    fprintf(stderr,
            "Usage:\n"
            "  %s tcc-check\n"
            "  %s discover --dir <sock_dir>\n"
            "  %s screencap --dir <sock_dir> [--pid <pid>] [--wid <wid>] [--out <file.ppm|file.bgr>] [--count N] [--1x]\n"
            "  %s click --dir <sock_dir> [--pid <pid>] [--wid <wid>] --x X --y Y [--button 0] [--no-screencap]\n"
            "  %s drag --dir <sock_dir> [--pid <pid>] [--wid <wid>] --x1 X1 --y1 Y1 --x2 X2 --y2 Y2 [--duration 300] [--step 2] [--button 0] [--no-screencap]\n"
            "  %s key-hold --dir <sock_dir> [--pid <pid>] [--wid <wid>] --vk <int_or_hex> --hold-ms <ms> [--no-screencap]\n"
            "  %s move-rel --dir <sock_dir> [--pid <pid>] [--wid <wid>] --dx DX --dy DY [--repeat N] [--no-screencap]\n"
            "  %s scroll --dir <sock_dir> [--pid <pid>] [--wid <wid>] --dx DX --dy DY [--no-screencap]\n"
            "  %s verify-suite --dir <sock_dir> [--pid <pid>] [--wid <wid>] [--no-screencap] [--save-ppm <path>]\n",
            argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0, argv0);
}

static void json_print_escaped(const char *s) {
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            putchar('\\');
            putchar(*p);
        } else if (*p == '\n') {
            fputs("\\n", stdout);
        } else if (*p == '\r') {
            fputs("\\r", stdout);
        } else if (*p == '\t') {
            fputs("\\t", stdout);
        } else if (*p < 0x20) {
            printf("\\u%04x", *p);
        } else {
            putchar(*p);
        }
    }
    putchar('"');
}

static void print_window_json(const fw_window_info_t *w) {
    printf("{\"wid\":%llu,\"cg_wid\":%u,\"pid\":%d,\"sock_path\":",
           (unsigned long long)w->wid, w->cg_wid, w->pid);
    json_print_escaped(w->sock_path);
    fputs(",\"title\":", stdout);
    json_print_escaped(w->title);
    fputs(",\"process_name\":", stdout);
    json_print_escaped(w->process_name);
    printf(",\"frame\":[%.2f,%.2f,%.2f,%.2f],\"client\":[%.2f,%.2f,%.2f,%.2f],"
           "\"backing_scale\":%.2f,\"retina_on\":%s,\"visible\":%s,\"focused\":%s,"
           "\"wine_client_w\":%d,\"wine_client_h\":%d}",
           w->frame_x, w->frame_y, w->frame_w, w->frame_h,
           w->client_x, w->client_y, w->client_w, w->client_h,
           w->backing_scale,
           w->retina_on ? "true" : "false",
           w->visible ? "true" : "false",
           w->focused ? "true" : "false",
           w->wine_client_w, w->wine_client_h);
}

static int select_window(const char *dir, int32_t pid, uint64_t wid, fw_window_info_t *out) {
    fw_window_info_t wins[64];
    int n = fw_discover_windows(dir, wins, 64);
    if (n < 0) {
        fprintf(stderr, "fw_discover_windows failed (%d): %s\n", n, fw_strerror(n));
        return n;
    }
    if (n == 0) {
        fprintf(stderr, "No windows discovered in '%s'\n", dir);
        return FW_ERR_NOT_FOUND;
    }
    if (wid > 0) {
        for (int i = 0; i < n; i++) {
            if (pid > 0 && wins[i].pid != pid) continue;
            if (wins[i].wid == wid) {
                *out = wins[i];
                return FW_OK;
            }
        }
    } else {
        /* Prefer visible window with real cg_wid and non-trivial client area */
        int best_idx = -1;
        double best_area = -1.0;
        for (int i = 0; i < n; i++) {
            if (pid > 0 && wins[i].pid != pid) continue;
            if (wins[i].visible && wins[i].cg_wid != 0) {
                double area = wins[i].client_w * wins[i].client_h;
                if (best_idx < 0 || area > best_area) {
                    best_idx = i;
                    best_area = area;
                }
            }
        }
        if (best_idx >= 0) {
            *out = wins[best_idx];
            return FW_OK;
        }
        for (int i = 0; i < n; i++) {
            if (pid > 0 && wins[i].pid != pid) continue;
            *out = wins[i];
            return FW_OK;
        }
    }
    fprintf(stderr, "No matching window (pid=%d wid=%llu) among %d windows\n",
            pid, (unsigned long long)wid, n);
    return FW_ERR_NOT_FOUND;
}

static int write_bgr_as_ppm(const char *path, const uint8_t *bgr, int w, int h, int stride) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    fprintf(fp, "P6\n%d %d\n255\n", w, h);
    uint8_t *row_rgb = (uint8_t *)malloc((size_t)w * 3);
    if (!row_rgb) {
        fclose(fp);
        return -1;
    }
    for (int y = 0; y < h; y++) {
        const uint8_t *src = bgr + (size_t)y * (size_t)stride;
        for (int x = 0; x < w; x++) {
            row_rgb[x * 3 + 0] = src[x * 3 + 2];
            row_rgb[x * 3 + 1] = src[x * 3 + 1];
            row_rgb[x * 3 + 2] = src[x * 3 + 0];
        }
        fwrite(row_rgb, 1, (size_t)w * 3, fp);
    }
    free(row_rgb);
    fclose(fp);
    return 0;
}

static int write_raw_bgr(const char *path, const uint8_t *bgr, int w, int h, int stride) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    for (int y = 0; y < h; y++) {
        fwrite(bgr + (size_t)y * (size_t)stride, 1, (size_t)w * 3, fp);
    }
    fclose(fp);
    return 0;
}

static void compute_frame_stats(const uint8_t *bgr, int w, int h, int stride, double *mean_out, double *stddev_out, int *non_zero_out) {
    double sum = 0.0;
    double sum_sq = 0.0;
    size_t count = (size_t)w * (size_t)h * 3;
    int nz = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *row = bgr + (size_t)y * (size_t)stride;
        for (int x = 0; x < w * 3; x++) {
            double v = (double)row[x];
            if (row[x] != 0) nz = 1;
            sum += v;
            sum_sq += v * v;
        }
    }
    double mean = count > 0 ? (sum / (double)count) : 0.0;
    double var = count > 0 ? (sum_sq / (double)count - mean * mean) : 0.0;
    if (var < 0.0) var = 0.0;
    *mean_out = mean;
    *stddev_out = sqrt(var);
    *non_zero_out = nz;
}

static bool has_suffix(const char *s, const char *suf) {
    size_t sl = strlen(s), sufl = strlen(suf);
    return sl >= sufl && strcmp(s + sl - sufl, suf) == 0;
}

typedef struct {
    const char *dir;
    const char *out_path;
    const char *save_ppm;
    int32_t pid;
    uint64_t wid;
    int count;
    int x, y, x1, y1, x2, y2;
    int dx, dy;
    int button;
    int duration;
    int step;
    int vk;
    int hold_ms;
    int repeat;
    bool no_screencap;
    bool use_1x;
} cli_opts_t;

static int parse_opts(int argc, char **argv, int start_idx, cli_opts_t *o) {
    memset(o, 0, sizeof(*o));
    o->count = 1;
    o->duration = 300;
    o->step = 2;
    o->hold_ms = 100;
    o->repeat = 1;

    for (int i = start_idx; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--dir") == 0 && i + 1 < argc) o->dir = argv[++i];
        else if (strcmp(a, "--out") == 0 && i + 1 < argc) o->out_path = argv[++i];
        else if (strcmp(a, "--save-ppm") == 0 && i + 1 < argc) o->save_ppm = argv[++i];
        else if (strcmp(a, "--pid") == 0 && i + 1 < argc) o->pid = atoi(argv[++i]);
        else if (strcmp(a, "--wid") == 0 && i + 1 < argc) o->wid = strtoull(argv[++i], NULL, 0);
        else if (strcmp(a, "--count") == 0 && i + 1 < argc) o->count = atoi(argv[++i]);
        else if (strcmp(a, "--x") == 0 && i + 1 < argc) o->x = atoi(argv[++i]);
        else if (strcmp(a, "--y") == 0 && i + 1 < argc) o->y = atoi(argv[++i]);
        else if (strcmp(a, "--x1") == 0 && i + 1 < argc) o->x1 = atoi(argv[++i]);
        else if (strcmp(a, "--y1") == 0 && i + 1 < argc) o->y1 = atoi(argv[++i]);
        else if (strcmp(a, "--x2") == 0 && i + 1 < argc) o->x2 = atoi(argv[++i]);
        else if (strcmp(a, "--y2") == 0 && i + 1 < argc) o->y2 = atoi(argv[++i]);
        else if (strcmp(a, "--dx") == 0 && i + 1 < argc) o->dx = atoi(argv[++i]);
        else if (strcmp(a, "--dy") == 0 && i + 1 < argc) o->dy = atoi(argv[++i]);
        else if (strcmp(a, "--button") == 0 && i + 1 < argc) o->button = atoi(argv[++i]);
        else if (strcmp(a, "--duration") == 0 && i + 1 < argc) o->duration = atoi(argv[++i]);
        else if (strcmp(a, "--step") == 0 && i + 1 < argc) o->step = atoi(argv[++i]);
        else if (strcmp(a, "--vk") == 0 && i + 1 < argc) o->vk = (int)strtol(argv[++i], NULL, 0);
        else if (strcmp(a, "--hold-ms") == 0 && i + 1 < argc) o->hold_ms = atoi(argv[++i]);
        else if (strcmp(a, "--repeat") == 0 && i + 1 < argc) o->repeat = atoi(argv[++i]);
        else if (strcmp(a, "--no-screencap") == 0) o->no_screencap = true;
        else if (strcmp(a, "--1x") == 0) o->use_1x = true;
        else {
            fprintf(stderr, "Unknown or incomplete argument: %s\n", a);
            return -1;
        }
    }
    return 0;
}

static fw_bridge_t *connect_target(const cli_opts_t *o, fw_window_info_t *win_out, int *exit_code_out) {
    if (!o->dir) {
        fprintf(stderr, "--dir is required\n");
        *exit_code_out = 1;
        return NULL;
    }
    if (select_window(o->dir, o->pid, o->wid, win_out) != FW_OK) {
        *exit_code_out = 1;
        return NULL;
    }
    uint32_t flags = FW_CONNECT_DEFAULT;
    if (o->no_screencap) flags |= FW_CONNECT_NO_SCREENCAP;
    if (o->use_1x) flags |= FW_CONNECT_CAPTURE_1X_NON_RETINA;

    int status = FW_OK;
    fw_bridge_t *b = fw_connect_ex(win_out->sock_path, win_out->wid, flags, &status);
    if (!b) {
        fprintf(stderr, "fw_connect_ex('%s', wid=%llu) failed (%d): %s\n",
                win_out->sock_path, (unsigned long long)win_out->wid, status, fw_strerror(status));
        *exit_code_out = (status == FW_ERR_TCC_DENIED) ? 2 : 1;
        return NULL;
    }
    return b;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }
    const char *cmd = argv[1];

    if (strcmp(cmd, "tcc-check") == 0) {
        bool granted = fw_has_screen_capture_permission();
        printf("{\"tcc_screen_capture\":%s,\"abi_version\":%u}\n",
               granted ? "true" : "false", fw_abi_version());
        return granted ? 0 : 2;
    }

    cli_opts_t o;
    if (parse_opts(argc, argv, 2, &o) != 0) {
        print_usage(argv[0]);
        return 1;
    }

    if (strcmp(cmd, "discover") == 0) {
        if (!o.dir) {
            fprintf(stderr, "--dir is required\n");
            return 1;
        }
        fw_window_info_t wins[64];
        int n = fw_discover_windows(o.dir, wins, 64);
        if (n < 0) {
            fprintf(stderr, "fw_discover_windows failed (%d): %s\n", n, fw_strerror(n));
            return 1;
        }
        putchar('[');
        for (int i = 0; i < n; i++) {
            if (i > 0) putchar(',');
            print_window_json(&wins[i]);
        }
        puts("]");
        return 0;
    }

    if (strcmp(cmd, "screencap") == 0) {
        fw_window_info_t win;
        int ec = 1;
        fw_bridge_t *b = connect_target(&o, &win, &ec);
        if (!b) return ec;

        int exit_rc = 0;
        for (int i = 0; i < o.count; i++) {
            uint8_t *buf = NULL;
            int w = 0, h = 0, stride = 0;
            fw_frame_stats_t st;
            int rc = fw_screencap_bgr(b, &buf, &w, &h, &stride, &st);
            if (rc != FW_OK) {
                fprintf(stderr, "fw_screencap_bgr failed (%d): %s (%s)\n",
                        rc, fw_strerror(rc), fw_last_error(b));
                exit_rc = (rc == FW_ERR_TCC_DENIED) ? 2 : 1;
                break;
            }
            double mean = 0.0, stddev = 0.0;
            int nz = 0;
            compute_frame_stats(buf, w, h, stride, &mean, &stddev, &nz);
            double ratio = h > 0 ? (double)w / (double)h : 0.0;
            bool ratio_ok = fabs(ratio - (16.0 / 9.0)) <= (16.0 / 9.0) * 0.02;

            if (i == o.count - 1 && o.out_path) {
                if (has_suffix(o.out_path, ".bgr")) {
                    write_raw_bgr(o.out_path, buf, w, h, stride);
                } else {
                    write_bgr_as_ppm(o.out_path, buf, w, h, stride);
                }
            }

            printf("{\"frame\":%d,\"w\":%d,\"h\":%d,\"stride\":%d,"
                   "\"raw_w\":%d,\"raw_h\":%d,\"crop_x\":%d,\"crop_y\":%d,"
                   "\"capture_wait_ms\":%.3f,\"convert_crop_ms\":%.3f,\"total_ms\":%.3f,"
                   "\"mean\":%.2f,\"stddev\":%.2f,\"non_zero\":%s,\"aspect_ratio\":%.5f,\"aspect_16_9_ok\":%s,\"pipeline\":\"%s\"}\n",
                   i, w, h, stride, st.raw_width, st.raw_height, st.crop_x, st.crop_y,
                   st.capture_wait_ms, st.convert_crop_ms, st.total_ms,
                   mean, stddev, nz ? "true" : "false", ratio, ratio_ok ? "true" : "false", st.pipeline);
            fw_free_frame(buf);
        }
        fw_disconnect(b);
        return exit_rc;
    }

    if (strcmp(cmd, "click") == 0) {
        fw_window_info_t win;
        int ec = 1;
        fw_bridge_t *b = connect_target(&o, &win, &ec);
        if (!b) return ec;
        int rc = fw_click(b, o.x, o.y, o.button);
        fw_disconnect(b);
        printf("{\"cmd\":\"click\",\"ok\":%s,\"status\":%d}\n", rc == FW_OK ? "true" : "false", rc);
        return rc == FW_OK ? 0 : 1;
    }

    if (strcmp(cmd, "drag") == 0) {
        fw_window_info_t win;
        int ec = 1;
        fw_bridge_t *b = connect_target(&o, &win, &ec);
        if (!b) return ec;
        int rc = fw_drag_interpolated(b, o.x1, o.y1, o.x2, o.y2, o.duration, o.step, o.button);
        fw_disconnect(b);
        printf("{\"cmd\":\"drag\",\"ok\":%s,\"status\":%d}\n", rc == FW_OK ? "true" : "false", rc);
        return rc == FW_OK ? 0 : 1;
    }

    if (strcmp(cmd, "key-hold") == 0) {
        fw_window_info_t win;
        int ec = 1;
        fw_bridge_t *b = connect_target(&o, &win, &ec);
        if (!b) return ec;
        int rc = fw_key_press(b, o.vk, o.hold_ms);
        fw_disconnect(b);
        printf("{\"cmd\":\"key-hold\",\"vk\":%d,\"hold_ms\":%d,\"ok\":%s,\"status\":%d}\n",
               o.vk, o.hold_ms, rc == FW_OK ? "true" : "false", rc);
        return rc == FW_OK ? 0 : 1;
    }

    if (strcmp(cmd, "move-rel") == 0) {
        fw_window_info_t win;
        int ec = 1;
        fw_bridge_t *b = connect_target(&o, &win, &ec);
        if (!b) return ec;
        int rc = FW_OK;
        for (int i = 0; i < o.repeat; i++) {
            rc = fw_mouse_move_rel(b, o.dx, o.dy);
            if (rc != FW_OK) break;
        }
        fw_disconnect(b);
        printf("{\"cmd\":\"move-rel\",\"dx\":%d,\"dy\":%d,\"repeat\":%d,\"ok\":%s,\"status\":%d}\n",
               o.dx, o.dy, o.repeat, rc == FW_OK ? "true" : "false", rc);
        return rc == FW_OK ? 0 : 1;
    }

    if (strcmp(cmd, "scroll") == 0) {
        fw_window_info_t win;
        int ec = 1;
        fw_bridge_t *b = connect_target(&o, &win, &ec);
        if (!b) return ec;
        int rc = fw_scroll(b, o.dx, o.dy);
        fw_disconnect(b);
        printf("{\"cmd\":\"scroll\",\"dx\":%d,\"dy\":%d,\"ok\":%s,\"status\":%d}\n",
               o.dx, o.dy, rc == FW_OK ? "true" : "false", rc);
        return rc == FW_OK ? 0 : 1;
    }

    if (strcmp(cmd, "verify-suite") == 0) {
        fw_window_info_t win;
        int ec = 1;
        fw_bridge_t *b = connect_target(&o, &win, &ec);
        if (!b) return ec;

        int rc = fw_get_window_info(b, &win);
        if (rc != FW_OK) {
            fprintf(stderr, "fw_get_window_info failed: %s\n", fw_strerror(rc));
            fw_disconnect(b);
            return 1;
        }

        fw_window_info_t popups[16];
        int popup_cnt = fw_find_popup_windows(b, popups, 16);
        if (popup_cnt < 0) {
            fprintf(stderr, "fw_find_popup_windows failed: %s\n", fw_strerror(popup_cnt));
            fw_disconnect(b);
            return 1;
        }

        if (!o.no_screencap) {
            uint8_t *buf = NULL;
            int w = 0, h = 0, stride = 0;
            fw_frame_stats_t st;
            rc = fw_screencap_bgr(b, &buf, &w, &h, &stride, &st);
            if (rc != FW_OK) {
                fprintf(stderr, "verify-suite screencap failed (%d): %s\n", rc, fw_strerror(rc));
                fw_disconnect(b);
                return (rc == FW_ERR_TCC_DENIED) ? 2 : 1;
            }
            double mean = 0.0, stddev = 0.0;
            int nz = 0;
            compute_frame_stats(buf, w, h, stride, &mean, &stddev, &nz);
            double ratio = h > 0 ? (double)w / (double)h : 0.0;
            bool ratio_ok = fabs(ratio - (16.0 / 9.0)) <= (16.0 / 9.0) * 0.02;
            if (o.save_ppm) {
                write_bgr_as_ppm(o.save_ppm, buf, w, h, stride);
            }
            fw_free_frame(buf);
            if (!nz || !ratio_ok) {
                fprintf(stderr, "verify-suite frame check failed: nz=%d ratio=%.4f ratio_ok=%d\n",
                        nz, ratio, ratio_ok);
                fw_disconnect(b);
                return 1;
            }
        }

        int cx = (win.wine_client_w > 0) ? (win.wine_client_w / 2) : 640;
        int cy = (win.wine_client_h > 0) ? (win.wine_client_h / 2) : 360;

        if ((rc = fw_click(b, cx, cy, FW_MOUSE_LEFT)) != FW_OK ||
            (rc = fw_key_press(b, 0x57, 120)) != FW_OK ||
            (rc = fw_key_press(b, 0x10, 60)) != FW_OK ||
            (rc = fw_drag_interpolated(b, cx - 100, cy, cx + 100, cy, 120, 10, FW_MOUSE_LEFT)) != FW_OK ||
            (rc = fw_mouse_move_rel(b, 25, -15)) != FW_OK ||
            (rc = fw_scroll(b, 0, 120)) != FW_OK) {
            fprintf(stderr, "verify-suite input step failed: %s\n", fw_strerror(rc));
            fw_disconnect(b);
            return 1;
        }
        fw_disconnect(b);

        /* Abrupt disconnect test: child holds key & mouse button and _exit(0)s without fw_disconnect */
        pid_t child = fork();
        if (child == 0) {
            int cst = FW_OK;
            fw_bridge_t *cb = fw_connect_ex(win.sock_path, win.wid,
                                            FW_CONNECT_DEFAULT | FW_CONNECT_NO_SCREENCAP, &cst);
            if (!cb) _exit(10);
            if (fw_key_down(cb, 0x57) != FW_OK) _exit(11);
            if (fw_mouse_down(cb, cx, cy, FW_MOUSE_LEFT) != FW_OK) _exit(12);
            _exit(0);
        }
        int cstatus = 0;
        waitpid(child, &cstatus, 0);
        if (!WIFEXITED(cstatus) || WEXITSTATUS(cstatus) != 0) {
            fprintf(stderr, "verify-suite abrupt-disconnect child failed (status=%d)\n", cstatus);
            return 1;
        }
        usleep(150000);

        /* Reconnect after child's abrupt exit to confirm socket is no longer busy */
        fw_bridge_t *b2 = fw_connect(win.sock_path, win.wid, FW_CONNECT_DEFAULT | FW_CONNECT_NO_SCREENCAP);
        if (!b2) {
            fprintf(stderr, "verify-suite reconnect after abrupt child exit failed\n");
            return 1;
        }
        fw_disconnect(b2);

        printf("{\"verify_suite\":\"ok\",\"screencap\":%s,\"popups\":%d,\"abrupt_disconnect_reattach\":true}\n",
               o.no_screencap ? "false" : "true", popup_cnt);
        return 0;
    }

    fprintf(stderr, "Unknown subcommand: %s\n", cmd);
    print_usage(argv[0]);
    return 1;
}
