#include "bridge_internal.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static void set_err(char *err_buf, size_t err_sz, const char *msg) {
    if (!err_buf || err_sz == 0) {
        return;
    }
    if (!msg) {
        err_buf[0] = '\0';
        return;
    }
    snprintf(err_buf, err_sz, "%s", msg);
}

int fw_uds_validate_dir(const char *dir, char *err_buf, size_t err_sz) {
    if (!dir || dir[0] == '\0') {
        set_err(err_buf, err_sz, "automation directory path is empty");
        return FW_ERR_INVALID_ARG;
    }
    size_t len = strlen(dir);
    if (len + 25 >= FW_SUN_PATH_LIMIT) {
        set_err(err_buf, err_sz, "automation directory path violates len(dir)+25 < 104 limit");
        return FW_ERR_PATH_TOO_LONG;
    }
    struct stat st;
    if (lstat(dir, &st) != 0) {
        snprintf(err_buf, err_sz, "lstat('%s') failed: %s", dir, strerror(errno));
        return FW_ERR_DIR_INVALID;
    }
    if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
        set_err(err_buf, err_sz, "automation directory must be a real non-symlink directory");
        return FW_ERR_DIR_INVALID;
    }
    if (st.st_uid != geteuid()) {
        set_err(err_buf, err_sz, "automation directory owner does not match current euid");
        return FW_ERR_DIR_INVALID;
    }
    if ((st.st_mode & 0777) != 0700) {
        set_err(err_buf, err_sz, "automation directory permissions must be strictly 0700");
        return FW_ERR_DIR_INVALID;
    }
    return FW_OK;
}

int fw_uds_validate_sock_path(const char *sock_path, char *err_buf, size_t err_sz) {
    if (!sock_path || sock_path[0] == '\0') {
        set_err(err_buf, err_sz, "socket path is empty");
        return FW_ERR_INVALID_ARG;
    }
    if (strlen(sock_path) >= FW_SUN_PATH_LIMIT) {
        set_err(err_buf, err_sz, "socket path exceeds 103-byte AF_UNIX sun_path limit");
        return FW_ERR_PATH_TOO_LONG;
    }
    struct stat st;
    if (lstat(sock_path, &st) != 0) {
        int e = errno;
        snprintf(err_buf, err_sz, "lstat('%s') failed: %s", sock_path, strerror(e));
        return (e == ENOENT) ? FW_ERR_NOT_FOUND : FW_ERR_SOCKET_IO;
    }
    if (S_ISLNK(st.st_mode) || !S_ISSOCK(st.st_mode)) {
        set_err(err_buf, err_sz, "socket path is a symlink or not a unix domain socket");
        return FW_ERR_DIR_INVALID;
    }
    if (st.st_uid != geteuid()) {
        set_err(err_buf, err_sz, "socket owner does not match current euid");
        return FW_ERR_DIR_INVALID;
    }
    return FW_OK;
}

bool fw_uds_parse_winemac_pid(const char *filename, pid_t *pid_out) {
    if (!filename) {
        return false;
    }
    const char *prefix = "winemac-";
    const char *suffix = ".sock";
    size_t plen = strlen(prefix);
    size_t slen = strlen(suffix);
    size_t flen = strlen(filename);
    if (flen <= plen + slen) {
        return false;
    }
    if (strncmp(filename, prefix, plen) != 0) {
        return false;
    }
    if (strcmp(filename + flen - slen, suffix) != 0) {
        return false;
    }
    const char *digits = filename + plen;
    size_t dlen = flen - plen - slen;
    if (dlen == 0 || dlen > 10) {
        return false;
    }
    for (size_t i = 0; i < dlen; i++) {
        if (!isdigit((unsigned char)digits[i])) {
            return false;
        }
    }
    char buf[16];
    memcpy(buf, digits, dlen);
    buf[dlen] = '\0';
    errno = 0;
    long val = strtol(buf, NULL, 10);
    if (errno != 0 || val <= 0) {
        return false;
    }
    if (pid_out) {
        *pid_out = (pid_t)val;
    }
    return true;
}

