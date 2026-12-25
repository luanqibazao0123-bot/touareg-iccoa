#if !defined(__QNX__) && !defined(__QNXNTO__) && !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "iccoa_nvdec.h"
#include "iccoa_common.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__QNX__) || defined(__QNXNTO__)
#define ICCOA_NVDEC_QNX 1
#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#elif defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/time.h>
#include <unistd.h>
#endif

#define ICCOA_NVDEC_MAX_SURFS 16
#define ICCOA_NVDEC_POST_BUFS 4
#define ICCOA_NVDEC_RENDER_Q_CAP 2

static const uint8_t k_nvdec_start4[4]   = { 0x00u, 0x00u, 0x00u, 0x01u };
#ifdef ICCOA_NVDEC_QNX
static const uint8_t k_nvdec_h264_aud[6] = { 0x00u, 0x00u, 0x00u, 0x01u, 0x09u, 0xF0u };

static uint64_t nv_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000L);
}

static void nv_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&ts, NULL);
}

static void nv_log(const char *fmt, ...) {
    if (!fmt) return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    int lvl = ICCOA_LOG_INFO;
    if (strncmp(msg, "ERR ", 4) == 0 || strncmp(msg, "ERR:", 4) == 0) {
        lvl = ICCOA_LOG_ERROR;
    } else if (strncmp(msg, "WARN ", 5) == 0 || strncmp(msg, "WRN ", 4) == 0) {
        lvl = ICCOA_LOG_WARN;
    }
    iccoa_log_write(lvl, "NVDEC", "%s", msg);
}
#endif

#ifdef ICCOA_NVDEC_QNX
static int nv_local_http_get(int port, const char *path, char *out_body, size_t body_cap, int timeout_ms) {
    if (out_body && body_cap > 0) out_body[0] = '\0';
    if (port <= 0 || !path) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv;
    int tms = (timeout_ms > 0) ? timeout_ms : 1000;
    tv.tv_sec = tms / 1000;
    tv.tv_usec = (tms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sin.sin_port = htons((uint16_t)port);
    if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0) {
        close(fd);
        return -1;
    }

    char req[384];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.0\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n",
                     path, port);
    if (n <= 0 || send(fd, req, (size_t)n, 0) < n) {
        close(fd);
        return -1;
    }

    char buf[4096];
    size_t tot = 0;
    while (tot + 1u < sizeof(buf)) {
        ssize_t r = recv(fd, buf + tot, sizeof(buf) - 1u - tot, 0);
        if (r <= 0) break;
        tot += (size_t)r;
    }
    close(fd);
    buf[tot] = '\0';

    const char *sp = strchr(buf, ' ');
    int code = sp ? atoi(sp + 1) : 0;
    const char *body = strstr(buf, "\r\n\r\n");
    if (body && out_body && body_cap > 0) {
        snprintf(out_body, body_cap, "%s", body + 4);
    }
    return code;
}

/* ---- Dynamic QNX Screen ABI (verified on P2878 firmware) ---- */
typedef struct _screen_context *screen_context_t;
typedef struct _screen_window  *screen_window_t;
typedef struct _screen_pixmap  *screen_pixmap_t;
typedef struct _screen_buffer  *screen_buffer_t;
typedef struct _screen_display *screen_display_t;

enum {
    SCR_APP_CTX          = 0,
    SCR_FMT_RGBX8888     = 9,
    SCR_FMT_YV12         = 13,
    SCR_USAGE_WRITE      = (1 << 2),
    SCR_USAGE_NATIVE     = (1 << 3),
    SCR_USAGE_OPENGL_ES2 = (1 << 5),
    SCR_WAIT_IDLE        = (1 << 0),

    SCR_PROP_BUF_SIZE    = 5,
    SCR_PROP_DISPLAY     = 11,
    SCR_PROP_FORMAT      = 14,
    SCR_PROP_ID_STRING   = 20,
    SCR_PROP_POINTER     = 34,
    SCR_PROP_POSITION    = 35,
    SCR_PROP_REND_BUFS   = 37,
    SCR_PROP_SIZE        = 40,
    SCR_PROP_STRIDE      = 44,
    SCR_PROP_USAGE       = 48,
    SCR_PROP_VISIBLE     = 51,
    SCR_PROP_DISP_CNT    = 59,
    SCR_PROP_DISPLAYS    = 60,
    SCR_PROP_ID          = 87,

    SCR_BLIT_END         = 0,
    SCR_BLIT_SRC_X       = 1,
    SCR_BLIT_SRC_Y       = 2,
    SCR_BLIT_SRC_W       = 3,
    SCR_BLIT_SRC_H       = 4,
    SCR_BLIT_DST_X       = 5,
    SCR_BLIT_DST_Y       = 6,
    SCR_BLIT_DST_W       = 7,
    SCR_BLIT_DST_H       = 8
};

typedef int (*fn_scr_create_ctx)(screen_context_t *, int);
typedef int (*fn_scr_destroy_ctx)(screen_context_t);
typedef int (*fn_scr_flush_ctx)(screen_context_t, int);
typedef int (*fn_scr_flush_blits)(screen_context_t, int);
typedef int (*fn_scr_get_ctx_iv)(screen_context_t, int, int *);
typedef int (*fn_scr_get_ctx_pv)(screen_context_t, int, void **);
typedef int (*fn_scr_get_disp_iv)(screen_display_t, int, int *);
typedef int (*fn_scr_create_win)(screen_window_t *, screen_context_t);
typedef int (*fn_scr_create_win_type)(screen_window_t *, screen_context_t, int);
typedef int (*fn_scr_destroy_win)(screen_window_t);
typedef int (*fn_scr_create_wbufs)(screen_window_t, int);
typedef int (*fn_scr_set_win_iv)(screen_window_t, int, const int *);
typedef int (*fn_scr_set_win_pv)(screen_window_t, int, void **);
typedef int (*fn_scr_set_win_cv)(screen_window_t, int, int, const char *);
typedef int (*fn_scr_get_win_iv)(screen_window_t, int, int *);
typedef int (*fn_scr_get_win_pv)(screen_window_t, int, void **);
typedef int (*fn_scr_get_win_cv)(screen_window_t, int, int, char *);
typedef int (*fn_scr_post_win)(screen_window_t, screen_buffer_t, int, const int *, int);
typedef int (*fn_scr_create_pix)(screen_pixmap_t *, screen_context_t);
typedef int (*fn_scr_destroy_pix)(screen_pixmap_t);
typedef int (*fn_scr_create_pbuf)(screen_pixmap_t);
typedef int (*fn_scr_set_pix_iv)(screen_pixmap_t, int, const int *);
typedef int (*fn_scr_get_pix_pv)(screen_pixmap_t, int, void **);
typedef int (*fn_scr_get_buf_iv)(screen_buffer_t, int, int *);
typedef int (*fn_scr_get_buf_pv)(screen_buffer_t, int, void **);
typedef int (*fn_scr_blit)(screen_context_t, screen_buffer_t, screen_buffer_t, const int *);
typedef int (*fn_scr_manage_win)(screen_window_t, const char *);

static struct {
    int loaded;
    void *h;
    fn_scr_create_ctx      create_ctx;
    fn_scr_destroy_ctx     destroy_ctx;
    fn_scr_flush_ctx       flush_ctx;
    fn_scr_flush_blits     flush_blits;
    fn_scr_get_ctx_iv      get_ctx_iv;
    fn_scr_get_ctx_pv      get_ctx_pv;
    fn_scr_get_disp_iv     get_disp_iv;
    fn_scr_create_win      create_win;
    fn_scr_create_win_type create_win_type;
    fn_scr_destroy_win     destroy_win;
    fn_scr_create_wbufs    create_wbufs;
    fn_scr_set_win_iv      set_win_iv;
    fn_scr_set_win_pv      set_win_pv;
    fn_scr_set_win_cv      set_win_cv;
    fn_scr_get_win_iv      get_win_iv;
    fn_scr_get_win_pv      get_win_pv;
    fn_scr_get_win_cv      get_win_cv;
    fn_scr_post_win        post_win;
    fn_scr_create_pix      create_pix;
    fn_scr_destroy_pix     destroy_pix;
    fn_scr_create_pbuf     create_pbuf;
    fn_scr_set_pix_iv      set_pix_iv;
    fn_scr_get_pix_pv      get_pix_pv;
    fn_scr_get_buf_iv      get_buf_iv;
    fn_scr_get_buf_pv      get_buf_pv;
    fn_scr_blit            blit;
    fn_scr_manage_win      manage_win;
} g_scr;

/* ---- Dynamic Tegra K1 NvMedia + NvParser ABI ---- */
typedef void *(*fn_nv_dev_create)(void);
typedef void  (*fn_nv_dev_destroy)(void *);
typedef void *(*fn_nv_dec_create)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void  (*fn_nv_destroy)(void *);
typedef int   (*fn_nv_dec_render)(void *, void *, void *, uint32_t, void *);
typedef void  (*fn_nv_dec_set_attr)(void *, uint32_t, void *);
typedef int   (*fn_nv_surf_wait)(void *, uint32_t);
typedef int   (*fn_nv_sibling_create)(void *, void *, void **);
typedef void *(*fn_nv_parser_create)(void *);
typedef int   (*fn_nv_parser_set_attr)(void *, uint32_t, uint32_t, void *);
typedef int   (*fn_nv_parser_parse)(void *, void *);
typedef int   (*fn_nv_parser_flush)(void *);
typedef void  (*fn_nv_parser_destroy)(void *);

static struct {
    int loaded;
    void *h_nvm;
    void *h_par;
    fn_nv_dev_create      DeviceCreate;
    fn_nv_dev_destroy     DeviceDestroy;
    fn_nv_dec_create      DecoderCreate;
    fn_nv_destroy         DecoderDestroy;
    fn_nv_dec_render      DecoderRender;
    fn_nv_dec_set_attr    DecoderSetAttr;
    fn_nv_surf_wait       SurfaceWait;
    fn_nv_sibling_create  SiblingCreate;
    fn_nv_destroy         SurfaceDestroy;
    fn_nv_parser_create   ParserCreate;
    fn_nv_parser_set_attr ParserSetAttr;
    fn_nv_parser_parse    ParserParse;
    fn_nv_parser_flush    ParserFlush;
    fn_nv_parser_destroy  ParserDestroy;
} g_nv;

static int g_pic_bufs[ICCOA_NVDEC_MAX_SURFS][6];
static uint8_t g_fake_renderer[512];
static iccoa_nvdec_t *g_active_ctx = NULL;
#endif /* ICCOA_NVDEC_QNX */

struct iccoa_nvdec {
    int                 win_x;
    int                 win_y;
    int                 win_w;
    int                 win_h;
    int                 cid;
    iccoa_render_mode_t render_mode;
    volatile int        crop_bottom;
    volatile iccoa_fill_mode_t fill_mode;
    volatile int        re_clear_post;
    volatile int        hidden;
    volatile int        hidden_applied;
    volatile int        lvds1_shown;
    volatile int        pending_show_retry;

    int                 claimed;
    uint64_t            stream_calls;
    uint64_t            bytes_fed;
    uint64_t            aud_flushes;
    uint64_t            sps_updates;
    uint64_t            pps_updates;
    uint64_t            frames_decoded;
    uint64_t            frames_displayed;
    uint64_t            frames_dropped;
    uint64_t            blit_errors;
    int                 frame_counter;
    int                 dec_w;
    int                 dec_h;
    int                 target_fps;
    int                 dst_x;
    int                 dst_y;
    int                 dst_w;
    int                 dst_h;
    int                 last_disp_didx;
    int                 last_posted_pidx;
    uint64_t            last_post_ms;
    int                 post_buf_idx;
    int                 obs_valid;
    int                 obs_vis;
    int                 obs_x;
    int                 obs_y;
    int                 obs_w;
    int                 obs_h;
    uint64_t            last_obs_ms;