int fw_uds_connect_sock(const char *sock_path, int *out_errno, char *err_buf, size_t err_sz) {
    if (out_errno) {
        *out_errno = 0;
    }
    if (!sock_path || strlen(sock_path) >= FW_SUN_PATH_LIMIT) {
        set_err(err_buf, err_sz, "invalid or overly long socket path");
        return -1;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        int e = errno;
        if (out_errno) *out_errno = e;
        snprintf(err_buf, err_sz, "socket() failed: %s", strerror(e));
        return -1;
    }

    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));

    struct timeval tv;
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    snprintf(sun.sun_path, sizeof(sun.sun_path), "%s", sock_path);

    if (connect(fd, (struct sockaddr *)&sun, sizeof(sun)) != 0) {
        int e = errno;
        if (out_errno) *out_errno = e;
        snprintf(err_buf, err_sz, "connect('%s') failed: %s", sock_path, strerror(e));
        close(fd);
        return -1;
    }

    return fd;
}

int fw_uds_request(int fd, const char *req_json, char **resp_line_out, char *err_buf, size_t err_sz) {
    if (fd < 0 || !req_json || !resp_line_out) {
        set_err(err_buf, err_sz, "invalid UDS request arguments");
        return FW_ERR_INVALID_ARG;
    }
    *resp_line_out = NULL;

    size_t req_len = strlen(req_json);
    size_t sent = 0;
    while (sent < req_len) {
        ssize_t n = send(fd, req_json + sent, req_len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            snprintf(err_buf, err_sz, "UDS send failed: %s", strerror(errno));
            return FW_ERR_SOCKET_IO;
        }
        if (n == 0) {
            set_err(err_buf, err_sz, "UDS send returned 0");
            return FW_ERR_SOCKET_IO;
        }
        sent += (size_t)n;
    }

    size_t cap = 4096;
    size_t len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        set_err(err_buf, err_sz, "out of memory allocating UDS read buffer");
        return FW_ERR_NOMEM;
    }

    for (;;) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, 5000);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            snprintf(err_buf, err_sz, "UDS poll failed: %s", strerror(errno));
            free(buf);
            return FW_ERR_SOCKET_IO;
        }
        if (pr == 0) {
            set_err(err_buf, err_sz, "UDS response timeout");
            free(buf);
            return FW_ERR_TIMEOUT;
        }

        char ch = 0;
        ssize_t r = recv(fd, &ch, 1, 0);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            snprintf(err_buf, err_sz, "UDS recv failed: %s", strerror(errno));
            free(buf);
            return FW_ERR_SOCKET_IO;
        }
        if (r == 0) {
            set_err(err_buf, err_sz, "UDS peer closed connection (EOF)");
            free(buf);
            return FW_ERR_SOCKET_IO;
        }
        if (ch == '\n') {
            if (len > 0 && buf[len - 1] == '\r') {
                len--;
            }
            buf[len] = '\0';
            *resp_line_out = buf;
            return FW_OK;
        }
        if (len + 2 >= FW_UDS_MAX_LINE) {
            set_err(err_buf, err_sz, "UDS response exceeded 64 KiB line limit");
            free(buf);
            return FW_ERR_PROTOCOL;
        }
        if (len + 2 >= cap) {
            size_t new_cap = cap * 2;
            if (new_cap > FW_UDS_MAX_LINE) {
                new_cap = FW_UDS_MAX_LINE;
            }
            char *nb = (char *)realloc(buf, new_cap);
            if (!nb) {
                set_err(err_buf, err_sz, "out of memory growing UDS buffer");
                free(buf);
                return FW_ERR_NOMEM;
            }
            buf = nb;
            cap = new_cap;
        }
        buf[len++] = ch;
    }
}

/* ---- Minimal strict JSON parser for Contract #1 responses ---- */

typedef struct {
    const char *p;
} json_cursor_t;

static void json_skip_ws(json_cursor_t *c) {
    while (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n') {
        c->p++;
    }
}

static int hex_val(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

static bool json_parse_hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int d = hex_val(p[i]);
        if (d < 0) return false;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return true;
}

static void append_utf8(char *dst, size_t dst_sz, size_t *pos, uint32_t cp) {
    char tmp[4];
    size_t n = 0;
    if (cp <= 0x7F) {
        tmp[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FF) {
        tmp[0] = (char)(0xC0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp <= 0xFFFF) {
        tmp[0] = (char)(0xE0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
    } else if (cp <= 0x10FFFF) {
        tmp[0] = (char)(0xF0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (dst && *pos + n < dst_sz) {
        memcpy(dst + *pos, tmp, n);
        *pos += n;
    }
}

static bool json_parse_string(json_cursor_t *c, char *out, size_t out_sz) {
    json_skip_ws(c);
    if (*c->p != '"') {
        return false;
    }
    c->p++;
    size_t pos = 0;
    while (*c->p != '\0') {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && out_sz > 0) {
                out[pos < out_sz ? pos : out_sz - 1] = '\0';
            }
            return true;
        }
        if (ch == '\\') {
            char esc = *c->p++;
            if (esc == '\0') return false;
            switch (esc) {
                case '"':  append_utf8(out, out_sz, &pos, '"'); break;
                case '\\': append_utf8(out, out_sz, &pos, '\\'); break;
                case '/':  append_utf8(out, out_sz, &pos, '/'); break;
                case 'b':  append_utf8(out, out_sz, &pos, '\b'); break;
                case 'f':  append_utf8(out, out_sz, &pos, '\f'); break;
                case 'n':  append_utf8(out, out_sz, &pos, '\n'); break;
                case 'r':  append_utf8(out, out_sz, &pos, '\r'); break;
                case 't':  append_utf8(out, out_sz, &pos, '\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!json_parse_hex4(c->p, &cp)) return false;
                    c->p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && c->p[0] == '\\' && c->p[1] == 'u') {
                        uint32_t low = 0;
                        if (json_parse_hex4(c->p + 2, &low) && low >= 0xDC00 && low <= 0xDFFF) {
                            c->p += 6;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                        }
                    }
                    append_utf8(out, out_sz, &pos, cp);
                    break;
                }
                default:
                    return false;
            }
        } else {
            if (out && pos + 1 < out_sz) {
                out[pos++] = ch;
            }
        }
    }
    return false;
}

static bool json_parse_bool(json_cursor_t *c, bool *val_out) {
    json_skip_ws(c);
    if (strncmp(c->p, "true", 4) == 0) {
        c->p += 4;
        *val_out = true;
        return true;
    }
    if (strncmp(c->p, "false", 5) == 0) {
        c->p += 5;
        *val_out = false;
        return true;
    }
    return false;
}

static bool json_parse_number(json_cursor_t *c, double *d_out, int64_t *i_out, uint64_t *u_out) {
    json_skip_ws(c);
    const char *start = c->p;
    if (*c->p == '-') {
        c->p++;
    }
    if (!isdigit((unsigned char)*c->p)) {
        c->p = start;
        return false;
    }
    while (isdigit((unsigned char)*c->p)) {
        c->p++;
    }
    if (*c->p == '.') {
        c->p++;
        if (!isdigit((unsigned char)*c->p)) {
            c->p = start;
            return false;
        }
        while (isdigit((unsigned char)*c->p)) {
            c->p++;
        }
    }
    if (*c->p == 'e' || *c->p == 'E') {
        c->p++;
        if (*c->p == '+' || *c->p == '-') {
            c->p++;
        }
        if (!isdigit((unsigned char)*c->p)) {
            c->p = start;
            return false;
        }
        while (isdigit((unsigned char)*c->p)) {
            c->p++;
        }
    }
    if (d_out) {
        *d_out = strtod(start, NULL);
    }
    if (i_out) {
        *i_out = strtoll(start, NULL, 10);
    }
    if (u_out) {
        *u_out = (*start == '-') ? 0ULL : strtoull(start, NULL, 10);
    }
    return true;
}

static bool json_skip_value(json_cursor_t *c) {
    json_skip_ws(c);
    char ch = *c->p;
    if (ch == '"') {
        return json_parse_string(c, NULL, 0);
    }
    if (ch == 't' || ch == 'f') {
        bool tmp = false;
        return json_parse_bool(c, &tmp);
    }
    if (ch == 'n') {
        if (strncmp(c->p, "null", 4) == 0) {
            c->p += 4;
            return true;
        }
        return false;
    }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        return json_parse_number(c, NULL, NULL, NULL);
    }
    if (ch == '{') {
        c->p++;
        json_skip_ws(c);
        if (*c->p == '}') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!json_parse_string(c, NULL, 0)) return false;
            json_skip_ws(c);
            if (*c->p != ':') return false;
            c->p++;
            if (!json_skip_value(c)) return false;
            json_skip_ws(c);
            if (*c->p == ',') {
                c->p++;
                continue;
            }
            if (*c->p == '}') {
                c->p++;
                return true;
            }
            return false;
        }
    }
    if (ch == '[') {
        c->p++;
        json_skip_ws(c);
        if (*c->p == ']') {
            c->p++;
            return true;
        }
        for (;;) {
            if (!json_skip_value(c)) return false;
            json_skip_ws(c);
            if (*c->p == ',') {
                c->p++;
                continue;
            }
            if (*c->p == ']') {
                c->p++;
                return true;
            }
            return false;
        }
    }
    return false;
}