    /* Streaming Annex-B SPS/PPS extractor (handles NAL units split across TS packets) */
    uint8_t             cached_sps[ICCOA_NVDEC_MAX_SPS_LEN];
    size_t              cached_sps_len;
    uint8_t             cached_pps[ICCOA_NVDEC_MAX_PPS_LEN];
    size_t              cached_pps_len;
    uint8_t             nal_zero_run;
    int                 nal_cap_type; /* 0=none, 7=SPS, 8=PPS */
    uint8_t             nal_cap_buf[ICCOA_NVDEC_MAX_SPS_LEN];
    size_t              nal_cap_len;

#ifdef ICCOA_NVDEC_QNX
    void               *device;
    void               *parser;
    void               *decoder;
    screen_context_t    scr_ctx;
    screen_display_t    lvds1_disp;
    screen_window_t     post_win;
    screen_buffer_t     post_bufs[ICCOA_NVDEC_POST_BUFS];
    int                 post_ready;
    int                 post_buf_dirty[ICCOA_NVDEC_POST_BUFS];

    screen_pixmap_t     black_pix;
    screen_buffer_t     black_buf;

    screen_window_t     decode_win;
    screen_buffer_t     decode_bufs[ICCOA_NVDEC_MAX_SURFS];
    void               *decode_siblings[ICCOA_NVDEC_MAX_SURFS];
    int                 surf_refcount[ICCOA_NVDEC_MAX_SURFS];
    int                 num_surfaces;
    int                 decode_ready;
    int                 rr_next;

    /* Strict lock order: NEVER acquire scr_mu while holding pipe_mu! */
    pthread_mutex_t     pipe_mu;
    pthread_mutex_t     scr_mu;
    pthread_cond_t      render_cv;
    pthread_cond_t      pause_cv;
    pthread_t           render_th;
    int                 locks_init;
    int                 render_started;
    int                 render_stop;
    int                 render_pause_req;
    int                 render_paused;
    int                 render_vis_dirty;
    int                 render_crop_dirty;
    int                 q_didx[ICCOA_NVDEC_RENDER_Q_CAP];
    int                 q_head;
    int                 q_count;
    int                 prev_didx;
    uint64_t            alloc_starve_cnt;
    uint64_t            decode_err_cnt;
#endif
};

/* ---- Streaming Annex-B SPS/PPS Scanner ---- */

static void finalize_nal_capture(iccoa_nvdec_t *ctx) {
    if (ctx->nal_cap_type == 0 || ctx->nal_cap_len == 0) {
        ctx->nal_cap_type = 0;
        ctx->nal_cap_len = 0;
        return;
    }
    /* Trim trailing start-code zero bytes (0x00) belonging to the next start code */
    size_t len = ctx->nal_cap_len;
    while (len > 1u && ctx->nal_cap_buf[len - 1u] == 0x00u && ctx->nal_zero_run > 0u) {
        len--;
        ctx->nal_zero_run--;
    }
    if (ctx->nal_cap_type == 7 && len <= sizeof(ctx->cached_sps)) {
        memcpy(ctx->cached_sps, ctx->nal_cap_buf, len);
        ctx->cached_sps_len = len;
        ctx->sps_updates++;
    } else if (ctx->nal_cap_type == 8 && len <= sizeof(ctx->cached_pps)) {
        memcpy(ctx->cached_pps, ctx->nal_cap_buf, len);
        ctx->cached_pps_len = len;
        ctx->pps_updates++;
    }
    ctx->nal_cap_type = 0;
    ctx->nal_cap_len = 0;
}

static void scan_annexb_sps_pps(iccoa_nvdec_t *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        uint8_t b = data[i];
        if (ctx->nal_zero_run >= 2u && b == 0x01u) {
            /* Start code detected -> finalize previous captured SPS/PPS */
            finalize_nal_capture(ctx);
            ctx->nal_zero_run = 0u;
            /* Peek NAL header byte if available in same chunk, else mark pending (-1) */
            ctx->nal_cap_type = -1;
            continue;
        }

        if (ctx->nal_cap_type == -1) {
            uint8_t ntype = b & 0x1Fu;
            if (ntype == 7u || ntype == 8u) {
                ctx->nal_cap_type = (int)ntype;
                ctx->nal_cap_buf[0] = b;
                ctx->nal_cap_len = 1u;
            } else {
                ctx->nal_cap_type = 0;
                ctx->nal_cap_len = 0;
            }
            ctx->nal_zero_run = (b == 0x00u) ? 1u : 0u;
            continue;
        }

        if (ctx->nal_cap_type == 7 || ctx->nal_cap_type == 8) {
            if (ctx->nal_cap_len < sizeof(ctx->nal_cap_buf)) {
                ctx->nal_cap_buf[ctx->nal_cap_len++] = b;
            } else {
                /* Overlong -> abort capture */
                ctx->nal_cap_type = 0;
                ctx->nal_cap_len = 0;
            }
        }

        if (b == 0x00u) {
            if (ctx->nal_zero_run < 4u) ctx->nal_zero_run++;
        } else {
            ctx->nal_zero_run = 0u;
        }
    }
}

#ifdef ICCOA_NVDEC_QNX

static int apply_center_layout(iccoa_nvdec_t *ctx, int retry_once) {
    if (!ctx->post_win) return 0;
    if (ctx->render_mode == ICCOA_RENDER_NATIVE59) {
        if (g_scr.flush_ctx && ctx->scr_ctx) {
            (void)g_scr.flush_ctx(ctx->scr_ctx, 0);
        }
        return 0;
    }

    int x = ctx->win_x, y = ctx->win_y, w = ctx->win_w, h = ctx->win_h;
    int is_full = (x == 0 && y == 0 && w >= 1900 && h >= 1000);
    int hmi_flag = is_full ? 0 : 1;
    const char *order = is_full ? "solo" : "front";

    int pos[2] = { x, y };
    int sz[2]  = { w, h };
    if (g_scr.set_win_iv) {
        (void)g_scr.set_win_iv(ctx->post_win, SCR_PROP_SIZE, sz);
        (void)g_scr.set_win_iv(ctx->post_win, SCR_PROP_POSITION, pos);
    }
    if (g_scr.flush_ctx && ctx->scr_ctx) (void)g_scr.flush_ctx(ctx->scr_ctx, 0);

    char url[240], resp[320];
    snprintf(url, sizeof(url),
             "/display/show?cid=%d&x=%d&y=%d&w=%d&h=%d&op=100&hmi=%d&order=%s",
             ctx->cid, x, y, w, h, hmi_flag, order);
    int sc = nv_local_http_get(6030, url, resp, sizeof(resp), 1500);
    if ((sc != 200 || strncmp(resp, "OK:", 3) != 0) && retry_once) {
        nv_sleep_ms(160);
        sc = nv_local_http_get(6030, url, resp, sizeof(resp), 1500);
    }
    if (sc == 200 && strncmp(resp, "OK:", 3) == 0) {
        ctx->lvds1_shown = 1;
        return 0;
    }
    return -1;
}

static void restore_center_hmi(iccoa_nvdec_t *ctx) {
    if (!ctx->lvds1_shown) return;
    ctx->lvds1_shown = 0;
    char resp[256];
    (void)nv_local_http_get(6030, "/display/restore", resp, sizeof(resp), 1200);
}

static void observe_post_win_props(iccoa_nvdec_t *ctx, const char *tag, int force_log) {
    if (!ctx->post_win || !g_scr.get_win_iv) return;
    int vis = -1;
    int pos[2] = { -1, -1 };
    int sz[2] = { -1, -1 };
    char id_str[16];
    memset(id_str, 0, sizeof(id_str));

    (void)g_scr.get_win_iv(ctx->post_win, SCR_PROP_VISIBLE, &vis);
    (void)g_scr.get_win_iv(ctx->post_win, SCR_PROP_POSITION, pos);
    (void)g_scr.get_win_iv(ctx->post_win, SCR_PROP_SIZE, sz);
    if (g_scr.get_win_cv) {
        (void)g_scr.get_win_cv(ctx->post_win, SCR_PROP_ID_STRING, (int)sizeof(id_str) - 1, id_str);
        id_str[sizeof(id_str) - 1] = '\0';
    }

    int changed = (!ctx->obs_valid ||
                   ctx->obs_vis != vis ||
                   ctx->obs_x != pos[0] || ctx->obs_y != pos[1] ||
                   ctx->obs_w != sz[0] || ctx->obs_h != sz[1]);
    ctx->obs_valid = 1;
    ctx->obs_vis = vis;
    ctx->obs_x = pos[0];
    ctx->obs_y = pos[1];
    ctx->obs_w = sz[0];
    ctx->obs_h = sz[1];
    ctx->last_obs_ms = nv_now_ms();

    if (force_log || changed) {
        nv_log("win_props[%s] cid=%d id=\"%s\" vis=%d pos=(%d,%d) size=%dx%d",
               tag ? tag : "obs", ctx->cid, id_str, vis, pos[0], pos[1], sz[0], sz[1]);
    }
}

static void sync_visibility(iccoa_nvdec_t *ctx) {
    if (!ctx->claimed) {
        ctx->hidden_applied = 0;
        return;
    }
    int want_hide = ctx->hidden ? 1 : 0;
    if (want_hide && !ctx->hidden_applied) {
        ctx->hidden_applied = 1;
        /* In ICCOA_RENDER_NATIVE59 mode, displaymanager exclusively owns cid=59 VISIBLE/POSITION/SIZE.
         * NEVER set SCR_PROP_VISIBLE=0 from app side (avoids permanent black screen after R-gear/popup!). */
        if (ctx->render_mode != ICCOA_RENDER_NATIVE59) {
            if (ctx->post_win && g_scr.set_win_iv) {
                int vis = 0;
                (void)g_scr.set_win_iv(ctx->post_win, SCR_PROP_VISIBLE, &vis);
                if (g_scr.flush_ctx && ctx->scr_ctx) (void)g_scr.flush_ctx(ctx->scr_ctx, 0);
            }
            restore_center_hmi(ctx);
        }
    } else if (!want_hide && ctx->hidden_applied) {
        ctx->hidden_applied = 0;
        if (ctx->post_win) {
            /* In ICCOA_RENDER_NATIVE59 mode, displaymanager owns cid=59 VISIBLE/POSITION/SIZE */
            if (ctx->render_mode != ICCOA_RENDER_NATIVE59 && g_scr.set_win_iv) {
                int vis = 1;
                (void)g_scr.set_win_iv(ctx->post_win, SCR_PROP_VISIBLE, &vis);
            }
            if (ctx->post_ready && ctx->last_posted_pidx >= 0 && g_scr.post_win) {
                int dirty[4] = { 0, 0, ctx->win_w, ctx->win_h };
                (void)g_scr.post_win(ctx->post_win, ctx->post_bufs[ctx->last_posted_pidx], 1, dirty, 0);
                ctx->last_post_ms = nv_now_ms();
            }
            if (g_scr.flush_ctx && ctx->scr_ctx) (void)g_scr.flush_ctx(ctx->scr_ctx, 0);
        }
        if (ctx->render_mode != ICCOA_RENDER_NATIVE59) {
            if (apply_center_layout(ctx, 1) != 0) {
                ctx->pending_show_retry = 1;
            }
        }
    }
}