static int map_remote_error(const char *remote_err, char *err_buf, size_t err_sz) {
    if (!remote_err || remote_err[0] == '\0') {
        set_err(err_buf, err_sz, "remote UDS error");
        return FW_ERR_PROTOCOL;
    }
    snprintf(err_buf, err_sz, "remote UDS error: %s", remote_err);
    if (strcmp(remote_err, "busy") == 0) {
        return FW_ERR_SOCKET_BUSY;
    }
    if (strcmp(remote_err, "window_not_found") == 0) {
        return FW_ERR_NOT_FOUND;
    }
    if (strcmp(remote_err, "not_attached") == 0) {
        return FW_ERR_NOT_CONNECTED;
    }
    return FW_ERR_PROTOCOL;
}

int fw_uds_parse_ok_response(const char *json, char *err_buf, size_t err_sz) {
    if (!json) {
        set_err(err_buf, err_sz, "empty JSON response");
        return FW_ERR_PROTOCOL;
    }
    json_cursor_t c = { json };
    json_skip_ws(&c);
    if (*c.p != '{') {
        set_err(err_buf, err_sz, "JSON response is not an object");
        return FW_ERR_PROTOCOL;
    }
    c.p++;

    bool has_ok = false;
    bool ok_val = false;
    char remote_err[128] = {0};

    json_skip_ws(&c);
    if (*c.p != '}') {
        for (;;) {
            char key[64];
            if (!json_parse_string(&c, key, sizeof(key))) {
                set_err(err_buf, err_sz, "malformed JSON key");
                return FW_ERR_PROTOCOL;
            }
            json_skip_ws(&c);
            if (*c.p != ':') {
                set_err(err_buf, err_sz, "expected ':' in JSON object");
                return FW_ERR_PROTOCOL;
            }
            c.p++;
            if (strcmp(key, "ok") == 0) {
                if (!json_parse_bool(&c, &ok_val)) {
                    set_err(err_buf, err_sz, "'ok' field is not boolean");
                    return FW_ERR_PROTOCOL;
                }
                has_ok = true;
            } else if (strcmp(key, "error") == 0) {
                if (!json_parse_string(&c, remote_err, sizeof(remote_err))) {
                    set_err(err_buf, err_sz, "'error' field is not string");
                    return FW_ERR_PROTOCOL;
                }
            } else {
                if (!json_skip_value(&c)) {
                    set_err(err_buf, err_sz, "malformed JSON value");
                    return FW_ERR_PROTOCOL;
                }
            }
            json_skip_ws(&c);
            if (*c.p == ',') {
                c.p++;
                continue;
            }
            if (*c.p == '}') {
                c.p++;
                break;
            }
            set_err(err_buf, err_sz, "malformed JSON object terminator");
            return FW_ERR_PROTOCOL;
        }
    }
    if (!has_ok) {
        set_err(err_buf, err_sz, "JSON response missing 'ok' field");
        return FW_ERR_PROTOCOL;
    }
    if (!ok_val) {
        return map_remote_error(remote_err, err_buf, err_sz);
    }
    return FW_OK;
}

int fw_uds_parse_ping_response(
    const char *json,
    int32_t *pid_out,
    char *proc_name_out,
    size_t proc_name_sz,
    char *err_buf,
    size_t err_sz) {
    if (!json) {
        set_err(err_buf, err_sz, "empty ping JSON response");
        return FW_ERR_PROTOCOL;
    }
    json_cursor_t c = { json };
    json_skip_ws(&c);
    if (*c.p != '{') {
        set_err(err_buf, err_sz, "ping response is not an object");
        return FW_ERR_PROTOCOL;
    }
    c.p++;

    bool has_ok = false;
    bool ok_val = false;
    char remote_err[128] = {0};
    int32_t pid = 0;
    if (proc_name_out && proc_name_sz > 0) {
        proc_name_out[0] = '\0';
    }

    json_skip_ws(&c);
    if (*c.p != '}') {
        for (;;) {
            char key[64];
            if (!json_parse_string(&c, key, sizeof(key))) {
                set_err(err_buf, err_sz, "malformed JSON key in ping response");
                return FW_ERR_PROTOCOL;
            }
            json_skip_ws(&c);
            if (*c.p != ':') {
                set_err(err_buf, err_sz, "expected ':' in ping response");
                return FW_ERR_PROTOCOL;
            }
            c.p++;
            if (strcmp(key, "ok") == 0) {
                if (!json_parse_bool(&c, &ok_val)) return FW_ERR_PROTOCOL;
                has_ok = true;
            } else if (strcmp(key, "error") == 0) {
                if (!json_parse_string(&c, remote_err, sizeof(remote_err))) return FW_ERR_PROTOCOL;
            } else if (strcmp(key, "pid") == 0) {
                int64_t iv = 0;
                if (!json_parse_number(&c, NULL, &iv, NULL)) return FW_ERR_PROTOCOL;
                pid = (int32_t)iv;
            } else if (strcmp(key, "process_name") == 0) {
                if (!json_parse_string(&c, proc_name_out, proc_name_sz)) return FW_ERR_PROTOCOL;
            } else {
                if (!json_skip_value(&c)) return FW_ERR_PROTOCOL;
            }
            json_skip_ws(&c);
            if (*c.p == ',') {
                c.p++;
                continue;
            }
            if (*c.p == '}') {
                c.p++;
                break;
            }
            set_err(err_buf, err_sz, "malformed ping JSON object");
            return FW_ERR_PROTOCOL;
        }
    }
    if (!has_ok) {
        set_err(err_buf, err_sz, "ping response missing 'ok'");
        return FW_ERR_PROTOCOL;
    }
    if (!ok_val) {
        return map_remote_error(remote_err, err_buf, err_sz);
    }
    if (pid_out) {
        *pid_out = pid;
    }
    return FW_OK;
}