static int load_libs(void) {
    if (!g_scr.loaded) {
        g_scr.loaded = -1;
        const char *scands[] = { "libscreen.so.1", "/usr/lib/libscreen.so.1", NULL };
        for (int i = 0; scands[i] && !g_scr.h; i++) g_scr.h = dlopen(scands[i], RTLD_NOW);
        if (!g_scr.h) {
            nv_log("ERR dlopen(libscreen.so.1): %s", dlerror());
            return -1;
        }
        g_scr.create_ctx      = (fn_scr_create_ctx)dlsym(g_scr.h, "screen_create_context");
        g_scr.destroy_ctx     = (fn_scr_destroy_ctx)dlsym(g_scr.h, "screen_destroy_context");
        g_scr.flush_ctx       = (fn_scr_flush_ctx)dlsym(g_scr.h, "screen_flush_context");
        g_scr.flush_blits     = (fn_scr_flush_blits)dlsym(g_scr.h, "screen_flush_blits");
        g_scr.get_ctx_iv      = (fn_scr_get_ctx_iv)dlsym(g_scr.h, "screen_get_context_property_iv");
        g_scr.get_ctx_pv      = (fn_scr_get_ctx_pv)dlsym(g_scr.h, "screen_get_context_property_pv");
        g_scr.get_disp_iv     = (fn_scr_get_disp_iv)dlsym(g_scr.h, "screen_get_display_property_iv");
        g_scr.create_win      = (fn_scr_create_win)dlsym(g_scr.h, "screen_create_window");
        g_scr.create_win_type = (fn_scr_create_win_type)dlsym(g_scr.h, "screen_create_window_type");
        g_scr.destroy_win     = (fn_scr_destroy_win)dlsym(g_scr.h, "screen_destroy_window");
        g_scr.create_wbufs    = (fn_scr_create_wbufs)dlsym(g_scr.h, "screen_create_window_buffers");
        g_scr.set_win_iv      = (fn_scr_set_win_iv)dlsym(g_scr.h, "screen_set_window_property_iv");
        g_scr.set_win_pv      = (fn_scr_set_win_pv)dlsym(g_scr.h, "screen_set_window_property_pv");
        g_scr.set_win_cv      = (fn_scr_set_win_cv)dlsym(g_scr.h, "screen_set_window_property_cv");
        g_scr.get_win_iv      = (fn_scr_get_win_iv)dlsym(g_scr.h, "screen_get_window_property_iv");
        g_scr.get_win_pv      = (fn_scr_get_win_pv)dlsym(g_scr.h, "screen_get_window_property_pv");
        g_scr.get_win_cv      = (fn_scr_get_win_cv)dlsym(g_scr.h, "screen_get_window_property_cv");
        g_scr.post_win        = (fn_scr_post_win)dlsym(g_scr.h, "screen_post_window");
        g_scr.create_pix      = (fn_scr_create_pix)dlsym(g_scr.h, "screen_create_pixmap");
        g_scr.destroy_pix     = (fn_scr_destroy_pix)dlsym(g_scr.h, "screen_destroy_pixmap");
        g_scr.create_pbuf     = (fn_scr_create_pbuf)dlsym(g_scr.h, "screen_create_pixmap_buffer");
        g_scr.set_pix_iv      = (fn_scr_set_pix_iv)dlsym(g_scr.h, "screen_set_pixmap_property_iv");
        g_scr.get_pix_pv      = (fn_scr_get_pix_pv)dlsym(g_scr.h, "screen_get_pixmap_property_pv");
        g_scr.get_buf_iv      = (fn_scr_get_buf_iv)dlsym(g_scr.h, "screen_get_buffer_property_iv");
        g_scr.get_buf_pv      = (fn_scr_get_buf_pv)dlsym(g_scr.h, "screen_get_buffer_property_pv");
        g_scr.blit            = (fn_scr_blit)dlsym(g_scr.h, "screen_blit");
        g_scr.manage_win      = (fn_scr_manage_win)dlsym(g_scr.h, "screen_manage_window");
        if (!g_scr.create_ctx || !g_scr.create_win || !g_scr.create_wbufs || !g_scr.blit || !g_scr.post_win) {
            nv_log("ERR missing critical libscreen symbols");
            return -1;
        }
        g_scr.loaded = 1;
        nv_log("libscreen.so.1 loaded OK (manage_win=%d)", g_scr.manage_win ? 1 : 0);
    }

    if (!g_nv.loaded) {
        g_nv.loaded = -1;
        const char *ncands[] = { "libnvmedia.so", "/lib/libnvmedia.so", NULL };
        const char *pcands[] = { "libnvparser.so", "/mnt/app/armle/lib/libnvparser.so", "/lib/libnvparser.so", "/usr/lib/libnvparser.so", NULL };
        for (int i = 0; ncands[i] && !g_nv.h_nvm; i++) g_nv.h_nvm = dlopen(ncands[i], RTLD_NOW);
        for (int i = 0; pcands[i] && !g_nv.h_par; i++) g_nv.h_par = dlopen(pcands[i], RTLD_NOW);
        if (!g_nv.h_nvm || !g_nv.h_par) {
            nv_log("ERR dlopen NvMedia=%p NvParser=%p", g_nv.h_nvm, g_nv.h_par);
            return -1;
        }
        g_nv.DeviceCreate   = (fn_nv_dev_create)dlsym(g_nv.h_nvm, "NvMediaDeviceCreate");
        g_nv.DeviceDestroy  = (fn_nv_dev_destroy)dlsym(g_nv.h_nvm, "NvMediaDeviceDestroy");
        g_nv.DecoderCreate  = (fn_nv_dec_create)dlsym(g_nv.h_nvm, "NvMediaVideoDecoderCreateEx");
        g_nv.DecoderDestroy = (fn_nv_destroy)dlsym(g_nv.h_nvm, "NvMediaVideoDecoderDestroy");
        g_nv.DecoderRender  = (fn_nv_dec_render)dlsym(g_nv.h_nvm, "NvMediaVideoDecoderRender");
        g_nv.DecoderSetAttr = (fn_nv_dec_set_attr)dlsym(g_nv.h_nvm, "NvMediaVideoDecoderSetAttributes");
        g_nv.SurfaceWait    = (fn_nv_surf_wait)dlsym(g_nv.h_nvm, "NvMediaVideoSurfaceWaitForCompletion");
        g_nv.SurfaceDestroy = (fn_nv_destroy)dlsym(g_nv.h_nvm, "NvMediaVideoSurfaceDestroy");
        g_nv.SiblingCreate  = (fn_nv_sibling_create)dlsym(g_nv.h_nvm, "NvxScreenCreateNvMediaVideoSurfaceSibling");
        g_nv.ParserCreate   = (fn_nv_parser_create)dlsym(g_nv.h_par, "video_parser_create");
        g_nv.ParserSetAttr  = (fn_nv_parser_set_attr)dlsym(g_nv.h_par, "video_parser_set_attribute");
        g_nv.ParserParse    = (fn_nv_parser_parse)dlsym(g_nv.h_par, "video_parser_parse");
        g_nv.ParserFlush    = (fn_nv_parser_flush)dlsym(g_nv.h_par, "video_parser_flush");
        g_nv.ParserDestroy  = (fn_nv_parser_destroy)dlsym(g_nv.h_par, "video_parser_destroy");
        if (!g_nv.DeviceCreate || !g_nv.DecoderCreate || !g_nv.DecoderRender ||
            !g_nv.SiblingCreate || !g_nv.ParserCreate || !g_nv.ParserParse) {
            nv_log("ERR missing critical NvMedia/NvParser symbols");
            return -1;
        }
        g_nv.loaded = 1;
        nv_log("libnvmedia.so + libnvparser.so loaded OK");
    }
    return 0;
}

static void flush_blits_idle(iccoa_nvdec_t *ctx) {
    if (g_scr.flush_blits) (void)g_scr.flush_blits(ctx->scr_ctx, SCR_WAIT_IDLE);
    else if (g_scr.flush_ctx) (void)g_scr.flush_ctx(ctx->scr_ctx, SCR_WAIT_IDLE);
}

static int clear_post_buf_black(iccoa_nvdec_t *ctx, screen_buffer_t dst) {
    if (!dst) return 0;
    int bw = ctx->win_w, bh = ctx->win_h;
    void *ptr = NULL;
    int stride = 0;
    if (g_scr.get_buf_pv && g_scr.get_buf_iv &&
        g_scr.get_buf_pv(dst, SCR_PROP_POINTER, &ptr) == 0 &&
        g_scr.get_buf_iv(dst, SCR_PROP_STRIDE, &stride) == 0 &&
        ptr && stride >= bw * 4) {
        memset(ptr, 0, (size_t)stride * (size_t)bh);
        return 1;
    }
    if (ctx->black_buf) {
        int a[] = {
            SCR_BLIT_SRC_X, 0, SCR_BLIT_SRC_Y, 0,
            SCR_BLIT_SRC_W, 256, SCR_BLIT_SRC_H, 128,
            SCR_BLIT_DST_X, 0, SCR_BLIT_DST_Y, 0,
            SCR_BLIT_DST_W, bw, SCR_BLIT_DST_H, bh & ~1,
            SCR_BLIT_END
        };
        if (g_scr.blit(ctx->scr_ctx, dst, ctx->black_buf, a) == 0) return 2;
    }
    return 0;
}

static int create_post_window_only(iccoa_nvdec_t *ctx) {
    if (!ctx->scr_ctx) return -1;
    int rc;
    if (g_scr.create_win_type) rc = g_scr.create_win_type(&ctx->post_win, ctx->scr_ctx, 0);
    else                       rc = g_scr.create_win(&ctx->post_win, ctx->scr_ctx);
    if (rc != 0 || !ctx->post_win) {
        nv_log("ERR create post_win rc=%d errno=%d", rc, errno);
        return -1;
    }

    if (ctx->lvds1_disp && g_scr.set_win_pv) {
        void *dv = (void *)ctx->lvds1_disp;
        (void)g_scr.set_win_pv(ctx->post_win, SCR_PROP_DISPLAY, &dv);
    }

    int sz[2] = { ctx->win_w, ctx->win_h };
    int pos[2] = { ctx->win_x, ctx->win_y };
    int pfmt = SCR_FMT_RGBX8888;
    int pusage = SCR_USAGE_NATIVE | SCR_USAGE_WRITE | SCR_USAGE_OPENGL_ES2;
    char did_buf[16];
    snprintf(did_buf, sizeof(did_buf), "%d", ctx->cid);

    g_scr.set_win_iv(ctx->post_win, SCR_PROP_SIZE, sz);
    g_scr.set_win_iv(ctx->post_win, SCR_PROP_BUF_SIZE, sz);
    g_scr.set_win_iv(ctx->post_win, SCR_PROP_POSITION, pos);
    g_scr.set_win_iv(ctx->post_win, SCR_PROP_FORMAT, &pfmt);
    g_scr.set_win_iv(ctx->post_win, SCR_PROP_USAGE, &pusage);
    g_scr.set_win_cv(ctx->post_win, SCR_PROP_ID_STRING, (int)strlen(did_buf), did_buf);

    ctx->obs_valid = 0;
    if (ctx->render_mode == ICCOA_RENDER_NATIVE59) {
        /* Exact P2878 libdisplayinit.so handshake BEFORE create_window_buffers */
        if (g_scr.manage_win) {
            int vis_init = 1;
            g_scr.set_win_iv(ctx->post_win, SCR_PROP_VISIBLE, &vis_init);
            int mrc = g_scr.manage_win(ctx->post_win, "How are you gentlemen?");
            nv_log("screen_manage_window(cid=%d) rc=%d", ctx->cid, mrc);
            if (mrc != 0) {
                int vis_zero = 0;
                g_scr.set_win_iv(ctx->post_win, SCR_PROP_VISIBLE, &vis_zero);
            }
        } else {
            int vis_zero = 0;
            g_scr.set_win_iv(ctx->post_win, SCR_PROP_VISIBLE, &vis_zero);
        }
    } else {
        int vis = ctx->hidden ? 0 : 1;
        g_scr.set_win_iv(ctx->post_win, SCR_PROP_VISIBLE, &vis);
    }
    g_scr.flush_ctx(ctx->scr_ctx, 0);
    if (ctx->render_mode == ICCOA_RENDER_NATIVE59) {
        observe_post_win_props(ctx, "after_manage", 1);
    }

    do { rc = g_scr.create_wbufs(ctx->post_win, ICCOA_NVDEC_POST_BUFS); } while (rc < 0 && errno == EINTR);
    if (rc != 0) {
        nv_log("ERR create post_win bufs(%d, %dx%d) rc=%d errno=%d",
               ICCOA_NVDEC_POST_BUFS, ctx->win_w, ctx->win_h, rc, errno);
        return -1;
    }
    g_scr.get_win_pv(ctx->post_win, SCR_PROP_REND_BUFS, (void **)ctx->post_bufs);

    for (int i = 0; i < ICCOA_NVDEC_POST_BUFS; i++) {
        (void)clear_post_buf_black(ctx, ctx->post_bufs[i]);
        ctx->post_buf_dirty[i] = 0;
    }
    flush_blits_idle(ctx);

    int dirty[4] = { 0, 0, ctx->win_w, ctx->win_h };
    g_scr.post_win(ctx->post_win, ctx->post_bufs[0], 1, dirty, 0);
    g_scr.flush_ctx(ctx->scr_ctx, 0);
    ctx->last_posted_pidx = 0;
    ctx->last_post_ms = nv_now_ms();
    ctx->post_buf_idx = 1;
    ctx->post_ready = 1;
    ctx->re_clear_post = 0;

    if (ctx->hidden) {
        ctx->hidden_applied = 1;
    } else {
        ctx->hidden_applied = 0;
        if (ctx->render_mode == ICCOA_RENDER_LEGACY37) {
            nv_sleep_ms(120);
            if (apply_center_layout(ctx, 1) != 0) {
                ctx->pending_show_retry = 1;
            }
        }
    }
    observe_post_win_props(ctx, "ready", 1);
    return 0;
}

static int setup_post_window(iccoa_nvdec_t *ctx) {
    if (ctx->post_ready) return 0;
    int rc = g_scr.create_ctx(&ctx->scr_ctx, SCR_APP_CTX);
    if (rc != 0 || !ctx->scr_ctx) {
        nv_log("ERR screen_create_context rc=%d errno=%d", rc, errno);
        return -1;
    }

    ctx->lvds1_disp = NULL;
    int ndisp = 0;
    screen_display_t disps[8];
    memset(disps, 0, sizeof(disps));
    if (g_scr.get_ctx_iv && g_scr.get_ctx_pv && g_scr.get_disp_iv &&
        g_scr.get_ctx_iv(ctx->scr_ctx, SCR_PROP_DISP_CNT, &ndisp) == 0 && ndisp > 0) {
        if (ndisp > 8) ndisp = 8;
        if (g_scr.get_ctx_pv(ctx->scr_ctx, SCR_PROP_DISPLAYS, (void **)disps) == 0) {
            for (int i = 0; i < ndisp; i++) {
                int did_i = -1, dsz[2] = { 0, 0 };
                g_scr.get_disp_iv(disps[i], SCR_PROP_ID, &did_i);
                g_scr.get_disp_iv(disps[i], SCR_PROP_SIZE, dsz);
                if (!ctx->lvds1_disp && (did_i == 1 || (dsz[0] == 1920 && dsz[1] >= 1000))) {
                    ctx->lvds1_disp = disps[i];
                }
            }
        }
    }

    if (g_scr.create_pix && g_scr.create_pbuf && g_scr.set_pix_iv && g_scr.get_pix_pv) {
        if (g_scr.create_pix(&ctx->black_pix, ctx->scr_ctx) == 0) {
            int bsz[2] = { 256, 128 };
            int bfmt = SCR_FMT_RGBX8888;
            int buse = SCR_USAGE_WRITE | SCR_USAGE_NATIVE;
            g_scr.set_pix_iv(ctx->black_pix, SCR_PROP_FORMAT, &bfmt);
            g_scr.set_pix_iv(ctx->black_pix, SCR_PROP_USAGE, &buse);
            g_scr.set_pix_iv(ctx->black_pix, SCR_PROP_BUF_SIZE, bsz);
            if (g_scr.create_pbuf(ctx->black_pix) == 0 &&
                g_scr.get_pix_pv(ctx->black_pix, SCR_PROP_REND_BUFS, (void **)&ctx->black_buf) == 0 &&
                ctx->black_buf) {
                void *bp = NULL; int bst = 0;
                if (g_scr.get_buf_pv(ctx->black_buf, SCR_PROP_POINTER, &bp) == 0 &&
                    g_scr.get_buf_iv(ctx->black_buf, SCR_PROP_STRIDE, &bst) == 0 && bp && bst > 0) {
                    memset(bp, 0, (size_t)bst * 128u);
                }
            }
        }
    }

    return create_post_window_only(ctx);
}

static void teardown_decode_surfaces(iccoa_nvdec_t *ctx) {
    if (ctx->decoder && g_nv.DecoderDestroy) {
        g_nv.DecoderDestroy(ctx->decoder);
        ctx->decoder = NULL;
    }
    for (int i = 0; i < ICCOA_NVDEC_MAX_SURFS; i++) {
        if (ctx->decode_siblings[i] && g_nv.SurfaceDestroy) {
            g_nv.SurfaceDestroy(ctx->decode_siblings[i]);
        }
        ctx->decode_siblings[i] = NULL;
        ctx->decode_bufs[i] = NULL;
        ctx->surf_refcount[i] = 0;
    }
    if (ctx->decode_win && g_scr.destroy_win) {
        g_scr.destroy_win(ctx->decode_win);
        ctx->decode_win = NULL;
    }
    ctx->num_surfaces = 0;
    ctx->decode_ready = 0;
    ctx->dec_w = 0;
    ctx->dec_h = 0;
    ctx->last_disp_didx = -1;
    ctx->rr_next = 0;
}

static int setup_decode_surfaces(iccoa_nvdec_t *ctx, int w, int h, int nsurf) {
    if (ctx->decode_ready && ctx->dec_w == w && ctx->dec_h == h && ctx->num_surfaces >= nsurf) {
        return 0;
    }
    teardown_decode_surfaces(ctx);
    if (!ctx->scr_ctx || !ctx->device) return -1;
    if (nsurf < 8) nsurf = 8;
    if (nsurf > ICCOA_NVDEC_MAX_SURFS) nsurf = ICCOA_NVDEC_MAX_SURFS;

    int rc;
    if (g_scr.create_win_type) rc = g_scr.create_win_type(&ctx->decode_win, ctx->scr_ctx, 0);
    else                       rc = g_scr.create_win(&ctx->decode_win, ctx->scr_ctx);
    if (rc != 0 || !ctx->decode_win) return -1;

    int bh_yv12 = ((h * 3 / 2) + 63) & ~63;
    int vis_sz[2] = { w, h };
    int buf_sz[2] = { w, bh_yv12 };
    int dec_fmt = SCR_FMT_YV12;
    int dec_usage = 0x480;

    g_scr.set_win_iv(ctx->decode_win, SCR_PROP_SIZE, vis_sz);
    g_scr.set_win_iv(ctx->decode_win, SCR_PROP_BUF_SIZE, buf_sz);
    g_scr.set_win_iv(ctx->decode_win, SCR_PROP_FORMAT, &dec_fmt);
    g_scr.set_win_iv(ctx->decode_win, SCR_PROP_USAGE, &dec_usage);

    do { rc = g_scr.create_wbufs(ctx->decode_win, nsurf); } while (rc < 0 && errno == EINTR);
    if (rc != 0) {
        teardown_decode_surfaces(ctx);
        return -1;
    }
    g_scr.get_win_pv(ctx->decode_win, SCR_PROP_REND_BUFS, (void **)ctx->decode_bufs);

    int ok = 0;
    for (int i = 0; i < nsurf; i++) {
        if (g_nv.SiblingCreate(ctx->device, ctx->decode_bufs[i], &ctx->decode_siblings[i]) == 0 &&
            ctx->decode_siblings[i]) {
            ok++;
        } else {
            ctx->decode_siblings[i] = NULL;
        }
        ctx->surf_refcount[i] = 0;
    }
    if (ok < 4) {
        teardown_decode_surfaces(ctx);
        return -1;
    }

    for (int i = 0; i < ICCOA_NVDEC_POST_BUFS; i++) ctx->post_buf_dirty[i] = 1;
    ctx->num_surfaces = nsurf;
    ctx->dec_w = w;
    ctx->dec_h = h;
    ctx->decode_ready = 1;
    nv_log("decode_win YV12 READY %dx%d (surfs=%d/%d)", w, h, ok, nsurf);
    return 0;
}

/* Exact Tegra K1 gal::nvSetParamsH264 translation (real-car proven on P2878) */
static void translate_h264_pd(const void *parser_pd, void *nv_pic_info_out) {
    const uint8_t *pd = (const uint8_t *)parser_pd;
    uint8_t *pi = (uint8_t *)nv_pic_info_out;
    memset(pi, 0, 0x2e0);

    *(uint32_t *)(pi + 0)  = *(const uint32_t *)(pd + 200);
    *(uint32_t *)(pi + 4)  = *(const uint32_t *)(pd + 0xcc);
    *(uint32_t *)(pi + 8)  = *(const uint32_t *)(pd + 0x24);
    *(uint16_t *)(pi + 12) = *(const uint16_t *)(pd + 0x2c);
    *(uint16_t *)(pi + 14) = *(const uint16_t *)(pd + 0xc4);

    pi[0x10] = pd[0x0c]; pi[0x11] = pd[0x10]; pi[0x12] = pd[0x90];
    pi[0x13] = pd[0xbe]; pi[0x14] = pd[0xbf]; pi[0x15] = pd[0xac];
    pi[0x16] = pd[0xb0]; pi[0x17] = pd[0x88]; pi[0x18] = pd[0xbd];
    pi[0x19] = pd[0xc2]; pi[0x1a] = pd[0xc3]; pi[0x1b] = pd[0xb4];
    pi[0x1c] = pd[0xa4]; pi[0x1d] = pd[0xa8]; pi[0x1e] = pd[0x78];
    pi[0x1f] = pd[0x7c]; pi[0x20] = pd[0x80]; pi[0x21] = pd[0x84];
    pi[0x22] = pd[0x8c]; pi[0x23] = pd[0xc0]; pi[0x24] = pd[0xc1];
    pi[0x25] = pd[0xbc]; pi[0x26] = pd[0xb8]; pi[0x27] = pd[0xd2];
    pi[0x28] = pd[0xd3];

    *(uint32_t *)(pi + 0x2c) = *(const uint32_t *)(pd + 0xd8);
    *(uint32_t *)(pi + 0x30) = *(const uint32_t *)(pd + 0xdc);
    pi[0x34] = pd[0xd0];
    pi[0x35] = pd[0xd1];

    memcpy(pi + 0x36, pd + 0x6a8, 0x60);
    memcpy(pi + 0x96, pd + 0x708, 0x80);

    *(uint32_t *)(pi + 0x2d8) = *(const uint32_t *)(pd + 0x44);
    *(uint32_t *)(pi + 0x2dc) = *(const uint32_t *)(pd + 0x48);

    uint8_t *rpi = pi;
    const uint8_t *rpd = pd;
    for (int i = 0; i < 16; i++) {
        int32_t  ref_obj = *(const int32_t *)(rpd + 0xe8);
        uint32_t flags   = *(const uint32_t *)(rpd + 0xfc);

        *(uint16_t *)(rpi + 0x4c * 4) = (uint16_t)*(const uint32_t *)(rpd + 0xec);
        *(uint32_t *)(rpi + 0x47 * 4) = *(const uint32_t *)(rpd + 0xf0);
        *(uint32_t *)(rpi + 0x4a * 4) = *(const uint32_t *)(rpd + 0x100);
        *(uint32_t *)(rpi + 0x48 * 4) = flags & 1u;
        *(uint32_t *)(rpi + 0x49 * 4) = (flags << 30) >> 31;
        *(uint32_t *)(rpi + 0x4b * 4) = *(const uint32_t *)(rpd + 0x104);

        int32_t ref_handle = 0;
        if (ref_obj != 0) ref_handle = *(const int32_t *)(ref_obj + 8);
        *(uint32_t *)(rpi + 0x46 * 4) = (uint32_t)ref_handle;

        rpi += 7 * 4;
        rpd += 0x20;
    }
}