static bool json_parse_window_obj(json_cursor_t *c, const char *sock_path, fw_window_info_t *w) {
    memset(w, 0, sizeof(*w));
    if (sock_path) {
        snprintf(w->sock_path, sizeof(w->sock_path), "%s", sock_path);
    }
    w->backing_scale = 1.0;

    json_skip_ws(c);
    if (*c->p != '{') return false;
    c->p++;
    json_skip_ws(c);
    if (*c->p == '}') {
        c->p++;
        return true;
    }

    for (;;) {
        char key[64];
        if (!json_parse_string(c, key, sizeof(key))) return false;
        json_skip_ws(c);
        if (*c->p != ':') return false;
        c->p++;

        if (strcmp(key, "wid") == 0) {
            if (!json_parse_number(c, NULL, NULL, &w->wid)) return false;
        } else if (strcmp(key, "cg_wid") == 0) {
            uint64_t uv = 0;
            if (!json_parse_number(c, NULL, NULL, &uv)) return false;
            w->cg_wid = (uint32_t)uv;
        } else if (strcmp(key, "pid") == 0) {
            int64_t iv = 0;
            if (!json_parse_number(c, NULL, &iv, NULL)) return false;
            w->pid = (int32_t)iv;
        } else if (strcmp(key, "title") == 0) {
            if (!json_parse_string(c, w->title, sizeof(w->title))) return false;
        } else if (strcmp(key, "process_name") == 0) {
            if (!json_parse_string(c, w->process_name, sizeof(w->process_name))) return false;
        } else if (strcmp(key, "frame_x") == 0) {
            if (!json_parse_number(c, &w->frame_x, NULL, NULL)) return false;
        } else if (strcmp(key, "frame_y") == 0) {
            if (!json_parse_number(c, &w->frame_y, NULL, NULL)) return false;
        } else if (strcmp(key, "frame_w") == 0) {
            if (!json_parse_number(c, &w->frame_w, NULL, NULL)) return false;
        } else if (strcmp(key, "frame_h") == 0) {
            if (!json_parse_number(c, &w->frame_h, NULL, NULL)) return false;
        } else if (strcmp(key, "client_x") == 0) {
            if (!json_parse_number(c, &w->client_x, NULL, NULL)) return false;
        } else if (strcmp(key, "client_y") == 0) {
            if (!json_parse_number(c, &w->client_y, NULL, NULL)) return false;
        } else if (strcmp(key, "client_w") == 0) {
            if (!json_parse_number(c, &w->client_w, NULL, NULL)) return false;
        } else if (strcmp(key, "client_h") == 0) {
            if (!json_parse_number(c, &w->client_h, NULL, NULL)) return false;
        } else if (strcmp(key, "backing_scale") == 0) {
            if (!json_parse_number(c, &w->backing_scale, NULL, NULL)) return false;
        } else if (strcmp(key, "retina_on") == 0) {
            if (!json_parse_bool(c, &w->retina_on)) return false;
        } else if (strcmp(key, "visible") == 0) {
            if (!json_parse_bool(c, &w->visible)) return false;
        } else if (strcmp(key, "focused") == 0) {
            if (!json_parse_bool(c, &w->focused)) return false;
        } else {
            if (!json_skip_value(c)) return false;
        }

        json_skip_ws(c);
        if (*c->p == ',') {
            c->p++;
            continue;
        }
        if (*c->p == '}') {
            c->p++;
            break;
        }
        return false;
    }

    double mult = w->retina_on ? 2.0 : 1.0;
    w->wine_client_w = (int32_t)llround(w->client_w * mult);
    w->wine_client_h = (int32_t)llround(w->client_h * mult);
    return true;
}