static void pause_render_thread(iccoa_nvdec_t *ctx) {
    if (!ctx->locks_init || !ctx->render_started) return;
    pthread_mutex_lock(&ctx->pipe_mu);
    ctx->render_pause_req = 1;
    pthread_cond_broadcast(&ctx->render_cv);
    while (!ctx->render_paused && !ctx->render_stop) {
        pthread_cond_wait(&ctx->pause_cv, &ctx->pipe_mu);
    }
    pthread_mutex_unlock(&ctx->pipe_mu);
}

static void resume_render_thread(iccoa_nvdec_t *ctx) {
    if (!ctx->locks_init || !ctx->render_started) return;
    pthread_mutex_lock(&ctx->pipe_mu);
    ctx->render_pause_req = 0;
    pthread_cond_broadcast(&ctx->render_cv);
    pthread_mutex_unlock(&ctx->pipe_mu);
}

static void drain_render_queue_locked(iccoa_nvdec_t *ctx) {
    while (ctx->q_count > 0) {
        int drop_idx = ctx->q_didx[ctx->q_head];
        ctx->q_head = (ctx->q_head + 1) % ICCOA_NVDEC_RENDER_Q_CAP;
        ctx->q_count--;
        if (drop_idx >= 0 && drop_idx < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[drop_idx] > 0) {
            ctx->surf_refcount[drop_idx]--;
        }
    }
    ctx->q_head = 0;
}

static void set_last_disp_locked(iccoa_nvdec_t *ctx, int didx) {
    if (ctx->last_disp_didx == didx) return;
    int old = ctx->last_disp_didx;
    ctx->last_disp_didx = didx;
    if (didx >= 0 && didx < ICCOA_NVDEC_MAX_SURFS) {
        ctx->surf_refcount[didx]++;
    }
    if (old >= 0 && old < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[old] > 0) {
        ctx->surf_refcount[old]--;
    }
}

static void stop_render_thread(iccoa_nvdec_t *ctx) {
    if (!ctx->locks_init || !ctx->render_started) return;
    pthread_mutex_lock(&ctx->pipe_mu);
    ctx->render_stop = 1;
    ctx->render_pause_req = 0;
    pthread_cond_broadcast(&ctx->render_cv);
    pthread_mutex_unlock(&ctx->pipe_mu);
    pthread_join(ctx->render_th, NULL);
    ctx->render_started = 0;
    ctx->render_paused = 0;
    ctx->q_head = 0;
    ctx->q_count = 0;
    ctx->prev_didx = -1;
}

static int cb_begin_sequence(void *user, int *si) {
    (void)user;
    iccoa_nvdec_t *ctx = g_active_ctx;
    if (!ctx || !si) return 0;
    int w = si[10], h = si[0xb], dpb = si[5];
    int bs_size = si[0x16];
    if (w < 16 || h < 16 || w > 4096 || h > 4096) return 0;
    if (bs_size < 0x100000) bs_size = 0x180000;
    /* v1.5 P1-2 (aligned with proven sc_nvdec.c): reserve dpb+7 (min 9) so 2-slot FIFO +
     * active VIC + prev_didx + pinned last_disp_didx never starve VDE! */
    int nbuf = dpb + 7;
    if (nbuf < 9) nbuf = 9;
    if (nbuf > ICCOA_NVDEC_MAX_SURFS) nbuf = ICCOA_NVDEC_MAX_SURFS;

    if (ctx->post_ready && ctx->decode_ready && ctx->decoder &&
        ctx->dec_w == w && ctx->dec_h == h && ctx->num_surfaces >= nbuf) {
        return nbuf;
    }

    nv_log("BeginSequence %dx%d dpb=%d nbuf=%d", w, h, dpb, nbuf);
    pause_render_thread(ctx);
    pthread_mutex_lock(&ctx->scr_mu);

    int ok = 1;
    if (!ctx->post_ready && setup_post_window(ctx) != 0) ok = 0;
    if (ok && setup_decode_surfaces(ctx, w, h, nbuf) != 0) {
        nv_log("ERR setup_decode_surfaces(%dx%d nbuf=%d) failed", w, h, nbuf);
        ok = 0;
    }

    if (ok && !ctx->decoder) {
        ctx->decoder = g_nv.DecoderCreate(0, (uint32_t)w, (uint32_t)h,
                                          (uint32_t)dpb, (uint32_t)bs_size, (uint32_t)nbuf, 0);
        if (!ctx->decoder) {
            nv_log("ERR NvMediaVideoDecoderCreateEx(%dx%d dpb=%d bs=%d nbuf=%d) failed",
                   w, h, dpb, bs_size, nbuf);
            ok = 0;
        } else {
            if (g_nv.DecoderSetAttr) {
                int dpb_val = dpb;
                g_nv.DecoderSetAttr(ctx->decoder, 1, &dpb_val);
            }
            nv_log("HW H.264 decoder created OK (%dx%d dpb=%d nbuf=%d)", w, h, dpb, nbuf);
        }
    }

    pthread_mutex_unlock(&ctx->scr_mu);
    resume_render_thread(ctx);
    return ok ? nbuf : 0;
}

static int cb_alloc_picture(void *user, void **pic_buf) {
    (void)user;
    iccoa_nvdec_t *ctx = g_active_ctx;
    if (!ctx || !pic_buf || ctx->num_surfaces <= 0) return 0;
    pthread_mutex_lock(&ctx->pipe_mu);
    for (int k = 0; k < ctx->num_surfaces; k++) {
        int i = (ctx->rr_next + k) % ctx->num_surfaces;
        if (ctx->surf_refcount[i] == 0 && ctx->decode_siblings[i]) {
            ctx->rr_next = (i + 1) % ctx->num_surfaces;
            g_pic_bufs[i][0] = i;
            g_pic_bufs[i][1] = 0;
            g_pic_bufs[i][2] = (int)(uintptr_t)ctx->decode_siblings[i];
            g_pic_bufs[i][3] = 0;
            g_pic_bufs[i][4] = 1;
            g_pic_bufs[i][5] = ctx->frame_counter;
            ctx->surf_refcount[i] = 1;
            *pic_buf = &g_pic_bufs[i][0];
            pthread_mutex_unlock(&ctx->pipe_mu);
            return 1;
        }
    }
    ctx->alloc_starve_cnt++;
    uint64_t sc = ctx->alloc_starve_cnt;
    pthread_mutex_unlock(&ctx->pipe_mu);
    if (sc <= 5u || (sc % 100u) == 0u) {
        nv_log("WARN AllocPictureBuffer starved (num=%d count=%llu)",
               ctx->num_surfaces, (unsigned long long)sc);
    }
    return 0;
}

static int cb_release(void *user, void *pic) {
    (void)user;
    iccoa_nvdec_t *ctx = g_active_ctx;
    if (!ctx || !pic) return 1;
    int *p = (int *)pic;
    int idx = p[0];
    if (idx >= 0 && idx < ICCOA_NVDEC_MAX_SURFS) {
        pthread_mutex_lock(&ctx->pipe_mu);
        if (ctx->surf_refcount[idx] > 0) ctx->surf_refcount[idx]--;
        if (p[4] > 0) p[4]--;
        pthread_mutex_unlock(&ctx->pipe_mu);
    }
    return 1;
}

static int cb_addref(void *user, void *pic) {
    (void)user;
    iccoa_nvdec_t *ctx = g_active_ctx;
    if (!ctx || !pic) return 1;
    int *p = (int *)pic;
    int idx = p[0];
    if (idx >= 0 && idx < ICCOA_NVDEC_MAX_SURFS) {
        pthread_mutex_lock(&ctx->pipe_mu);
        p[4]++;
        ctx->surf_refcount[idx]++;
        pthread_mutex_unlock(&ctx->pipe_mu);
    }
    return 1;
}

static int cb_decode_picture(void *user, void *pic_info) {
    (void)user;
    iccoa_nvdec_t *ctx = g_active_ctx;
    if (!ctx || !pic_info || !ctx->decoder || !g_nv.DecoderRender) return 1;
    int *pi = (int *)pic_info;
    int *curr_pic = (int *)(uintptr_t)pi[2];
    if (!curr_pic) return 1;
    void *target_surface = (void *)(uintptr_t)curr_pic[2];
    if (!target_surface) return 1;

    ctx->frame_counter++;
    curr_pic[5] = ctx->frame_counter;

    static struct {
        void    *pBitstreamData;
        uint32_t nBitstreamDataLen;
        uint32_t pad[6];
    } bs_desc __attribute__((aligned(8)));
    bs_desc.pBitstreamData    = (void *)(uintptr_t)pi[14];
    bs_desc.nBitstreamDataLen = (uint32_t)pi[13];

    static uint8_t nv_pi[1024] __attribute__((aligned(8)));
    translate_h264_pd(pic_info, nv_pi);

    int drc = g_nv.DecoderRender(ctx->decoder, target_surface, nv_pi, 1, &bs_desc);
    if (drc != 0) {
        ctx->decode_err_cnt++;
        if (ctx->decode_err_cnt <= 10u || (ctx->decode_err_cnt % 100u) == 0u) {
            nv_log("WARN NvMediaVideoDecoderRender failed rc=%d (frame=%d errs=%llu)",
                   drc, ctx->frame_counter, (unsigned long long)ctx->decode_err_cnt);
        }
    }
    ctx->frames_decoded++;
    return 1;
}

static int render_decode_buf_to_post(iccoa_nvdec_t *ctx, int didx, int count_frame, int wait_idle) {
    if (!ctx->post_ready || !ctx->decode_ready) return -1;
    if (didx < 0 || didx >= ctx->num_surfaces || !ctx->decode_bufs[didx]) return -1;

    int pidx = ctx->post_buf_idx;
    ctx->post_buf_idx = (pidx + 1) % ICCOA_NVDEC_POST_BUFS;

    if (ctx->re_clear_post) {
        ctx->re_clear_post = 0;
        for (int i = 0; i < ICCOA_NVDEC_POST_BUFS; i++) ctx->post_buf_dirty[i] = 1;
    }
    if (ctx->post_buf_dirty[pidx]) {
        ctx->post_buf_dirty[pidx] = 0;
        (void)clear_post_buf_black(ctx, ctx->post_bufs[pidx]);
        flush_blits_idle(ctx);
    }

    int bw = ctx->win_w;
    int bh = ctx->win_h;
    int bh_even = bh & ~1;

    int sx = 0, sy = 0;
    int sw = ctx->dec_w & ~1;
    int sh = ctx->dec_h & ~1;

    int cb = ctx->crop_bottom & ~1;
    if (cb > 0 && cb < sh - 64) {
        sh = (sh - cb) & ~1;
    }

    int dx = 0, dy = 0, dw = bw, dh = bh_even;
    if (ctx->fill_mode == ICCOA_FILL_LETTER) {
        double src_ar = (double)sw / (double)sh;
        double dst_ar = (double)bw / (double)bh_even;
        double diff = src_ar - dst_ar;
        if (diff < 0.0) diff = -diff;
        /* 1664/736 (2.2609) vs 1672/748 (2.2353) differs by 0.0256 -> fill 1:1 edge-to-edge (<0.03) */
        if (diff > 0.03) {
            if (src_ar > dst_ar) {
                dw = bw;
                dh = ((int)((double)bw / src_ar)) & ~1;
                if (dh < 2) dh = 2;
                if (dh > bh_even) dh = bh_even;
                dy = ((bh - dh) / 2) & ~1;
            } else {
                dh = bh_even;
                dw = ((int)((double)dh * src_ar)) & ~1;
                if (dw < 2) dw = 2;
                if (dw > bw) dw = bw;
                dx = ((bw - dw) / 2) & ~1;
            }
        }
    }

    if (sx + sw > ctx->dec_w) sw = (ctx->dec_w - sx) & ~1;
    if (sy + sh > ctx->dec_h) sh = (ctx->dec_h - sy) & ~1;
    if (dx + dw > bw) dw = (bw - dx) & ~1;
    if (dy + dh > bh) dh = (bh - dy) & ~1;

    ctx->dst_x = dx; ctx->dst_y = dy; ctx->dst_w = dw; ctx->dst_h = dh;

    int blit_attribs[] = {
        SCR_BLIT_SRC_X, sx, SCR_BLIT_SRC_Y, sy,
        SCR_BLIT_SRC_W, sw, SCR_BLIT_SRC_H, sh,
        SCR_BLIT_DST_X, dx, SCR_BLIT_DST_Y, dy,
        SCR_BLIT_DST_W, dw, SCR_BLIT_DST_H, dh,
        SCR_BLIT_END
    };

    int brc = g_scr.blit(ctx->scr_ctx, ctx->post_bufs[pidx], ctx->decode_bufs[didx], blit_attribs);
    int frc = 0;
    if (brc == 0) {
        int flush_flags = wait_idle ? SCR_WAIT_IDLE : 0;
        if (g_scr.flush_blits) frc = g_scr.flush_blits(ctx->scr_ctx, flush_flags);
        else                   frc = g_scr.flush_ctx(ctx->scr_ctx, flush_flags);
    }
    if (brc != 0 || frc != 0) {
        ctx->blit_errors++;
        if (ctx->blit_errors <= 5u || (ctx->blit_errors % 100u) == 0u) {
            nv_log("ERR VIC blit/flush failed brc=%d frc=%d errno=%d (errs=%llu src=%dx%d dst=%d,%d,%dx%d)",
                   brc, frc, errno, (unsigned long long)ctx->blit_errors,
                   sw, sh, dx, dy, dw, dh);
        }
        return -1;
    }

    int dirty[4] = { 0, 0, bw, bh };
    g_scr.post_win(ctx->post_win, ctx->post_bufs[pidx], 1, dirty, 0);
    g_scr.flush_ctx(ctx->scr_ctx, 0);
    ctx->last_posted_pidx = pidx;
    ctx->last_post_ms = nv_now_ms();
    if (count_frame) {
        ctx->frames_displayed++;
        if (ctx->frames_displayed <= 3u) {
            nv_log("DISPLAYED frame #%llu (%dx%d -> dst=%d,%d,%dx%d cid=%d)",
                   (unsigned long long)ctx->frames_displayed,
                   sw, sh, dx, dy, dw, dh, ctx->cid);
        }
    }
    return 0;
}

static void *render_thread_main(void *arg) {
    iccoa_nvdec_t *ctx = (iccoa_nvdec_t *)arg;
    pthread_mutex_lock(&ctx->pipe_mu);
    for (;;) {
        if (ctx->render_pause_req && !ctx->render_stop) {
            drain_render_queue_locked(ctx);
            set_last_disp_locked(ctx, -1);
            int drop_prev = ctx->prev_didx;
            ctx->prev_didx = -1;
            if (drop_prev >= 0) {
                pthread_mutex_unlock(&ctx->pipe_mu);
                pthread_mutex_lock(&ctx->scr_mu);
                if (ctx->scr_ctx) flush_blits_idle(ctx);
                pthread_mutex_unlock(&ctx->scr_mu);
                pthread_mutex_lock(&ctx->pipe_mu);
                if (drop_prev < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[drop_prev] > 0) {
                    ctx->surf_refcount[drop_prev]--;
                }
                drain_render_queue_locked(ctx);
            }
            ctx->render_paused = 1;
            pthread_cond_broadcast(&ctx->pause_cv);
            while (ctx->render_pause_req && !ctx->render_stop) {
                pthread_cond_wait(&ctx->render_cv, &ctx->pipe_mu);
            }
            ctx->render_paused = 0;
            pthread_cond_broadcast(&ctx->pause_cv);
            continue;
        }
        if (ctx->render_stop) {
            drain_render_queue_locked(ctx);
            set_last_disp_locked(ctx, -1);
            int drop_prev = ctx->prev_didx;
            ctx->prev_didx = -1;
            if (drop_prev >= 0) {
                pthread_mutex_unlock(&ctx->pipe_mu);
                pthread_mutex_lock(&ctx->scr_mu);
                if (ctx->scr_ctx) flush_blits_idle(ctx);
                pthread_mutex_unlock(&ctx->scr_mu);
                pthread_mutex_lock(&ctx->pipe_mu);
                if (drop_prev < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[drop_prev] > 0) {
                    ctx->surf_refcount[drop_prev]--;
                }
                drain_render_queue_locked(ctx);
            }
            break;
        }

        int didx = -1;
        int repost_idx = -1;
        int do_vis = ctx->render_vis_dirty;
        int do_repost = ctx->render_crop_dirty;
        if (ctx->q_count > 0) {
            didx = ctx->q_didx[ctx->q_head];
            ctx->q_head = (ctx->q_head + 1) % ICCOA_NVDEC_RENDER_Q_CAP;
            ctx->q_count--;
            if (ctx->q_count == 0) ctx->q_head = 0;
        } else if (do_repost && !ctx->hidden && ctx->last_disp_didx >= 0 &&
                   ctx->last_disp_didx < ctx->num_surfaces && ctx->decode_bufs[ctx->last_disp_didx]) {
            repost_idx = ctx->last_disp_didx;
            ctx->surf_refcount[repost_idx]++;
        }
        ctx->render_vis_dirty = 0;
        ctx->render_crop_dirty = 0;

        if (didx < 0 && repost_idx < 0 && !do_vis) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 250000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += 1;
                ts.tv_nsec -= 1000000000L;
            }
            (void)pthread_cond_timedwait(&ctx->render_cv, &ctx->pipe_mu, &ts);
            if (ctx->q_count == 0 && !ctx->render_vis_dirty && !ctx->render_crop_dirty &&
                !ctx->render_pause_req && !ctx->render_stop) {
                int drop_prev = ctx->prev_didx;
                ctx->prev_didx = -1;
                int hidden_now = ctx->hidden ? 1 : 0;
                pthread_mutex_unlock(&ctx->pipe_mu);
                pthread_mutex_lock(&ctx->scr_mu);
                if (drop_prev >= 0 && ctx->scr_ctx) {
                    flush_blits_idle(ctx);
                }
                if (!hidden_now) {
                    uint64_t now = nv_now_ms();
                    if (!ctx->hidden && ctx->post_ready && ctx->last_posted_pidx >= 0 &&
                        (now - ctx->last_post_ms >= 250ULL)) {
                        int dirty[4] = { 0, 0, ctx->win_w, ctx->win_h };
                        g_scr.post_win(ctx->post_win, ctx->post_bufs[ctx->last_posted_pidx], 1, dirty, 0);
                        g_scr.flush_ctx(ctx->scr_ctx, 0);
                        ctx->last_post_ms = now;
                    }
                }
                pthread_mutex_unlock(&ctx->scr_mu);
                pthread_mutex_lock(&ctx->pipe_mu);
                if (drop_prev >= 0 && drop_prev < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[drop_prev] > 0) {
                    ctx->surf_refcount[drop_prev]--;
                }
            }
            continue;
        }

        void *yuv_surf = (didx >= 0 && didx < ctx->num_surfaces) ? ctx->decode_siblings[didx] : NULL;
        pthread_mutex_unlock(&ctx->pipe_mu);

        pthread_mutex_lock(&ctx->scr_mu);
        sync_visibility(ctx);
        if (ctx->pending_show_retry && !ctx->hidden) {
            ctx->pending_show_retry = 0;
            (void)apply_center_layout(ctx, 0);
        }
        pthread_mutex_unlock(&ctx->scr_mu);

        int blitted_async = 0;
        if (didx >= 0 && !ctx->hidden) {
            if (yuv_surf && g_nv.SurfaceWait) g_nv.SurfaceWait(yuv_surf, 0);
            pthread_mutex_lock(&ctx->scr_mu);
            if (!ctx->hidden && ctx->post_ready && ctx->decode_ready) {
                if (render_decode_buf_to_post(ctx, didx, 1, 0) == 0) {
                    blitted_async = 1;
                }
            }
            pthread_mutex_unlock(&ctx->scr_mu);
        } else if (repost_idx >= 0 && !ctx->hidden) {
            pthread_mutex_lock(&ctx->scr_mu);
            if (!ctx->hidden && ctx->post_ready && ctx->decode_ready) {
                (void)render_decode_buf_to_post(ctx, repost_idx, 0, 1);
            }
            pthread_mutex_unlock(&ctx->scr_mu);
        }

        pthread_mutex_lock(&ctx->pipe_mu);
        if (blitted_async) {
            int old_prev = ctx->prev_didx;
            ctx->prev_didx = didx;
            if (old_prev >= 0 && old_prev < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[old_prev] > 0) {
                ctx->surf_refcount[old_prev]--;
            }
        } else {
            if (didx >= 0 && didx < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[didx] > 0) {
                ctx->surf_refcount[didx]--;
            }
            if (ctx->hidden) {
                drain_render_queue_locked(ctx);
                int drop_prev = ctx->prev_didx;
                ctx->prev_didx = -1;
                if (drop_prev >= 0) {
                    pthread_mutex_unlock(&ctx->pipe_mu);
                    pthread_mutex_lock(&ctx->scr_mu);
                    if (ctx->scr_ctx) flush_blits_idle(ctx);
                    pthread_mutex_unlock(&ctx->scr_mu);
                    pthread_mutex_lock(&ctx->pipe_mu);
                    if (drop_prev < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[drop_prev] > 0) {
                        ctx->surf_refcount[drop_prev]--;
                    }
                }
            }
        }
        if (repost_idx >= 0 && repost_idx < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[repost_idx] > 0) {
            ctx->surf_refcount[repost_idx]--;
        }
    }
    pthread_mutex_unlock(&ctx->pipe_mu);
    return NULL;
}