int fw_uds_parse_windows_response(
    const char *json,
    const char *sock_path,
    fw_window_info_t **wins_out,
    int *count_out,
    char *err_buf,
    size_t err_sz) {
    if (!json || !wins_out || !count_out) {
        return FW_ERR_INVALID_ARG;
    }
    *wins_out = NULL;
    *count_out = 0;

    json_cursor_t c = { json };
    json_skip_ws(&c);
    if (*c.p != '{') {
        set_err(err_buf, err_sz, "list_windows response is not a JSON object");
        return FW_ERR_PROTOCOL;
    }
    c.p++;

    bool has_ok = false;
    bool ok_val = false;
    char remote_err[128] = {0};
    fw_window_info_t *wins = NULL;
    int count = 0;
    int cap = 0;

    json_skip_ws(&c);
    if (*c.p != '}') {
        for (;;) {
            char key[64];
            if (!json_parse_string(&c, key, sizeof(key))) {
                free(wins);
                set_err(err_buf, err_sz, "malformed JSON key in list_windows");
                return FW_ERR_PROTOCOL;
            }
            json_skip_ws(&c);
            if (*c.p != ':') {
                free(wins);
                set_err(err_buf, err_sz, "expected ':' in list_windows");
                return FW_ERR_PROTOCOL;
            }
            c.p++;

            if (strcmp(key, "ok") == 0) {
                if (!json_parse_bool(&c, &ok_val)) {
                    free(wins);
                    return FW_ERR_PROTOCOL;
                }
                has_ok = true;
            } else if (strcmp(key, "error") == 0) {
                if (!json_parse_string(&c, remote_err, sizeof(remote_err))) {
                    free(wins);
                    return FW_ERR_PROTOCOL;
                }
            } else if (strcmp(key, "windows") == 0) {
                json_skip_ws(&c);
                if (*c.p != '[') {
                    free(wins);
                    set_err(err_buf, err_sz, "'windows' is not an array");
                    return FW_ERR_PROTOCOL;
                }
                c.p++;
                json_skip_ws(&c);
                if (*c.p == ']') {
                    c.p++;
                } else {
                    for (;;) {
                        fw_window_info_t w;
                        if (!json_parse_window_obj(&c, sock_path, &w)) {
                            free(wins);
                            set_err(err_buf, err_sz, "malformed window object in list_windows");
                            return FW_ERR_PROTOCOL;
                        }
                        if (count == cap) {
                            int ncap = cap == 0 ? 4 : cap * 2;
                            fw_window_info_t *nw = (fw_window_info_t *)realloc(wins, (size_t)ncap * sizeof(*nw));
                            if (!nw) {
                                free(wins);
                                set_err(err_buf, err_sz, "out of memory parsing windows");
                                return FW_ERR_NOMEM;
                            }
                            wins = nw;
                            cap = ncap;
                        }
                        wins[count++] = w;
                        json_skip_ws(&c);
                        if (*c.p == ',') {
                            c.p++;
                            continue;
                        }
                        if (*c.p == ']') {
                            c.p++;
                            break;
                        }
                        free(wins);
                        set_err(err_buf, err_sz, "malformed windows array");
                        return FW_ERR_PROTOCOL;
                    }
                }
            } else {
                if (!json_skip_value(&c)) {
                    free(wins);
                    return FW_ERR_PROTOCOL;
                }
            }

            json_skip_ws(&c);
            if (*c.p == ',') {
                c.p++;
                continue;
            }
            if (*c.p == '}') {
                c.p++;
                break;
            }
            free(wins);
            set_err(err_buf, err_sz, "malformed list_windows JSON object");
            return FW_ERR_PROTOCOL;
        }
    }

    if (!has_ok) {
        free(wins);
        set_err(err_buf, err_sz, "list_windows missing 'ok'");
        return FW_ERR_PROTOCOL;
    }
    if (!ok_val) {
        free(wins);
        return map_remote_error(remote_err, err_buf, err_sz);
    }

    *wins_out = wins;
    *count_out = count;
    return FW_OK;
}