static int cb_display_picture(void *user, void *disp_info) {
    (void)user;
    iccoa_nvdec_t *ctx = g_active_ctx;
    if (!ctx || !disp_info || !ctx->post_ready || !ctx->decode_ready) return 1;
    int *di = (int *)disp_info;
    void *yuv_surface = (void *)(uintptr_t)di[2];
    if (!yuv_surface) return 1;

    int didx = -1;
    for (int i = 0; i < ctx->num_surfaces; i++) {
        if (ctx->decode_siblings[i] == yuv_surface) { didx = i; break; }
    }
    if (didx < 0 || !ctx->decode_bufs[didx]) return 1;

    if (ctx->render_started) {
        pthread_mutex_lock(&ctx->pipe_mu);
        set_last_disp_locked(ctx, didx);
        if (!ctx->hidden) {
            ctx->surf_refcount[didx]++;
            if (ctx->q_count >= ICCOA_NVDEC_RENDER_Q_CAP) {
                int old_idx = ctx->q_didx[ctx->q_head];
                ctx->q_head = (ctx->q_head + 1) % ICCOA_NVDEC_RENDER_Q_CAP;
                ctx->q_count--;
                if (old_idx >= 0 && old_idx < ICCOA_NVDEC_MAX_SURFS && ctx->surf_refcount[old_idx] > 0) {
                    ctx->surf_refcount[old_idx]--;
                }
                ctx->frames_dropped++;
            }
            int tail = (ctx->q_head + ctx->q_count) % ICCOA_NVDEC_RENDER_Q_CAP;
            ctx->q_didx[tail] = didx;
            ctx->q_count++;
            pthread_cond_signal(&ctx->render_cv);
        }
        pthread_mutex_unlock(&ctx->pipe_mu);
        return 1;
    }

    if (g_nv.SurfaceWait) g_nv.SurfaceWait(yuv_surface, 0);
    ctx->last_disp_didx = didx;
    pthread_mutex_lock(&ctx->scr_mu);
    sync_visibility(ctx);
    if (!ctx->hidden) {
        if (ctx->pending_show_retry) {
            ctx->pending_show_retry = 0;
            (void)apply_center_layout(ctx, 0);
        }
        (void)render_decode_buf_to_post(ctx, didx, 1, 1);
    }
    pthread_mutex_unlock(&ctx->scr_mu);
    return 1;
}

static int cb_stub(void *user, void *p) { (void)user; (void)p; return 0; }

static int create_nv_pipeline(iccoa_nvdec_t *ctx) {
    if (load_libs() != 0) return -1;
    g_active_ctx = ctx;
    if (!ctx->device) {
        ctx->device = g_nv.DeviceCreate();
        if (!ctx->device) {
            nv_log("ERR NvMediaDeviceCreate failed");
            return -1;
        }
    }
    if (setup_post_window(ctx) != 0) return -1;

    memset(g_fake_renderer, 0, sizeof(g_fake_renderer));
    void **cbs = (void **)(g_fake_renderer + 0x28);
    cbs[0] = (void *)cb_begin_sequence;
    cbs[1] = (void *)cb_decode_picture;
    cbs[2] = (void *)cb_display_picture;
    cbs[3] = (void *)cb_stub;
    cbs[4] = (void *)cb_alloc_picture;
    cbs[5] = (void *)cb_release;
    cbs[6] = (void *)cb_addref;
    for (int i = 7; i < 15; i++) cbs[i] = (void *)cb_stub;
    *(void **)(g_fake_renderer + 0xD0) = ctx->device;

    uint32_t params[6] = { 0 };
    params[0] = (uint32_t)(uintptr_t)(g_fake_renderer + 0x28);
    params[1] = (uint32_t)(uintptr_t)g_fake_renderer;
    params[4] = 4; /* H.264 */

    ctx->parser = g_nv.ParserCreate(params);
    if (!ctx->parser) {
        nv_log("ERR video_parser_create(H.264) failed");
        return -1;
    }
    float fps = (ctx->target_fps >= 15 && ctx->target_fps <= 120) ? (float)ctx->target_fps : 60.0f;
    if (g_nv.ParserSetAttr) g_nv.ParserSetAttr(ctx->parser, 9, 4, &fps);

    ctx->render_stop = 0;
    ctx->render_pause_req = 0;
    ctx->render_paused = 0;
    ctx->render_vis_dirty = 0;
    ctx->render_crop_dirty = 0;
    ctx->q_head = 0;
    ctx->q_count = 0;
    ctx->prev_didx = -1;
    pthread_attr_t rattr;
    pthread_attr_init(&rattr);
    pthread_attr_setstacksize(&rattr, 262144);
    if (pthread_create(&ctx->render_th, &rattr, render_thread_main, ctx) == 0) {
        ctx->render_started = 1;
    }
    pthread_attr_destroy(&rattr);
    nv_log("NVDEC pipeline ready (cid=%d mode=%s win=%d,%d %dx%d fps=%d render_th=%d)",
           ctx->cid,
           (ctx->render_mode == ICCOA_RENDER_NATIVE59) ? "native59" : "legacy37",
           ctx->win_x, ctx->win_y, ctx->win_w, ctx->win_h, ctx->target_fps, ctx->render_started);
    return 0;
}

static void destroy_nv_pipeline(iccoa_nvdec_t *ctx) {
    stop_render_thread(ctx);
    pthread_mutex_lock(&ctx->scr_mu);
    /* v1.5 P0 FIX: Clear post_ready/decode_ready BEFORE ParserFlush/ParserDestroy so any
     * synchronous cb_display_picture() callback returns early at L1425 instead of deadlocking
     * on non-recursive scr_mu when render_started==0! */
    ctx->post_ready = 0;
    ctx->decode_ready = 0;
    if (ctx->parser) {
        if (g_nv.ParserFlush) g_nv.ParserFlush(ctx->parser);
        if (g_nv.ParserDestroy) g_nv.ParserDestroy(ctx->parser);
        ctx->parser = NULL;
    }
    teardown_decode_surfaces(ctx);
    if (ctx->black_pix && g_scr.destroy_pix) {
        g_scr.destroy_pix(ctx->black_pix);
        ctx->black_pix = NULL;
        ctx->black_buf = NULL;
    }
    if (ctx->post_win && g_scr.destroy_win) {
        g_scr.destroy_win(ctx->post_win);
        ctx->post_win = NULL;
    }
    ctx->post_ready = 0;
    ctx->last_posted_pidx = -1;
    if (ctx->scr_ctx && g_scr.destroy_ctx) {
        g_scr.flush_ctx(ctx->scr_ctx, 0);
        g_scr.destroy_ctx(ctx->scr_ctx);
        ctx->scr_ctx = NULL;
    }
    if (ctx->device && g_nv.DeviceDestroy) {
        g_nv.DeviceDestroy(ctx->device);
        ctx->device = NULL;
    }
    if (g_active_ctx == ctx) g_active_ctx = NULL;
    pthread_mutex_unlock(&ctx->scr_mu);
}

static void parser_feed_raw_qnx(iccoa_nvdec_t *ctx, const uint8_t *data, size_t len) {
    if (!ctx->parser || !data || len == 0) return;
    uint32_t pd[9] = { 0 };
    pd[0] = (uint32_t)(uintptr_t)data;
    pd[1] = (uint32_t)len;
    (void)g_nv.ParserParse(ctx->parser, pd);
}

#endif /* ICCOA_NVDEC_QNX */

/* ---- Public API ---- */

iccoa_nvdec_t *iccoa_nvdec_create(const iccoa_nvdec_config_t *cfg) {
    iccoa_nvdec_t *ctx = (iccoa_nvdec_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    iccoa_nvdec_config_t def;
    memset(&def, 0, sizeof(def));
    def.win_x       = ICCOA_CENTER_WIN_X;
    def.win_y       = ICCOA_CENTER_WIN_Y;
    def.win_w       = ICCOA_CENTER_WIN_W;
    def.win_h       = ICCOA_CENTER_WIN_H;
    def.crop_bottom = 0;
    def.cid         = 0;
    def.target_fps  = 60;
    def.fill_mode   = ICCOA_FILL_LETTER;
    def.render_mode = ICCOA_RENDER_NATIVE59;

    const iccoa_nvdec_config_t *c = cfg ? cfg : &def;
    ctx->win_x       = (c->win_x >= 0) ? c->win_x : ICCOA_CENTER_WIN_X;
    ctx->win_y       = (c->win_y >= 0) ? c->win_y : ICCOA_CENTER_WIN_Y;
    ctx->win_w       = (c->win_w >= 200) ? (c->win_w & ~1) : ICCOA_CENTER_WIN_W;
    ctx->win_h       = (c->win_h >= 200) ? (c->win_h & ~1) : ICCOA_CENTER_WIN_H;
    ctx->crop_bottom = (c->crop_bottom >= 0 && c->crop_bottom <= 200) ? (c->crop_bottom & ~1) : 0;
    ctx->fill_mode   = c->fill_mode;
    ctx->render_mode = c->render_mode;
    ctx->target_fps  = (c->target_fps >= 15 && c->target_fps <= 120) ? c->target_fps : 60;
    ctx->dst_x = 0; ctx->dst_y = 0;
    ctx->dst_w = ctx->win_w; ctx->dst_h = ctx->win_h;
    ctx->cid = (c->cid > 0) ? c->cid :
               ((c->render_mode == ICCOA_RENDER_NATIVE59) ? ICCOA_CID_NATIVE_CARLIFE : ICCOA_CID_LEGACY_OVERLAY);
    ctx->last_disp_didx = -1;
    ctx->last_posted_pidx = -1;

#ifdef ICCOA_NVDEC_QNX
    pthread_mutex_init(&ctx->pipe_mu, NULL);
    pthread_mutex_init(&ctx->scr_mu, NULL);
    pthread_cond_init(&ctx->render_cv, NULL);
    pthread_cond_init(&ctx->pause_cv, NULL);
    ctx->locks_init = 1;
    ctx->prev_didx = -1;
#endif
    return ctx;
}

void iccoa_nvdec_destroy(iccoa_nvdec_t *ctx) {
    if (!ctx) return;
    iccoa_nvdec_release(ctx);
#ifdef ICCOA_NVDEC_QNX
    if (ctx->locks_init) {
        pthread_cond_destroy(&ctx->pause_cv);
        pthread_cond_destroy(&ctx->render_cv);
        pthread_mutex_destroy(&ctx->scr_mu);
        pthread_mutex_destroy(&ctx->pipe_mu);
        ctx->locks_init = 0;
    }
#endif
    free(ctx);
}

int iccoa_nvdec_claim(iccoa_nvdec_t *ctx) {
    if (!ctx) return -1;
    if (ctx->claimed) return 0;
#ifdef ICCOA_NVDEC_QNX
    char resp[128];
    if (nv_local_http_get(50423, "/stop?target=center", resp, sizeof(resp), 300) == 200) {
        nv_sleep_ms(120);
    }
    if (create_nv_pipeline(ctx) != 0) {
        restore_center_hmi(ctx);
        destroy_nv_pipeline(ctx);
        return -1;
    }
#endif
    ctx->claimed = 1;
    return 0;
}

void iccoa_nvdec_release(iccoa_nvdec_t *ctx) {
    if (!ctx || !ctx->claimed) return;
    ctx->claimed = 0;
    ctx->hidden = 0;
    ctx->hidden_applied = 0;
    ctx->dst_x = 0;
    ctx->dst_y = 0;
    ctx->dst_w = ctx->win_w;
    ctx->dst_h = ctx->win_h;
#ifdef ICCOA_NVDEC_QNX
    stop_render_thread(ctx);
    restore_center_hmi(ctx);
    destroy_nv_pipeline(ctx);
#endif
}

void iccoa_nvdec_emergency_restore(iccoa_nvdec_t *ctx) {
#ifdef ICCOA_NVDEC_QNX
    if (ctx && ctx->lvds1_shown) {
        restore_center_hmi(ctx);
    }
#else
    (void)ctx;
#endif
}

int iccoa_nvdec_switch_mode(iccoa_nvdec_t *ctx, int cid, iccoa_render_mode_t mode) {
    if (!ctx) return -1;
    int target_cid = (cid > 0) ? cid :
                     ((mode == ICCOA_RENDER_NATIVE59) ? ICCOA_CID_NATIVE_CARLIFE : ICCOA_CID_LEGACY_OVERLAY);
    if (ctx->render_mode == mode && ctx->cid == target_cid) return 0;

#ifdef ICCOA_NVDEC_QNX
    if (ctx->claimed && ctx->scr_ctx) {
        pause_render_thread(ctx);
        pthread_mutex_lock(&ctx->scr_mu);
        if (ctx->render_mode == ICCOA_RENDER_LEGACY37 && ctx->lvds1_shown) {
            restore_center_hmi(ctx);
        }
        if (ctx->post_win && g_scr.destroy_win) {
            g_scr.destroy_win(ctx->post_win);
            ctx->post_win = NULL;
        }
        ctx->post_ready = 0;
        ctx->last_posted_pidx = -1;
        ctx->lvds1_shown = 0;
        ctx->obs_valid = 0;
        if (g_scr.flush_ctx) (void)g_scr.flush_ctx(ctx->scr_ctx, 0);

        ctx->render_mode = mode;
        ctx->cid = target_cid;
        if (create_post_window_only(ctx) != 0) {
            pthread_mutex_unlock(&ctx->scr_mu);
            resume_render_thread(ctx);
            return -1;
        }
        if (!ctx->hidden && ctx->decode_ready && ctx->last_disp_didx >= 0) {
            (void)render_decode_buf_to_post(ctx, ctx->last_disp_didx, 0, 1);
        }
        pthread_mutex_unlock(&ctx->scr_mu);
        resume_render_thread(ctx);
    } else {
        ctx->render_mode = mode;
        ctx->cid = target_cid;
    }
#else
    ctx->render_mode = mode;
    ctx->cid = target_cid;
#endif
    return 0;
}

int iccoa_nvdec_feed_stream(iccoa_nvdec_t *ctx, const uint8_t *data, size_t len) {
    if (!ctx || !data || len == 0) return -1;
    if (!ctx->claimed) {
        if (iccoa_nvdec_claim(ctx) != 0) return -1;
    }

    scan_annexb_sps_pps(ctx, data, len);
    ctx->stream_calls++;
    ctx->bytes_fed += (uint64_t)len;

#ifdef ICCOA_NVDEC_QNX
    parser_feed_raw_qnx(ctx, data, len);
#endif
    iccoa_nvdec_tick(ctx);
    return 0;
}

int iccoa_nvdec_flush_aud(iccoa_nvdec_t *ctx) {
    if (!ctx) return -1;
    if (!ctx->claimed) {
        if (iccoa_nvdec_claim(ctx) != 0) return -1;
    }

    finalize_nal_capture(ctx);
    ctx->nal_zero_run = 0u;
    ctx->aud_flushes++;
    ctx->bytes_fed += 6ULL;

#ifdef ICCOA_NVDEC_QNX
    parser_feed_raw_qnx(ctx, k_nvdec_h264_aud, sizeof(k_nvdec_h264_aud));
#else
    /* Host mock: count one decoded/displayed frame per flushed access unit */
    ctx->frames_decoded++;
    if (!ctx->hidden) ctx->frames_displayed++;
#endif
    return 0;
}

int iccoa_nvdec_reinject_sps_pps(iccoa_nvdec_t *ctx) {
    if (!ctx || ctx->cached_sps_len == 0 || ctx->cached_pps_len == 0) return -1;
    uint8_t buf[ICCOA_NVDEC_MAX_SPS_LEN + ICCOA_NVDEC_MAX_PPS_LEN + 8u];
    size_t off = 0;
    memcpy(buf + off, k_nvdec_start4, 4u); off += 4u;
    memcpy(buf + off, ctx->cached_sps, ctx->cached_sps_len); off += ctx->cached_sps_len;
    memcpy(buf + off, k_nvdec_start4, 4u); off += 4u;
    memcpy(buf + off, ctx->cached_pps, ctx->cached_pps_len); off += ctx->cached_pps_len;

    ctx->bytes_fed += (uint64_t)off;
#ifdef ICCOA_NVDEC_QNX
    parser_feed_raw_qnx(ctx, buf, off);
#endif
    return 0;
}

size_t iccoa_nvdec_get_cached_sps(const iccoa_nvdec_t *ctx, uint8_t *out, size_t cap) {
    if (!ctx || ctx->cached_sps_len == 0) return 0;
    if (out && cap > 0) {
        size_t cp = (ctx->cached_sps_len < cap) ? ctx->cached_sps_len : cap;
        memcpy(out, ctx->cached_sps, cp);
    }
    return ctx->cached_sps_len;
}

size_t iccoa_nvdec_get_cached_pps(const iccoa_nvdec_t *ctx, uint8_t *out, size_t cap) {
    if (!ctx || ctx->cached_pps_len == 0) return 0;
    if (out && cap > 0) {
        size_t cp = (ctx->cached_pps_len < cap) ? ctx->cached_pps_len : cap;
        memcpy(out, ctx->cached_pps, cp);
    }
    return ctx->cached_pps_len;
}

void iccoa_nvdec_tick(iccoa_nvdec_t *ctx) {
    if (!ctx || !ctx->claimed) return;
#ifdef ICCOA_NVDEC_QNX
    if (!ctx->render_started) {
        pthread_mutex_lock(&ctx->scr_mu);
        sync_visibility(ctx);
        if (ctx->pending_show_retry && !ctx->hidden) {
            ctx->pending_show_retry = 0;
            (void)apply_center_layout(ctx, 0);
        }
        if (ctx->re_clear_post && !ctx->hidden && ctx->post_ready && ctx->decode_ready && ctx->last_disp_didx >= 0) {
            (void)render_decode_buf_to_post(ctx, ctx->last_disp_didx, 0, 1);
        }
        pthread_mutex_unlock(&ctx->scr_mu);
    }
#else
    ctx->hidden_applied = ctx->hidden ? 1 : 0;
#endif
}

void iccoa_nvdec_set_hidden(iccoa_nvdec_t *ctx, int hidden) {
    if (!ctx) return;
    int nh = hidden ? 1 : 0;
    if (ctx->hidden != nh) {
        ctx->hidden = nh;
#ifdef ICCOA_NVDEC_QNX
        if (ctx->locks_init) {
            pthread_mutex_lock(&ctx->pipe_mu);
            ctx->render_vis_dirty = 1;
            pthread_cond_signal(&ctx->render_cv);
            pthread_mutex_unlock(&ctx->pipe_mu);
        }
#else
        ctx->hidden_applied = nh;
#endif
    }
}

int iccoa_nvdec_is_hidden(const iccoa_nvdec_t *ctx) {
    return (ctx && ctx->hidden) ? 1 : 0;
}

void iccoa_nvdec_set_crop_bottom(iccoa_nvdec_t *ctx, int crop_px) {
    if (!ctx) return;
    if (crop_px < 0) crop_px = 0;
    if (crop_px > 200) crop_px = 200;
    crop_px &= ~1;
    if (ctx->crop_bottom != crop_px) {
        ctx->crop_bottom = crop_px;
        ctx->re_clear_post = 1;
#ifdef ICCOA_NVDEC_QNX
        if (ctx->locks_init) {
            pthread_mutex_lock(&ctx->pipe_mu);
            ctx->render_crop_dirty = 1;
            pthread_cond_signal(&ctx->render_cv);
            pthread_mutex_unlock(&ctx->pipe_mu);
        }
#endif
    }
}

void iccoa_nvdec_set_fill_mode(iccoa_nvdec_t *ctx, iccoa_fill_mode_t fill) {
    if (!ctx) return;
    if (ctx->fill_mode != fill) {
        ctx->fill_mode = fill;
        ctx->re_clear_post = 1;
#ifdef ICCOA_NVDEC_QNX
        if (ctx->locks_init) {
            pthread_mutex_lock(&ctx->pipe_mu);
            ctx->render_crop_dirty = 1;
            pthread_cond_signal(&ctx->render_cv);
            pthread_mutex_unlock(&ctx->pipe_mu);
        }
#endif
    }
}

void iccoa_nvdec_set_target_fps(iccoa_nvdec_t *ctx, int fps) {
    if (!ctx) return;
    if (fps < 15) fps = 15;
    if (fps > 120) fps = 120;
    ctx->target_fps = fps;
}

bool iccoa_nvdec_get_dst_rect(const iccoa_nvdec_t *ctx, int *x, int *y, int *w, int *h) {
    if (!ctx || !ctx->claimed) return false;
    int dx = ctx->dst_x;
    int dy = ctx->dst_y;
    int dw = ctx->dst_w;
    int dh = ctx->dst_h;
    if (dw <= 0 || dh <= 0) return false;
    if (x) *x = dx;
    if (y) *y = dy;
    if (w) *w = dw;
    if (h) *h = dh;
    return true;
}

void iccoa_nvdec_get_stats(const iccoa_nvdec_t *ctx, iccoa_nvdec_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!ctx) return;
    out->stream_calls     = ctx->stream_calls;
    out->bytes_fed        = ctx->bytes_fed;
    out->aud_flushes      = ctx->aud_flushes;
    out->sps_updates      = ctx->sps_updates;
    out->pps_updates      = ctx->pps_updates;
    out->frames_decoded   = ctx->frames_decoded;
    out->frames_displayed = ctx->frames_displayed;
    out->frames_dropped   = ctx->frames_dropped;
    out->blit_errors      = ctx->blit_errors;
    out->cached_sps_len   = ctx->cached_sps_len;
    out->cached_pps_len   = ctx->cached_pps_len;
    out->dec_w            = ctx->dec_w;
    out->dec_h            = ctx->dec_h;
    out->win_x            = ctx->win_x;
    out->win_y            = ctx->win_y;
    out->win_w            = ctx->win_w;
    out->win_h            = ctx->win_h;
    out->crop_bottom      = ctx->crop_bottom;
    out->hidden           = ctx->hidden ? 1 : 0;
    out->claimed          = ctx->claimed;
    out->cid              = ctx->cid;
    out->native_carlife   = (ctx->render_mode == ICCOA_RENDER_NATIVE59) ? 1 : 0;
    out->obs_valid        = ctx->obs_valid;
    out->obs_vis          = ctx->obs_vis;
    out->obs_x            = ctx->obs_x;
    out->obs_y            = ctx->obs_y;
    out->obs_w            = ctx->obs_w;
    out->obs_h            = ctx->obs_h;
}

void iccoa_nvdec_set_test_geometry(iccoa_nvdec_t *ctx, int dec_w, int dec_h,
                                   int dst_x, int dst_y, int dst_w, int dst_h) {
    if (!ctx) return;
    ctx->dec_w = dec_w;
    ctx->dec_h = dec_h;
    if (dst_w > 0 && dst_h > 0) {
        ctx->claimed = 1;
        ctx->dst_x = dst_x;
        ctx->dst_y = dst_y;
        ctx->dst_w = dst_w;
        ctx->dst_h = dst_h;
    }
}
