#if !defined(__QNX__) && !defined(__QNXNTO__) && !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "iccoa_audio.h"
#include "iccoa_common.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "neaacdec.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef CRITICAL_SECTION au_mutex_t;
static inline void au_mutex_init(au_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void au_mutex_destroy(au_mutex_t *m) { DeleteCriticalSection(m); }
static inline void au_mutex_lock(au_mutex_t *m)    { EnterCriticalSection(m); }
static inline void au_mutex_unlock(au_mutex_t *m)  { LeaveCriticalSection(m); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef pthread_mutex_t au_mutex_t;
static inline void au_mutex_init(au_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void au_mutex_destroy(au_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void au_mutex_lock(au_mutex_t *m)    { pthread_mutex_lock(m); }
static inline void au_mutex_unlock(au_mutex_t *m)  { pthread_mutex_unlock(m); }
#endif

static void au_strip_crlf(char *s) {
    if (!s) return;
    for (char *p = s; *p; p++) {
        if (*p == '\r' || *p == '\n') *p = ' ';
    }
    size_t n = strlen(s);
    while (n > 0 && s[n - 1u] == ' ') {
        s[--n] = '\0';
    }
}

static void au_log(const char *fmt, ...) {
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
    iccoa_log_write(lvl, "AUDIO", "%s", msg);
}

#if defined(__QNX__) || defined(__QNXNTO__)
#define ICCOA_AUDIO_QNX_ALSA 1
#include <dlfcn.h>
#include <sched.h>
#include <sys/asoundlib.h>

static void au_boost_thread_prio_qnx(int delta, const char *name) {
    int policy = 0;
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    if (pthread_getschedparam(pthread_self(), &policy, &sp) == 0) {
        int max_p = sched_get_priority_max(policy);
        int target = sp.sched_priority + delta;
        if (max_p > 0 && target > max_p) target = max_p;
        if (target > sp.sched_priority) {
            sp.sched_priority = target;
            if (pthread_setschedparam(pthread_self(), policy, &sp) == 0) {
                au_log("Boosted QNX %s thread priority -> %d (policy=%d)", name, target, policy);
            }
        }
    }
}

static uint64_t au_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000L);
}

static void au_sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&ts, NULL);
}

static void au_make_cond_deadline(struct timespec *ts, uint32_t add_ms) {
    /* ctx->cv is initialized with NULL attr -> CLOCK_REALTIME on QNX 6.6 */
    if (clock_gettime(CLOCK_REALTIME, ts) != 0) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        ts->tv_sec = tv.tv_sec;
        ts->tv_nsec = (long)tv.tv_usec * 1000L;
    }
    ts->tv_sec += (time_t)(add_ms / 1000u);
    ts->tv_nsec += (long)((add_ms % 1000u) * 1000000u);
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}
#endif

#ifdef ICCOA_AUDIO_QNX_ALSA
static int au_local_http_get(int port, const char *path, char *out_body, size_t body_cap, int timeout_ms) {
    if (out_body && body_cap > 0) out_body[0] = '\0';
    if (port <= 0 || !path) return -1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv;
    int tms = (timeout_ms > 0) ? timeout_ms : 1500;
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

    char req[256];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.0\r\nHost: 127.0.0.1:%d\r\nConnection: close\r\n\r\n",
                     path, port);
    if (n <= 0 || send(fd, req, (size_t)n, 0) < n) {
        close(fd);
        return -1;
    }

    char buf[2048];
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

typedef int         (*fn_snd_pcm_open_name_t)(snd_pcm_t **, char *, int);
typedef int         (*fn_snd_pcm_open_preferred_t)(snd_pcm_t **, int *, int *, int);
typedef int         (*fn_snd_pcm_close_t)(snd_pcm_t *);
typedef int         (*fn_snd_pcm_plugin_info_t)(snd_pcm_t *, snd_pcm_channel_info_t *);
typedef int         (*fn_snd_pcm_plugin_params_t)(snd_pcm_t *, snd_pcm_channel_params_t *);
typedef int         (*fn_snd_pcm_plugin_prepare_t)(snd_pcm_t *, int);
typedef ssize_t     (*fn_snd_pcm_plugin_write_t)(snd_pcm_t *, const void *, size_t);
typedef ssize_t     (*fn_snd_pcm_plugin_read_t)(snd_pcm_t *, void *, size_t);
typedef int         (*fn_snd_pcm_plugin_status_t)(snd_pcm_t *, snd_pcm_channel_status_t *);
typedef int         (*fn_snd_pcm_plugin_flush_t)(snd_pcm_t *, int);
typedef int         (*fn_snd_pcm_capture_go_t)(snd_pcm_t *);
typedef const char *(*fn_snd_strerror_t)(int);
typedef int         (*fn_snd_ctl_open_t)(snd_ctl_t **, int);
typedef int         (*fn_snd_ctl_close_t)(snd_ctl_t *);
typedef int         (*fn_snd_ctl_mixer_switch_list_t)(snd_ctl_t *, int, snd_switch_list_t *);
typedef int         (*fn_snd_ctl_mixer_switch_read_t)(snd_ctl_t *, int, snd_switch_t *);

static struct {
    int loaded;
    void *h;
    fn_snd_pcm_open_name_t          open_name;
    fn_snd_pcm_open_preferred_t     open_preferred;
    fn_snd_pcm_close_t              close;
    fn_snd_pcm_plugin_info_t        plugin_info;
    fn_snd_pcm_plugin_params_t      plugin_params;
    fn_snd_pcm_plugin_prepare_t     plugin_prepare;
    fn_snd_pcm_plugin_write_t       plugin_write;
    fn_snd_pcm_plugin_read_t        plugin_read;
    fn_snd_pcm_plugin_status_t      plugin_status;
    fn_snd_pcm_plugin_flush_t       plugin_flush;
    fn_snd_pcm_capture_go_t         capture_go;
    fn_snd_strerror_t               strerror;
    fn_snd_ctl_open_t               ctl_open;
    fn_snd_ctl_close_t              ctl_close;
    fn_snd_ctl_mixer_switch_list_t  ctl_sw_list;
    fn_snd_ctl_mixer_switch_read_t  ctl_sw_read;
} g_alsa;

static int load_alsa_api(void) {
    if (g_alsa.loaded != 0) return (g_alsa.loaded == 1) ? 0 : -1;
    g_alsa.loaded = -1;
    static const char *cands[] = {
        "libasound.so.2",
        "/usr/lib/libasound.so.2",
        "/lib/libasound.so.2",
        NULL
    };
    for (int i = 0; cands[i] && !g_alsa.h; i++) {
        g_alsa.h = dlopen(cands[i], RTLD_LAZY);
    }
    if (!g_alsa.h) {
        au_log("WARN dlopen(libasound.so.2) failed: %s", dlerror());
        return -1;
    }

#define LOAD_ALSA(field, sym) do { \
    g_alsa.field = (fn_##sym##_t)dlsym(g_alsa.h, #sym); \
    if (!g_alsa.field) { \
        au_log("WARN missing libasound symbol %s", #sym); \
        dlclose(g_alsa.h); \
        g_alsa.h = NULL; \
        return -1; \
    } \
} while (0)

    LOAD_ALSA(open_name,      snd_pcm_open_name);
    LOAD_ALSA(open_preferred, snd_pcm_open_preferred);
    LOAD_ALSA(close,          snd_pcm_close);
    LOAD_ALSA(plugin_info,    snd_pcm_plugin_info);
    LOAD_ALSA(plugin_params,  snd_pcm_plugin_params);
    LOAD_ALSA(plugin_prepare, snd_pcm_plugin_prepare);
    LOAD_ALSA(plugin_write,   snd_pcm_plugin_write);
    LOAD_ALSA(plugin_status,  snd_pcm_plugin_status);
    LOAD_ALSA(plugin_flush,   snd_pcm_plugin_flush);
    LOAD_ALSA(strerror,       snd_strerror);
#undef LOAD_ALSA

    /* Optional capture symbols for MIC6/MIC3 */
    g_alsa.plugin_read = (fn_snd_pcm_plugin_read_t)dlsym(g_alsa.h, "snd_pcm_plugin_read");
    g_alsa.capture_go  = (fn_snd_pcm_capture_go_t)dlsym(g_alsa.h, "snd_pcm_capture_go");

    /* Optional read-only Tegra AHUB MS_ENT switch probe symbols (never blocks playback if absent) */
    g_alsa.ctl_open    = (fn_snd_ctl_open_t)dlsym(g_alsa.h, "snd_ctl_open");
    g_alsa.ctl_close   = (fn_snd_ctl_close_t)dlsym(g_alsa.h, "snd_ctl_close");
    g_alsa.ctl_sw_list = (fn_snd_ctl_mixer_switch_list_t)dlsym(g_alsa.h, "snd_ctl_mixer_switch_list");
    g_alsa.ctl_sw_read = (fn_snd_ctl_mixer_switch_read_t)dlsym(g_alsa.h, "snd_ctl_mixer_switch_read");

    int has_ctl = (g_alsa.ctl_open && g_alsa.ctl_close && g_alsa.ctl_sw_list && g_alsa.ctl_sw_read) ? 1 : 0;
    g_alsa.loaded = 1;
    au_log("libasound.so.2 loaded OK (mic_read=%d ms_ent_probe=%d)",
           g_alsa.plugin_read ? 1 : 0, has_ctl);
    return 0;
}

static int read_ms_ent_src_readonly(int *out_src, int *out_dst) {
    if (out_src) *out_src = -1;
    if (out_dst) *out_dst = -1;
    if (load_alsa_api() != 0) return -1;
    if (!g_alsa.ctl_open || !g_alsa.ctl_close || !g_alsa.ctl_sw_list || !g_alsa.ctl_sw_read) {
        return -1;
    }

    snd_ctl_t *ctl = NULL;
    int rc = g_alsa.ctl_open(&ctl, 0);
    if (rc < 0 || !ctl) {
        return -1;
    }

    int found_src = -1;
    int found_dst = -1;
    snd_switch_list_t sl;
    memset(&sl, 0, sizeof(sl));
    if (g_alsa.ctl_sw_list(ctl, 0, &sl) == 0 && sl.switches_over > 0) {
        int cnt = sl.switches_over;
        if (cnt > 64) cnt = 64;
        snd_switch_list_item_t *items =
            (snd_switch_list_item_t *)calloc((size_t)cnt, sizeof(snd_switch_list_item_t));
        if (items) {
            memset(&sl, 0, sizeof(sl));
            sl.switches_size = cnt;
            sl.pswitches = items;
            if (g_alsa.ctl_sw_list(ctl, 0, &sl) == 0) {
                for (int i = 0; i < sl.switches; i++) {
                    if (strcmp(items[i].name, "MS_ENT") == 0) {
                        snd_switch_t sw;
                        memset(&sw, 0, sizeof(sw));
                        snprintf(sw.name, sizeof(sw.name), "%s", items[i].name);
                        if (g_alsa.ctl_sw_read(ctl, 0, &sw) == 0) {
                            found_src = (int)sw.value.raw[0];
                            found_dst = (int)sw.value.raw[2];
                        }
                        break;
                    }
                }
            }
            free(items);
        }
    }
    (void)g_alsa.ctl_close(ctl);

    if (out_src) *out_src = found_src;
    if (out_dst) *out_dst = found_dst;
    return (found_src >= 0) ? 0 : -1;
}
#endif /* ICCOA_AUDIO_QNX_ALSA */

/* Strict paired stereo media fallback route table (Tegra K1 AHUB MS_ENT alignment on P2878):
 *   conn=167 (CL_ENT_AMP_BCL_MEDIA) -> MS_ENT src=9 -> /dev/snd/MPL8
 *   conn=156 (CL_ENT_AMP_MEDIA)     -> MS_ENT src=3 -> /dev/snd/MPL6
 * v1.6 P0-1 FIX: Mono announcement channel ANN8/112 (MS_ENT=0) is REMOVED from automatic
 * media fallback so transient DSI states NEVER lock cabin audio onto non-media ANN8!
 * Excludes CarPlay DIO conn=162 and NEVER mixes MPL6 with conn=167. */
static const iccoa_audio_route_pair_t g_fallback_routes[] = {
    { "/dev/snd/MPL8", 167, 9 },
    { "/dev/snd/MPL6", 156, 3 },
};

const iccoa_audio_route_pair_t *iccoa_audio_get_fallback_routes(size_t *out_count) {
    if (out_count) {
        *out_count = sizeof(g_fallback_routes) / sizeof(g_fallback_routes[0]);
    }
    return g_fallback_routes;
}

const char *iccoa_audio_dev_for_conn(int dsi_conn_id) {
    for (size_t i = 0; i < sizeof(g_fallback_routes) / sizeof(g_fallback_routes[0]); i++) {
        if (g_fallback_routes[i].conn == dsi_conn_id) {
            return g_fallback_routes[i].dev;
        }
    }
    /* Manual / speech override support (NEVER in g_fallback_routes) */
    if (dsi_conn_id == ICCOA_AUDIO_TEL_CONN) {
        return ICCOA_AUDIO_TEL_DEV;
    }
    if (dsi_conn_id == 112) {
        return "/dev/snd/ANN8";
    }
    return NULL;
}

int iccoa_audio_conn_for_dev(const char *dev_name) {
    if (!dev_name || !dev_name[0]) return -1;
    for (size_t i = 0; i < sizeof(g_fallback_routes) / sizeof(g_fallback_routes[0]); i++) {
        if (strcmp(g_fallback_routes[i].dev, dev_name) == 0) {
            return g_fallback_routes[i].conn;
        }
    }
    if (strstr(dev_name, "MPL8")) return 167;
    if (strstr(dev_name, "MPL6")) return 156;
    if (strstr(dev_name, "TEL6")) return ICCOA_AUDIO_TEL_CONN;
    if (strstr(dev_name, "ANN8")) return 112;
    return -1;
}

static bool resp_extract_int_kv(const char *resp, const char *key, int *out_val) {
    if (!resp || !key || !key[0]) return false;
    size_t klen = strlen(key);
    const char *p = resp;
    while ((p = strstr(p, key)) != NULL) {
        bool left_ok = (p == resp) || (!isalnum((unsigned char)p[-1]) && p[-1] != '_');
        if (left_ok) {
            const char *v = p + klen;
            const char *s = v;
            if (*s == '-') s++;
            if (isdigit((unsigned char)*s)) {
                char *endp = NULL;
                long val = strtol(v, &endp, 10);
                if (endp && endp > v && !isdigit((unsigned char)*endp)) {
                    if (out_val) *out_val = (int)val;
                    return true;
                }
            }
        }
        p += klen;
    }
    return false;
}

int iccoa_audio_check_focus_resp(int http_code, const char *resp, bool *out_user_muted) {
    int active_v = -1;
    bool muted = resp_extract_int_kv(resp, "active=", &active_v) && (active_v == 8);
    if (out_user_muted) *out_user_muted = muted;
    if (http_code != 200 || !resp) return 0;
    if (strncmp(resp, "OK:", 3) != 0) return 0;
    int err_v = -1;
    if (!resp_extract_int_kv(resp, "err=", &err_v) || err_v != 0) return 0;
    if (strstr(resp, "confirmed=false") != NULL) return 0;
    return 1;
}

void iccoa_audio_parse_focus_resp(int http_code, const char *resp, int req_conn,
                                  iccoa_audio_focus_resp_info_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->err_code       = -1;
    out->active_conn    = -1;
    out->ent_conn       = -1;
    out->confirmed_conn = -1;

    bool has_pause_ev = false;
    if (resp) {
        (void)resp_extract_int_kv(resp, "err=", &out->err_code);
        (void)resp_extract_int_kv(resp, "active=", &out->active_conn);
        (void)resp_extract_int_kv(resp, "ent=", &out->ent_conn);
        out->not_bound  = (strstr(resp, "not bound") != NULL);
        out->user_muted = (out->active_conn == 8);
        has_pause_ev    = (strstr(resp, "ev=pauseConn") != NULL);
    }

    bool muted_dummy = false;
    out->ok_confirmed = (iccoa_audio_check_focus_resp(http_code, resp, &muted_dummy) == 1);
    if (out->ok_confirmed) {
        out->confirmed_conn = (req_conn > 0) ? req_conn : ICCOA_AUDIO_DEFAULT_CONN;
        out->is_paused = has_pause_ev ||
                         (out->active_conn > 0 && out->confirmed_conn > 0 &&
                          out->active_conn != out->confirmed_conn);
        return;
    }

    /* v1.6 P0-1 FIX: Recognize late-arriving MPL8/167 (or target) confirmation inside
     * an err=0 response (e.g. L265 "ERR: conn=156 ev=fadedIn(167) err=0 confirmed=false active=167 ent=167")! */
    if (http_code == 200 && !out->not_bound && out->err_code == 0) {
        if ((req_conn == 167 || req_conn == 156) &&
            (out->active_conn == 167 || out->ent_conn == 167)) {
            out->late_confirmed = true;
            out->confirmed_conn = 167;
            out->is_paused = has_pause_ev ||
                             (out->active_conn > 0 && out->active_conn != 167);
            return;
        }
        if (req_conn == 156 &&
            (out->active_conn == 156 || out->ent_conn == 156)) {
            out->late_confirmed = true;
            out->confirmed_conn = 156;
            out->is_paused = has_pause_ev ||
                             (out->active_conn > 0 && out->active_conn != 156);
            return;
        }
        if (resp && strstr(resp, "confirmed=false") != NULL) {
            out->is_transient = true;
        }
    }
    out->is_paused = has_pause_ev ||
                     (out->active_conn > 0 && req_conn > 0 &&
                      out->active_conn != req_conn);
}

/* Optional runtime override file (/tmp/iccoa_force_audio_dev):
 * Supports "/dev/snd/MPL6", "MPL6", "/dev/snd/MPL6 156", "/dev/snd/MPL6,156", or "156".
 * Empty / "auto" / missing file disables runtime override (restores MPL8/167 primary). */
static bool au_read_force_override(const char *path, char *out_dev, size_t dev_cap, int *out_conn) {
    if (out_dev && dev_cap > 0) out_dev[0] = '\0';
    if (out_conn) *out_conn = -1;
    if (!path || !path[0]) return false;

    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    char line[128];
    size_t n = fread(line, 1, sizeof(line) - 1u, fp);
    fclose(fp);
    line[n] = '\0';

    /* Take first line only and trim whitespace */
    char *nl = strpbrk(line, "\r\n");
    if (nl) *nl = '\0';
    char *s = line;
    while (*s == ' ' || *s == '\t') s++;
    size_t slen = strlen(s);
    while (slen > 0 && (s[slen - 1u] == ' ' || s[slen - 1u] == '\t')) {
        s[--slen] = '\0';
    }
    if (slen == 0 || strcmp(s, "auto") == 0 || strcmp(s, "none") == 0 || strcmp(s, "0") == 0) {
        return false;
    }

    /* Check if pure positive integer (conn ID only) */
    bool all_digits = true;
    for (size_t i = 0; i < slen; i++) {
        if (!isdigit((unsigned char)s[i])) {
            all_digits = false;
            break;
        }
    }
    if (all_digits) {
        int conn = atoi(s);
        if (conn <= 0 || conn > 512) return false;
        const char *dev = iccoa_audio_dev_for_conn(conn);
        if (out_dev && dev_cap > 0) {
            snprintf(out_dev, dev_cap, "%s", dev ? dev : ICCOA_AUDIO_DEFAULT_DEV);
        }
        if (out_conn) *out_conn = conn;
        return true;
    }

    /* Parse "<dev>" with optional delimiter (' ', '\t', ',', ':') and "<conn>" */
    char tok1[64];
    size_t t1 = 0;
    while (s[t1] && s[t1] != ' ' && s[t1] != '\t' && s[t1] != ',' && s[t1] != ':' &&
           t1 + 1u < sizeof(tok1)) {
        tok1[t1] = s[t1];
        t1++;
    }
    tok1[t1] = '\0';
    if (tok1[0] == '\0') return false;

    const char *rest = s + t1;
    while (*rest == ' ' || *rest == '\t' || *rest == ',' || *rest == ':') rest++;
    int conn = -1;
    if (*rest && isdigit((unsigned char)*rest)) {
        int c = atoi(rest);
        if (c > 0 && c <= 512) conn = c;
    }

    char dev_full[64];
    if (tok1[0] == '/') {
        snprintf(dev_full, sizeof(dev_full), "%s", tok1);
    } else {
        snprintf(dev_full, sizeof(dev_full), "/dev/snd/%s", tok1);
    }
    if (conn <= 0) {
        int matched = iccoa_audio_conn_for_dev(dev_full);
        conn = (matched > 0) ? matched : ICCOA_AUDIO_DEFAULT_CONN;
    }

    if (out_dev && dev_cap > 0) {
        snprintf(out_dev, dev_cap, "%s", dev_full);
    }
    if (out_conn) *out_conn = conn;
    return true;
}

/* ---- Stereo 48kHz Bus Ring + Phase-Continuous Linear Resampler ---- */

typedef struct {
    int16_t  samples[ICCOA_AUDIO_RING_CAP_FRAMES * 2u];
    size_t   head; /* frame index */
    size_t   tail; /* frame index */
    size_t   used; /* buffered stereo frames */
} iccoa_pcm_bus_t;

/* Exact rational phase-continuous linear resampler state (protected by dec_mx, outside ctx->mx!) */
typedef struct {
    int      last_rate;
    int      has_prev;
    int16_t  prev_l;
    int16_t  prev_r;
    uint32_t phase_num; /* 0 .. ICCOA_AUDIO_OUT_RATE - 1 */
} iccoa_resamp_state_t;

typedef struct {
    int16_t  samples[ICCOA_AUDIO_TEL_RING_CAP];
    size_t   head;
    size_t   tail;
    size_t   used;
    int      last_rate;
    uint32_t phase_num;
} iccoa_tel_bus_t;

typedef struct {
    NeAACDecHandle dec;
    int            inited;
    int            sample_rate;
    int            channels;
    int            err_streak;
} iccoa_aac_dec_t;

struct iccoa_audio {
    au_mutex_t      dec_mx; /* Strict lock order: dec_mx -> mx (playback worker NEVER takes dec_mx!) */
    au_mutex_t      mx;

    /* FAAD2 decoders (protected by dec_mx so decoding NEVER blocks prio-12 ALSA playback!) */
    iccoa_aac_dec_t wfd_aac;
    iccoa_aac_dec_t media_aac;

    /* Per-bus resampler states (protected by dec_mx, outside ctx->mx!) */
    iccoa_resamp_state_t music_rs;
    iccoa_resamp_state_t voice_rs;
    iccoa_resamp_state_t ring_rs;
    iccoa_resamp_state_t prompt_rs;

    /* Cached decoded AAC format mirrored under ctx->mx for lock-safe stats */
    int             aac_sample_rate_cached;
    int             aac_channels_cached;

    /* v2.0.7: 0 = wired 80/160/300ms (zero regression), 1 = wireless 200/320/520ms */
    int             wireless_mode;

    /* Independent 48kHz stereo software mixer buses (v1.9.1: split overlay into voice/ring/prompt
     * so concurrent S26U type=2/4/5 streams mix in parallel on the same timeline at 1.00x rate!)
     * + 16kHz mono TEL6 speech bus (optional /tmp/iccoa_use_tel6 Mode C) */
    iccoa_pcm_bus_t music_bus;
    iccoa_pcm_bus_t voice_bus;   /* type=1 (IP_CALL) & type=2 (MODEM_CALL) */
    iccoa_pcm_bus_t ring_bus;    /* type=4 (RING) */
    iccoa_pcm_bus_t prompt_bus;  /* type=3/5/6/7 (AI/NOTIFICATION/TTS/SYSTEM) */
    iccoa_tel_bus_t tel_bus;

    /* Gain, ducking & full-duplex call routing state (v1.8/v1.9.1 P0/P1) */
    volatile int    volume_0_100;
    volatile int    mute;
    int             mic_duck_q8;
    int             overlay_hint_mask;     /* bitmask of active overlay streams from NotifyAudioPlayerState */
    int             call_stream_active_mask;/* bitmask of active full-duplex call/ring streams (type=1/2/4) */
    int             call_voice_stream_mask;/* bitmask of active voice call streams (type=1/2) */
    int             call_voice_started;    /* 1 once type=1/2 START or CallInfo ACTIVE(7) seen */
    int             has_call_pcm;          /* 1 once any type=1/2/4 packet arrived (safe even at now_ms=0) */
    int             has_call_voice_pcm;    /* 1 once any type=1/2 packet arrived (cleared on stop/flush) */
    uint64_t        last_call_pcm_ms;      /* monotonic ms of most recent type=1/2/4 packet */
    uint64_t        last_call_voice_pcm_ms;/* monotonic ms of most recent type=1/2 packet */
    uint32_t        call_voice_rx_frames;  /* valid type=1/2 packets received while HFP active */
    int             veh_active_conn;       /* latest :6030/status activeConn (-1 unknown) */
    int             veh_active_ent_conn;   /* latest :6030/status activeEntConn (-1 unknown) */
    int             veh_hfp_active;        /* 1 iff veh_active_conn in {103, 104, 106, 174} */
    int             manual_phone_call_yield;
    int             call_session_active;   /* 1 while ICCOA CallInfo/NotifyPhoneState reports active call */
    int             call_route_mode;       /* iccoa_call_route_mode_t */
    int             use_tel6_override;     /* -1 = cached /tmp/iccoa_use_tel6 (default off -> Mode A MPL8/167), 0=ModeA, 1=ModeC */
    int             use_tel6_cached;       /* unlocked low-rate cached existence of use_tel6_path (0/1) */
    uint64_t        use_tel6_checked_ms;   /* last monotonic ms use_tel6_path was stat'd outside ctx->mx */
    char            use_tel6_path[256];
    char            no_ann_heal_path[256]; /* escape hatch: /tmp/iccoa_no_ann_heal */
    int             tel_focus_held;        /* 1 when conn=168 (CL_ANN_AMP_BCL_SPEECH) is held */
    int             tel_probe_req;         /* 1 to run call HFP yield / optional TEL6 probe on worker */
    int             tel_release_req;       /* 1 to close TEL6 & /audio/release?conn=168 on worker */
    int             tel_probe_attempted;   /* legacy/compat flag: 1 once probed in current conflict */
    int             tel_probe_attempts;    /* probe retry counter (capped at ICCOA_AUDIO_TEL_PROBE_MAX_TRIES) */
    int             tel_probe_last_veh_conn;/* veh_active_conn snapshot on last HFP yield / TEL6 probe */
    uint64_t        tel_probe_last_ms;     /* monotonic ms of last HFP yield / TEL6 probe */
    int             tel_hfp_yield_tried;   /* 1 once /audio/hfp_yield tried in current call */
    int             tel_hfp_yielded;       /* 1 if :6035/audio/hfp_yield yielded BT HFP during call */
    int             session_hfp_yield_req; /* 1 to invoke :6035/audio/hfp_yield?mode=session on worker */
    int             session_hfp_yielded;   /* 1 if session-scoped Tier1 BT HFP yield is active */
    int             session_hfp_armed;     /* 1 if :6035 armed late-arrival BT HFP guard (needs restore to disarm!) */
    int             tel_hfp_restore_req;   /* 1 to invoke :6035/audio/hfp_restore on worker */
    int             tel_conflict_warned;   /* 1 once user-actionable HFP conflict WARN emitted */
    int             overlay_hold_frames;   /* short release tail (~80ms) to avoid choppy ducking between words */
    int             overlay_ducking_active;
    volatile int    phone_call_active;
    volatile int    mic_active;

    /* Focus & ALSA config */
    char            pref_dev[64];
    int             pref_conn;
    char            dev_name[64];
    volatile int    active_conn;
    char            mic_dev[64];
    char            force_dev_path[256];

    int             focus_want;
    int             focus_tried;
    int             focus_held;
    int             focus_port;
    int             focus_requested;
    int             focus_release_req;
    int             flush_req;
    int             ms_ent_src;
    int             ms_ent_verify_pending;
    int             ms_ent_refresh_req;
    int             last_logged_ms_ent_src;
    uint64_t        ms_ent_last_check_ms;
    uint32_t        ms_ent_zero_streak;
    uint32_t        ms_ent_zero_heal_attempts;
    uint64_t        ms_ent_zero_last_heal_ms;
    uint64_t        stuck_ann_since_ms;
    int             stuck_ann_heal_req;
    uint32_t        stuck_ann_heal_attempts;
    uint64_t        stuck_ann_last_heal_ms;
    int             user_muted;
    int             last_peak_abs;
    int             window_peak_abs;
    int             last_tel_peak_abs;
    int             window_tel_peak_abs;
    uint32_t        route_fallback_mask; /* bitmask of g_fallback_routes already failed open */
    uint64_t        last_focus_release_ms;
    uint64_t        next_focus_retry_ms;
    uint64_t        not_bound_since_ms;

    /* v1.6 silence telemetry & cross-session L2 watchdog guard */
    int             recent_music_peak;
    uint64_t        music_aac_rx_count;
    uint64_t        music_non_zero_frames;
    uint64_t        music_non_zero_ms;
    uint64_t        last_music_rx_ms;
    uint32_t        wd_l2_consecutive;
    uint64_t        wd_last_l2_ms;

    /* Optional host unit-test focus & MS_ENT hooks */
    iccoa_audio_focus_hooks_t  focus_hooks;
    iccoa_audio_read_ms_ent_fn ms_ent_hook_fn;
    void                      *ms_ent_hook_user;

    /* Telemetry */
    uint64_t        aac_frames_decoded;
    uint64_t        aac_decode_errors;
    uint64_t        music_frames_in;
    uint64_t        overlay_frames_in;
    uint64_t        mixed_frames_out;
    uint64_t        ducked_frames;
    uint64_t        clipped_samples;
    uint64_t        drift_trims;
    uint64_t        ring_drops;
    uint64_t        pcm_bytes_written;
    uint64_t        underruns;
    uint64_t        write_errors;
    uint64_t        gated_drops;
    uint64_t        call_yield_drops;
    uint64_t        tel_pcm_bytes_written;
    uint64_t        call_voice_rx_pkts;
    uint64_t        call_first_rx_ms;
    uint64_t        call_first_nz_ms;
    int             call_first_nz_peak;
    uint64_t        tel_probe_reqs;
    uint64_t        tel_probe_ok;
    uint64_t        tel_hfp_yield_reqs;
    uint64_t        tel_hfp_yield_ok;
    uint64_t        tel_hfp_restores;
    uint64_t        ms_ent_heals;
    uint64_t        stuck_ann_heals;
    uint64_t        tel_first_wr_ms;
    uint64_t        mic_bytes_captured;
    uint64_t        mic_starts;
    uint64_t        mic_reuses;
    int             mic_window_peak;
    int             mic_aes_gain_q8;
    int             far_echo_peak;
    uint64_t        far_echo_ms;
    int             last_far_ref_peak;

    /* MIC6/MIC3 callback */
    iccoa_audio_mic_cb_t mic_cb;
    void                *mic_user;
    int                  mic_rate;
    int                  mic_ch;

#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_t  cv;
    pthread_t       pb_th;
    int             pb_started;
    volatile int    pb_stop;
    snd_pcm_t      *pcm;
    int             pcm_rate;
    int             pcm_ch;
    uint64_t        last_open_fail_ms;

    snd_pcm_t      *tel_pcm;
    int             tel_pcm_rate;
    int             tel_pcm_ch;
    uint64_t        tel_last_open_fail_ms;

    pthread_t       mic_th;
    int             mic_started;
    volatile int    mic_stop;
#endif
};

/* ---- Core Software Mixer Helpers (~150 lines) ---- */

static inline int16_t clamp_s16(int32_t v, uint64_t *clip_cnt) {
    if (v > 32767) {
        if (clip_cnt) (*clip_cnt)++;
        return 32767;
    }
    if (v < -32768) {
        if (clip_cnt) (*clip_cnt)++;
        return -32768;
    }
    return (int16_t)v;
}

static void bus_reset(iccoa_pcm_bus_t *b) {
    b->head = 0;
    b->tail = 0;
    b->used = 0;
}

static void resamp_reset(iccoa_resamp_state_t *rs) {
    if (!rs) return;
    rs->last_rate = 0;
    rs->has_prev  = 0;
    rs->prev_l    = 0;
    rs->prev_r    = 0;
    rs->phase_num = 0u;
}

static inline size_t au_music_target_wm_locked(const iccoa_audio_t *ctx) {
    return (ctx && ctx->wireless_mode) ? (size_t)ICCOA_AUDIO_WL_TARGET_WM_FRAMES
                                       : (size_t)ICCOA_AUDIO_TARGET_WM_FRAMES;
}

static inline size_t au_music_high_wm_locked(const iccoa_audio_t *ctx) {
    return (ctx && ctx->wireless_mode) ? (size_t)ICCOA_AUDIO_WL_HIGH_WM_FRAMES
                                       : (size_t)ICCOA_AUDIO_HIGH_WM_FRAMES;
}

static inline size_t au_music_hard_max_locked(const iccoa_audio_t *ctx) {
    return (ctx && ctx->wireless_mode) ? (size_t)ICCOA_AUDIO_WL_HARD_MAX_FRAMES
                                       : (size_t)ICCOA_AUDIO_HARD_MAX_FRAMES;
}

static void bus_push_48k_stereo(iccoa_pcm_bus_t *b, const int16_t *lr, size_t frames,
                                size_t target_wm, size_t hard_max,
                                uint64_t *ring_drops) {
    if (!b || !lr || frames == 0) return;

    if (target_wm == 0u || target_wm >= ICCOA_AUDIO_RING_CAP_FRAMES) {
        target_wm = ICCOA_AUDIO_TARGET_WM_FRAMES;
    }
    if (hard_max <= target_wm || hard_max > ICCOA_AUDIO_RING_CAP_FRAMES) {
        hard_max = ICCOA_AUDIO_HARD_MAX_FRAMES;
    }

    /* Overflow protection: cap at hard_max and snap to target_wm so latency never builds unbounded */
    if (frames >= ICCOA_AUDIO_RING_CAP_FRAMES) {
        lr += (frames - target_wm) * 2u;
        frames = target_wm;
        b->head = 0;
        b->tail = 0;
        b->used = 0;
        if (ring_drops) (*ring_drops)++;
    } else if (b->used + frames > hard_max) {
        size_t keep = (target_wm > frames) ? (target_wm - frames) : 0u;
        if (b->used > keep) {
            size_t drop = b->used - keep;
            b->head = (b->head + drop) % ICCOA_AUDIO_RING_CAP_FRAMES;
            b->used -= drop;
            if (ring_drops) (*ring_drops)++;
        }
    }

    size_t first = ICCOA_AUDIO_RING_CAP_FRAMES - b->tail;
    if (first >= frames) {
        memcpy(b->samples + b->tail * 2u, lr, frames * 2u * sizeof(int16_t));
    } else {
        memcpy(b->samples + b->tail * 2u, lr, first * 2u * sizeof(int16_t));
        memcpy(b->samples, lr + first * 2u, (frames - first) * 2u * sizeof(int16_t));
    }
    b->tail = (b->tail + frames) % ICCOA_AUDIO_RING_CAP_FRAMES;
    b->used += frames;
}

/* Pure CPU phase-continuous linear resampler (any rate -> 48kHz stereo); runs OUTSIDE ctx->mx under dec_mx! */
static size_t resamp_to_48k_stereo(iccoa_resamp_state_t *rs, int src_rate, int src_ch,
                                   const int16_t *in_pcm, size_t in_frames,
                                   int16_t *out_lr, size_t out_cap_frames) {
    if (!rs || !in_pcm || !out_lr || in_frames == 0 || out_cap_frames == 0) return 0;
    if (src_rate < 8000 || src_rate > 96000) src_rate = (int)ICCOA_AUDIO_OUT_RATE;
    if (src_ch != 1 && src_ch != 2) src_ch = 2;

    if (src_rate == (int)ICCOA_AUDIO_OUT_RATE && src_ch == 2) {
        size_t copy_n = (in_frames <= out_cap_frames) ? in_frames : out_cap_frames;
        memcpy(out_lr, in_pcm, copy_n * 2u * sizeof(int16_t));
        rs->last_rate = src_rate;
        rs->prev_l = in_pcm[(in_frames - 1u) * 2u];
        rs->prev_r = in_pcm[(in_frames - 1u) * 2u + 1u];
        rs->has_prev = 1;
        rs->phase_num = 0u;
        return copy_n;
    }

    if (rs->last_rate != src_rate) {
        rs->last_rate = src_rate;
        rs->has_prev = 0;
        rs->phase_num = 0u;
    }

    if (src_rate == (int)ICCOA_AUDIO_OUT_RATE && src_ch == 1) {
        size_t copy_n = (in_frames <= out_cap_frames) ? in_frames : out_cap_frames;
        for (size_t i = 0; i < copy_n; i++) {
            int16_t s = in_pcm[i];
            out_lr[i * 2u]      = s;
            out_lr[i * 2u + 1u] = s;
        }
        rs->prev_l = rs->prev_r = in_pcm[in_frames - 1u];
        rs->has_prev = 1;
        return copy_n;
    }

    const uint32_t out_rate = ICCOA_AUDIO_OUT_RATE;
    const uint32_t step_num = (uint32_t)src_rate;
    uint32_t phase = rs->phase_num;
    size_t idx = 0;
    size_t out_n = 0;

    while (idx < in_frames && out_n < out_cap_frames) {
        size_t i1 = (idx + 1u < in_frames) ? (idx + 1u) : idx;
        int16_t l0 = (src_ch == 1) ? in_pcm[idx] : in_pcm[idx * 2u];
        int16_t r0 = (src_ch == 1) ? in_pcm[idx] : in_pcm[idx * 2u + 1u];
        int16_t l1 = (src_ch == 1) ? in_pcm[i1]  : in_pcm[i1 * 2u];
        int16_t r1 = (src_ch == 1) ? in_pcm[i1]  : in_pcm[i1 * 2u + 1u];

        int32_t lo = (int32_t)l0 + (int32_t)(((int64_t)(l1 - l0) * (int64_t)phase) / (int64_t)out_rate);
        int32_t ro = (int32_t)r0 + (int32_t)(((int64_t)(r1 - r0) * (int64_t)phase) / (int64_t)out_rate);
        out_lr[out_n * 2u]      = (int16_t)lo;
        out_lr[out_n * 2u + 1u] = (int16_t)ro;
        out_n++;

        phase += step_num;
        while (phase >= out_rate) {
            phase -= out_rate;
            idx++;
        }
    }

    rs->phase_num = phase;
    rs->prev_l = (src_ch == 1) ? in_pcm[in_frames - 1u] : in_pcm[(in_frames - 1u) * 2u];
    rs->prev_r = (src_ch == 1) ? in_pcm[in_frames - 1u] : in_pcm[(in_frames - 1u) * 2u + 1u];
    rs->has_prev = 1;
    return out_n;
}

/* Pull 1 stereo frame from bus (returns 1 if available, 0 if empty) */
static inline int bus_pop_one(iccoa_pcm_bus_t *b, int16_t *l, int16_t *r) {
    if (b->used == 0) {
        *l = 0; *r = 0;
        return 0;
    }
    size_t idx = b->head * 2u;
    *l = b->samples[idx];
    *r = b->samples[idx + 1u];
    b->head = (b->head + 1u) % ICCOA_AUDIO_RING_CAP_FRAMES;
    b->used--;
    return 1;
}

/* Smooth anti-drift micro-trim: when buffered watermark exceeds high_wm (160ms wired / 320ms wireless),
 * discard 1 stereo frame per pull */
static inline int bus_check_drift_trim(iccoa_pcm_bus_t *b, size_t high_wm, uint64_t *drift_trims) {
    if (b->used > high_wm) {
        b->head = (b->head + 1u) % ICCOA_AUDIO_RING_CAP_FRAMES;
        b->used--;
        if (drift_trims) (*drift_trims)++;
        return 1;
    }
    return 0;
}

static int is_overlay_stream(iccoa_audio_stream_type_t st) {
    return (st != ICCOA_AUDIO_STREAM_CAST_MUSIC);
}

static int is_call_duplex_stream(iccoa_audio_stream_type_t st) {
    return (st == ICCOA_AUDIO_STREAM_IP_CALL ||
            st == ICCOA_AUDIO_STREAM_MODEM_CALL ||
            st == ICCOA_AUDIO_STREAM_RING);
}

static int is_call_voice_stream(iccoa_audio_stream_type_t st) {
    return (st == ICCOA_AUDIO_STREAM_IP_CALL ||
            st == ICCOA_AUDIO_STREAM_MODEM_CALL);
}

bool iccoa_audio_is_hfp_conn(int conn) {
    return (conn == 103 || conn == 104 || conn == 106 || conn == 174);
}

static bool au_flag_exists(const char *path) {
    if (!path || !path[0]) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    fclose(fp);
    return true;
}

static bool au_is_tel6_enabled_locked(const iccoa_audio_t *ctx) {
    if (!ctx) return false;
    if (ctx->use_tel6_override >= 0) {
        return ctx->use_tel6_override != 0;
    }
    return ctx->use_tel6_cached != 0;
}

static void au_refresh_use_tel6_unlocked(iccoa_audio_t *ctx, uint64_t now_m, bool force) {
    if (!ctx) return;
    char path_local[256];
    path_local[0] = '\0';
    au_mutex_lock(&ctx->mx);
    if (ctx->use_tel6_override >= 0) {
        au_mutex_unlock(&ctx->mx);
        return;
    }
    if (!force && ctx->use_tel6_checked_ms != 0u &&
        now_m >= ctx->use_tel6_checked_ms &&
        (now_m - ctx->use_tel6_checked_ms) < 1000u) {
        au_mutex_unlock(&ctx->mx);
        return;
    }
    snprintf(path_local, sizeof(path_local), "%s", ctx->use_tel6_path);
    au_mutex_unlock(&ctx->mx);

    int exists = au_flag_exists(path_local) ? 1 : 0;

    au_mutex_lock(&ctx->mx);
    ctx->use_tel6_cached = exists;
    ctx->use_tel6_checked_ms = (now_m != 0u) ? now_m : 1u;
    au_mutex_unlock(&ctx->mx);
}

static void au_reset_all_overlays_locked(iccoa_audio_t *ctx) {
    bus_reset(&ctx->voice_bus);
    bus_reset(&ctx->ring_bus);
    bus_reset(&ctx->prompt_bus);
}

static size_t au_max_overlay_used_locked(const iccoa_audio_t *ctx) {
    size_t u = ctx->voice_bus.used;
    if (ctx->ring_bus.used > u) u = ctx->ring_bus.used;
    if (ctx->prompt_bus.used > u) u = ctx->prompt_bus.used;
    return u;
}

#ifdef ICCOA_AUDIO_QNX_ALSA
static size_t au_max_avail_locked(const iccoa_audio_t *ctx) {
    size_t ov = au_max_overlay_used_locked(ctx);
    return (ctx->music_bus.used > ov) ? ctx->music_bus.used : ov;
}

static void au_trim_bus_to_wm_locked(iccoa_pcm_bus_t *b, size_t wm) {
    if (b->used > wm) {
        size_t trim = b->used - wm;
        b->head = (b->head + trim) % ICCOA_AUDIO_RING_CAP_FRAMES;
        b->used -= trim;
    }
}
#endif

static iccoa_pcm_bus_t *au_select_overlay_bus(iccoa_audio_t *ctx, iccoa_audio_stream_type_t st) {
    if (is_call_voice_stream(st)) return &ctx->voice_bus;
    if (st == ICCOA_AUDIO_STREAM_RING) return &ctx->ring_bus;
    return &ctx->prompt_bus;
}

static iccoa_resamp_state_t *au_select_resamp_state(iccoa_audio_t *ctx, iccoa_audio_stream_type_t st) {
    if (!is_overlay_stream(st)) return &ctx->music_rs;
    if (is_call_voice_stream(st)) return &ctx->voice_rs;
    if (st == ICCOA_AUDIO_STREAM_RING) return &ctx->ring_rs;
    return &ctx->prompt_rs;
}

static void au_record_call_voice_nz_locked(iccoa_audio_t *ctx, int peak, int sr, int ch, uint64_t now_m) {
    if (peak <= 0) return;
    if (ctx->call_first_nz_ms == 0u) {
        ctx->call_first_nz_ms = (now_m > 0u) ? now_m : 1u;
        ctx->call_first_nz_peak = peak;
        uint64_t delta = (ctx->call_first_rx_ms > 0u && now_m >= ctx->call_first_rx_ms)
                       ? (now_m - ctx->call_first_rx_ms) : 0u;
        au_log("First non-zero call voice frame rx: peak=%d rate=%dHz ch=%d (+%llums from first call pkt)",
               peak, sr, ch, (unsigned long long)delta);
    }
}

/* ---- 16kHz 1ch S16_LE TEL6 Speech Bus Ring (Mode C HW AEC path) ---- */

static void tel_bus_reset(iccoa_tel_bus_t *tb) {
    if (!tb) return;
    tb->head = 0u;
    tb->tail = 0u;
    tb->used = 0u;
    tb->phase_num = 0u;
}

static void tel_bus_push_mono_16k(iccoa_tel_bus_t *tb, const int16_t *mono, size_t n) {
    if (!tb || !mono || n == 0u) return;
    const size_t cap = ICCOA_AUDIO_TEL_RING_CAP;
    const size_t max_lat = 2400u; /* 150ms @ 16kHz */
    const size_t target  = 960u;  /* 60ms @ 16kHz */
    if (n >= cap) {
        mono += (n - target);
        n = target;
        tb->head = 0u;
        tb->tail = 0u;
        tb->used = 0u;
    } else if (tb->used + n > max_lat) {
        size_t keep = (target > n) ? (target - n) : 0u;
        if (tb->used > keep) {
            size_t drop = tb->used - keep;
            tb->head = (tb->head + drop) % cap;
            tb->used -= drop;
        }
    }
    size_t first = cap - tb->tail;
    if (first >= n) {
        memcpy(tb->samples + tb->tail, mono, n * sizeof(int16_t));
    } else {
        memcpy(tb->samples + tb->tail, mono, first * sizeof(int16_t));
        memcpy(tb->samples, mono + first, (n - first) * sizeof(int16_t));
    }
    tb->tail = (tb->tail + n) % cap;
    tb->used += n;
}

static size_t tel_bus_push_downmixed_16k(iccoa_tel_bus_t *tb, int src_rate, int src_ch,
                                         const int16_t *in_pcm, size_t in_frames) {
    if (!tb || !in_pcm || in_frames == 0u) return 0u;
    if (src_rate < 8000 || src_rate > 96000) src_rate = (int)ICCOA_AUDIO_TEL_RATE;
    if (src_ch != 1 && src_ch != 2) src_ch = 2;

    if (src_rate == (int)ICCOA_AUDIO_TEL_RATE && src_ch == 1) {
        tb->last_rate = src_rate;
        tb->phase_num = 0u;
        tel_bus_push_mono_16k(tb, in_pcm, in_frames);
        return in_frames;
    }

    if (src_rate == (int)ICCOA_AUDIO_TEL_RATE && src_ch == 2) {
        int16_t tmp[512];
        size_t done = 0u;
        while (done < in_frames) {
            size_t chunk = in_frames - done;
            if (chunk > 512u) chunk = 512u;
            for (size_t i = 0; i < chunk; i++) {
                int32_t l = (int32_t)in_pcm[(done + i) * 2u];
                int32_t r = (int32_t)in_pcm[(done + i) * 2u + 1u];
                tmp[i] = (int16_t)((l + r) >> 1);
            }
            tel_bus_push_mono_16k(tb, tmp, chunk);
            done += chunk;
        }
        tb->last_rate = src_rate;
        tb->phase_num = 0u;
        return in_frames;
    }

    if (tb->last_rate != src_rate) {
        tb->last_rate = src_rate;
        tb->phase_num = 0u;
    }
    const uint32_t out_rate = ICCOA_AUDIO_TEL_RATE;
    const uint32_t step_num = (uint32_t)src_rate;
    uint32_t phase = tb->phase_num;
    size_t idx = 0u;
    int16_t tmp[512];
    size_t out_n = 0u;
    size_t total_out = 0u;
    while (idx < in_frames) {
        size_t i1 = (idx + 1u < in_frames) ? (idx + 1u) : idx;
        int32_t s0 = (src_ch == 1)
            ? (int32_t)in_pcm[idx]
            : (((int32_t)in_pcm[idx * 2u] + (int32_t)in_pcm[idx * 2u + 1u]) >> 1);
        int32_t s1 = (src_ch == 1)
            ? (int32_t)in_pcm[i1]
            : (((int32_t)in_pcm[i1 * 2u] + (int32_t)in_pcm[i1 * 2u + 1u]) >> 1);
        int32_t so = s0 + (int32_t)(((int64_t)(s1 - s0) * (int64_t)phase) / (int64_t)out_rate);
        tmp[out_n++] = (int16_t)so;
        total_out++;
        if (out_n == 512u) {
            tel_bus_push_mono_16k(tb, tmp, out_n);
            out_n = 0u;
        }
        phase += step_num;
        while (phase >= out_rate) {
            phase -= out_rate;
            idx++;
        }
    }
    if (out_n > 0u) {
        tel_bus_push_mono_16k(tb, tmp, out_n);
    }
    tb->phase_num = phase;
    return total_out;
}

static size_t tel_bus_pull_locked(iccoa_tel_bus_t *tb, int16_t *out, size_t max_samples) {
    if (!tb || !out || max_samples == 0u || tb->used == 0u) return 0u;
    size_t take = (tb->used < max_samples) ? tb->used : max_samples;
    const size_t cap = ICCOA_AUDIO_TEL_RING_CAP;
    size_t first = cap - tb->head;
    if (first >= take) {
        memcpy(out, tb->samples + tb->head, take * sizeof(int16_t));
    } else {
        memcpy(out, tb->samples + tb->head, first * sizeof(int16_t));
        memcpy(out + first, tb->samples, (take - first) * sizeof(int16_t));
    }
    tb->head = (tb->head + take) % cap;
    tb->used -= take;
    return take;
}

/* ---- FAAD2 2.11 Single-Frame ADTS Decoder ---- */

static void aac_dec_close(iccoa_aac_dec_t *d) {
    if (d->dec) {
        NeAACDecClose(d->dec);
        d->dec = NULL;
    }
    d->inited = 0;
    d->sample_rate = 0;
    d->channels = 0;
    d->err_streak = 0;
}

static int aac_dec_ensure_open(iccoa_aac_dec_t *d) {
    if (d->dec) return 0;
    d->dec = NeAACDecOpen();
    if (!d->dec) return -1;
    NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(d->dec);
    if (cfg) {
        cfg->outputFormat = FAAD_FMT_16BIT;
        cfg->downMatrix = 1;
        cfg->dontUpSampleImplicitSBR = 0;
        NeAACDecSetConfiguration(d->dec, cfg);
    }
    return 0;
}

/* Decode exactly ONE standalone ADTS frame into out_pcm (max_samples int16_t) */
static int aac_decode_single_adts(iccoa_aac_dec_t *d, const uint8_t *adts_frame, size_t len,
                                  int16_t *out_pcm, size_t max_samples,
                                  int *out_rate, int *out_ch) {
    if (!d || !adts_frame || len < 7u || !out_pcm) return -1;
    if (aac_dec_ensure_open(d) != 0) return -1;

    if (!d->inited) {
        unsigned long sr = 0;
        unsigned char ch = 0;
        long consumed = NeAACDecInit(d->dec, (unsigned char *)adts_frame, (unsigned long)len, &sr, &ch);
        if (consumed < 0 || sr == 0 || ch == 0) {
            d->err_streak++;
            if (d->err_streak >= 3) {
                ICCOA_LOGW("AUDIO", "FAAD2 init failed %d consecutive times -> resetting decoder", d->err_streak);
                aac_dec_close(d);
            }
            return -1;
        }
        d->inited = 1;
        d->sample_rate = (int)sr;
        d->channels = (int)ch;
        d->err_streak = 0;
        if ((size_t)consumed >= len) {
            if (out_rate) *out_rate = d->sample_rate;
            if (out_ch)   *out_ch   = d->channels;
            return 0;
        }
        adts_frame += (size_t)consumed;
        len -= (size_t)consumed;
    }

    NeAACDecFrameInfo fi;
    memset(&fi, 0, sizeof(fi));
    int16_t *pcm = (int16_t *)NeAACDecDecode(d->dec, &fi, (unsigned char *)adts_frame, (unsigned long)len);
    if (fi.error != 0) {
        d->err_streak++;
        if (d->err_streak >= 3) {
            ICCOA_LOGW("AUDIO", "FAAD2 decode err_streak=%d (last err=%u) -> resetting decoder",
                       d->err_streak, (unsigned)fi.error);
            aac_dec_close(d);
        }
        return -1;
    }
    d->err_streak = 0;
    if (!pcm || fi.samples == 0) {
        /* FAAD2 priming frame (e.g. first ADTS frame initializes overlap-add): NOT an error! */
        if (fi.samplerate) d->sample_rate = (int)fi.samplerate;
        if (fi.channels)   d->channels    = (int)fi.channels;
        if (out_rate) *out_rate = d->sample_rate;
        if (out_ch)   *out_ch   = d->channels;
        return 0;
    }

    int ch = fi.channels ? (int)fi.channels : (d->channels ? d->channels : 2);
    int sr = fi.samplerate ? (int)fi.samplerate : (d->sample_rate ? d->sample_rate : 48000);
    d->sample_rate = sr;
    d->channels = ch;

    size_t n_samp = (size_t)fi.samples;
    if (n_samp > max_samples) n_samp = max_samples;
    memcpy(out_pcm, pcm, n_samp * sizeof(int16_t));
    if (out_rate) *out_rate = sr;
    if (out_ch)   *out_ch   = ch;
    return (int)(n_samp / (size_t)ch); /* return decoded frames */
}

/* ---- Portable DSI Focus State Machine & Clock/HTTP/Route Helpers ---- */

static uint64_t au_ctx_now_ms(const iccoa_audio_t *ctx) {
    if (ctx && ctx->focus_hooks.now_ms) {
        return ctx->focus_hooks.now_ms(ctx->focus_hooks.user);
    }
#ifdef ICCOA_AUDIO_QNX_ALSA
    return au_now_ms();
#else
    return iccoa_monotonic_ms();
#endif
}

static void au_ctx_sleep_ms(const iccoa_audio_t *ctx, uint32_t ms) {
    if (ms == 0u) return;
    if (ctx && ctx->focus_hooks.sleep_ms) {
        ctx->focus_hooks.sleep_ms(ctx->focus_hooks.user, ms);
        return;
    }
#ifdef ICCOA_AUDIO_QNX_ALSA
    au_sleep_ms(ms);
#else
    iccoa_sleep_ms(ms);
#endif
}

static int au_ctx_http_get(const iccoa_audio_t *ctx, int port, const char *path,
                           char *out_body, size_t body_cap, int timeout_ms) {
    if (out_body && body_cap > 0) out_body[0] = '\0';
    if (ctx && ctx->focus_hooks.http_get) {
        return ctx->focus_hooks.http_get(ctx->focus_hooks.user, port, path,
                                         out_body, body_cap, timeout_ms);
    }
#ifdef ICCOA_AUDIO_QNX_ALSA
    return au_local_http_get(port, path, out_body, body_cap, timeout_ms);
#else
    (void)port;
    (void)path;
    (void)timeout_ms;
    return -1;
#endif
}

/* Unified focus HTTP GET: tries primary :6030 (VWTouaregPlus) first so cars with VWTouaregPlus
 * take the exact original path with zero change; ONLY when code < 0 (TCP connection refused =
 * VWTouaregPlus absent) seamlessly falls back to built-in VWICCOABridge AudioFocusServer :6035. */
static int au_ctx_focus_http_get(iccoa_audio_t *ctx, const char *path,
                                 char *out_body, size_t body_cap,
                                 int timeout_ms, int *out_port) {
    int used_port = ICCOA_AUDIO_FOCUS_PORT_PRIMARY;
    int code = au_ctx_http_get(ctx, ICCOA_AUDIO_FOCUS_PORT_PRIMARY, path,
                               out_body, body_cap, timeout_ms);
    if (code < 0) {
        used_port = ICCOA_AUDIO_FOCUS_PORT_FALLBACK;
        code = au_ctx_http_get(ctx, ICCOA_AUDIO_FOCUS_PORT_FALLBACK, path,
                               out_body, body_cap, timeout_ms);
    }
    if (out_port) *out_port = used_port;
    if (ctx && code >= 0) {
        au_mutex_lock(&ctx->mx);
        ctx->focus_port = used_port;
        au_mutex_unlock(&ctx->mx);
    }
    return code;
}

static int au_compute_pcm_peak(const int16_t *pcm, size_t n_samples) {
    int32_t peak = 0;
    if (!pcm) return 0;
    for (size_t i = 0; i < n_samples; i++) {
        int32_t v = (int32_t)pcm[i];
        int32_t a = (v < 0) ? -v : v;
        if (a > peak) peak = a;
    }
    return (int)peak;
}

static void au_record_music_activity_locked(iccoa_audio_t *ctx, int frame_peak, uint64_t now_m, bool is_aac) {
    if (is_aac) {
        ctx->music_aac_rx_count++;
    }
    ctx->last_music_rx_ms = now_m;
    ctx->recent_music_peak = frame_peak;
    if (frame_peak > 0) {
        ctx->music_non_zero_frames++;
        ctx->music_non_zero_ms = now_m;
        ctx->wd_l2_consecutive = 0u; /* Sound restored -> clear consecutive L2 failure guard */
    }
}

/* Reset route back to primary MPL8/167 unless CLI explicit pref or runtime override file is active. */
static bool au_apply_primary_route_locked(iccoa_audio_t *ctx, bool has_rt_ov,
                                          const char *rt_dev, int rt_conn) {
    const char *target_dev = ICCOA_AUDIO_DEFAULT_DEV;
    int target_conn = ICCOA_AUDIO_DEFAULT_CONN;

    if (ctx->pref_conn > 0 || ctx->pref_dev[0] != '\0') {
        target_conn = (ctx->pref_conn > 0) ? ctx->pref_conn : ICCOA_AUDIO_DEFAULT_CONN;
        if (ctx->pref_dev[0] != '\0') {
            target_dev = ctx->pref_dev;
        } else {
            const char *matched = iccoa_audio_dev_for_conn(target_conn);
            target_dev = matched ? matched : ICCOA_AUDIO_DEFAULT_DEV;
        }
    } else if (has_rt_ov && rt_dev && rt_dev[0] != '\0' && rt_conn > 0) {
        target_dev = rt_dev;
        target_conn = rt_conn;
    }

    bool changed = (ctx->active_conn != target_conn) || (strcmp(ctx->dev_name, target_dev) != 0);
    ctx->active_conn = target_conn;
    snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", target_dev);
    ctx->route_fallback_mask = 0u;
    return changed;
}

/* Schedule next focus acquisition while strictly enforcing >= 400ms post-release cooldown. */
static void au_schedule_focus_retry_locked(iccoa_audio_t *ctx, uint64_t now_m) {
    ctx->focus_tried = 0;
    uint64_t cool_until = (ctx->last_focus_release_ms > 0u)
                        ? (ctx->last_focus_release_ms + (uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS)
                        : 0u;
    ctx->next_focus_retry_ms = (cool_until > now_m) ? cool_until : 0u;
}

static int au_read_ms_ent_src(iccoa_audio_t *ctx, int *out_src, int *out_dst) {
    iccoa_audio_read_ms_ent_fn hook = NULL;
    void *hook_user = NULL;
    if (ctx) {
        au_mutex_lock(&ctx->mx);
        hook = ctx->ms_ent_hook_fn;
        hook_user = ctx->ms_ent_hook_user;
        au_mutex_unlock(&ctx->mx);
    }
    if (hook) {
        return hook(hook_user, out_src, out_dst);
    }
#ifdef ICCOA_AUDIO_QNX_ALSA
    return read_ms_ent_src_readonly(out_src, out_dst);
#else
    (void)out_src;
    (void)out_dst;
    return -1;
#endif
}

static int expected_ms_ent_for_conn(int conn) {
    for (size_t i = 0; i < sizeof(g_fallback_routes) / sizeof(g_fallback_routes[0]); i++) {
        if (g_fallback_routes[i].conn == conn) {
            return g_fallback_routes[i].expected_ms_ent_src;
        }
    }
    return -1;
}

/* v1.8 P1-1: Strict AHUB MS_ENT verification & safe degradation gate.
 *   1. ONLY allow auto-degradation from MPL8/167 -> MPL6/156 when:
 *        info != NULL && info->active_conn == 167 && !info->is_paused && !info->user_muted.
 *   2. NEVER degrade when active_conn != 167 (e.g. active=104 HFP, active=8 mute) or ev=pauseConn!
 *   3. NEVER degrade on MS_ENT == 0 (crossbar disconnected/paused/not yet switched)!
 *      Retry up to 3x at 50ms intervals, and degrade ONLY if a definite non-zero wrong source
 *      (ms_src > 0 && ms_src != 9, e.g. src=3 MPL6) persists across all retries. */
static void verify_ms_ent_after_focus(iccoa_audio_t *ctx, int *conn_io, char *dev_io, size_t dev_cap,
                                      int allow_auto_fallback,
                                      const iccoa_audio_focus_resp_info_t *focus_info) {
    int exp_src = expected_ms_ent_for_conn(*conn_io);
    bool focus_active_for_ent = (focus_info != NULL) &&
                                (focus_info->active_conn == *conn_io) &&
                                !focus_info->is_paused &&
                                !focus_info->user_muted;
    bool can_auto_degrade = (allow_auto_fallback != 0) &&
                            (*conn_io == ICCOA_AUDIO_DEFAULT_CONN) &&
                            (exp_src == 9) &&
                            focus_active_for_ent;

    /* If conn=167 was paused by HFP(104)/announcement(112) or user-muted(8), AHUB MS_ENT is
     * legitimately 0 or owned by another source. Record pending verification & keep MPL8/167
     * untouched — v1.9.2 periodic MS_ENT re-verify & stuck-112 watchdog will self-heal if needed! */
    if (*conn_io == ICCOA_AUDIO_DEFAULT_CONN && focus_info != NULL && !focus_active_for_ent) {
        int ms_src = -1, ms_dst = -1;
        int rc = au_read_ms_ent_src(ctx, &ms_src, &ms_dst);
        uint64_t now_m = au_ctx_now_ms(ctx);
        au_mutex_lock(&ctx->mx);
        ctx->ms_ent_src = (rc == 0) ? ms_src : -1;
        ctx->last_logged_ms_ent_src = ctx->ms_ent_src;
        ctx->ms_ent_verify_pending = 1;
        ctx->ms_ent_last_check_ms = now_m ? now_m : 1u;
        ctx->ms_ent_zero_streak = 0u;
        if (focus_info->active_conn == ICCOA_AUDIO_STUCK_ANN_CONN && ctx->stuck_ann_since_ms == 0u) {
            ctx->stuck_ann_since_ms = now_m ? now_m : 1u;
        }
        au_mutex_unlock(&ctx->mx);
        au_log("AHUB MS_ENT verify deferred (dev=%s conn=%d active=%d paused=%d muted=%d ms_ent=%d) -> keeping MPL8/167 (periodic recheck armed)",
               dev_io, *conn_io, focus_info->active_conn,
               focus_info->is_paused ? 1 : 0, focus_info->user_muted ? 1 : 0,
               (rc == 0) ? ms_src : -1);
        return;
    }

    int ms_src = -1, ms_dst = -1;
    if (au_read_ms_ent_src(ctx, &ms_src, &ms_dst) != 0) {
        au_mutex_lock(&ctx->mx);
        ctx->ms_ent_src = -1;
        ctx->ms_ent_verify_pending = 0;
        au_mutex_unlock(&ctx->mx);
        return;
    }

    if (exp_src >= 0 && ms_src != exp_src) {
        /* Give audioProc SwitchMediator up to 3 x 50ms to finish AHUB crossbar update */
        for (int retry = 0; retry < 3 && ms_src != exp_src; retry++) {
            au_ctx_sleep_ms(ctx, 50);
            (void)au_read_ms_ent_src(ctx, &ms_src, &ms_dst);
        }
    }

    uint64_t now_v = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    ctx->ms_ent_src = ms_src;
    ctx->last_logged_ms_ent_src = ms_src;
    ctx->ms_ent_verify_pending = (exp_src >= 0 && ms_src != exp_src) ? 1 : 0;
    ctx->ms_ent_last_check_ms = now_v ? now_v : 1u;
    ctx->ms_ent_zero_streak = (exp_src > 0 && ms_src == 0) ? 1u : 0u;
    if (exp_src > 0 && ms_src == exp_src) {
        ctx->ms_ent_zero_heal_attempts = 0u;
        ctx->stuck_ann_since_ms = 0u;
        ctx->stuck_ann_heal_attempts = 0u;
    }
    au_mutex_unlock(&ctx->mx);

    au_log("AHUB MS_ENT verify: src=%d dst=%d (expected=%d for dev=%s conn=%d)",
           ms_src, ms_dst, exp_src, dev_io, *conn_io);

    if (can_auto_degrade && ms_src == 0) {
        au_log("AHUB MS_ENT src=0 (disconnected/idle) for dev=/dev/snd/MPL8 conn=167 -> NOT degrading to MPL6/156");
        return;
    }

    /* Degrade to paired { "/dev/snd/MPL6", 156 } ONLY on definite non-zero wrong source (e.g. src=3). */
    if (can_auto_degrade && ms_src > 0 && ms_src != 9) {
        au_log("WARN AHUB MS_ENT mismatch for dev=/dev/snd/MPL8 conn=167 (got non-zero src=%d, expected 9) -> degrading to paired dev=/dev/snd/MPL6 conn=156",
               ms_src);
        char resp2[384];
        int port2 = ICCOA_AUDIO_FOCUS_PORT_PRIMARY;
        int code2 = au_ctx_focus_http_get(ctx, "/audio/focus?conn=156", resp2, sizeof(resp2), 2500, &port2);
        au_strip_crlf(resp2);
        iccoa_audio_focus_resp_info_t info2;
        iccoa_audio_parse_focus_resp(code2, resp2, 156, &info2);
        if (info2.late_confirmed && info2.confirmed_conn == 167) {
            int ms_src2 = -1, ms_dst2 = -1;
            au_ctx_sleep_ms(ctx, 30);
            int rc2 = au_read_ms_ent_src(ctx, &ms_src2, &ms_dst2);
            au_mutex_lock(&ctx->mx);
            ctx->ms_ent_src = (rc2 == 0) ? ms_src2 : -1;
            ctx->ms_ent_verify_pending = (rc2 == 0 && ms_src2 == 9) ? 0 : 1;
            ctx->user_muted = info2.user_muted ? 1 : 0;
            au_mutex_unlock(&ctx->mx);
            au_log("AHUB MS_ENT fallback saw late active=167/ent=167 (port=%d) -> keeping dev=/dev/snd/MPL8 conn=167 ms_ent=%d (%s)",
                   port2, (rc2 == 0) ? ms_src2 : -1, resp2);
        } else if (info2.ok_confirmed || info2.late_confirmed) {
            int ms_src2 = -1, ms_dst2 = -1;
            au_ctx_sleep_ms(ctx, 30);
            int rc2 = au_read_ms_ent_src(ctx, &ms_src2, &ms_dst2);
            *conn_io = 156;
            snprintf(dev_io, dev_cap, "%s", "/dev/snd/MPL6");
            au_mutex_lock(&ctx->mx);
            ctx->active_conn = 156;
            snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", "/dev/snd/MPL6");
            ctx->ms_ent_src = (rc2 == 0) ? ms_src2 : -1;
            ctx->ms_ent_verify_pending = 0;
            ctx->user_muted = info2.user_muted ? 1 : 0;
            ctx->flush_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
            ctx->last_open_fail_ms = 0;
            pthread_cond_signal(&ctx->cv);
#endif
            au_mutex_unlock(&ctx->mx);
            au_log("AHUB MS_ENT fallback OK (port=%d) -> dev=/dev/snd/MPL6 conn=156 ms_ent=%d (%s)",
                   port2, (rc2 == 0) ? ms_src2 : -1, resp2);
            if (info2.user_muted) {
                au_log("WARN DSI audio focus reports active=8 (MUTE_USER): cabin is muted by user; dev=/dev/snd/MPL6 conn=156");
            }
        } else {
            au_log("WARN paired fallback dev=/dev/snd/MPL6 conn=156 focus failed (port=%d http=%d resp=%s) -> keeping dev=%s conn=%d",
                   port2, code2, resp2[0] ? resp2 : "<empty>", dev_io, *conn_io);
        }
    }
}

/* v1.9.2 P0 FIX: Periodic MS_ENT re-verify & self-heal (eliminates permanent "verify deferred"
 * dead end AND keeps HB telemetry honest if an external source steals entertainment focus). */
static void do_ms_ent_refresh_sync(iccoa_audio_t *ctx) {
    char dev_local[64];
    int conn_local = -1;
    int prev_ms = -1;
    int prev_pending = 0;
    int prev_logged = -2;
    au_mutex_lock(&ctx->mx);
    ctx->ms_ent_refresh_req = 0;
    conn_local = ctx->active_conn;
    prev_ms = ctx->ms_ent_src;
    prev_pending = ctx->ms_ent_verify_pending;
    prev_logged = ctx->last_logged_ms_ent_src;
    snprintf(dev_local, sizeof(dev_local), "%s", ctx->dev_name);
    au_mutex_unlock(&ctx->mx);

    int exp_src = expected_ms_ent_for_conn(conn_local);
    int ms_src = -1, ms_dst = -1;
    if (au_read_ms_ent_src(ctx, &ms_src, &ms_dst) != 0) {
        au_mutex_lock(&ctx->mx);
        ctx->ms_ent_verify_pending = 0;
        au_mutex_unlock(&ctx->mx);
        return;
    }
    if (exp_src >= 0 && ms_src != exp_src && prev_pending) {
        au_ctx_sleep_ms(ctx, 50);
        (void)au_read_ms_ent_src(ctx, &ms_src, &ms_dst);
    }

    uint64_t now_m = au_ctx_now_ms(ctx);
    int trigger_zero_heal = 0;
    uint32_t streak_snap = 0u;
    int vact_snap = -1;
    int vent_snap = -1;
    int log_ok = 0;
    int log_warn = 0;

    au_mutex_lock(&ctx->mx);
    ctx->ms_ent_src = ms_src;
    ctx->ms_ent_last_check_ms = now_m ? now_m : 1u;
    vact_snap = ctx->veh_active_conn;
    vent_snap = ctx->veh_active_ent_conn;

    if (exp_src > 0 && ms_src == exp_src) {
        ctx->ms_ent_verify_pending = 0;
        ctx->ms_ent_zero_streak = 0u;
        ctx->ms_ent_zero_heal_attempts = 0u;
        ctx->stuck_ann_since_ms = 0u;
        ctx->stuck_ann_heal_attempts = 0u;
        if (prev_pending || prev_ms != exp_src) {
            log_ok = 1;
        }
        ctx->last_logged_ms_ent_src = ms_src;
    } else if (exp_src > 0 && ms_src == 0) {
        ctx->ms_ent_verify_pending = 1;
        if (prev_logged != 0) {
            log_warn = 1;
            ctx->last_logged_ms_ent_src = 0;
        }
        bool own_active = (ctx->focus_want && ctx->focus_held && !ctx->phone_call_active &&
                           !ctx->user_muted && !ctx->tel_focus_held &&
                           ctx->veh_active_conn == conn_local &&
                           (ctx->veh_active_ent_conn < 0 || ctx->veh_active_ent_conn == conn_local));
        if (own_active) {
            ctx->ms_ent_zero_streak++;
            streak_snap = ctx->ms_ent_zero_streak;
            bool cool_ok = (ctx->ms_ent_zero_last_heal_ms == 0u) ||
                           (now_m >= ctx->ms_ent_zero_last_heal_ms &&
                            (now_m - ctx->ms_ent_zero_last_heal_ms) >= (uint64_t)ICCOA_AUDIO_SELF_HEAL_COOLDOWN_MS);
            if (ctx->ms_ent_zero_streak >= ICCOA_AUDIO_MS_ENT_ZERO_HEAL_CHECKS &&
                ctx->ms_ent_zero_heal_attempts < ICCOA_AUDIO_SELF_HEAL_MAX_TRIES &&
                cool_ok) {
                ctx->ms_ent_zero_streak = 0u;
                ctx->ms_ent_zero_heal_attempts++;
                ctx->ms_ent_zero_last_heal_ms = now_m ? now_m : 1u;
                ctx->ms_ent_heals++;
                ctx->focus_held = 0;
                au_schedule_focus_retry_locked(ctx, now_m);
#ifdef ICCOA_AUDIO_QNX_ALSA
                pthread_cond_signal(&ctx->cv);
#endif
                trigger_zero_heal = 1;
            }
        } else {
            ctx->ms_ent_zero_streak = 0u;
        }
    } else {
        ctx->ms_ent_zero_streak = 0u;
        /* If an external entertainment source genuinely owns activeEntConn (e.g. user switched to Radio/BT),
         * clear pending so we don't fight user source selection; otherwise keep pending for recheck. */
        bool external_ent = (ctx->veh_active_ent_conn > 0 && ctx->veh_active_ent_conn != conn_local);
        ctx->ms_ent_verify_pending = external_ent ? 0 : ((exp_src > 0 && ms_src != exp_src) ? 1 : 0);
        if (prev_logged != ms_src) {
            log_ok = 1;
            ctx->last_logged_ms_ent_src = ms_src;
        }
    }
    au_mutex_unlock(&ctx->mx);

    if (log_ok) {
        au_log("AHUB MS_ENT refreshed: src=%d dst=%d (expected=%d for dev=%s conn=%d active=%d ent=%d)",
               ms_src, ms_dst, exp_src, dev_local, conn_local, vact_snap, vent_snap);
    } else if (log_warn) {
        au_log("WARN AHUB MS_ENT still 0 for dev=%s conn=%d (active=%d ent=%d) -> periodic recheck active",
               dev_local, conn_local, vact_snap, vent_snap);
    }
    if (trigger_zero_heal) {
        au_log("WARN AHUB MS_ENT stuck at 0 for dev=%s conn=%d (%u consecutive checks, active=%d) -> triggering in-place DSI focus self-heal",
               dev_local, conn_local, (unsigned)streak_snap, vact_snap);
    }
}

/* v1.9.2 P0 FIX: Self-heal stuck conn=112 (CL_ANN_AMP_TTS_SDS) that pauses ent=167 with ms_ent=0
 * continuously past ICCOA_AUDIO_STUCK_ANN_HEAL_MS (15s). Invokes :6035/audio/force_release?conn=112
 * strictly outside ctx->mx, re-verifies MS_ENT, and re-acquires MPL8/167 in-place if still muted. */
static void do_stuck_ann_heal_sync(iccoa_audio_t *ctx) {
    char no_heal_path[256];
    char dev_local[64];
    int conn_local = -1;
    int ms_before = -1;
    uint64_t since_ms = 0u;
    uint32_t attempt_no = 0u;
    uint64_t now_m = au_ctx_now_ms(ctx);

    au_mutex_lock(&ctx->mx);
    ctx->stuck_ann_heal_req = 0;
    snprintf(no_heal_path, sizeof(no_heal_path), "%s", ctx->no_ann_heal_path);
    snprintf(dev_local, sizeof(dev_local), "%s", ctx->dev_name);
    conn_local = ctx->active_conn;
    ms_before = ctx->ms_ent_src;
    since_ms = ctx->stuck_ann_since_ms;
    bool still_stuck = (ctx->focus_want && ctx->focus_held && !ctx->phone_call_active &&
                        !ctx->user_muted && !ctx->tel_focus_held &&
                        ctx->veh_active_conn == ICCOA_AUDIO_STUCK_ANN_CONN);
    au_mutex_unlock(&ctx->mx);

    if (!still_stuck) return;
    if (au_flag_exists(no_heal_path)) {
        au_log("Stuck conn=112 self-heal skipped (disabled by %s)", no_heal_path);
        return;
    }

    au_mutex_lock(&ctx->mx);
    ctx->stuck_ann_heal_attempts++;
    attempt_no = ctx->stuck_ann_heal_attempts;
    ctx->stuck_ann_last_heal_ms = now_m ? now_m : 1u;
    au_mutex_unlock(&ctx->mx);

    uint64_t held_ms = (since_ms > 0u && now_m >= since_ms) ? (now_m - since_ms) : 0u;
    au_log("WARN Stuck conn=%d blocked dev=%s conn=%d for %llums (ms_ent=%d, attempt %u/%u) -> invoking :%d/audio/force_release?conn=%d",
           ICCOA_AUDIO_STUCK_ANN_CONN, dev_local, conn_local,
           (unsigned long long)held_ms, ms_before,
           (unsigned)attempt_no, (unsigned)ICCOA_AUDIO_SELF_HEAL_MAX_TRIES,
           ICCOA_AUDIO_FOCUS_PORT_FALLBACK, ICCOA_AUDIO_STUCK_ANN_CONN);

    char path[96], resp[320];
    snprintf(path, sizeof(path), "/audio/force_release?conn=%d&reason=iccoa_wd", ICCOA_AUDIO_STUCK_ANN_CONN);
    int port = ICCOA_AUDIO_FOCUS_PORT_FALLBACK;
    int code = au_ctx_http_get(ctx, port, path, resp, sizeof(resp), 2500);
    au_strip_crlf(resp);
    au_log("DSI force_release conn=%d via :%d -> http=%d resp=%s",
           ICCOA_AUDIO_STUCK_ANN_CONN, port, code, resp[0] ? resp : "<empty>");

    if (code != 200 || strncmp(resp, "OK:", 3) != 0) {
        return;
    }

    int resp_act = -1, resp_ent = -1;
    (void)resp_extract_int_kv(resp, "active=", &resp_act);
    (void)resp_extract_int_kv(resp, "ent=", &resp_ent);
    bool cleared = (strstr(resp, "cleared=true") != NULL);

    au_ctx_sleep_ms(ctx, 80);
    int exp_src = expected_ms_ent_for_conn(conn_local);
    int ms_src = -1, ms_dst = -1;
    int rc_ms = au_read_ms_ent_src(ctx, &ms_src, &ms_dst);
    uint64_t after_m = au_ctx_now_ms(ctx);

    int need_reacq = 0;
    au_mutex_lock(&ctx->mx);
    ctx->stuck_ann_heals++;
    if (resp_act >= 0) {
        ctx->veh_active_conn = resp_act;
        if (resp_act != ICCOA_AUDIO_STUCK_ANN_CONN) {
            ctx->stuck_ann_since_ms = 0u;
        }
    }
    if (resp_ent >= 0) {
        ctx->veh_active_ent_conn = resp_ent;
    }
    if (rc_ms == 0) {
        ctx->ms_ent_src = ms_src;
        ctx->last_logged_ms_ent_src = ms_src;
        ctx->ms_ent_last_check_ms = after_m ? after_m : 1u;
    }
    if (rc_ms == 0 && exp_src > 0 && ms_src == exp_src) {
        ctx->ms_ent_verify_pending = 0;
        ctx->ms_ent_zero_streak = 0u;
        ctx->stuck_ann_since_ms = 0u;
        ctx->stuck_ann_heal_attempts = 0u;
    } else if (cleared && ctx->focus_want && !ctx->phone_call_active && !ctx->user_muted) {
        /* 112 is cleared, but MS_ENT is not yet routed to MPL8/167 -> re-acquire MPL8/167 in-place! */
        ctx->ms_ent_verify_pending = 1;
        ctx->focus_held = 0;
        au_schedule_focus_retry_locked(ctx, after_m);
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
        need_reacq = 1;
    }
    au_mutex_unlock(&ctx->mx);

    if (rc_ms == 0 && exp_src > 0 && ms_src == exp_src) {
        au_log("Stuck conn=%d self-heal RECOVERED cabin audio immediately (dev=%s conn=%d ms_ent=%d)",
               ICCOA_AUDIO_STUCK_ANN_CONN, dev_local, conn_local, ms_src);
    } else if (need_reacq) {
        au_log("Stuck conn=%d cleared (active=%d ent=%d ms_ent=%d) -> scheduled in-place DSI focus reacquire for dev=%s conn=%d",
               ICCOA_AUDIO_STUCK_ANN_CONN, resp_act, resp_ent,
               (rc_ms == 0) ? ms_src : -1, dev_local, conn_local);
    }
}

/* Evaluate periodic MS_ENT re-verify & stuck conn=112 watchdog timers under ctx->mx. */
static void au_eval_ms_ent_watchdog_locked(iccoa_audio_t *ctx, uint64_t now_m) {
    if (!ctx) return;
    if (!ctx->focus_want || !ctx->focus_held || ctx->phone_call_active ||
        ctx->user_muted || ctx->tel_focus_held) {
        ctx->stuck_ann_since_ms = 0u;
        ctx->ms_ent_zero_streak = 0u;
        return;
    }

    int exp_src = expected_ms_ent_for_conn(ctx->active_conn);
    if (exp_src <= 0) return;

    /* 1. Stuck conn=112 (CL_ANN_AMP_TTS_SDS) timer: heal after 15s continuous block */
    if (ctx->veh_active_conn == ICCOA_AUDIO_STUCK_ANN_CONN && ctx->ms_ent_src != exp_src) {
        if (ctx->stuck_ann_since_ms == 0u) {
            ctx->stuck_ann_since_ms = now_m ? now_m : 1u;
        } else if (now_m >= ctx->stuck_ann_since_ms &&
                   (now_m - ctx->stuck_ann_since_ms) >= (uint64_t)ICCOA_AUDIO_STUCK_ANN_HEAL_MS) {
            bool cool_ok = (ctx->stuck_ann_last_heal_ms == 0u) ||
                           (now_m >= ctx->stuck_ann_last_heal_ms &&
                            (now_m - ctx->stuck_ann_last_heal_ms) >= (uint64_t)ICCOA_AUDIO_SELF_HEAL_COOLDOWN_MS);
            if (!ctx->stuck_ann_heal_req &&
                ctx->stuck_ann_heal_attempts < ICCOA_AUDIO_SELF_HEAL_MAX_TRIES &&
                cool_ok) {
                ctx->stuck_ann_heal_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
                pthread_cond_signal(&ctx->cv);
#endif
            }
        }
    } else if (ctx->veh_active_conn != ICCOA_AUDIO_STUCK_ANN_CONN || ctx->ms_ent_src == exp_src) {
        ctx->stuck_ann_since_ms = 0u;
    }

    /* 2. Periodic MS_ENT re-probe every 2s whenever deferred or mismatched */
    bool need_recheck = (ctx->ms_ent_verify_pending != 0) ||
                        (ctx->ms_ent_src >= 0 && ctx->ms_ent_src != exp_src &&
                         (ctx->veh_active_ent_conn < 0 || ctx->veh_active_ent_conn == ctx->active_conn));
    if (need_recheck && !ctx->ms_ent_refresh_req) {
        if (ctx->ms_ent_last_check_ms == 0u ||
            (now_m >= ctx->ms_ent_last_check_ms &&
             (now_m - ctx->ms_ent_last_check_ms) >= (uint64_t)ICCOA_AUDIO_MS_ENT_RECHECK_MS)) {
            ctx->ms_ent_last_check_ms = now_m ? now_m : 1u;
            ctx->ms_ent_refresh_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
            pthread_cond_signal(&ctx->cv);
#endif
        }
    }
}

/* ---- Data-Driven 3-Mode Full-Duplex Call Audio Arbitrator (v1.8 P0-1 & P0-2) ---- */

static int au_is_call_duplex_locked(const iccoa_audio_t *ctx, uint64_t now_m) {
    if (ctx->call_session_active != 0) return 1;
    if (ctx->call_stream_active_mask != 0) return 1;
    if (ctx->voice_bus.used > 0u || ctx->ring_bus.used > 0u) return 1;
    if (ctx->has_call_pcm && now_m >= ctx->last_call_pcm_ms &&
        (now_m - ctx->last_call_pcm_ms) < (uint64_t)ICCOA_AUDIO_CALL_DUPLEX_HOLD_MS) {
        return 1;
    }
    return 0;
}

static void au_eval_call_route_locked(iccoa_audio_t *ctx, uint64_t now_m) {
    bool voice_recent_350 = (ctx->has_call_voice_pcm != 0) &&
                            (now_m >= ctx->last_call_voice_pcm_ms) &&
                            ((now_m - ctx->last_call_voice_pcm_ms) < (uint64_t)ICCOA_AUDIO_CALL_HFP_NO_PCM_MS);
    bool voice_recent_600 = (ctx->has_call_voice_pcm != 0) &&
                            (now_m >= ctx->last_call_voice_pcm_ms) &&
                            ((now_m - ctx->last_call_voice_pcm_ms) < (uint64_t)ICCOA_AUDIO_CALL_TEL_IDLE_MS);
    int duplex_active = au_is_call_duplex_locked(ctx, now_m);
    int prev_yield = ctx->phone_call_active;
    bool call_allowed = (ctx->focus_want != 0 || ctx->call_session_active != 0);
    bool use_tel6 = au_is_tel6_enabled_locked(ctx);

    /* 1. Mode C active (experimental TEL6 / conn=168 held): keep held until stop or 600ms silence */
    if (ctx->tel_focus_held) {
        if (!call_allowed || (ctx->focus_release_req && !ctx->call_session_active) || !voice_recent_600) {
            if (!ctx->tel_release_req) {
                ctx->tel_release_req = 1;
                ctx->call_voice_rx_frames = 0u;
                ctx->tel_probe_attempted = 0;
                ctx->tel_probe_attempts = 0;
                ctx->tel_probe_last_ms = 0u;
                ctx->tel_conflict_warned = 0;
                if (ctx->tel_hfp_yielded && !ctx->session_hfp_yielded && !ctx->call_session_active) {
                    ctx->tel_hfp_restore_req = 1;
                }
#ifdef ICCOA_AUDIO_QNX_ALSA
                pthread_cond_signal(&ctx->cv);
#endif
            }
        } else {
            ctx->call_route_mode = ICCOA_CALL_ROUTE_TEL6_168;
            ctx->phone_call_active = 1;
        }
        return;
    }

    /* 2. Direct manual yield (e.g. explicit HFP yield): pause ALSA & clear music, KEEP ent=167! */
    if (ctx->manual_phone_call_yield) {
        if (!prev_yield) {
            bus_reset(&ctx->music_bus);
            au_reset_all_overlays_locked(ctx);
            ctx->overlay_hold_frames = 0;
        }
        ctx->phone_call_active = 1;
        ctx->call_route_mode = ICCOA_CALL_ROUTE_HFP_YIELD;
        return;
    }

    /* 3. Vehicle BT HFP active (activeConn in {103,104,106,174}) OR experimental Mode C independent TEL6 */
    bool need_independent_tel = (use_tel6 && !ctx->focus_want && ctx->call_session_active != 0 &&
                                 (ctx->has_call_voice_pcm != 0 || ctx->tel_probe_req != 0));
    if (ctx->veh_hfp_active || ctx->tel_probe_req || need_independent_tel) {
        if (!prev_yield) {
            bus_reset(&ctx->music_bus);
            ctx->overlay_hold_frames = 0;
        }
        ctx->phone_call_active = 1;
        /* v1.9.1 P0 FIX:
         *   - Default Mode A (!use_tel6): trigger on-demand HFP yield IMMEDIATELY on call edge
         *     (call_session_active==1, without waiting for 3x type=2 PCM frames!) OR once 3 voice
         *     frames arrive, then stay/resume on live-verified clear MPL8/167 full-duplex!
         *   - Experimental Mode C (use_tel6): probe TEL6/168 once >=3 type=1/2 frames arrive. */
        bool ready_to_probe = (!use_tel6 && ctx->call_session_active != 0) ||
                              (voice_recent_350 && ctx->call_voice_rx_frames >= ICCOA_AUDIO_CALL_TEL_MIN_FRAMES);
        if (ready_to_probe) {
            bool state_changed = (ctx->tel_probe_attempts > 0 &&
                                  ctx->veh_active_conn != ctx->tel_probe_last_veh_conn);
            bool cooldown_ok   = (ctx->tel_probe_attempts > 0 &&
                                  ctx->tel_probe_last_ms > 0u &&
                                  now_m >= ctx->tel_probe_last_ms &&
                                  (now_m - ctx->tel_probe_last_ms) >= (uint64_t)ICCOA_AUDIO_TEL_PROBE_RETRY_MS);
            bool can_probe = (ctx->tel_probe_attempts == 0) ||
                             (ctx->tel_probe_attempts < (int)ICCOA_AUDIO_TEL_PROBE_MAX_TRIES &&
                              (state_changed || cooldown_ok));
            if (can_probe && !ctx->tel_probe_req && call_allowed) {
                ctx->tel_probe_req = 1;
                ctx->call_route_mode = ICCOA_CALL_ROUTE_HFP_YIELD;
#ifdef ICCOA_AUDIO_QNX_ALSA
                pthread_cond_signal(&ctx->cv);
#endif
            } else if (ctx->tel_probe_attempted || ctx->tel_probe_attempts > 0) {
                ctx->call_route_mode = ICCOA_CALL_ROUTE_HFP_CONFLICT;
            } else {
                ctx->call_route_mode = ICCOA_CALL_ROUTE_HFP_YIELD;
            }
        } else {
            ctx->call_route_mode = ICCOA_CALL_ROUTE_HFP_YIELD;
            if (!voice_recent_600) {
                tel_bus_reset(&ctx->tel_bus);
            }
        }
        return;
    }

    /* 4. No BT HFP active: pure USB playback (Mode A full-duplex call on MPL8/167 OR normal) */
    ctx->tel_probe_attempted = 0;
    ctx->tel_probe_attempts = 0;
    ctx->tel_probe_last_ms = 0u;
    ctx->tel_conflict_warned = 0;
    ctx->call_voice_rx_frames = 0u;
    tel_bus_reset(&ctx->tel_bus);
    ctx->phone_call_active = 0;
    ctx->call_route_mode = duplex_active ? ICCOA_CALL_ROUTE_USB_DUPLEX : ICCOA_CALL_ROUTE_NONE;
    if (prev_yield) {
        if (ctx->focus_want && !ctx->focus_held) {
            au_schedule_focus_retry_locked(ctx, now_m);
        }
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
    }
}

/* Session-scoped Tier 1 BT HFP temporary yield on ICCOA foreground entry (mirrors OEM CarPlay;
 * NEVER deletes BT pairing and NEVER touches DSI entertainment focus). */
static void do_session_hfp_yield_sync(iccoa_audio_t *ctx) {
    au_mutex_lock(&ctx->mx);
    ctx->session_hfp_yield_req = 0;
    int already = ctx->session_hfp_yielded;
    au_mutex_unlock(&ctx->mx);

    if (already) return;
    if (au_flag_exists(ICCOA_AUDIO_NO_SESS_HFP_PATH)) {
        au_log("Session BT HFP yield skipped (disabled by %s)", ICCOA_AUDIO_NO_SESS_HFP_PATH);
        return;
    }

    char resp[320];
    int port = ICCOA_AUDIO_FOCUS_PORT_FALLBACK;
    int code = au_ctx_http_get(ctx, port, "/audio/hfp_yield?mode=session", resp, sizeof(resp), 2500);
    au_strip_crlf(resp);
    au_mutex_lock(&ctx->mx);
    ctx->tel_hfp_yield_reqs++;
    if (code == 200 && strncmp(resp, "OK: yielded=true", 16) == 0) {
        ctx->session_hfp_yielded = 1;
        ctx->session_hfp_armed = 1;
        ctx->tel_hfp_yield_ok++;
    } else if (code == 200 && strstr(resp, "armed=true") != NULL) {
        /* Late-arrival BT HFP guard armed on :6035 -> MUST send /audio/hfp_restore on exit! */
        ctx->session_hfp_armed = 1;
    }
    au_mutex_unlock(&ctx->mx);
    au_log("DSI session BT HFP yield via :%d -> http=%d resp=%s",
           port, code, resp[0] ? resp : "<empty>");
}

/* Call HFP conflict handler:
 *   - Default Mode A (!use_tel6, live-verified clear & loud on P2878 MPL8/167):
 *       NEVER touches silent TEL6/168! Immediately calls :6035/audio/hfp_yield?mode=call to
 *       clear OEM BT HFP (104/106/174) and routes full-duplex call audio directly via MPL8/167!
 *   - Experimental Mode C (use_tel6 == true, e.g. /tmp/iccoa_use_tel6):
 *       Probes :6035/audio/focus?conn=168 with auto HFP-yield retry & Mode A fallback. */
static void do_tel_focus_probe_sync(iccoa_audio_t *ctx) {
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_refresh_use_tel6_unlocked(ctx, now_m, true);
    au_mutex_lock(&ctx->mx);
    ctx->tel_probe_req = 0;
    bool call_allowed = (ctx->focus_want != 0 || ctx->call_session_active != 0);
    if (ctx->tel_focus_held || !call_allowed || (ctx->focus_release_req && !ctx->call_session_active)) {
        au_mutex_unlock(&ctx->mx);
        return;
    }
    bool use_tel6 = au_is_tel6_enabled_locked(ctx);
    ctx->tel_probe_attempted = 1;
    ctx->tel_probe_attempts++;
    ctx->tel_probe_last_ms = now_m;
    ctx->tel_probe_last_veh_conn = ctx->veh_active_conn;
    int veh_conn_snap = ctx->veh_active_conn;
    int veh_hfp_snap = ctx->veh_hfp_active;
    int yield_tried_snap = ctx->tel_hfp_yield_tried;
    int focus_want_snap = ctx->focus_want;
    int manual_yield_snap = ctx->manual_phone_call_yield;
    if (use_tel6) {
        ctx->tel_probe_reqs++;
    }
    au_mutex_unlock(&ctx->mx);

    int port = ICCOA_AUDIO_FOCUS_PORT_FALLBACK;

    /* ---- DEFAULT MODE A PATH (!use_tel6): yield HFP directly into live-verified MPL8/167 ---- */
    if (!use_tel6) {
        char yresp[320];
        au_mutex_lock(&ctx->mx);
        ctx->tel_hfp_yield_tried = 1;
        ctx->tel_hfp_yield_reqs++;
        au_mutex_unlock(&ctx->mx);

        int ycode = au_ctx_http_get(ctx, port, "/audio/hfp_yield?mode=call", yresp, sizeof(yresp), 2500);
        au_strip_crlf(yresp);
        au_log("DSI P0 Mode-A call HFP yield via :%d -> http=%d resp=%s",
               port, ycode, yresp[0] ? yresp : "<empty>");

        bool y_ok = (ycode == 200 && strncmp(yresp, "OK:", 3) == 0);
        bool y_cleared = y_ok && (strstr(yresp, "cleared=true") != NULL);
        int y_active = -1;
        if (y_ok) {
            (void)resp_extract_int_kv(yresp, "active=", &y_active);
        }

        if (y_ok && y_cleared && !iccoa_audio_is_hfp_conn(y_active) && !manual_yield_snap) {
            uint64_t now2 = au_ctx_now_ms(ctx);
            char dev_local[64];
            int conn_local = ICCOA_AUDIO_DEFAULT_CONN;
            au_mutex_lock(&ctx->mx);
            ctx->tel_hfp_yielded = 1;
            ctx->tel_hfp_yield_ok++;
            ctx->veh_hfp_active = 0;
            if (y_active >= 0) {
                ctx->veh_active_conn = y_active;
            }
            ctx->phone_call_active = 0;
            ctx->call_route_mode = ICCOA_CALL_ROUTE_USB_DUPLEX;
            /* Ensure ent=167 MPL8 focus is active even if call started with focus_want==0 (Call #1 fix!) */
            ctx->focus_want = 1;
            ctx->focus_release_req = 0;
            if (!ctx->focus_held) {
                au_schedule_focus_retry_locked(ctx, now2);
            }
            snprintf(dev_local, sizeof(dev_local), "%s", ctx->dev_name);
            conn_local = ctx->active_conn;
#ifdef ICCOA_AUDIO_QNX_ALSA
            pthread_cond_signal(&ctx->cv);
#endif
            au_mutex_unlock(&ctx->mx);
            au_log("DSI HFP yielded cleanly (active=%d) -> Mode A USB full-duplex call active on dev=%s conn=%d",
                   y_active, dev_local, conn_local);
            return;
        }

        bool y_did_yield = y_ok && (strstr(yresp, "yielded=true") != NULL ||
                                    strstr(yresp, "yielded=partial") != NULL);
        int emit_warn = 0;
        au_mutex_lock(&ctx->mx);
        if (y_did_yield) ctx->tel_hfp_yielded = 1;
        ctx->call_route_mode = ICCOA_CALL_ROUTE_HFP_CONFLICT;
        if (!ctx->tel_conflict_warned) {
            ctx->tel_conflict_warned = 1;
            emit_warn = 1;
        }
        au_mutex_unlock(&ctx->mx);
        if (emit_warn) {
            int hfp_id = (y_active > 0) ? y_active : (veh_conn_snap > 0 ? veh_conn_snap : 104);
            ICCOA_LOGW("AUDIO",
                       "原车蓝牙 HFP (conn=%d) 正在抢占通话焦点且自动暂离未清除，请在手机蓝牙设置中关闭途锐的‘通话音频’开关以启用清晰 USB 全双工通话 (port=%d http=%d resp=%s)",
                       hfp_id, port, ycode, yresp[0] ? yresp : "<empty>");
        }
        return;
    }

    /* ---- EXPERIMENTAL MODE C PATH (use_tel6 == true): /dev/snd/TEL6 (conn=168) ---- */
    char path[64], resp[384];
    snprintf(path, sizeof(path), "/audio/focus?conn=%d", ICCOA_AUDIO_TEL_CONN);
    int code = au_ctx_http_get(ctx, port, path, resp, sizeof(resp), 2000);
    au_strip_crlf(resp);

    iccoa_audio_focus_resp_info_t info;
    iccoa_audio_parse_focus_resp(code, resp, ICCOA_AUDIO_TEL_CONN, &info);
    bool tel_ok = (info.ok_confirmed || info.late_confirmed) &&
                  !info.is_paused &&
                  (info.active_conn == ICCOA_AUDIO_TEL_CONN);

    /* Safety cleanup before any yield retry if :6035 returned OK/confirmed yet active != 168 */
    if (!tel_ok && code == 200 && (info.ok_confirmed || info.late_confirmed)) {
        char rel_path[64], rel_resp[256];
        snprintf(rel_path, sizeof(rel_path), "/audio/release?conn=%d", ICCOA_AUDIO_TEL_CONN);
        int rel_code = au_ctx_http_get(ctx, port, rel_path, rel_resp, sizeof(rel_resp), 1500);
        au_strip_crlf(rel_resp);
        au_log("DSI TEL6 client-side reject cleanup via :%d (active=%d paused=%d rel_http=%d rel_resp=%s)",
               port, info.active_conn, info.is_paused ? 1 : 0, rel_code,
               rel_resp[0] ? rel_resp : "<empty>");
    }

    /* Automatic HFP yield & retry under Mode C */
    bool hfp_preempted = iccoa_audio_is_hfp_conn(info.active_conn) || (veh_hfp_snap != 0);
    if (!tel_ok && code == 200 && hfp_preempted && !yield_tried_snap) {
        au_mutex_lock(&ctx->mx);
        ctx->tel_hfp_yield_tried = 1;
        ctx->tel_hfp_yield_reqs++;
        au_mutex_unlock(&ctx->mx);

        char yresp[320];
        int ycode = au_ctx_http_get(ctx, port, "/audio/hfp_yield?mode=call", yresp, sizeof(yresp), 2500);
        au_strip_crlf(yresp);
        au_log("DSI P0 auto HFP yield via :%d -> http=%d resp=%s",
               port, ycode, yresp[0] ? yresp : "<empty>");

        if (ycode == 200 && strncmp(yresp, "OK:", 3) == 0) {
            bool y_cleared = (strstr(yresp, "cleared=true") != NULL);
            int y_active = -1;
            (void)resp_extract_int_kv(yresp, "active=", &y_active);

            au_mutex_lock(&ctx->mx);
            ctx->tel_hfp_yielded = 1;
            if (y_cleared) {
                ctx->tel_hfp_yield_ok++;
            }
            ctx->tel_probe_reqs++;
            au_mutex_unlock(&ctx->mx);

            /* Immediately retry TEL6/168 now that HFP preemption has been yielded */
            code = au_ctx_http_get(ctx, port, path, resp, sizeof(resp), 2000);
            au_strip_crlf(resp);
            iccoa_audio_parse_focus_resp(code, resp, ICCOA_AUDIO_TEL_CONN, &info);
            tel_ok = (info.ok_confirmed || info.late_confirmed) &&
                     !info.is_paused &&
                     (info.active_conn == ICCOA_AUDIO_TEL_CONN);

            if (!tel_ok && code == 200 && (info.ok_confirmed || info.late_confirmed)) {
                char rel_path[64], rel_resp[256];
                snprintf(rel_path, sizeof(rel_path), "/audio/release?conn=%d", ICCOA_AUDIO_TEL_CONN);
                (void)au_ctx_http_get(ctx, port, rel_path, rel_resp, sizeof(rel_resp), 1500);
            }

            /* Mode A emergency rescue: if HFP was completely cleared yet TEL6/168 declined -> MPL8/167! */
            if (!tel_ok && y_cleared && !iccoa_audio_is_hfp_conn(y_active) &&
                !iccoa_audio_is_hfp_conn(info.active_conn) &&
                focus_want_snap && !manual_yield_snap) {
                uint64_t now2 = au_ctx_now_ms(ctx);
                au_mutex_lock(&ctx->mx);
                ctx->veh_hfp_active = 0;
                if (y_active >= 0) {
                    ctx->veh_active_conn = y_active;
                }
                ctx->phone_call_active = 0;
                ctx->call_route_mode = ICCOA_CALL_ROUTE_USB_DUPLEX;
                if (!ctx->focus_held) {
                    au_schedule_focus_retry_locked(ctx, now2);
                }
#ifdef ICCOA_AUDIO_QNX_ALSA
                pthread_cond_signal(&ctx->cv);
#endif
                au_mutex_unlock(&ctx->mx);
                au_log("DSI HFP cleared (active=%d) while TEL6/168 declined -> switching call audio to Mode A USB duplex (dev=%s conn=%d)",
                       y_active, ctx->dev_name, ctx->active_conn);
                return;
            }
        }
    }

    if (tel_ok) {
        au_mutex_lock(&ctx->mx);
        bool still_allowed = (ctx->focus_want != 0 || ctx->call_session_active != 0);
        int aborted = (!still_allowed || (ctx->focus_release_req && !ctx->call_session_active));
#ifdef ICCOA_AUDIO_QNX_ALSA
        if (ctx->pb_stop) aborted = 1;
#endif
        if (aborted) {
            ctx->tel_focus_held = 1;
            ctx->tel_release_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
            pthread_cond_signal(&ctx->cv);
#endif
            au_mutex_unlock(&ctx->mx);
            return;
        }
        ctx->tel_focus_held = 1;
        ctx->tel_probe_ok++;
        ctx->call_route_mode = ICCOA_CALL_ROUTE_TEL6_168;
        ctx->phone_call_active = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
        ctx->tel_last_open_fail_ms = 0;
        pthread_cond_signal(&ctx->cv);
#endif
        au_mutex_unlock(&ctx->mx);
        au_log("DSI TEL6 speech focus OK (port=%d) -> dev=%s conn=%d (%s)",
               port, ICCOA_AUDIO_TEL_DEV, ICCOA_AUDIO_TEL_CONN, resp);
        return;
    }

    int emit_warn = 0;
    au_mutex_lock(&ctx->mx);
    ctx->call_route_mode = ICCOA_CALL_ROUTE_HFP_CONFLICT;
    if (!ctx->tel_conflict_warned) {
        ctx->tel_conflict_warned = 1;
        emit_warn = 1;
    }
    au_mutex_unlock(&ctx->mx);

    if (emit_warn) {
        int hfp_id = (info.active_conn > 0) ? info.active_conn : (veh_conn_snap > 0 ? veh_conn_snap : 104);
        ICCOA_LOGW("AUDIO",
                   "原车蓝牙 HFP (conn=%d) 压制了 CarLife 语音通道 (168) 且自动让出未成功，请在手机蓝牙设置中关闭途锐的‘通话音频’开关以启用无损 USB 全双工通话 (port=%d http=%d resp=%s)",
                   hfp_id, port, code, resp[0] ? resp : "<empty>");
    }
}

/* Restore OEM BT HFP service after ICCOA session disconnect / CarPlay yield / power-off / call hangup. */
static void do_hfp_restore_sync(iccoa_audio_t *ctx) {
    au_mutex_lock(&ctx->mx);
    int need = (ctx->tel_hfp_yielded || ctx->session_hfp_yielded || ctx->session_hfp_armed);
    ctx->tel_hfp_restore_req = 0;
    ctx->tel_hfp_yielded = 0;
    ctx->session_hfp_yielded = 0;
    ctx->session_hfp_armed = 0;
    ctx->tel_hfp_yield_tried = 0;
    au_mutex_unlock(&ctx->mx);

    if (!need) return;

    char resp[256];
    int port = ICCOA_AUDIO_FOCUS_PORT_FALLBACK;
    int code = au_ctx_http_get(ctx, port, "/audio/hfp_restore", resp, sizeof(resp), 2000);
    au_strip_crlf(resp);
    au_mutex_lock(&ctx->mx);
    ctx->tel_hfp_restores++;
    au_mutex_unlock(&ctx->mx);
    au_log("DSI BT HFP restored (port=%d http=%d resp=%s)",
           port, code, resp[0] ? resp : "<empty>");
}

/* Mode C cleanup: release ONLY conn=168 strictly via built-in :6035 /audio/release?conn=168,
 * NEVER touching :6030 or ent=167! */
static void do_tel_focus_release_sync(iccoa_audio_t *ctx) {
    au_mutex_lock(&ctx->mx);
    int was_held = ctx->tel_focus_held;
    int restore_hfp = (ctx->tel_hfp_yielded && !ctx->session_hfp_yielded && !ctx->call_session_active);
    ctx->tel_focus_held = 0;
    ctx->tel_release_req = 0;
    tel_bus_reset(&ctx->tel_bus);
    au_mutex_unlock(&ctx->mx);

    if (was_held) {
        char path[64], resp[320];
        snprintf(path, sizeof(path), "/audio/release?conn=%d", ICCOA_AUDIO_TEL_CONN);
        int port = ICCOA_AUDIO_FOCUS_PORT_FALLBACK;
        int code = au_ctx_http_get(ctx, port, path, resp, sizeof(resp), 2000);
        au_strip_crlf(resp);
        au_log("DSI TEL6 speech focus released (port=%d http=%d resp=%s)",
               port, code, resp[0] ? resp : "<empty>");

        if (restore_hfp) {
            do_hfp_restore_sync(ctx);
        }

        int resp_ent = -1;
        (void)resp_extract_int_kv(resp, "ent=", &resp_ent);
        uint64_t now_m = au_ctx_now_ms(ctx);
        au_mutex_lock(&ctx->mx);
        if (resp_ent >= 0 && resp_ent != ctx->active_conn && ctx->focus_want && !ctx->veh_hfp_active) {
            ctx->focus_held = 0;
            au_schedule_focus_retry_locked(ctx, now_m);
        }
        au_eval_call_route_locked(ctx, now_m);
        au_mutex_unlock(&ctx->mx);
        return;
    }

    if (restore_hfp) {
        do_hfp_restore_sync(ctx);
    }

    uint64_t now_m = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    au_eval_call_route_locked(ctx, now_m);
    au_mutex_unlock(&ctx->mx);
}

#ifdef ICCOA_AUDIO_QNX_ALSA

/* Forward declaration for playback_worker_main locked mixer pull */
static size_t mixer_pull_locked(iccoa_audio_t *ctx, int16_t *out_stereo, size_t num_frames);
#endif /* ICCOA_AUDIO_QNX_ALSA */

static void do_focus_begin_sync(iccoa_audio_t *ctx) {
    char dev_local[64];
    char pref_dev_local[64];
    char force_path_local[256];
    char rt_dev[64];
    int rt_conn = -1;

    au_refresh_use_tel6_unlocked(ctx, au_ctx_now_ms(ctx), false);
    au_mutex_lock(&ctx->mx);
    snprintf(force_path_local, sizeof(force_path_local), "%s", ctx->force_dev_path);
    au_mutex_unlock(&ctx->mx);

    /* Read optional /tmp/iccoa_force_audio_dev strictly OUTSIDE ctx->mx */
    bool has_rt_ov = au_read_force_override(force_path_local, rt_dev, sizeof(rt_dev), &rt_conn);

    au_mutex_lock(&ctx->mx);
    if (ctx->focus_held || ctx->phone_call_active || !ctx->focus_want) {
        if (!ctx->focus_held) ctx->focus_tried = 0;
        au_mutex_unlock(&ctx->mx);
        return;
    }
    int pref_conn_local = ctx->pref_conn;
    snprintf(pref_dev_local, sizeof(pref_dev_local), "%s", ctx->pref_dev);
    int allow_auto_fb = (pref_conn_local <= 0 && pref_dev_local[0] == '\0' && !has_rt_ov) ? 1 : 0;

    if (!allow_auto_fb || ctx->route_fallback_mask == 0u) {
        /* Always start from primary MPL8/167 (or explicit CLI / runtime override) */
        (void)au_apply_primary_route_locked(ctx, has_rt_ov, rt_dev, rt_conn);
    }
    int conn_local = (ctx->active_conn > 0) ? ctx->active_conn : ICCOA_AUDIO_DEFAULT_CONN;
    uint32_t fb_mask = ctx->route_fallback_mask;
    uint64_t last_rel_ms = ctx->last_focus_release_ms;
    snprintf(dev_local, sizeof(dev_local), "%s",
             ctx->dev_name[0] ? ctx->dev_name : ICCOA_AUDIO_DEFAULT_DEV);
    au_mutex_unlock(&ctx->mx);

    /* v1.6 P0-1 FIX #1: Enforce >= 400ms cooldown after /audio/release strictly OUTSIDE ctx->mx! */
    if (last_rel_ms > 0u) {
        uint64_t now_c = au_ctx_now_ms(ctx);
        if (now_c >= last_rel_ms &&
            (now_c - last_rel_ms) < (uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS) {
            uint32_t wait_ms = (uint32_t)((uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS - (now_c - last_rel_ms));
            au_log("DSI focus release cooldown active -> waiting %ums before requesting dev=%s conn=%d",
                   (unsigned)wait_ms, dev_local, conn_local);
            au_ctx_sleep_ms(ctx, wait_ms);

            au_mutex_lock(&ctx->mx);
            int abort_acq = (ctx->focus_held || ctx->phone_call_active ||
                             !ctx->focus_want || ctx->focus_release_req);
#ifdef ICCOA_AUDIO_QNX_ALSA
            if (ctx->pb_stop) abort_acq = 1;
#endif
            if (abort_acq && !ctx->focus_held) ctx->focus_tried = 0;
            au_mutex_unlock(&ctx->mx);
            if (abort_acq) return;
        }
    }

    /* v1.6 P0-1 FIX #2: Try primary route (e.g. MPL8/167); if err=0 && confirmed=false
     * (transitional state like ev=fadedIn(21)), retry IN-PLACE after 300ms up to 3 times
     * instead of domino-downgrading immediately! */
    char path[160], resp[384];
    int code = -1;
    iccoa_audio_focus_resp_info_t info;
    memset(&info, 0, sizeof(info));
    snprintf(path, sizeof(path), "/audio/focus?conn=%d", conn_local);

    for (uint32_t attempt = 0u; attempt <= ICCOA_AUDIO_TRANSIT_MAX_RETRIES; attempt++) {
        if (attempt > 0u) {
            au_ctx_sleep_ms(ctx, ICCOA_AUDIO_TRANSIT_RETRY_MS);
            au_mutex_lock(&ctx->mx);
            int abort_acq = (ctx->focus_held || ctx->phone_call_active ||
                             !ctx->focus_want || ctx->focus_release_req);
#ifdef ICCOA_AUDIO_QNX_ALSA
            if (ctx->pb_stop) abort_acq = 1;
#endif
            if (abort_acq && !ctx->focus_held) ctx->focus_tried = 0;
            au_mutex_unlock(&ctx->mx);
            if (abort_acq) return;
        }

        int focus_port = ICCOA_AUDIO_FOCUS_PORT_PRIMARY;
        code = au_ctx_focus_http_get(ctx, path, resp, sizeof(resp), 2500, &focus_port);
        au_strip_crlf(resp);
        if (code == 200) {
            au_mutex_lock(&ctx->mx);
            ctx->focus_requested = 1;
            au_mutex_unlock(&ctx->mx);
        }

        iccoa_audio_parse_focus_resp(code, resp, conn_local, &info);
        if (info.ok_confirmed || info.late_confirmed) {
            int eff_conn = info.confirmed_conn;
            const char *eff_dev = (eff_conn == conn_local)
                                ? dev_local
                                : (iccoa_audio_dev_for_conn(eff_conn) ? iccoa_audio_dev_for_conn(eff_conn) : dev_local);
            char eff_dev_buf[64];
            snprintf(eff_dev_buf, sizeof(eff_dev_buf), "%s", eff_dev);

            au_mutex_lock(&ctx->mx);
            bool dev_changed = (strcmp(ctx->dev_name, eff_dev_buf) != 0);
            ctx->focus_held = 1;
            ctx->focus_tried = 1;
            ctx->next_focus_retry_ms = 0;
            ctx->not_bound_since_ms = 0;
            ctx->active_conn = eff_conn;
            if (info.active_conn >= 0) {
                ctx->veh_active_conn = info.active_conn;
            }
            if (info.ent_conn >= 0) {
                ctx->veh_active_ent_conn = info.ent_conn;
            }
            ctx->user_muted = info.user_muted ? 1 : 0;
            snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", eff_dev_buf);
            if (dev_changed) {
                ctx->flush_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
                ctx->last_open_fail_ms = 0;
#endif
            }
#ifdef ICCOA_AUDIO_QNX_ALSA
            pthread_cond_signal(&ctx->cv);
#endif
            au_mutex_unlock(&ctx->mx);

            au_log("DSI focus %s (port=%d) -> dev=%s conn=%d (%s)",
                   info.late_confirmed ? "late-confirmed OK" : "OK",
                   focus_port, eff_dev_buf, eff_conn, resp);
            if (info.user_muted) {
                au_log("WARN DSI audio focus reports active=8 (MUTE_USER): cabin is muted by user; audio routed to dev=%s conn=%d",
                       eff_dev_buf, eff_conn);
            }
            verify_ms_ent_after_focus(ctx, &eff_conn, eff_dev_buf, sizeof(eff_dev_buf),
                                      allow_auto_fb, &info);
            return;
        }

        if (info.is_transient) {
            if (attempt < ICCOA_AUDIO_TRANSIT_MAX_RETRIES) {
                au_log("WARN DSI focus transient dev=%s conn=%d (port=%d retry %u/%u in %ums, http=%d resp=%s)",
                       dev_local, conn_local, focus_port, (unsigned)(attempt + 1u),
                       (unsigned)ICCOA_AUDIO_TRANSIT_MAX_RETRIES,
                       (unsigned)ICCOA_AUDIO_TRANSIT_RETRY_MS,
                       code, resp[0] ? resp : "<empty>");
                continue;
            }
            au_log("WARN DSI focus transient exhausted dev=%s conn=%d after %u retries (port=%d http=%d resp=%s)",
                   dev_local, conn_local, (unsigned)ICCOA_AUDIO_TRANSIT_MAX_RETRIES,
                   focus_port, code, resp[0] ? resp : "<empty>");
            break;
        }

        au_log("WARN DSI focus req dev=%s conn=%d failed (port=%d http=%d resp=%s)",
               dev_local, conn_local, focus_port, code, resp[0] ? resp : "<empty>");
        break;
    }

    if (allow_auto_fb && code == 200 && !info.not_bound) {
        /* Strict stereo media fallback ONLY: {MPL8,167} -> {MPL6,156} (ZERO ANN8/112 auto-fallback!) */
        for (size_t i = 0; i < sizeof(g_fallback_routes) / sizeof(g_fallback_routes[0]); i++) {
            if (g_fallback_routes[i].conn == conn_local) continue;
            if ((fb_mask & (1u << i)) != 0u) continue;
            int fb_conn = g_fallback_routes[i].conn;
            const char *fb_dev = g_fallback_routes[i].dev;
            snprintf(path, sizeof(path), "/audio/focus?conn=%d", fb_conn);
            int fb_port = ICCOA_AUDIO_FOCUS_PORT_PRIMARY;
            code = au_ctx_focus_http_get(ctx, path, resp, sizeof(resp), 2500, &fb_port);
            au_strip_crlf(resp);
            if (code == 200) {
                au_mutex_lock(&ctx->mx);
                ctx->focus_requested = 1;
                au_mutex_unlock(&ctx->mx);
            }
            iccoa_audio_focus_resp_info_t fb_info;
            iccoa_audio_parse_focus_resp(code, resp, fb_conn, &fb_info);

            /* v1.6 P0-1 FIX #3: If conn=156 response already shows active=167 or ent=167,
             * recognize late-arriving MPL8/167 focus acquisition instead of treating it as failure! */
            if (fb_info.late_confirmed && fb_info.confirmed_conn == ICCOA_AUDIO_DEFAULT_CONN) {
                int eff_conn = ICCOA_AUDIO_DEFAULT_CONN;
                snprintf(dev_local, sizeof(dev_local), "%s", ICCOA_AUDIO_DEFAULT_DEV);
                au_mutex_lock(&ctx->mx);
                bool dev_changed = (strcmp(ctx->dev_name, ICCOA_AUDIO_DEFAULT_DEV) != 0);
                ctx->focus_held = 1;
                ctx->focus_tried = 1;
                ctx->next_focus_retry_ms = 0;
                ctx->active_conn = eff_conn;
                ctx->user_muted = fb_info.user_muted ? 1 : 0;
                snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", ICCOA_AUDIO_DEFAULT_DEV);
                if (dev_changed) {
                    ctx->flush_req = 1;
                }
#ifdef ICCOA_AUDIO_QNX_ALSA
                ctx->last_open_fail_ms = 0;
                pthread_cond_signal(&ctx->cv);
#endif
                au_mutex_unlock(&ctx->mx);
                au_log("DSI focus late-confirmed during fallback(dev=%s conn=%d port=%d) -> dev=/dev/snd/MPL8 conn=167 (%s)",
                       fb_dev, fb_conn, fb_port, resp);
                if (fb_info.user_muted) {
                    au_log("WARN DSI audio focus reports active=8 (MUTE_USER): cabin is muted by user; audio routed to dev=/dev/snd/MPL8 conn=167");
                }
                verify_ms_ent_after_focus(ctx, &eff_conn, dev_local, sizeof(dev_local), 0, &fb_info);
                return;
            }

            if (fb_info.ok_confirmed || fb_info.late_confirmed) {
                int eff_conn = fb_info.confirmed_conn;
                snprintf(dev_local, sizeof(dev_local), "%s", fb_dev);
                au_mutex_lock(&ctx->mx);
                ctx->focus_held = 1;
                ctx->focus_tried = 1;
                ctx->next_focus_retry_ms = 0;
                ctx->active_conn = eff_conn;
                ctx->user_muted = fb_info.user_muted ? 1 : 0;
                snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", fb_dev);
                ctx->flush_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
                ctx->last_open_fail_ms = 0;
                pthread_cond_signal(&ctx->cv);
#endif
                au_mutex_unlock(&ctx->mx);
                au_log("DSI focus paired fallback OK (port=%d) -> dev=%s conn=%d (%s)",
                       fb_port, fb_dev, eff_conn, resp);
                if (fb_info.user_muted) {
                    au_log("WARN DSI audio focus reports active=8 (MUTE_USER): cabin is muted by user; audio routed to dev=%s conn=%d",
                           fb_dev, eff_conn);
                }
                verify_ms_ent_after_focus(ctx, &eff_conn, dev_local, sizeof(dev_local), 0, &fb_info);
                return;
            }
            au_log("WARN DSI focus fallback dev=%s conn=%d failed (port=%d http=%d resp=%s)",
                   fb_dev, fb_conn, fb_port, code, resp[0] ? resp : "<empty>");
        }
    }

    /* v1.9.0 P2-A3 FIX: Shorten cold-boot "DSIAudioManagement not bound yet" retry from 3000ms
     * to 400ms (eliminates the 8-second silent startup window while preserving :6030 ownership).
     * If :6030 remains stuck not_bound for >= 12000ms, try :6035 emergency fallback. */
    uint64_t fail_now = au_ctx_now_ms(ctx);
    if (info.not_bound) {
        au_mutex_lock(&ctx->mx);
        if (ctx->not_bound_since_ms == 0u) {
            ctx->not_bound_since_ms = fail_now ? fail_now : 1u;
        }
        uint64_t stuck_ms = (fail_now >= ctx->not_bound_since_ms)
                          ? (fail_now - ctx->not_bound_since_ms) : 0u;
        au_mutex_unlock(&ctx->mx);

        if (stuck_ms >= (uint64_t)ICCOA_AUDIO_NOT_BOUND_FB_MS) {
            char fb_resp[384];
            int fb_code = au_ctx_http_get(ctx, ICCOA_AUDIO_FOCUS_PORT_FALLBACK,
                                          path, fb_resp, sizeof(fb_resp), 2000);
            au_strip_crlf(fb_resp);
            iccoa_audio_focus_resp_info_t fb6035;
            iccoa_audio_parse_focus_resp(fb_code, fb_resp, conn_local, &fb6035);
            if (fb6035.ok_confirmed || fb6035.late_confirmed) {
                int eff_conn = fb6035.confirmed_conn;
                au_mutex_lock(&ctx->mx);
                ctx->focus_held = 1;
                ctx->focus_tried = 1;
                ctx->focus_port = ICCOA_AUDIO_FOCUS_PORT_FALLBACK;
                ctx->focus_requested = 1;
                ctx->next_focus_retry_ms = 0;
                ctx->not_bound_since_ms = 0;
                ctx->active_conn = eff_conn;
                ctx->user_muted = fb6035.user_muted ? 1 : 0;
#ifdef ICCOA_AUDIO_QNX_ALSA
                pthread_cond_signal(&ctx->cv);
#endif
                au_mutex_unlock(&ctx->mx);
                au_log("DSI focus :6035 fallback OK after :6030 not_bound %llums -> dev=%s conn=%d (%s)",
                       (unsigned long long)stuck_ms, dev_local, eff_conn, fb_resp);
                verify_ms_ent_after_focus(ctx, &eff_conn, dev_local, sizeof(dev_local),
                                          allow_auto_fb, &fb6035);
                return;
            }
        }
    } else {
        au_mutex_lock(&ctx->mx);
        ctx->not_bound_since_ms = 0u;
        au_mutex_unlock(&ctx->mx);
    }

    uint32_t retry_ms = info.not_bound ? ICCOA_AUDIO_NOT_BOUND_RETRY_MS : 3000u;
    au_mutex_lock(&ctx->mx);
    if (!ctx->focus_held) {
        ctx->focus_tried = 0;
        ctx->next_focus_retry_ms = fail_now + (uint64_t)retry_ms;
    }
    au_mutex_unlock(&ctx->mx);
    au_log("WARN DSI focus not acquired (dev=%s conn=%d) -> will retry in %ums",
           dev_local, conn_local, (unsigned)retry_ms);
}

static void do_focus_end_sync(iccoa_audio_t *ctx) {
    au_mutex_lock(&ctx->mx);
    int need_rel = (ctx->focus_held || ctx->focus_requested);
    ctx->focus_held = 0;
    ctx->focus_requested = 0;
    au_mutex_unlock(&ctx->mx);
    if (!need_rel) return;

    char resp[320];
    int rel_port = ICCOA_AUDIO_FOCUS_PORT_PRIMARY;
    int code = au_ctx_focus_http_get(ctx, "/audio/release", resp, sizeof(resp), 2000, &rel_port);
    au_strip_crlf(resp);
    uint64_t rel_done_ms = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    ctx->last_focus_release_ms = rel_done_ms;
    uint64_t cool_until = rel_done_ms + (uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS;
    if (ctx->focus_want && !ctx->focus_held && ctx->next_focus_retry_ms < cool_until) {
        ctx->next_focus_retry_ms = cool_until;
    }
    au_mutex_unlock(&ctx->mx);
    au_log("DSI focus released (port=%d http=%d resp=%s cooldown=%ums)",
           rel_port, code, resp[0] ? resp : "<empty>", (unsigned)ICCOA_AUDIO_RELEASE_COOLDOWN_MS);
}

#ifdef ICCOA_AUDIO_QNX_ALSA

static int open_alsa_pcm_exact(snd_pcm_t **out_pcm, const char *dev_name,
                               int want_rate, int want_ch,
                               int *out_rate, int *out_ch) {
    *out_pcm = NULL;
    snd_pcm_t *pcm = NULL;
    int rc = -1;
    if (dev_name && dev_name[0]) {
        rc = g_alsa.open_name(&pcm, (char *)dev_name, SND_PCM_OPEN_PLAYBACK);
        if (rc < 0) return rc;
    } else {
        int card = 0, dev = 0;
        rc = g_alsa.open_preferred(&pcm, &card, &dev, SND_PCM_OPEN_PLAYBACK);
        if (rc < 0) return rc;
    }

    snd_pcm_channel_info_t pi;
    memset(&pi, 0, sizeof(pi));
    pi.channel = SND_PCM_CHANNEL_PLAYBACK;
    (void)g_alsa.plugin_info(pcm, &pi);

    snd_pcm_channel_params_t pp;
    memset(&pp, 0, sizeof(pp));
    pp.mode = SND_PCM_MODE_BLOCK;
    pp.channel = SND_PCM_CHANNEL_PLAYBACK;
    pp.start_mode = SND_PCM_START_DATA;
    pp.stop_mode = SND_PCM_STOP_STOP;
    int rate_eff = (want_rate > 0) ? want_rate : (int)ICCOA_AUDIO_OUT_RATE;
    int ch_eff = (want_ch > 0) ? want_ch : 2;
    int want_frag = ch_eff * 2 * (rate_eff / 50); /* 20ms: 3840B @ 48k/2ch, 640B @ 16k/1ch */
    pp.buf.block.frag_size = (pi.max_fragment_size > 0 && pi.max_fragment_size < want_frag)
                                ? pi.max_fragment_size : want_frag;
    if (pp.buf.block.frag_size < 256) pp.buf.block.frag_size = 256;
    pp.buf.block.frags_max = ICCOA_AUDIO_ALSA_FRAGS_MAX;
    pp.buf.block.frags_min = 1;
    pp.format.interleave = 1;
    pp.format.rate = want_rate;
    pp.format.voices = want_ch;
    pp.format.format = SND_PCM_SFMT_S16_LE;

    rc = g_alsa.plugin_params(pcm, &pp);
    if (rc < 0) { g_alsa.close(pcm); return rc; }
    rc = g_alsa.plugin_prepare(pcm, SND_PCM_CHANNEL_PLAYBACK);
    if (rc < 0) { g_alsa.close(pcm); return rc; }

    *out_pcm = pcm;
    if (out_rate) *out_rate = pp.format.rate;
    if (out_ch)   *out_ch   = pp.format.voices;
    return 0;
}

static int ensure_alsa_open_worker(iccoa_audio_t *ctx) {
    if (ctx->pcm && ctx->pcm_rate > 0) return 0;
    if (load_alsa_api() != 0) return -1;

    uint64_t now = au_now_ms();
    if (ctx->last_open_fail_ms && (now - ctx->last_open_fail_ms < 2500ULL)) return -1;

    char dev_local[64];
    char pref_dev_local[64];
    int pref_conn_local = -1;
    int conn_local = -1;
    au_mutex_lock(&ctx->mx);
    if (!ctx->focus_want || ctx->phone_call_active) {
        au_mutex_unlock(&ctx->mx);
        return -1;
    }
    snprintf(dev_local, sizeof(dev_local), "%s", ctx->dev_name);
    snprintf(pref_dev_local, sizeof(pref_dev_local), "%s", ctx->pref_dev);
    pref_conn_local = ctx->pref_conn;
    conn_local = ctx->active_conn;
    au_mutex_unlock(&ctx->mx);

    int want_c = (int)ICCOA_AUDIO_OUT_CHANNELS;
    if (strstr(dev_local, "ANN8") || strstr(dev_local, "ANN_M") || strstr(dev_local, "ANN4")) {
        want_c = 1;
    }

    int got_r = 0, got_c = 0;
    snd_pcm_t *pcm = NULL;
    int rc = open_alsa_pcm_exact(&pcm, dev_local, (int)ICCOA_AUDIO_OUT_RATE, want_c, &got_r, &got_c);
    if (rc < 0 && want_c == 2 && rc != -EAGAIN && rc != -ENOENT && rc != -EBUSY) {
        rc = open_alsa_pcm_exact(&pcm, dev_local, (int)ICCOA_AUDIO_OUT_RATE, 1, &got_r, &got_c);
    }
    if (rc == 0 && pcm) {
        au_mutex_lock(&ctx->mx);
        ctx->pcm = pcm;
        ctx->pcm_rate = got_r;
        ctx->pcm_ch = got_c;
        au_mutex_unlock(&ctx->mx);
        au_log("ALSA playback ready dev=%s conn=%d rate=%dHz ch=%d", dev_local, conn_local, got_r, got_c);
        return 0;
    }

    au_log("WARN ALSA open dev=%s (conn=%d) failed rc=%d (%s)",
           dev_local, conn_local, rc, g_alsa.strerror ? g_alsa.strerror(rc) : "?");

    /* Auto-paired stereo media route degradation on open error / EBUSY:
     * {MPL8,167} -> {MPL6,156} ONLY (NEVER auto-degrade to mono ANN8/112!). */
    char force_path_local[256];
    au_mutex_lock(&ctx->mx);
    snprintf(force_path_local, sizeof(force_path_local), "%s", ctx->force_dev_path);
    au_mutex_unlock(&ctx->mx);
    bool has_rt_ov = au_read_force_override(force_path_local, NULL, 0, NULL);
    if (pref_conn_local <= 0 && pref_dev_local[0] == '\0' && !has_rt_ov) {
        const size_t n_routes = sizeof(g_fallback_routes) / sizeof(g_fallback_routes[0]);
        au_mutex_lock(&ctx->mx);
        for (size_t i = 0; i < n_routes; i++) {
            if (strcmp(g_fallback_routes[i].dev, dev_local) == 0) {
                ctx->route_fallback_mask |= (1u << i);
                break;
            }
        }
        int next_idx = -1;
        for (size_t i = 0; i < n_routes; i++) {
            if ((ctx->route_fallback_mask & (1u << i)) == 0u) {
                next_idx = (int)i;
                break;
            }
        }
        if (next_idx >= 0) {
            const iccoa_audio_route_pair_t *nr = &g_fallback_routes[next_idx];
            snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", nr->dev);
            ctx->active_conn = nr->conn;
            ctx->focus_held = 0;
            ctx->focus_tried = 0;
            ctx->next_focus_retry_ms = 0;
            ctx->last_open_fail_ms = 0;
            au_mutex_unlock(&ctx->mx);
            au_log("WARN ALSA open fallback -> switching strict paired route to dev=%s conn=%d",
                   nr->dev, nr->conn);
            return -1;
        }
        /* All routes tried in this cycle: reset mask and backoff 2500ms from primary MPL8/167 */
        ctx->route_fallback_mask = 0u;
        snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", g_fallback_routes[0].dev);
        ctx->active_conn = g_fallback_routes[0].conn;
        ctx->focus_held = 0;
        ctx->focus_tried = 0;
        ctx->next_focus_retry_ms = now + 2500ULL;
        ctx->last_open_fail_ms = now;
        au_mutex_unlock(&ctx->mx);
        return -1;
    }

    ctx->last_open_fail_ms = now;
    return -1;
}

static void close_alsa_worker(iccoa_audio_t *ctx) {
    au_mutex_lock(&ctx->mx);
    snd_pcm_t *pcm = ctx->pcm;
    ctx->pcm = NULL;
    ctx->pcm_rate = 0;
    ctx->pcm_ch = 0;
    au_mutex_unlock(&ctx->mx);
    if (pcm) {
        if (g_alsa.plugin_flush) (void)g_alsa.plugin_flush(pcm, SND_PCM_CHANNEL_PLAYBACK);
        if (g_alsa.close) (void)g_alsa.close(pcm);
    }
}

static int ensure_tel_alsa_open_worker(iccoa_audio_t *ctx) {
    if (ctx->tel_pcm && ctx->tel_pcm_rate > 0) return 0;
    if (load_alsa_api() != 0) return -1;

    uint64_t now = au_now_ms();
    if (ctx->tel_last_open_fail_ms && (now - ctx->tel_last_open_fail_ms < 1500ULL)) return -1;

    int got_r = 0, got_c = 0;
    snd_pcm_t *pcm = NULL;
    int rc = open_alsa_pcm_exact(&pcm, ICCOA_AUDIO_TEL_DEV,
                                 (int)ICCOA_AUDIO_TEL_RATE, (int)ICCOA_AUDIO_TEL_CHANNELS,
                                 &got_r, &got_c);
    if (rc == 0 && pcm) {
        au_mutex_lock(&ctx->mx);
        ctx->tel_pcm = pcm;
        ctx->tel_pcm_rate = got_r;
        ctx->tel_pcm_ch = got_c;
        au_mutex_unlock(&ctx->mx);
        au_log("ALSA TEL6 playback ready dev=%s conn=%d rate=%dHz ch=%d",
               ICCOA_AUDIO_TEL_DEV, ICCOA_AUDIO_TEL_CONN, got_r, got_c);
        return 0;
    }

    ctx->tel_last_open_fail_ms = now;
    au_log("WARN ALSA TEL6 open dev=%s (conn=%d) failed rc=%d (%s)",
           ICCOA_AUDIO_TEL_DEV, ICCOA_AUDIO_TEL_CONN, rc,
           g_alsa.strerror ? g_alsa.strerror(rc) : "?");
    return -1;
}

static void close_tel_alsa_worker(iccoa_audio_t *ctx) {
    au_mutex_lock(&ctx->mx);
    snd_pcm_t *pcm = ctx->tel_pcm;
    ctx->tel_pcm = NULL;
    ctx->tel_pcm_rate = 0;
    ctx->tel_pcm_ch = 0;
    au_mutex_unlock(&ctx->mx);
    if (pcm) {
        if (g_alsa.plugin_flush) (void)g_alsa.plugin_flush(pcm, SND_PCM_CHANNEL_PLAYBACK);
        if (g_alsa.close) (void)g_alsa.close(pcm);
    }
}

static void *playback_worker_main(void *arg) {
    iccoa_audio_t *ctx = (iccoa_audio_t *)arg;
    au_boost_thread_prio_qnx(4, "playback");
    int16_t mix_buf[3840 * 2];    /* up to 80ms (4 x 20ms) @ 48kHz stereo for wireless startup burst */
    int16_t mono_buf[3840];
    int16_t tel_buf[320];         /* 20ms @ 16kHz mono for /dev/snd/TEL6 */
    bool need_prebuf = true;
    bool burst_prefill_on_start = true;
    bool idle_prepare_needed = false;
    uint64_t empty_since_ms = 0;
    uint64_t last_hb_ms = au_now_ms();
    uint64_t last_werr_log_ms = 0;
    uint64_t last_tel_werr_log_ms = 0;
    int write_err_streak = 0;
    int tel_write_err_streak = 0;

    for (;;) {
        int do_flush = 0;
        int do_focus_acq = 0;
        int do_focus_rel = 0;
        int do_tel_probe = 0;
        int do_tel_rel = 0;
        int do_tel_close_only = 0;
        int do_sess_hfp_yield = 0;
        int do_hfp_restore = 0;
        int do_ms_ent_ref = 0;
        int do_stuck_ann_heal = 0;
        int need_open_alsa = 0;
        int need_open_tel = 0;
        size_t frames = 0;
        size_t tel_samples = 0;

        au_mutex_lock(&ctx->mx);
        for (;;) {
            if (ctx->pb_stop) {
                do_tel_rel = ctx->tel_focus_held ? 1 : 0;
                do_hfp_restore = (ctx->tel_hfp_yielded || ctx->session_hfp_yielded || ctx->session_hfp_armed) ? 1 : 0;
                do_focus_rel = (ctx->focus_held || ctx->focus_requested);
                break;
            }
            if (ctx->tel_release_req) {
                ctx->tel_release_req = 0;
                tel_bus_reset(&ctx->tel_bus);
                do_tel_rel = 1;
                break;
            }
            if (ctx->tel_hfp_restore_req && !ctx->tel_focus_held) {
                ctx->tel_hfp_restore_req = 0;
                do_hfp_restore = 1;
                break;
            }
            if (ctx->session_hfp_yield_req && !ctx->session_hfp_yielded) {
                ctx->session_hfp_yield_req = 0;
                do_sess_hfp_yield = 1;
                break;
            }
            if (ctx->focus_release_req) {
                ctx->focus_release_req = 0;
                ctx->focus_tried = 0;
                ctx->next_focus_retry_ms = 0;
                ctx->flush_req = 0;
                ctx->stuck_ann_since_ms = 0u;
                ctx->stuck_ann_heal_req = 0;
                ctx->ms_ent_zero_streak = 0u;
                bus_reset(&ctx->music_bus);
                au_reset_all_overlays_locked(ctx);
                if (!ctx->call_session_active) {
                    tel_bus_reset(&ctx->tel_bus);
                    if (ctx->tel_focus_held) do_tel_rel = 1;
                    if (ctx->tel_hfp_yielded && !ctx->session_hfp_yielded && !ctx->session_hfp_armed) do_hfp_restore = 1;
                }
                need_prebuf = true;
                burst_prefill_on_start = true;
                idle_prepare_needed = false;
                empty_since_ms = 0;
                do_flush = 1;
                do_focus_rel = 1;
                break;
            }
            if (ctx->tel_probe_req) {
                do_tel_probe = 1;
                break;
            }
            if (ctx->stuck_ann_heal_req) {
                ctx->stuck_ann_heal_req = 0;
                do_stuck_ann_heal = 1;
                break;
            }
            if (ctx->ms_ent_refresh_req) {
                ctx->ms_ent_refresh_req = 0;
                do_ms_ent_ref = 1;
                break;
            }

            uint64_t now_m = au_now_ms();
            int focus_pending = (ctx->focus_want && !ctx->focus_held &&
                                 !ctx->focus_tried && !ctx->phone_call_active);
            uint64_t rel_cool_until = (ctx->last_focus_release_ms > 0u)
                                    ? (ctx->last_focus_release_ms + (uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS)
                                    : 0u;
            uint64_t eff_retry_ms = (rel_cool_until > ctx->next_focus_retry_ms)
                                  ? rel_cool_until : ctx->next_focus_retry_ms;
            if (focus_pending && (eff_retry_ms == 0 || now_m >= eff_retry_ms)) {
                ctx->focus_tried = 1;
                do_focus_acq = 1;
                break;
            }

            if (ctx->flush_req) {
                ctx->flush_req = 0;
                bus_reset(&ctx->music_bus);
                au_reset_all_overlays_locked(ctx);
                need_prebuf = true;
                burst_prefill_on_start = true;
                idle_prepare_needed = false;
                empty_since_ms = 0;
                do_flush = 1;
                break;
            }

            /* P1 focus_want gate: NEVER reopen or write MPL8 ALSA while focus_want==0!
             * v1.9.0 P0 FIX: Still allow independent TEL6/168 speech channel when call_session_active! */
            if (!ctx->focus_want) {
                if (ctx->pcm != NULL) {
                    need_prebuf = true;
                    burst_prefill_on_start = true;
                    idle_prepare_needed = false;
                    empty_since_ms = 0;
                    do_flush = 1;
                    break;
                }
                if (ctx->call_session_active && ctx->tel_focus_held) {
                    /* Fall through to Mode C TEL6/168 playback block below! */
                } else {
                    if (ctx->tel_pcm != NULL) {
                        do_tel_close_only = 1;
                        break;
                    }
                    pthread_cond_wait(&ctx->cv, &ctx->mx);
                    continue;
                }
            }

            /* v1.8/v1.9 Mode C: /dev/snd/TEL6 (conn=168) 16kHz 1ch HW-AEC speech playback */
            if (ctx->tel_focus_held) {
                au_eval_call_route_locked(ctx, now_m);
                if (ctx->tel_release_req) {
                    ctx->tel_release_req = 0;
                    tel_bus_reset(&ctx->tel_bus);
                    do_tel_rel = 1;
                    break;
                }
                if (ctx->tel_bus.used > 0u) {
                    if (!ctx->tel_pcm || ctx->tel_pcm_rate <= 0) {
                        need_open_tel = 1;
                        break;
                    }
                    tel_samples = tel_bus_pull_locked(&ctx->tel_bus, tel_buf, 320u);
                    if (tel_samples > 0u) {
                        break;
                    }
                }
                struct timespec ts;
                au_make_cond_deadline(&ts, 100u);
                (void)pthread_cond_timedwait(&ctx->cv, &ctx->mx, &ts);
                continue;
            } else if (ctx->tel_pcm != NULL) {
                do_tel_close_only = 1;
                break;
            }

            /* v1.9.0 P1-A2 FIX: While focus is NOT yet held (e.g. cold boot "DSIAudioManagement not
             * bound yet" first 8s) and ALSA is not opened yet, NEVER open/write MPL8 prematurely
             * (eliminates 29/43 boot underruns!). Keep rings fresh <= 80ms and wait cleanly for retry. */
            if (!ctx->focus_held && ctx->pcm == NULL) {
                au_trim_bus_to_wm_locked(&ctx->music_bus, au_music_target_wm_locked(ctx));
                au_trim_bus_to_wm_locked(&ctx->voice_bus, ICCOA_AUDIO_TARGET_WM_FRAMES);
                au_trim_bus_to_wm_locked(&ctx->ring_bus, ICCOA_AUDIO_TARGET_WM_FRAMES);
                au_trim_bus_to_wm_locked(&ctx->prompt_bus, ICCOA_AUDIO_TARGET_WM_FRAMES);
                uint32_t wait_ms = 200u;
                if (focus_pending && eff_retry_ms > now_m) {
                    uint64_t rem = eff_retry_ms - now_m;
                    wait_ms = (rem > 500ULL) ? 500u : (uint32_t)rem;
                    if (wait_ms < 5u) wait_ms = 5u;
                }
                struct timespec ts;
                au_make_cond_deadline(&ts, wait_ms);
                (void)pthread_cond_timedwait(&ctx->cv, &ctx->mx, &ts);
                continue;
            }

            /* v1.6 P0-1: During the short <=400ms post-release cooldown window while ALSA is closed,
             * wait cleanly on cv (lock released by timedwait!) before re-acquiring MPL8/167. */
            if (focus_pending && rel_cool_until > now_m && ctx->pcm == NULL) {
                uint64_t rem = rel_cool_until - now_m;
                uint32_t wait_ms = (rem > (uint64_t)ICCOA_AUDIO_RELEASE_COOLDOWN_MS)
                                 ? ICCOA_AUDIO_RELEASE_COOLDOWN_MS : (uint32_t)rem;
                if (wait_ms < 5u) wait_ms = 5u;
                struct timespec ts;
                au_make_cond_deadline(&ts, wait_ms);
                (void)pthread_cond_timedwait(&ctx->cv, &ctx->mx, &ts);
                continue;
            }

            size_t avail = au_max_avail_locked(ctx);
            if (ctx->phone_call_active || avail == 0u) {
                if (empty_since_ms == 0) {
                    empty_since_ms = now_m;
                } else if (now_m >= empty_since_ms &&
                           (now_m - empty_since_ms) >= (uint64_t)ICCOA_AUDIO_IDLE_PREPARE_MS) {
                    need_prebuf = true;
                    burst_prefill_on_start = true;
                    idle_prepare_needed = true;
                }
                if (focus_pending && eff_retry_ms > now_m) {
                    uint64_t rem = eff_retry_ms - now_m;
                    uint32_t wait_ms = (rem > 500ULL) ? 500u : (uint32_t)rem;
                    if (wait_ms < 10u) wait_ms = 10u;
                    struct timespec ts;
                    au_make_cond_deadline(&ts, wait_ms);
                    (void)pthread_cond_timedwait(&ctx->cv, &ctx->mx, &ts);
                } else {
                    pthread_cond_wait(&ctx->cv, &ctx->mx);
                }
                continue;
            }

            /* Re-arm startup prebuffer & silent ALSA prepare if buffer stayed empty for >= 60ms */
            if (empty_since_ms != 0) {
                if (now_m >= empty_since_ms &&
                    (now_m - empty_since_ms) >= (uint64_t)ICCOA_AUDIO_IDLE_PREPARE_MS) {
                    need_prebuf = true;
                    burst_prefill_on_start = true;
                    idle_prepare_needed = true;
                }
                empty_since_ms = 0;
            }

            /* Open ALSA BEFORE clearing need_prebuf so the very first hardware write always benefits
             * from the full prebuffer burst (fixes v1.8 startup urun after ALSA open/reopen!). */
            if (!ctx->pcm || ctx->pcm_rate <= 0) {
                need_open_alsa = 1;
                break;
            }

            /* v1.9.1 / v2.0.7 Startup prebuffer smoothing:
             *   - Wired Music:    80ms (3840 frames) / max wait 85ms (0 urun verified on car!)
             *   - Wireless Music: 200ms (9600 frames) / max wait 240ms (burst <=80ms -> >=120ms ring cushion!)
             *   - Call/Ring/TTS:  60ms (2880 frames) / max wait 65ms (absorbs 40ms S26U packets!). */
            bool is_low_lat = (au_is_call_duplex_locked(ctx, now_m) != 0) ||
                              (au_max_overlay_used_locked(ctx) > 0u) ||
                              (ctx->overlay_hint_mask != 0);
            bool wl_mode = (ctx->wireless_mode != 0);
            size_t prebuf_target = iccoa_audio_calc_prebuf_frames_mode(is_low_lat, wl_mode);
            if (need_prebuf && avail < prebuf_target) {
                uint64_t wait_cap = (uint64_t)iccoa_audio_calc_prebuf_wait_ms(is_low_lat, wl_mode);
                uint64_t pre_deadline = now_m + wait_cap;
                while (!ctx->pb_stop && !ctx->flush_req && !ctx->focus_release_req &&
                       !ctx->tel_probe_req && !ctx->tel_release_req && !ctx->ms_ent_refresh_req &&
                       !ctx->stuck_ann_heal_req &&
                       !ctx->session_hfp_yield_req && !ctx->tel_hfp_restore_req &&
                       ctx->focus_want && !ctx->phone_call_active && !ctx->tel_focus_held) {
                    uint64_t cur_m = au_now_ms();
                    bool cur_low_lat = (au_is_call_duplex_locked(ctx, cur_m) != 0) ||
                                       (au_max_overlay_used_locked(ctx) > 0u) ||
                                       (ctx->overlay_hint_mask != 0);
                    wl_mode = (ctx->wireless_mode != 0);
                    prebuf_target = iccoa_audio_calc_prebuf_frames_mode(cur_low_lat, wl_mode);
                    avail = au_max_avail_locked(ctx);
                    if (avail >= prebuf_target) break;
                    if (cur_low_lat && !is_low_lat) {
                        uint64_t call_dl = now_m + (uint64_t)ICCOA_AUDIO_PREBUF_CALL_WAIT_MS;
                        if (call_dl < pre_deadline) pre_deadline = call_dl;
                        is_low_lat = true;
                    }
                    if (cur_m >= pre_deadline) break;
                    struct timespec ts;
                    au_make_cond_deadline(&ts, (uint32_t)(pre_deadline - cur_m));
                    int wrc = pthread_cond_timedwait(&ctx->cv, &ctx->mx, &ts);
                    if (wrc == ETIMEDOUT) break;
                }
                if (ctx->pb_stop || ctx->flush_req || ctx->focus_release_req ||
                    ctx->tel_probe_req || ctx->tel_release_req || ctx->ms_ent_refresh_req ||
                    ctx->stuck_ann_heal_req ||
                    ctx->session_hfp_yield_req || ctx->tel_hfp_restore_req ||
                    !ctx->focus_want || ctx->phone_call_active || ctx->tel_focus_held) {
                    continue;
                }
                need_prebuf = false;
                avail = au_max_avail_locked(ctx);
                if (avail == 0u) continue;
            } else if (need_prebuf) {
                need_prebuf = false;
            }

            /* v1.9.1 / v2.0.7: On fresh ALSA start/resume, burst-prefill via iccoa_audio_calc_burst_frames_mode()
             * (wired music <=60ms; wireless music <=80ms leaving >=120ms cushion; call/ring <=40ms). */
            size_t want = 0u;
            if (burst_prefill_on_start) {
                burst_prefill_on_start = false;
                want = iccoa_audio_calc_burst_frames_mode(avail, is_low_lat, ctx->wireless_mode != 0);
            } else {
                want = iccoa_audio_calc_pull_frames(avail, false);
            }
            if (want == 0u) {
                uint64_t tail_deadline = au_now_ms() + 12ULL;
                while (!ctx->pb_stop && !ctx->flush_req && !ctx->focus_release_req &&
                       !ctx->tel_probe_req && !ctx->tel_release_req && !ctx->ms_ent_refresh_req &&
                       !ctx->stuck_ann_heal_req &&
                       !ctx->session_hfp_yield_req && !ctx->tel_hfp_restore_req &&
                       ctx->focus_want && !ctx->phone_call_active && !ctx->tel_focus_held) {
                    avail = au_max_avail_locked(ctx);
                    if (avail >= 960u) break;
                    uint64_t cur_m = au_now_ms();
                    if (cur_m >= tail_deadline) break;
                    struct timespec ts;
                    au_make_cond_deadline(&ts, (uint32_t)(tail_deadline - cur_m));
                    int wrc = pthread_cond_timedwait(&ctx->cv, &ctx->mx, &ts);
                    if (wrc == ETIMEDOUT) break;
                }
                if (ctx->pb_stop || ctx->flush_req || ctx->focus_release_req ||
                    ctx->tel_probe_req || ctx->tel_release_req || ctx->ms_ent_refresh_req ||
                    ctx->stuck_ann_heal_req ||
                    ctx->session_hfp_yield_req || ctx->tel_hfp_restore_req ||
                    !ctx->focus_want || ctx->phone_call_active || ctx->tel_focus_held) {
                    continue;
                }
                avail = au_max_avail_locked(ctx);
                want = iccoa_audio_calc_pull_frames(avail, true);
                if (want == 0u) continue;
            }

            frames = mixer_pull_locked(ctx, mix_buf, want);
            break;
        }
        int stop_now = ctx->pb_stop;
        au_mutex_unlock(&ctx->mx);

        if (stop_now) {
            close_tel_alsa_worker(ctx);
            close_alsa_worker(ctx);
            if (do_tel_rel) do_tel_focus_release_sync(ctx);
            if (do_hfp_restore) do_hfp_restore_sync(ctx);
            if (do_focus_rel) do_focus_end_sync(ctx);
            break;
        }
        if (do_tel_rel && !do_focus_rel) {
            tel_write_err_streak = 0;
            close_tel_alsa_worker(ctx);
            do_tel_focus_release_sync(ctx);
            continue;
        }
        if (do_hfp_restore && !do_focus_rel) {
            do_hfp_restore_sync(ctx);
            continue;
        }
        if (do_sess_hfp_yield) {
            do_session_hfp_yield_sync(ctx);
            continue;
        }
        if (do_tel_close_only) {
            tel_write_err_streak = 0;
            close_tel_alsa_worker(ctx);
            continue;
        }
        if (do_tel_probe) {
            do_tel_focus_probe_sync(ctx);
            continue;
        }
        if (do_stuck_ann_heal) {
            do_stuck_ann_heal_sync(ctx);
            continue;
        }
        if (do_ms_ent_ref) {
            do_ms_ent_refresh_sync(ctx);
            continue;
        }
        if (do_focus_acq) {
            do_focus_begin_sync(ctx);
            continue;
        }
        if (do_flush) {
            if (do_tel_rel) {
                tel_write_err_streak = 0;
                close_tel_alsa_worker(ctx);
                do_tel_focus_release_sync(ctx);
            }
            if (do_hfp_restore) {
                do_hfp_restore_sync(ctx);
            }
            close_alsa_worker(ctx);
            if (do_focus_rel) do_focus_end_sync(ctx);
            continue;
        }
        if (need_open_tel) {
            if (ensure_tel_alsa_open_worker(ctx) != 0) {
                au_sleep_ms(20);
            } else {
                tel_write_err_streak = 0;
            }
            continue;
        }
        if (need_open_alsa) {
            if (ensure_alsa_open_worker(ctx) != 0) {
                au_sleep_ms(20);
            } else {
                idle_prepare_needed = false;
                burst_prefill_on_start = true;
            }
            continue;
        }
        if (tel_samples > 0u) {
            int tpeak_cur = au_compute_pcm_peak(tel_buf, tel_samples);
            size_t tbytes = tel_samples * sizeof(int16_t);
            ssize_t twr = g_alsa.plugin_write(ctx->tel_pcm, tel_buf, tbytes);
            if (twr < (ssize_t)tbytes) {
                snd_pcm_channel_status_t tst;
                memset(&tst, 0, sizeof(tst));
                tst.channel = SND_PCM_CHANNEL_PLAYBACK;
                if (g_alsa.plugin_status(ctx->tel_pcm, &tst) == 0 &&
                    (tst.status == SND_PCM_STATUS_UNDERRUN || tst.status == SND_PCM_STATUS_READY)) {
                    (void)g_alsa.plugin_prepare(ctx->tel_pcm, SND_PCM_CHANNEL_PLAYBACK);
                    twr = g_alsa.plugin_write(ctx->tel_pcm, tel_buf, tbytes);
                }
            }
            if (twr > 0) {
                uint64_t now_t = au_now_ms();
                au_mutex_lock(&ctx->mx);
                ctx->tel_pcm_bytes_written += (uint64_t)twr;
                ctx->last_tel_peak_abs = tpeak_cur;
                if (tpeak_cur > ctx->window_tel_peak_abs) {
                    ctx->window_tel_peak_abs = tpeak_cur;
                }
                if (ctx->tel_first_wr_ms == 0u) {
                    ctx->tel_first_wr_ms = now_t;
                }
                au_mutex_unlock(&ctx->mx);
                tel_write_err_streak = 0;
            }
            if (twr < (ssize_t)tbytes) {
                int werr = errno;
                au_mutex_lock(&ctx->mx);
                ctx->write_errors++;
                au_mutex_unlock(&ctx->mx);
                tel_write_err_streak++;
                uint64_t now_e = au_now_ms();
                if (last_tel_werr_log_ms == 0 || (now_e - last_tel_werr_log_ms) >= 2000ULL) {
                    last_tel_werr_log_ms = now_e;
                    au_log("WARN ALSA TEL6 write error dev=%s written=%ld/%u errno=%d (%s) streak=%d",
                           ICCOA_AUDIO_TEL_DEV, (long)twr, (unsigned)tbytes, werr, strerror(werr),
                           tel_write_err_streak);
                }
                if (tel_write_err_streak >= 5) {
                    tel_write_err_streak = 0;
                    close_tel_alsa_worker(ctx);
                    au_sleep_ms(50);
                }
            }
        } else if (frames > 0u) {
            /* v1.6 P1-3 FIX: After >= 120ms empty-buffer pause, silently prepare an underrun/ready
             * PCM stream before writing the first resumed frame (eliminates 9/9 false pause urun!). */
            if (idle_prepare_needed) {
                idle_prepare_needed = false;
                snd_pcm_channel_status_t pst;
                memset(&pst, 0, sizeof(pst));
                pst.channel = SND_PCM_CHANNEL_PLAYBACK;
                if (g_alsa.plugin_status(ctx->pcm, &pst) == 0 &&
                    (pst.status == SND_PCM_STATUS_UNDERRUN ||
                     pst.status == SND_PCM_STATUS_READY ||
                     pst.status == SND_PCM_STATUS_PAUSED)) {
                    (void)g_alsa.plugin_prepare(ctx->pcm, SND_PCM_CHANNEL_PLAYBACK);
                }
            }

            const void *wptr = mix_buf;
            size_t wbytes = frames * 4u;
            if (ctx->pcm_ch == 1) {
                for (size_t i = 0; i < frames; i++) {
                    mono_buf[i] = (int16_t)(((int32_t)mix_buf[i * 2u] + (int32_t)mix_buf[i * 2u + 1u]) / 2);
                }
                wptr = mono_buf;
                wbytes = frames * 2u;
            }

            ssize_t written = g_alsa.plugin_write(ctx->pcm, wptr, wbytes);
            if (written < (ssize_t)wbytes) {
                int first_werr = errno;
                snd_pcm_channel_status_t st;
                memset(&st, 0, sizeof(st));
                st.channel = SND_PCM_CHANNEL_PLAYBACK;
                bool st_ok = (g_alsa.plugin_status(ctx->pcm, &st) == 0);
                bool is_urun = st_ok && (st.status == SND_PCM_STATUS_UNDERRUN);
                if (iccoa_audio_should_reprebuf_on_underrun(is_urun, first_werr)) {
                    au_mutex_lock(&ctx->mx);
                    ctx->underruns++;
                    au_mutex_unlock(&ctx->mx);
                    (void)g_alsa.plugin_prepare(ctx->pcm, SND_PCM_CHANNEL_PLAYBACK);
                    /* v2.0.7 P0 FIX: Force full prebuffer + burst re-arm after ANY ALSA underrun/EPIPE!
                     * Keeps ALSA cleanly in PREPARED while rebuilding 200ms(wireless)/80ms(wired) cushion,
                     * breaking the <60ms IDLE_PREPARE_MS blind spot that trapped playback at ~20ms! */
                    need_prebuf = true;
                    burst_prefill_on_start = true;
                    idle_prepare_needed = false;
                    write_err_streak = 0;
                    continue;
                }
                if (st_ok && st.status == SND_PCM_STATUS_READY) {
                    au_mutex_lock(&ctx->mx);
                    ctx->underruns++;
                    au_mutex_unlock(&ctx->mx);
                    (void)g_alsa.plugin_prepare(ctx->pcm, SND_PCM_CHANNEL_PLAYBACK);
                    need_prebuf = true;
                    burst_prefill_on_start = true;
                    idle_prepare_needed = false;
                    written = g_alsa.plugin_write(ctx->pcm, wptr, wbytes);
                }
            }
            if (written > 0) {
                au_mutex_lock(&ctx->mx);
                ctx->pcm_bytes_written += (uint64_t)written;
                au_mutex_unlock(&ctx->mx);
                write_err_streak = 0;
            }
            if (written < (ssize_t)wbytes) {
                int werr = errno;
                au_mutex_lock(&ctx->mx);
                ctx->write_errors++;
                au_mutex_unlock(&ctx->mx);
                write_err_streak++;
                uint64_t now_e = au_now_ms();
                if (last_werr_log_ms == 0 || (now_e - last_werr_log_ms) >= 2000ULL) {
                    last_werr_log_ms = now_e;
                    au_log("WARN ALSA write error dev=%s written=%ld/%u errno=%d (%s) streak=%d",
                           ctx->dev_name, (long)written, (unsigned)wbytes, werr, strerror(werr),
                           write_err_streak);
                }
                if (write_err_streak >= 5) {
                    write_err_streak = 0;
                    close_alsa_worker(ctx);
                    au_sleep_ms(50);
                }
            }
        } else {
            continue;
        }

        /* P1 periodic 5s runtime audio telemetry heartbeat (covers BOTH MPL8/MPL6 and Mode C TEL6!) */
        uint64_t now_hb = au_now_ms();
        if (now_hb >= last_hb_ms && (now_hb - last_hb_ms) >= 5000ULL) {
            last_hb_ms = now_hb;
            char hb_dev[64];
            int hb_conn, hb_ms_ent, hb_focus, hb_muted, hb_peak, hb_tpeak, hb_cmode, hb_tel, hb_vact, hb_vent;
            uint64_t hb_aac, hb_aerr, hb_mus, hb_ov, hb_bytes, hb_tbytes, hb_urun, hb_werr, hb_gdrop, hb_cdrop, hb_rdrop;
            uint64_t hb_crx, hb_treq, hb_tok, hb_yreq, hb_yok, hb_mheal, hb_aheal;
            au_mutex_lock(&ctx->mx);
            au_eval_ms_ent_watchdog_locked(ctx, now_hb);
            snprintf(hb_dev, sizeof(hb_dev), "%s", ctx->dev_name);
            hb_conn   = ctx->active_conn;
            hb_vact   = ctx->veh_active_conn;
            hb_vent   = ctx->veh_active_ent_conn;
            hb_ms_ent = ctx->ms_ent_src;
            hb_focus  = ctx->focus_held;
            hb_muted  = ctx->user_muted;
            hb_cmode  = ctx->call_route_mode;
            hb_tel    = ctx->tel_focus_held;
            hb_peak   = ctx->window_peak_abs;
            ctx->window_peak_abs = 0;
            hb_tpeak  = ctx->window_tel_peak_abs;
            ctx->window_tel_peak_abs = 0;
            hb_aac    = ctx->aac_frames_decoded;
            hb_aerr   = ctx->aac_decode_errors;
            hb_mus    = ctx->music_frames_in;
            hb_ov     = ctx->overlay_frames_in;
            hb_bytes  = ctx->pcm_bytes_written;
            hb_tbytes = ctx->tel_pcm_bytes_written;
            hb_crx    = ctx->call_voice_rx_pkts;
            hb_treq   = ctx->tel_probe_reqs;
            hb_tok    = ctx->tel_probe_ok;
            hb_yreq   = ctx->tel_hfp_yield_reqs;
            hb_yok    = ctx->tel_hfp_yield_ok;
            hb_mheal  = ctx->ms_ent_heals;
            hb_aheal  = ctx->stuck_ann_heals;
            hb_urun   = ctx->underruns;
            hb_werr   = ctx->write_errors;
            hb_gdrop  = ctx->gated_drops;
            hb_cdrop  = ctx->call_yield_drops;
            hb_rdrop  = ctx->ring_drops;
            uint64_t hb_mic_b = ctx->mic_bytes_captured;
            int hb_mic_pk = ctx->mic_window_peak;
            int hb_aes_g  = ctx->mic_aes_gain_q8;
            int hb_far_pk = ctx->last_far_ref_peak;
            ctx->mic_window_peak = 0;
            ctx->last_far_ref_peak = 0;
            au_mutex_unlock(&ctx->mx);
            au_log("HB dev=%s conn=%d vact=%d vent=%d ms_ent=%d focus=%d muted=%d cmode=%d tel=%d aac_dec=%llu(err=%llu) "
                   "music_in=%llu ov_in=%llu pcm_KB=%llu tel_KB=%llu call_rx=%llu tel_req=%llu/%llu yld=%llu/%llu heal=%llu/%llu "
                   "peak=%d tpeak=%d mic_KB=%llu mic_pk=%d aes_g=%d far_pk=%d urun=%llu write_err=%llu rdrop=%llu gdrop=%llu cdrop=%llu",
                   hb_dev, hb_conn, hb_vact, hb_vent, hb_ms_ent, hb_focus, hb_muted, hb_cmode, hb_tel,
                   (unsigned long long)hb_aac, (unsigned long long)hb_aerr,
                   (unsigned long long)hb_mus, (unsigned long long)hb_ov,
                   (unsigned long long)(hb_bytes / 1024ULL), (unsigned long long)(hb_tbytes / 1024ULL),
                   (unsigned long long)hb_crx,
                   (unsigned long long)hb_tok, (unsigned long long)hb_treq,
                   (unsigned long long)hb_yok, (unsigned long long)hb_yreq,
                   (unsigned long long)hb_aheal, (unsigned long long)hb_mheal,
                   hb_peak, hb_tpeak, (unsigned long long)(hb_mic_b / 1024ULL), hb_mic_pk,
                   hb_aes_g, hb_far_pk,
                   (unsigned long long)hb_urun, (unsigned long long)hb_werr,
                   (unsigned long long)hb_rdrop, (unsigned long long)hb_gdrop, (unsigned long long)hb_cdrop);
        }
    }
    return NULL;
}

static bool au_load_mic_dev_override(char *out, size_t cap) {
    if (!out || cap < 8u) return false;
    out[0] = '\0';
    FILE *fp = fopen(ICCOA_AUDIO_MIC_DEV_OVERRIDE, "r");
    if (!fp) return false;
    if (!fgets(out, (int)cap, fp)) {
        fclose(fp);
        out[0] = '\0';
        return false;
    }
    fclose(fp);
    au_strip_crlf(out);
    while (out[0] == ' ' || out[0] == '\t') {
        memmove(out, out + 1, strlen(out));
    }
    size_t len = strlen(out);
    while (len > 0u && (out[len - 1u] == ' ' || out[len - 1u] == '\t')) {
        out[--len] = '\0';
    }
    return (len > 0u && strncmp(out, "/dev/snd/", 9) == 0);
}

static int au_mic_dev_to_conn(const char *dev_path) {
    if (!dev_path) return -1;
    if (strstr(dev_path, "MIC6") != NULL) return 169;
    if (strstr(dev_path, "MIC3") != NULL) return 159;
    if (strstr(dev_path, "SDS_UL") != NULL) return 113;
    return -1;
}

static bool au_mic_route_ctrl(iccoa_audio_t *ctx, const char *op, int conn) {
    if (!ctx || !op || conn <= 0) return false;
    char path[96];
    char resp[256];
    resp[0] = '\0';
    snprintf(path, sizeof(path), "/mic/route?op=%s&conn=%d", op, conn);
    int code = au_ctx_http_get(ctx, ICCOA_AUDIO_FOCUS_PORT_FALLBACK, path,
                               resp, sizeof(resp), 1200);
    au_strip_crlf(resp);
    bool ok = (code == 200 && strncmp(resp, "OK:", 3) == 0);
    if (ok) {
        au_log("MIC route %s conn=%d via :%d -> http=%d resp=%s",
               op, conn, ICCOA_AUDIO_FOCUS_PORT_FALLBACK, code, resp);
    } else {
        au_log("WARN MIC route %s conn=%d via :%d -> http=%d resp=%s",
               op, conn, ICCOA_AUDIO_FOCUS_PORT_FALLBACK, code, resp[0] ? resp : "(empty)");
    }
    return ok;
}

static int au_try_mic_params(snd_pcm_t *pcm, const snd_pcm_channel_info_t *ci,
                             int rate, int ch, size_t *out_frag_size, int *out_prc, int *out_rrc) {
    snd_pcm_channel_params_t pp;
    memset(&pp, 0, sizeof(pp));
    pp.mode = SND_PCM_MODE_BLOCK;
    pp.channel = SND_PCM_CHANNEL_CAPTURE;
    pp.start_mode = SND_PCM_START_GO;
    pp.stop_mode = SND_PCM_STOP_STOP;
    pp.buf.block.frag_size = (ch == 2) ? 1280 : 640; /* 20ms @ 16kHz S16_LE */
    if (ci && ci->max_fragment_size > 0 && ci->max_fragment_size < pp.buf.block.frag_size) {
        pp.buf.block.frag_size = ci->max_fragment_size;
    }
    if (pp.buf.block.frag_size < 256) pp.buf.block.frag_size = 256;
    pp.buf.block.frags_max = 6;
    pp.buf.block.frags_min = 1;
    pp.format.interleave = 1;
    pp.format.rate = rate;
    pp.format.voices = ch;
    pp.format.format = SND_PCM_SFMT_S16_LE;

    int prc = g_alsa.plugin_params(pcm, &pp);
    int rrc = (prc >= 0) ? g_alsa.plugin_prepare(pcm, SND_PCM_CHANNEL_CAPTURE) : -1;
    if (out_frag_size) *out_frag_size = (size_t)pp.buf.block.frag_size;
    if (out_prc) *out_prc = prc;
    if (out_rrc) *out_rrc = rrc;
    return (prc >= 0 && rrc >= 0) ? 0 : -1;
}

static snd_pcm_t *au_open_and_prep_mic(const char *dev_path, int want_rate, int want_ch,
                                       int *out_hw_ch, size_t *out_want_bytes) {
    snd_pcm_t *pcm = NULL;
    int rc = g_alsa.open_name(&pcm, (char *)dev_path, SND_PCM_OPEN_CAPTURE);
    if (rc < 0 || !pcm) {
        au_log("WARN open MIC %s failed rc=%d", dev_path, rc);
        return NULL;
    }

    snd_pcm_channel_info_t ci;
    memset(&ci, 0, sizeof(ci));
    ci.channel = SND_PCM_CHANNEL_CAPTURE;
    int irc = g_alsa.plugin_info(pcm, &ci);

    int eff_rate = (want_rate >= 8000 && want_rate <= 48000) ? want_rate : (int)ICCOA_AUDIO_MIC_RATE;
    int eff_ch   = (want_ch == 1 || want_ch == 2) ? want_ch : (int)ICCOA_AUDIO_MIC_CHANNELS;
    int hw_ch    = eff_ch;
    size_t frag_sz = 0;
    int prc = -1, rrc = -1;

    if (au_try_mic_params(pcm, &ci, eff_rate, eff_ch, &frag_sz, &prc, &rrc) != 0) {
        au_log("WARN MIC %s params/prepare failed (params_rc=%d prep_rc=%d rate=%d ch=%d ci_fmts=0x%x)",
               dev_path, prc, rrc, eff_rate, eff_ch, (unsigned)ci.formats);
        if (eff_ch == 2) {
            /* v2.0.14 FIX (Issue #2): vivo OriginOS 6 requests ch=2 (ICCOA_CH_STEREO).
             * If QNX MIC6/MIC3 rejects 2ch capture, fall back to 1ch HW capture and
             * upmix mono -> stereo (L=R) before sending upstream! */
            hw_ch = 1;
            if (au_try_mic_params(pcm, &ci, eff_rate, 1, &frag_sz, &prc, &rrc) != 0) {
                au_log("WARN MIC %s mono fallback failed (params_rc=%d prep_rc=%d rate=%d)",
                       dev_path, prc, rrc, eff_rate);
                g_alsa.close(pcm);
                return NULL;
            }
            au_log("MIC %s stereo(%dch) rejected -> falling back to mono(1ch) capture with stereo upmix",
                   dev_path, eff_ch);
        } else {
            g_alsa.close(pcm);
            return NULL;
        }
    }
    if (g_alsa.capture_go) (void)g_alsa.capture_go(pcm);

    size_t want_bytes = (size_t)eff_rate * (size_t)hw_ch * 2u / 50u; /* 20ms */
    if (want_bytes < 320u) want_bytes = 320u;
    if (want_bytes > 1280u) want_bytes = 1280u;
    if (out_hw_ch) *out_hw_ch = hw_ch;
    if (out_want_bytes) *out_want_bytes = want_bytes;

    au_log("MIC capture ready dev=%s rate=%dHz hw_ch=%d out_ch=%d frag=%zu want=%zuB (info_rc=%d ci_fmts=0x%x)",
           dev_path, eff_rate, hw_ch, eff_ch, frag_sz, want_bytes, irc, (unsigned)ci.formats);
    return pcm;
}

static snd_pcm_t *au_open_mic_with_route(iccoa_audio_t *ctx, const char *dev_path,
                                         int want_rate, int want_ch,
                                         int *out_hw_ch, size_t *out_want_bytes, int *io_held_conn) {
    int want_conn = au_mic_dev_to_conn(dev_path);
    int held_conn = io_held_conn ? *io_held_conn : -1;
    if (held_conn > 0 && held_conn != want_conn) {
        (void)au_mic_route_ctrl(ctx, "stop", held_conn);
        held_conn = -1;
        if (io_held_conn) *io_held_conn = -1;
    }
    if (want_conn > 0 && held_conn != want_conn) {
        if (au_mic_route_ctrl(ctx, "start", want_conn)) {
            held_conn = want_conn;
            if (io_held_conn) *io_held_conn = held_conn;
            au_sleep_ms(30);
        }
    }
    return au_open_and_prep_mic(dev_path, want_rate, want_ch, out_hw_ch, out_want_bytes);
}

static void *mic_capture_worker_main(void *arg) {
    iccoa_audio_t *ctx = (iccoa_audio_t *)arg;
    au_boost_thread_prio_qnx(2, "mic");
    snd_pcm_t *pcm = NULL;
    int held_mic_conn = -1;

    if (load_alsa_api() != 0 || !g_alsa.plugin_read) {
        au_log("WARN MIC capture unavailable (libasound missing plugin_read)");
        goto cleanup;
    }

    char override_dev[64];
    bool has_override = au_load_mic_dev_override(override_dev, sizeof(override_dev));
    const char *cands[3];
    int cand_count = 0;
    if (has_override) {
        cands[cand_count++] = override_dev;
        au_log("MIC override active: %s", override_dev);
    } else {
        cands[cand_count++] = ctx->mic_dev;
        if (strcmp(ctx->mic_dev, ICCOA_AUDIO_MIC_FALLBACK_DEV) != 0) {
            cands[cand_count++] = ICCOA_AUDIO_MIC_FALLBACK_DEV;
        }
        if (strcmp(ctx->mic_dev, ICCOA_AUDIO_MIC_FALLBACK2_DEV) != 0) {
            cands[cand_count++] = ICCOA_AUDIO_MIC_FALLBACK2_DEV;
        }
    }

    int want_ch = (ctx->mic_ch == 1 || ctx->mic_ch == 2) ? ctx->mic_ch : (int)ICCOA_AUDIO_MIC_CHANNELS;
    int hw_ch = want_ch;
    size_t want_bytes = 640u;
    int cand_idx = 0;
    char opened_dev[64];
    opened_dev[0] = '\0';

    while (cand_idx < cand_count && !pcm) {
        snprintf(opened_dev, sizeof(opened_dev), "%s", cands[cand_idx]);
        pcm = au_open_mic_with_route(ctx, opened_dev, ctx->mic_rate, want_ch,
                                     &hw_ch, &want_bytes, &held_mic_conn);
        if (!pcm) cand_idx++;
    }
    if (!pcm) {
        au_log("ERR open MIC failed on all %d candidate(s)", cand_count);
        goto cleanup;
    }

    uint8_t buf[1280];
    uint8_t upmix_buf[2560];
    uint32_t silent_blocks = 0u;
    uint32_t aes_cfg_tick = 0u;
    bool aes_bypass = au_flag_exists(ICCOA_AUDIO_NO_MIC_AES_PATH);
    int aes_gain_q8 = ICCOA_AUDIO_MIC_AES_QUIET_Q8;
    bool first_nz_logged = false;
    bool all_silent_warned = false;
    if (aes_bypass) {
        au_log("MIC AES bypassed (%s present)", ICCOA_AUDIO_NO_MIC_AES_PATH);
    }

    while (!ctx->mic_stop) {
        ssize_t n = g_alsa.plugin_read(pcm, buf, want_bytes);
        if (n > 0) {
            int blk_peak = au_compute_pcm_peak((const int16_t *)buf, (size_t)n / 2u);
            if (!first_nz_logged) {
                if (blk_peak > 0) {
                    first_nz_logged = true;
                    au_log("MIC first non-zero audio dev=%s conn=%d peak=%d hw_ch=%d out_ch=%d after_blocks=%u",
                           opened_dev, held_mic_conn, blk_peak, hw_ch, want_ch, (unsigned)silent_blocks);
                } else {
                    silent_blocks++;
                    if (silent_blocks >= 50u) {
                        if (!has_override && (cand_idx + 1) < cand_count) {
                            au_log("WARN MIC %s returned pure silence (%u blocks peak=0) -> probing fallback %s",
                                   opened_dev, (unsigned)silent_blocks, cands[cand_idx + 1]);
                            (void)g_alsa.plugin_flush(pcm, SND_PCM_CHANNEL_CAPTURE);
                            g_alsa.close(pcm);
                            pcm = NULL;
                            silent_blocks = 0u;
                            cand_idx++;
                            while (cand_idx < cand_count && !pcm) {
                                snprintf(opened_dev, sizeof(opened_dev), "%s", cands[cand_idx]);
                                pcm = au_open_mic_with_route(ctx, opened_dev, ctx->mic_rate, want_ch,
                                                             &hw_ch, &want_bytes, &held_mic_conn);
                                if (!pcm) cand_idx++;
                            }
                            if (!pcm) {
                                au_log("ERR MIC fallback exhausted after silence");
                                goto cleanup;
                            }
                            continue;
                        } else if (!all_silent_warned) {
                            all_silent_warned = true;
                            au_log("WARN MIC %s still pure silence after %u blocks (no more fallbacks)",
                                   opened_dev, (unsigned)silent_blocks);
                        }
                    }
                }
            }

            if ((aes_cfg_tick++ % 50u) == 0u) {
                aes_bypass = au_flag_exists(ICCOA_AUDIO_NO_MIC_AES_PATH);
            }

            const uint8_t *tx_ptr = buf;
            size_t tx_len = (size_t)n;
            if (hw_ch == 1 && want_ch == 2) {
                size_t n_samp = (size_t)n / 2u;
                if (n_samp > (sizeof(upmix_buf) / 4u)) n_samp = sizeof(upmix_buf) / 4u;
                const int16_t *src = (const int16_t *)buf;
                int16_t *dst = (int16_t *)upmix_buf;
                for (size_t i = 0; i < n_samp; i++) {
                    dst[i * 2u]      = src[i];
                    dst[i * 2u + 1u] = src[i];
                }
                tx_ptr = upmix_buf;
                tx_len = n_samp * 4u;
            }

            uint64_t now_m = au_ctx_now_ms(ctx);
            int in_call = 0;
            int far_ref = 0;
            au_mutex_lock(&ctx->mx);
            in_call = (ctx->call_session_active != 0 || ctx->call_voice_started != 0) ? 1 : 0;
            if (in_call && ctx->far_echo_ms != 0u && now_m >= ctx->far_echo_ms) {
                uint64_t age = now_m - ctx->far_echo_ms;
                if (age <= (uint64_t)ICCOA_AUDIO_MIC_AES_HOLD_MS) {
                    /* Linear tail decay over echo hold window (covers cabin acoustic delay + tail) */
                    far_ref = (int)(((uint64_t)ctx->far_echo_peak *
                                     ((uint64_t)ICCOA_AUDIO_MIC_AES_HOLD_MS - age)) /
                                    (uint64_t)ICCOA_AUDIO_MIC_AES_HOLD_MS);
                    if (age < 80u) far_ref = ctx->far_echo_peak;
                }
            }
            if (far_ref > ctx->last_far_ref_peak) ctx->last_far_ref_peak = far_ref;
            au_mutex_unlock(&ctx->mx);

            int applied_g = 256;
            if (in_call && !aes_bypass) {
                applied_g = iccoa_audio_apply_mic_aes((int16_t *)tx_ptr, tx_len / 2u,
                                                      far_ref, &aes_gain_q8);
            } else {
                aes_gain_q8 = ICCOA_AUDIO_MIC_AES_QUIET_Q8;
            }

            au_mutex_lock(&ctx->mx);
            ctx->mic_bytes_captured += (uint64_t)tx_len;
            ctx->mic_aes_gain_q8 = applied_g;
            if (blk_peak > ctx->mic_window_peak) ctx->mic_window_peak = blk_peak;
            iccoa_audio_mic_cb_t cb = ctx->mic_cb;
            void *u = ctx->mic_user;
            au_mutex_unlock(&ctx->mx);
            if (cb) cb(u, tx_ptr, tx_len);
        } else {
            snd_pcm_channel_status_t st;
            memset(&st, 0, sizeof(st));
            st.channel = SND_PCM_CHANNEL_CAPTURE;
            if (g_alsa.plugin_status(pcm, &st) == 0 && st.status == SND_PCM_STATUS_OVERRUN) {
                (void)g_alsa.plugin_prepare(pcm, SND_PCM_CHANNEL_CAPTURE);
                if (g_alsa.capture_go) (void)g_alsa.capture_go(pcm);
            } else {
                au_sleep_ms(5);
            }
        }
    }

    (void)g_alsa.plugin_flush(pcm, SND_PCM_CHANNEL_CAPTURE);
    g_alsa.close(pcm);
    pcm = NULL;

cleanup:
    if (held_mic_conn > 0) {
        (void)au_mic_route_ctrl(ctx, "stop", held_mic_conn);
        held_mic_conn = -1;
    }
    /* v1.8.0 P1 FIX: ALWAYS clear mic_active on EVERY exit path (early open/params failure
     * OR normal stop) while keeping mic_started intact so next iccoa_audio_mic_start() sees
     * can_reuse==0, safely joins this exited thread via iccoa_audio_mic_stop(), and reopens
     * MIC6 cleanly without zombie lock-out or permanent playback muting! */
    au_mutex_lock(&ctx->mx);
    ctx->mic_active = 0;
    au_mutex_unlock(&ctx->mx);
    return NULL;
}

#endif /* ICCOA_AUDIO_QNX_ALSA */

/* ---- Public API ---- */

iccoa_audio_t *iccoa_audio_create(const iccoa_audio_config_t *cfg) {
    iccoa_audio_t *ctx = (iccoa_audio_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;

    au_mutex_init(&ctx->dec_mx);
    au_mutex_init(&ctx->mx);
    ctx->volume_0_100 = 100;
    ctx->mute = 0;
    ctx->ms_ent_src = -1;
    ctx->last_logged_ms_ent_src = -2;
    ctx->veh_active_conn = -1;
    ctx->veh_active_ent_conn = -1;
    ctx->use_tel6_override = -1;
    snprintf(ctx->use_tel6_path, sizeof(ctx->use_tel6_path), "%s", ICCOA_AUDIO_USE_TEL6_FLAG_PATH);
    snprintf(ctx->no_ann_heal_path, sizeof(ctx->no_ann_heal_path), "%s", ICCOA_AUDIO_NO_ANN_HEAL_PATH);
    ctx->use_tel6_cached = au_flag_exists(ctx->use_tel6_path) ? 1 : 0;
    ctx->use_tel6_checked_ms = au_ctx_now_ms(ctx);
    if (ctx->use_tel6_checked_ms == 0u) ctx->use_tel6_checked_ms = 1u;
    ctx->mic_duck_q8 = (cfg && cfg->mic_duck_q8 >= 0 && cfg->mic_duck_q8 <= 64)
                           ? cfg->mic_duck_q8 : ICCOA_AUDIO_GAIN_MIC_MUTE_Q8;

    int want_worker = cfg ? cfg->start_worker : 1;
    /* Host unit-test manual pull mode (start_worker==0) starts with focus_want=1 so existing
     * tests can push PCM/AAC directly while focus_end() still exercises the P1 gate cleanly.
     * Production QNX mode (start_worker!=0) starts with focus_want=0 until focus_begin(). */
    ctx->focus_want = (want_worker == 0) ? 1 : 0;

    if (cfg && cfg->force_dev_path && cfg->force_dev_path[0]) {
        snprintf(ctx->force_dev_path, sizeof(ctx->force_dev_path), "%s", cfg->force_dev_path);
    } else {
        snprintf(ctx->force_dev_path, sizeof(ctx->force_dev_path), "%s", ICCOA_AUDIO_FORCE_DEV_PATH);
    }

    bool has_explicit_dev = (cfg && cfg->playback_dev && cfg->playback_dev[0] &&
                             strcmp(cfg->playback_dev, "auto") != 0);
    bool has_explicit_conn = (cfg && cfg->dsi_conn_id > 0);

    if (has_explicit_dev && has_explicit_conn) {
        ctx->pref_conn = cfg->dsi_conn_id;
        ctx->active_conn = cfg->dsi_conn_id;
        snprintf(ctx->pref_dev, sizeof(ctx->pref_dev), "%s", cfg->playback_dev);
        snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", cfg->playback_dev);
    } else if (has_explicit_conn) {
        /* Auto-pair device with forced DSI conn so we NEVER mix MPL6 + conn=167! */
        ctx->pref_conn = cfg->dsi_conn_id;
        ctx->active_conn = cfg->dsi_conn_id;
        const char *matched_dev = iccoa_audio_dev_for_conn(cfg->dsi_conn_id);
        snprintf(ctx->pref_dev, sizeof(ctx->pref_dev), "%s",
                 matched_dev ? matched_dev : ICCOA_AUDIO_DEFAULT_DEV);
        snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", ctx->pref_dev);
    } else if (has_explicit_dev) {
        /* Auto-pair DSI conn with forced playback device */
        int matched_conn = iccoa_audio_conn_for_dev(cfg->playback_dev);
        ctx->pref_conn = (matched_conn > 0) ? matched_conn : ICCOA_AUDIO_DEFAULT_CONN;
        ctx->active_conn = ctx->pref_conn;
        snprintf(ctx->pref_dev, sizeof(ctx->pref_dev), "%s", cfg->playback_dev);
        snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", cfg->playback_dev);
    } else {
        ctx->pref_conn = -1;
        char rt_dev[64];
        int rt_conn = -1;
        if (au_read_force_override(ctx->force_dev_path, rt_dev, sizeof(rt_dev), &rt_conn)) {
            ctx->active_conn = rt_conn;
            snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", rt_dev);
        } else {
            ctx->active_conn = ICCOA_AUDIO_DEFAULT_CONN;
            snprintf(ctx->dev_name, sizeof(ctx->dev_name), "%s", ICCOA_AUDIO_DEFAULT_DEV);
        }
    }

    if (cfg && cfg->mic_dev && cfg->mic_dev[0]) {
        snprintf(ctx->mic_dev, sizeof(ctx->mic_dev), "%s", cfg->mic_dev);
    } else {
        snprintf(ctx->mic_dev, sizeof(ctx->mic_dev), "%s", ICCOA_AUDIO_MIC_DEFAULT_DEV);
    }

#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_init(&ctx->cv, NULL);
    if (want_worker) {
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 262144);
        if (pthread_create(&ctx->pb_th, &attr, playback_worker_main, ctx) == 0) {
            ctx->pb_started = 1;
        }
        pthread_attr_destroy(&attr);
    }
#endif
    return ctx;
}

void iccoa_audio_destroy(iccoa_audio_t *ctx) {
    if (!ctx) return;
    iccoa_audio_mic_stop(ctx);
#ifdef ICCOA_AUDIO_QNX_ALSA
    if (ctx->pb_started) {
        au_mutex_lock(&ctx->mx);
        ctx->focus_want = 0;
        ctx->pb_stop = 1;
        pthread_cond_signal(&ctx->cv);
        au_mutex_unlock(&ctx->mx);
        pthread_join(ctx->pb_th, NULL);
        ctx->pb_started = 0;
    }
    pthread_cond_destroy(&ctx->cv);
#endif
    aac_dec_close(&ctx->wfd_aac);
    aac_dec_close(&ctx->media_aac);
    au_mutex_destroy(&ctx->mx);
    au_mutex_destroy(&ctx->dec_mx);
    free(ctx);
}

/* Helper: resample arbitrary rate/ch PCM into 48kHz stereo in chunks under dec_mx (OUTSIDE ctx->mx!)
 * and push each chunk under ctx->mx with <20us memcpy hold.
 * Caller MUST NOT hold dec_mx or mx! */
static size_t au_resample_push_bus_unlocked(iccoa_audio_t *ctx,
                                            iccoa_audio_stream_type_t stream_type,
                                            int src_rate, int src_ch,
                                            const int16_t *in_pcm, size_t in_frames,
                                            bool record_aac_meta,
                                            int dec_sr, int dec_ch,
                                            int frame_peak, uint64_t now_m,
                                            bool is_aac_music) {
    if (!ctx || !in_pcm || in_frames == 0u) return 0u;
    int eff_sr = (src_rate >= 8000 && src_rate <= 96000) ? src_rate : (int)ICCOA_AUDIO_OUT_RATE;
    int eff_ch = (src_ch == 1 || src_ch == 2) ? src_ch : 2;
    bool overlay = (is_overlay_stream(stream_type) != 0);
    iccoa_resamp_state_t *rs = au_select_resamp_state(ctx, stream_type);

    /* Fast path: exact 48kHz stereo -> zero-copy direct ring push under short ctx->mx */
    if (eff_sr == (int)ICCOA_AUDIO_OUT_RATE && eff_ch == 2) {
        au_mutex_lock(&ctx->dec_mx);
        rs->last_rate = eff_sr;
        rs->prev_l    = in_pcm[(in_frames - 1u) * 2u];
        rs->prev_r    = in_pcm[(in_frames - 1u) * 2u + 1u];
        rs->has_prev  = 1;
        rs->phase_num = 0u;
        au_mutex_unlock(&ctx->dec_mx);

        au_mutex_lock(&ctx->mx);
        if (record_aac_meta) {
            ctx->aac_frames_decoded++;
            if (!overlay) {
                ctx->aac_sample_rate_cached = dec_sr;
                ctx->aac_channels_cached    = dec_ch;
            }
        }
        if (overlay) {
            iccoa_pcm_bus_t *dst_bus = au_select_overlay_bus(ctx, stream_type);
            bus_push_48k_stereo(dst_bus, in_pcm, in_frames,
                                ICCOA_AUDIO_TARGET_WM_FRAMES, ICCOA_AUDIO_HARD_MAX_FRAMES,
                                &ctx->ring_drops);
            ctx->overlay_frames_in += (uint64_t)in_frames;
        } else {
            bus_push_48k_stereo(&ctx->music_bus, in_pcm, in_frames,
                                au_music_target_wm_locked(ctx), au_music_hard_max_locked(ctx),
                                &ctx->ring_drops);
            ctx->music_frames_in += (uint64_t)in_frames;
            au_record_music_activity_locked(ctx, frame_peak, now_m, is_aac_music);
        }
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
        au_mutex_unlock(&ctx->mx);
        return in_frames;
    }

    /* Resample chunks of <=512 input frames (<=3073 output frames @ 8k->48k) under dec_mx,
     * then push 48kHz stereo chunk under short ctx->mx (<20us memcpy). */
    int16_t rs_buf[3200 * 2];
    size_t done = 0u;
    size_t total_pushed = 0u;
    bool meta_recorded = false;
    while (done < in_frames) {
        size_t chunk = in_frames - done;
        if (chunk > 512u) chunk = 512u;
        const int16_t *chunk_ptr = (eff_ch == 1) ? (in_pcm + done) : (in_pcm + done * 2u);

        au_mutex_lock(&ctx->dec_mx);
        size_t out_n = resamp_to_48k_stereo(rs, eff_sr, eff_ch, chunk_ptr, chunk, rs_buf, 3200u);
        au_mutex_unlock(&ctx->dec_mx);

        done += chunk;
        bool is_last = (done >= in_frames);
        if (out_n > 0u || (is_last && record_aac_meta && !meta_recorded)) {
            au_mutex_lock(&ctx->mx);
            if (record_aac_meta && !meta_recorded) {
                ctx->aac_frames_decoded++;
                if (!overlay) {
                    ctx->aac_sample_rate_cached = dec_sr;
                    ctx->aac_channels_cached    = dec_ch;
                }
                meta_recorded = true;
            }
            if (out_n > 0u) {
                if (overlay) {
                    iccoa_pcm_bus_t *dst_bus = au_select_overlay_bus(ctx, stream_type);
                    bus_push_48k_stereo(dst_bus, rs_buf, out_n,
                                        ICCOA_AUDIO_TARGET_WM_FRAMES, ICCOA_AUDIO_HARD_MAX_FRAMES,
                                        &ctx->ring_drops);
                    ctx->overlay_frames_in += (uint64_t)out_n;
                } else {
                    bus_push_48k_stereo(&ctx->music_bus, rs_buf, out_n,
                                        au_music_target_wm_locked(ctx), au_music_hard_max_locked(ctx),
                                        &ctx->ring_drops);
                    ctx->music_frames_in += (uint64_t)out_n;
                }
                total_pushed += out_n;
            }
            if (is_last && !overlay) {
                au_record_music_activity_locked(ctx, frame_peak, now_m, is_aac_music);
            }
#ifdef ICCOA_AUDIO_QNX_ALSA
            if (is_last) {
                pthread_cond_signal(&ctx->cv);
            }
#endif
            au_mutex_unlock(&ctx->mx);
        }
    }
    return total_pushed;
}

int iccoa_audio_feed_wfd_adts(iccoa_audio_t *ctx, const uint8_t *adts_frame, size_t len) {
    if (!ctx || !adts_frame || len < 7u) return -1;

    int16_t pcm_buf[8192];
    int sr = 0, ch = 0;
    uint64_t now_m = au_ctx_now_ms(ctx);

    /* Fast gate check under ctx->mx (<1us) before running FAAD2 decode */
    au_mutex_lock(&ctx->mx);
    if (!ctx->focus_want) {
        ctx->gated_drops++;
        au_mutex_unlock(&ctx->mx);
        return 0;
    }
    if (ctx->phone_call_active) {
        ctx->call_yield_drops++;
        au_mutex_unlock(&ctx->mx);
        return 0;
    }
    au_mutex_unlock(&ctx->mx);

    /* v2.0.7 P0 FIX: Run FAAD2 decoding & peak scan 100% OUTSIDE ctx->mx (under dec_mx),
     * eliminating lock contention against the prio-12 ALSA playback worker thread! */
    au_mutex_lock(&ctx->dec_mx);
    int frames = aac_decode_single_adts(&ctx->wfd_aac, adts_frame, len,
                                        pcm_buf, 8192u, &sr, &ch);
    int dec_sr = ctx->wfd_aac.sample_rate;
    int dec_ch = ctx->wfd_aac.channels;
    au_mutex_unlock(&ctx->dec_mx);

    if (frames < 0) {
        au_mutex_lock(&ctx->mx);
        ctx->aac_decode_errors++;
        au_mutex_unlock(&ctx->mx);
        return -1;
    }
    if (frames > 0) {
        int frame_peak = au_compute_pcm_peak(pcm_buf, (size_t)frames * (size_t)(ch > 0 ? ch : 2));
        (void)au_resample_push_bus_unlocked(ctx, ICCOA_AUDIO_STREAM_CAST_MUSIC,
                                            sr, ch, pcm_buf, (size_t)frames,
                                            true, dec_sr, dec_ch,
                                            frame_peak, now_m, true);
    }
    return frames;
}

int iccoa_audio_push_media_pcm(iccoa_audio_t *ctx, iccoa_audio_stream_type_t stream_type,
                               int sample_rate, int channels,
                               const int16_t *pcm, size_t num_frames) {
    if (!ctx || !pcm || num_frames == 0) return -1;

    uint64_t now_m = au_ctx_now_ms(ctx);
    int is_duplex = is_call_duplex_stream(stream_type);
    int is_voice = is_call_voice_stream(stream_type);
    int eff_ch_in = (channels == 1) ? 1 : 2;
    int frame_peak_in = (is_voice || !is_overlay_stream(stream_type))
                      ? au_compute_pcm_peak(pcm, num_frames * (size_t)eff_ch_in) : 0;

    au_mutex_lock(&ctx->mx);
    if (is_voice) {
        ctx->call_voice_rx_pkts++;
        if (ctx->call_first_rx_ms == 0u) {
            ctx->call_first_rx_ms = now_m;
        }
        au_record_call_voice_nz_locked(ctx, frame_peak_in, sample_rate, eff_ch_in, now_m);
    }
    bool use_tel6 = au_is_tel6_enabled_locked(ctx);
    /* v1.9.1 P0 FIX (Call #1): Allow active ICCOA call voice/ring streams during call_session_active
     * even if focus_want==0 transiently (e.g. deferred on HFP entry), so voice/ring is NEVER gated
     * into gdrop while HFP yield / focus reacquire is completing! */
    bool call_voice_bypass = (is_duplex != 0) && (ctx->call_session_active != 0) &&
                             (ctx->manual_phone_call_yield == 0);
    if (!ctx->focus_want && !call_voice_bypass) {
        ctx->gated_drops++;
        au_mutex_unlock(&ctx->mx);
        return 0;
    }

    if (is_duplex) {
        ctx->has_call_pcm = 1;
        ctx->last_call_pcm_ms = now_m;
    }
    if (is_voice) {
        ctx->has_call_voice_pcm = 1;
        ctx->last_call_voice_pcm_ms = now_m;
        if (ctx->veh_hfp_active || ctx->tel_focus_held || ctx->tel_probe_req ||
            (use_tel6 && !ctx->focus_want)) {
            if (!ctx->tel_focus_held) {
                ctx->call_voice_rx_frames++;
            }
            if (use_tel6 || ctx->tel_focus_held) {
                size_t tel_pushed = tel_bus_push_downmixed_16k(&ctx->tel_bus, sample_rate, channels, pcm, num_frames);
                if (frame_peak_in > ctx->window_tel_peak_abs) {
                    ctx->window_tel_peak_abs = frame_peak_in;
                }
                ctx->last_tel_peak_abs = frame_peak_in;
                au_eval_call_route_locked(ctx, now_m);
                if (ctx->tel_focus_held) {
                    ctx->overlay_frames_in += (uint64_t)tel_pushed;
#ifdef ICCOA_AUDIO_QNX_ALSA
                    pthread_cond_signal(&ctx->cv);
#endif
                    au_mutex_unlock(&ctx->mx);
                    return (int)tel_pushed;
                }
            } else {
                au_eval_call_route_locked(ctx, now_m);
            }
            ctx->call_yield_drops++;
            au_mutex_unlock(&ctx->mx);
            return 0;
        }
        if (ctx->phone_call_active) {
            ctx->call_yield_drops++;
            au_mutex_unlock(&ctx->mx);
            return 0;
        }
        au_eval_call_route_locked(ctx, now_m);
    } else if (ctx->phone_call_active) {
        ctx->call_yield_drops++;
        au_mutex_unlock(&ctx->mx);
        return 0;
    } else if (is_duplex) {
        au_eval_call_route_locked(ctx, now_m);
    }

    /* v1.9.1 P0-C1: Drop trailing RING packets arriving after call connected (type=1/2 START)
     * so Samsung's 213ms post-answer ring tail never pollutes the first spoken word! */
    if (stream_type == ICCOA_AUDIO_STREAM_RING && ctx->call_voice_started &&
        (ctx->call_stream_active_mask & (1 << (int)ICCOA_AUDIO_STREAM_RING)) == 0) {
        au_mutex_unlock(&ctx->mx);
        return 0;
    }
    au_mutex_unlock(&ctx->mx);

    size_t pushed = au_resample_push_bus_unlocked(ctx, stream_type,
                                                  sample_rate, channels, pcm, num_frames,
                                                  false, 0, 0,
                                                  frame_peak_in, now_m, false);
    return (int)pushed;
}

int iccoa_audio_push_media_adts(iccoa_audio_t *ctx, iccoa_audio_stream_type_t stream_type,
                                const uint8_t *adts_frame, size_t len) {
    if (!ctx || !adts_frame || len < 7u) return -1;

    int16_t pcm_buf[8192];
    int sr = 0, ch = 0;
    uint64_t now_m = au_ctx_now_ms(ctx);
    int is_duplex = is_call_duplex_stream(stream_type);
    int is_voice = is_call_voice_stream(stream_type);

    au_mutex_lock(&ctx->mx);
    if (is_voice) {
        ctx->call_voice_rx_pkts++;
        if (ctx->call_first_rx_ms == 0u) {
            ctx->call_first_rx_ms = now_m;
        }
    }
    bool call_voice_bypass = (is_voice != 0) && (ctx->call_session_active != 0) &&
                             (ctx->manual_phone_call_yield == 0);
    if (!ctx->focus_want && !call_voice_bypass) {
        ctx->gated_drops++;
        au_mutex_unlock(&ctx->mx);
        return 0;
    }
    if (!is_voice && ctx->phone_call_active) {
        ctx->call_yield_drops++;
        au_mutex_unlock(&ctx->mx);
        return 0;
    }
    if (is_voice && ctx->phone_call_active &&
        !ctx->veh_hfp_active && !ctx->tel_focus_held && !ctx->tel_probe_req && ctx->focus_want) {
        ctx->call_yield_drops++;
        au_mutex_unlock(&ctx->mx);
        return 0;
    }
    au_mutex_unlock(&ctx->mx);

    /* v2.0.7 P0 FIX: Run FAAD2 decoding & peak scan 100% OUTSIDE ctx->mx (under dec_mx) */
    iccoa_aac_dec_t *dec = is_overlay_stream(stream_type) ? &ctx->media_aac : &ctx->wfd_aac;
    au_mutex_lock(&ctx->dec_mx);
    int frames = aac_decode_single_adts(dec, adts_frame, len, pcm_buf, 8192u, &sr, &ch);
    int dec_sr = dec->sample_rate;
    int dec_ch = dec->channels;
    au_mutex_unlock(&ctx->dec_mx);

    if (frames < 0) {
        au_mutex_lock(&ctx->mx);
        ctx->aac_decode_errors++;
        au_mutex_unlock(&ctx->mx);
        return -1;
    }
    if (frames > 0) {
        int dec_ch_eff = (ch > 0) ? ch : 2;
        int frame_peak = au_compute_pcm_peak(pcm_buf, (size_t)frames * (size_t)dec_ch_eff);

        bool drop_ring_tail = false;
        au_mutex_lock(&ctx->mx);
        bool use_tel6 = au_is_tel6_enabled_locked(ctx);
        if (is_duplex) {
            ctx->has_call_pcm = 1;
            ctx->last_call_pcm_ms = now_m;
        }
        if (is_voice) {
            ctx->has_call_voice_pcm = 1;
            ctx->last_call_voice_pcm_ms = now_m;
            au_record_call_voice_nz_locked(ctx, frame_peak, sr, dec_ch_eff, now_m);
            if (ctx->veh_hfp_active || ctx->tel_focus_held || ctx->tel_probe_req ||
                (use_tel6 && !ctx->focus_want)) {
                ctx->aac_frames_decoded++;
                if (!ctx->tel_focus_held) {
                    ctx->call_voice_rx_frames++;
                }
                if (use_tel6 || ctx->tel_focus_held) {
                    size_t tel_pushed = tel_bus_push_downmixed_16k(&ctx->tel_bus, sr, ch, pcm_buf, (size_t)frames);
                    if (frame_peak > ctx->window_tel_peak_abs) {
                        ctx->window_tel_peak_abs = frame_peak;
                    }
                    ctx->last_tel_peak_abs = frame_peak;
                    au_eval_call_route_locked(ctx, now_m);
                    if (ctx->tel_focus_held) {
                        ctx->overlay_frames_in += (uint64_t)tel_pushed;
#ifdef ICCOA_AUDIO_QNX_ALSA
                        pthread_cond_signal(&ctx->cv);
#endif
                        au_mutex_unlock(&ctx->mx);
                        return frames;
                    }
                } else {
                    au_eval_call_route_locked(ctx, now_m);
                }
                ctx->call_yield_drops++;
                au_mutex_unlock(&ctx->mx);
                return 0;
            }
            au_eval_call_route_locked(ctx, now_m);
        } else if (is_duplex) {
            au_eval_call_route_locked(ctx, now_m);
        }

        if (stream_type == ICCOA_AUDIO_STREAM_RING && ctx->call_voice_started &&
            (ctx->call_stream_active_mask & (1 << (int)ICCOA_AUDIO_STREAM_RING)) == 0) {
            ctx->aac_frames_decoded++;
            drop_ring_tail = true;
        }
        au_mutex_unlock(&ctx->mx);

        if (!drop_ring_tail) {
            (void)au_resample_push_bus_unlocked(ctx, stream_type,
                                                sr, ch, pcm_buf, (size_t)frames,
                                                true, dec_sr, dec_ch,
                                                frame_peak, now_m, true);
        }
    }
    return frames;
}

void iccoa_audio_set_stream_state(iccoa_audio_t *ctx, iccoa_audio_stream_type_t stream_type, bool playing) {
    if (!ctx) return;
    int bit = 1 << ((int)stream_type & 31);
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    if (is_overlay_stream(stream_type) && stream_type != ICCOA_AUDIO_STREAM_MICROPHONE) {
        if (playing) ctx->overlay_hint_mask |= bit;
        else         ctx->overlay_hint_mask &= ~bit;
    }
    if (is_call_duplex_stream(stream_type)) {
        if (playing) {
            ctx->call_stream_active_mask |= bit;
            ctx->has_call_pcm = 1;
            ctx->last_call_pcm_ms = now_m;
        } else {
            ctx->call_stream_active_mask &= ~bit;
        }
    }
    if (is_call_voice_stream(stream_type)) {
        if (playing) {
            ctx->call_voice_stream_mask |= bit;
            ctx->call_voice_started = 1;
            /* Clear stale RING bit & ring_bus so S26U's +213ms post-answer trailing type=4
             * packets (arriving before type=4 STOP) are dropped immediately! If a new 2nd
             * incoming call arrives later, its type=4 START naturally re-arms bit 4 above. */
            ctx->call_stream_active_mask &= ~(1 << (int)ICCOA_AUDIO_STREAM_RING);
            bus_reset(&ctx->ring_bus);
        } else {
            ctx->call_voice_stream_mask &= ~bit;
            if (ctx->call_voice_stream_mask == 0) {
                ctx->call_voice_started = 0;
                ctx->has_call_voice_pcm = 0;
                ctx->last_call_voice_pcm_ms = 0u;
                ctx->call_voice_rx_frames = 0u;
            }
        }
    } else if (stream_type == ICCOA_AUDIO_STREAM_RING && !playing) {
        bus_reset(&ctx->ring_bus);
    }
    if (is_call_duplex_stream(stream_type)) {
        au_eval_call_route_locked(ctx, now_m);
    }
    au_mutex_unlock(&ctx->mx);
}

size_t iccoa_audio_calc_pull_frames(size_t avail, bool timed_out) {
    if (avail == 0u) return 0u;
    if (avail >= 960u) return 960u;
    return timed_out ? avail : 0u;
}

size_t iccoa_audio_calc_prebuf_frames_mode(bool is_call_or_overlay, bool wireless) {
    if (is_call_or_overlay) {
        return (size_t)ICCOA_AUDIO_PREBUF_CALL_FRAMES;
    }
    return wireless ? (size_t)ICCOA_AUDIO_WL_PREBUF_MUSIC_FRAMES
                    : (size_t)ICCOA_AUDIO_PREBUF_MUSIC_FRAMES;
}

uint32_t iccoa_audio_calc_prebuf_wait_ms(bool is_call_or_overlay, bool wireless) {
    if (is_call_or_overlay) {
        return ICCOA_AUDIO_PREBUF_CALL_WAIT_MS;
    }
    return wireless ? ICCOA_AUDIO_WL_PREBUF_MUSIC_WAIT_MS
                    : ICCOA_AUDIO_PREBUF_MUSIC_WAIT_MS;
}

size_t iccoa_audio_calc_prebuf_frames(bool is_call_or_overlay) {
    return iccoa_audio_calc_prebuf_frames_mode(is_call_or_overlay, false);
}

size_t iccoa_audio_calc_burst_frames_mode(size_t avail, bool is_low_lat, bool wireless) {
    if (is_low_lat) {
        /* Cap initial low-lat burst at 1920 frames (40ms) and ALWAYS leave >=960 frames (20ms)
         * jitter cushion in the ring so 40ms S26U call/ring packets never drain to zero! */
        if (avail >= 2880u) return 1920u;
        if (avail >= 1920u) return 960u;
        return iccoa_audio_calc_pull_frames(avail, false);
    }
    if (wireless) {
        /* v2.0.7 wireless music: cap initial burst at <=3840 frames (80ms) so after 200ms (9600)
         * prebuf, >=120ms (5760 frames) ALWAYS stays in user-space ring as 2.4GHz jitter cushion! */
        if (avail >= ICCOA_AUDIO_WL_PREBUF_MUSIC_FRAMES) return ICCOA_AUDIO_WL_BURST_MAX_FRAMES;
        if (avail >= 5760u) return 2880u;
        if (avail >= 3840u) return 1920u;
        if (avail >= 1920u) return 960u;
        return iccoa_audio_calc_pull_frames(avail, false);
    }
    if (avail >= 2880u) return 2880u;
    if (avail >= 1920u) return 1920u;
    return iccoa_audio_calc_pull_frames(avail, false);
}

size_t iccoa_audio_calc_burst_frames(size_t avail, bool is_low_lat) {
    return iccoa_audio_calc_burst_frames_mode(avail, is_low_lat, false);
}

void iccoa_audio_set_wireless_mode(iccoa_audio_t *ctx, bool wireless) {
    if (!ctx) return;
    int want = wireless ? 1 : 0;
    au_mutex_lock(&ctx->mx);
    int prev = ctx->wireless_mode;
    ctx->wireless_mode = want;
    au_mutex_unlock(&ctx->mx);
    if (prev != want) {
        au_log("Audio jitter profile -> %s (prebuf=%ums target=%ums high_wm=%ums hard_max=%ums)",
               want ? "WIRELESS" : "WIRED",
               want ? 200u : 120u,
               want ? 200u : 120u,
               want ? 320u : 220u,
               want ? 520u : 450u);
    }
}

bool iccoa_audio_is_wireless_mode(const iccoa_audio_t *ctx) {
    if (!ctx) return false;
    iccoa_audio_t *mut = (iccoa_audio_t *)ctx;
    au_mutex_lock(&mut->mx);
    bool wl = (ctx->wireless_mode != 0);
    au_mutex_unlock(&mut->mx);
    return wl;
}

bool iccoa_audio_should_reprebuf_on_underrun(bool alsa_is_underrun, int write_errno) {
    return alsa_is_underrun || (write_errno == EPIPE);
}

size_t iccoa_audio_tel_pull(iccoa_audio_t *ctx, int16_t *out_mono, size_t max_samples) {
    if (!ctx || !out_mono || max_samples == 0u) return 0u;
    au_mutex_lock(&ctx->mx);
    size_t n = tel_bus_pull_locked(&ctx->tel_bus, out_mono, max_samples);
    au_mutex_unlock(&ctx->mx);
    return n;
}

static size_t mixer_pull_locked(iccoa_audio_t *ctx, int16_t *out_stereo, size_t num_frames) {
    if (ctx->phone_call_active || ctx->mute) {
        memset(out_stereo, 0, num_frames * 2u * sizeof(int16_t));
        ctx->overlay_ducking_active = 0;
        return num_frames;
    }

    /* Independent anti-drift smooth 1-frame micro-trim per bus (160ms wired / 320ms wireless music) */
    (void)bus_check_drift_trim(&ctx->music_bus, au_music_high_wm_locked(ctx), &ctx->drift_trims);
    (void)bus_check_drift_trim(&ctx->voice_bus, ICCOA_AUDIO_HIGH_WM_FRAMES, &ctx->drift_trims);
    (void)bus_check_drift_trim(&ctx->ring_bus, ICCOA_AUDIO_HIGH_WM_FRAMES, &ctx->drift_trims);
    (void)bus_check_drift_trim(&ctx->prompt_bus, ICCOA_AUDIO_HIGH_WM_FRAMES, &ctx->drift_trims);

    int vol = ctx->volume_0_100;
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    int mic_on = ctx->mic_active ? 1 : 0;
    int mic_q8 = ctx->mic_duck_q8;
    uint64_t now_m = au_ctx_now_ms(ctx);
    int call_duplex = au_is_call_duplex_locked(ctx, now_m);

    int duck_active_any = 0;
    int32_t peak_abs = 0;
    for (size_t i = 0; i < num_frames; i++) {
        int16_t ml = 0, mr = 0;
        int16_t vl = 0, vr = 0;
        int16_t rl = 0, rr = 0;
        int16_t pl = 0, pr = 0;
        (void)bus_pop_one(&ctx->music_bus, &ml, &mr);
        int has_v = bus_pop_one(&ctx->voice_bus, &vl, &vr);
        int has_r = bus_pop_one(&ctx->ring_bus, &rl, &rr);
        int has_p = bus_pop_one(&ctx->prompt_bus, &pl, &pr);
        int has_ov = (has_v || has_r || has_p);

        int duck_now = 0;
        if (has_ov || ctx->overlay_hint_mask != 0) {
            duck_now = 1;
            if (has_ov) ctx->overlay_hold_frames = 3840; /* 80ms smooth hold between TTS phrases */
        } else if (ctx->overlay_hold_frames > 0) {
            ctx->overlay_hold_frames--;
            duck_now = 1;
        }

        /* v1.9.1 P0-C1 true 4-bus parallel amplitude mixing:
         *   - Full-duplex call/ring (call_duplex != 0):
         *       music  = 0 (zero echo leak into MIC6)
         *       voice  = 204/256 (~-2dB, NEVER muted by mic_active!)
         *       ring   = 230/256 (~-1dB, NEVER muted by mic_active!)
         *       prompt = 128/256 (0.5x soft notification/nav during call)
         *   - Half-duplex VR voice assistant (mic_on && !call_duplex):
         *       all buses -> mic_q8 (default 0, prevents VR acoustic feedback loop)
         *   - Normal music + nav/TTS/notification:
         *       music = 64/256 (0.25x ducking) when overlay active, else 256/256;
         *       voice/ring/prompt = 256/256 (1.0x). */
        int music_gain_q8;
        int voice_gain_q8;
        int ring_gain_q8;
        int prompt_gain_q8;
        if (call_duplex) {
            music_gain_q8  = 0;
            voice_gain_q8  = ICCOA_AUDIO_GAIN_CALL_OV_Q8;
            ring_gain_q8   = ICCOA_AUDIO_GAIN_CALL_RING_Q8;
            prompt_gain_q8 = ICCOA_AUDIO_GAIN_CALL_PROMPT_Q8;
        } else if (mic_on) {
            music_gain_q8  = mic_q8;
            voice_gain_q8  = mic_q8;
            ring_gain_q8   = mic_q8;
            prompt_gain_q8 = mic_q8;
        } else {
            music_gain_q8  = duck_now ? ICCOA_AUDIO_GAIN_DUCK_Q8 : ICCOA_AUDIO_GAIN_FULL_Q8;
            voice_gain_q8  = ICCOA_AUDIO_GAIN_FULL_Q8;
            ring_gain_q8   = ICCOA_AUDIO_GAIN_FULL_Q8;
            prompt_gain_q8 = ICCOA_AUDIO_GAIN_FULL_Q8;
        }
        if (duck_now) {
            duck_active_any = 1;
            ctx->ducked_frames++;
        }

        int32_t mix_l = (((int32_t)ml * music_gain_q8) >> 8)
                      + (((int32_t)vl * voice_gain_q8) >> 8)
                      + (((int32_t)rl * ring_gain_q8) >> 8)
                      + (((int32_t)pl * prompt_gain_q8) >> 8);
        int32_t mix_r = (((int32_t)mr * music_gain_q8) >> 8)
                      + (((int32_t)vr * voice_gain_q8) >> 8)
                      + (((int32_t)rr * ring_gain_q8) >> 8)
                      + (((int32_t)pr * prompt_gain_q8) >> 8);

        if (vol < 100) {
            mix_l = (mix_l * vol) / 100;
            mix_r = (mix_r * vol) / 100;
        }

        int16_t sl = clamp_s16(mix_l, &ctx->clipped_samples);
        int16_t sr_s = clamp_s16(mix_r, &ctx->clipped_samples);
        out_stereo[i * 2u]      = sl;
        out_stereo[i * 2u + 1u] = sr_s;

        int32_t al = (sl < 0) ? -(int32_t)sl : (int32_t)sl;
        int32_t ar = (sr_s < 0) ? -(int32_t)sr_s : (int32_t)sr_s;
        if (al > peak_abs) peak_abs = al;
        if (ar > peak_abs) peak_abs = ar;
    }

    ctx->last_peak_abs = (int)peak_abs;
    if ((int)peak_abs > ctx->window_peak_abs) {
        ctx->window_peak_abs = (int)peak_abs;
    }
    if (call_duplex && peak_abs >= 300) {
        if ((int)peak_abs >= ctx->far_echo_peak ||
            ctx->far_echo_ms == 0u ||
            (now_m >= ctx->far_echo_ms && (now_m - ctx->far_echo_ms) >= 60u)) {
            ctx->far_echo_peak = (int)peak_abs;
            ctx->far_echo_ms   = now_m;
        }
    }
    ctx->overlay_ducking_active = duck_active_any;
    ctx->mixed_frames_out += (uint64_t)num_frames;
    return num_frames;
}

size_t iccoa_audio_mixer_pull(iccoa_audio_t *ctx, int16_t *out_stereo, size_t num_frames) {
    if (!ctx || !out_stereo || num_frames == 0) return 0;

    au_mutex_lock(&ctx->mx);
    size_t pulled = mixer_pull_locked(ctx, out_stereo, num_frames);
    au_mutex_unlock(&ctx->mx);
    return pulled;
}

void iccoa_audio_flush(iccoa_audio_t *ctx) {
    if (!ctx) return;
    /* Strict lock order: dec_mx -> mx (zero lock inversion!) */
    au_mutex_lock(&ctx->dec_mx);
    aac_dec_close(&ctx->wfd_aac);
    aac_dec_close(&ctx->media_aac);
    resamp_reset(&ctx->music_rs);
    resamp_reset(&ctx->voice_rs);
    resamp_reset(&ctx->ring_rs);
    resamp_reset(&ctx->prompt_rs);

    au_mutex_lock(&ctx->mx);
    bus_reset(&ctx->music_bus);
    au_reset_all_overlays_locked(ctx);
    tel_bus_reset(&ctx->tel_bus);
    ctx->aac_sample_rate_cached = 0;
    ctx->aac_channels_cached    = 0;
    ctx->overlay_hold_frames = 0;
    ctx->overlay_hint_mask = 0;
    ctx->call_stream_active_mask = 0;
    ctx->call_voice_stream_mask = 0;
    ctx->call_voice_started = 0;
    ctx->has_call_pcm = 0;
    ctx->has_call_voice_pcm = 0;
    ctx->last_call_pcm_ms = 0u;
    ctx->last_call_voice_pcm_ms = 0u;
    ctx->call_voice_rx_frames = 0u;
    ctx->recent_music_peak = 0;
    ctx->flush_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_signal(&ctx->cv);
#endif
    au_mutex_unlock(&ctx->mx);
    au_mutex_unlock(&ctx->dec_mx);
}

void iccoa_audio_reset_primary_route(iccoa_audio_t *ctx) {
    if (!ctx) return;
    char force_path_local[256];
    char rt_dev[64];
    int rt_conn = -1;
    au_mutex_lock(&ctx->mx);
    snprintf(force_path_local, sizeof(force_path_local), "%s", ctx->force_dev_path);
    au_mutex_unlock(&ctx->mx);

    bool has_rt_ov = au_read_force_override(force_path_local, rt_dev, sizeof(rt_dev), &rt_conn);
    uint64_t now_m = au_ctx_now_ms(ctx);

    au_mutex_lock(&ctx->mx);
    bool changed = au_apply_primary_route_locked(ctx, has_rt_ov, rt_dev, rt_conn);
    if (changed) {
        ctx->focus_held = 0;
        ctx->flush_req = 1;
        if (ctx->focus_want) {
            au_schedule_focus_retry_locked(ctx, now_m);
        }
#ifdef ICCOA_AUDIO_QNX_ALSA
        ctx->last_open_fail_ms = 0;
        pthread_cond_signal(&ctx->cv);
#endif
    }
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_focus_begin(iccoa_audio_t *ctx) {
    if (!ctx) return;
    char force_path_local[256];
    char rt_dev[64];
    int rt_conn = -1;
    au_mutex_lock(&ctx->mx);
    snprintf(force_path_local, sizeof(force_path_local), "%s", ctx->force_dev_path);
    au_mutex_unlock(&ctx->mx);

    bool has_rt_ov = au_read_force_override(force_path_local, rt_dev, sizeof(rt_dev), &rt_conn);
    uint64_t now_m = au_ctx_now_ms(ctx);

    au_mutex_lock(&ctx->mx);
    if (!ctx->focus_want || !ctx->focus_held) {
        (void)au_apply_primary_route_locked(ctx, has_rt_ov, rt_dev, rt_conn);
    }
    ctx->focus_want = 1;
    ctx->focus_release_req = 0;
    if (!ctx->focus_held) {
        au_schedule_focus_retry_locked(ctx, now_m);
    }
#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_signal(&ctx->cv);
#endif
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_focus_end(iccoa_audio_t *ctx) {
    if (!ctx) return;
    char force_path_local[256];
    char rt_dev[64];
    int rt_conn = -1;
    au_mutex_lock(&ctx->mx);
    snprintf(force_path_local, sizeof(force_path_local), "%s", ctx->force_dev_path);
    au_mutex_unlock(&ctx->mx);

    bool has_rt_ov = au_read_force_override(force_path_local, rt_dev, sizeof(rt_dev), &rt_conn);

    au_mutex_lock(&ctx->mx);
    int was_active = (ctx->focus_want || ctx->focus_held || ctx->focus_requested ||
                      ctx->tel_focus_held || ctx->tel_hfp_yielded);
    ctx->focus_want = 0;
    ctx->next_focus_retry_ms = 0;
    ctx->not_bound_since_ms = 0;
    ctx->stuck_ann_since_ms = 0u;
    ctx->stuck_ann_heal_req = 0;
    ctx->ms_ent_zero_streak = 0u;
    ctx->recent_music_peak = 0;
    if (!ctx->call_session_active) {
        ctx->call_stream_active_mask = 0;
        ctx->call_voice_stream_mask = 0;
        ctx->has_call_pcm = 0;
        ctx->has_call_voice_pcm = 0;
        ctx->last_call_pcm_ms = 0u;
        ctx->last_call_voice_pcm_ms = 0u;
        ctx->call_voice_rx_frames = 0u;
        ctx->tel_probe_req = 0;
        ctx->tel_probe_attempted = 0;
        ctx->tel_probe_attempts = 0;
        ctx->tel_probe_last_ms = 0u;
        ctx->tel_conflict_warned = 0;
        tel_bus_reset(&ctx->tel_bus);
        if (ctx->tel_focus_held) {
            ctx->tel_release_req = 1;
        }
        if (ctx->tel_hfp_yielded && !ctx->session_hfp_yielded) {
            ctx->tel_hfp_restore_req = 1;
        }
    }
    bus_reset(&ctx->music_bus);
    au_reset_all_overlays_locked(ctx);
    /* v1.6 P0-1 FIX: Never latch a fallback route past focus_end; reset back to primary MPL8/167! */
    (void)au_apply_primary_route_locked(ctx, has_rt_ov, rt_dev, rt_conn);
    if (was_active) {
        ctx->focus_release_req = 1;
        ctx->flush_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
    }
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_focus_reacquire(iccoa_audio_t *ctx, int cur_active_ent_conn) {
    if (!ctx) return;
    char force_path_local[256];
    char rt_dev[64];
    char new_dev[64];
    int rt_conn = -1;
    au_mutex_lock(&ctx->mx);
    snprintf(force_path_local, sizeof(force_path_local), "%s", ctx->force_dev_path);
    au_mutex_unlock(&ctx->mx);

    bool has_rt_ov = au_read_force_override(force_path_local, rt_dev, sizeof(rt_dev), &rt_conn);
    uint64_t now_m = au_ctx_now_ms(ctx);

    int need_reacq = 0;
    int prev_conn = -1;
    int new_conn = -1;
    au_mutex_lock(&ctx->mx);
    prev_conn = ctx->active_conn;
    /* v1.6 P0-1 FIX: Always reset back to primary MPL8/167 (unless CLI/runtime override) on reacquire! */
    bool route_reset = au_apply_primary_route_locked(ctx, has_rt_ov, rt_dev, rt_conn);
    if (route_reset || !ctx->focus_held ||
        (cur_active_ent_conn >= 0 && cur_active_ent_conn != ctx->active_conn)) {
        ctx->focus_held = 0;
        if (route_reset) {
            ctx->flush_req = 1;
        }
        au_schedule_focus_retry_locked(ctx, now_m);
        need_reacq = 1;
    }
    ctx->focus_want = 1;
    ctx->focus_release_req = 0;
    new_conn = ctx->active_conn;
    snprintf(new_dev, sizeof(new_dev), "%s", ctx->dev_name);
#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_signal(&ctx->cv);
#endif
    au_mutex_unlock(&ctx->mx);
    if (need_reacq) {
        ICCOA_LOGI("AUDIO", "DSI focus reacquire triggered (cur_ent=%d prev_conn=%d -> dev=%s conn=%d)",
                   cur_active_ent_conn, prev_conn, new_dev, new_conn);
    }
}

int iccoa_audio_get_active_conn(const iccoa_audio_t *ctx) {
    if (!ctx) return -1;
    return ctx->active_conn;
}

void iccoa_audio_release_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    iccoa_audio_set_call_session_active(ctx, false);
    iccoa_audio_session_hfp_restore(ctx);
    iccoa_audio_focus_end(ctx);
#ifdef ICCOA_AUDIO_QNX_ALSA
    for (int i = 0; i < 15; i++) {
        au_mutex_lock(&ctx->mx);
        int busy = (ctx->focus_held || ctx->focus_requested || ctx->focus_release_req ||
                    ctx->tel_focus_held || ctx->tel_release_req ||
                    ctx->tel_hfp_yielded || ctx->session_hfp_yielded ||
                    ctx->session_hfp_armed || ctx->tel_hfp_restore_req);
        au_mutex_unlock(&ctx->mx);
        if (!busy) return;
        au_sleep_ms(20);
    }
    do_tel_focus_release_sync(ctx);
    do_hfp_restore_sync(ctx);
    do_focus_end_sync(ctx);
#endif
}

void iccoa_audio_set_user_muted(iccoa_audio_t *ctx, bool muted) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->user_muted = muted ? 1 : 0;
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_on_vehicle_active_conn(iccoa_audio_t *ctx, int active_conn) {
    iccoa_audio_on_vehicle_audio_state(ctx, active_conn, -1);
}

void iccoa_audio_on_vehicle_audio_state(iccoa_audio_t *ctx, int active_conn, int active_ent_conn) {
    if (!ctx || (active_conn < 0 && active_ent_conn < 0)) return;
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    int prev_conn = ctx->veh_active_conn;
    int prev_ent  = ctx->veh_active_ent_conn;
    if (active_conn >= 0) {
        ctx->veh_active_conn = active_conn;
        ctx->user_muted = (active_conn == 8) ? 1 : 0;
        ctx->veh_hfp_active = iccoa_audio_is_hfp_conn(active_conn) ? 1 : 0;
    }
    if (active_ent_conn >= 0) {
        ctx->veh_active_ent_conn = active_ent_conn;
    }
    au_eval_call_route_locked(ctx, now_m);

    int exp_src = expected_ms_ent_for_conn(ctx->active_conn);
    /* v1.8/v1.9.2: Trigger immediate AHUB MS_ENT refresh when activeConn returns to our route
     * OR when activeEntConn transitions away from our route (keeps telemetry accurate if BT/Radio took focus!). */
    bool returned_to_own = (active_conn >= 0 && active_conn == ctx->active_conn && ctx->focus_held &&
                            (ctx->ms_ent_verify_pending ||
                             (prev_conn != ctx->active_conn && exp_src > 0 && ctx->ms_ent_src != exp_src)));
    bool ent_changed_away = (active_ent_conn > 0 && ctx->focus_held &&
                             active_ent_conn != ctx->active_conn && prev_ent != active_ent_conn);
    if (returned_to_own || ent_changed_away) {
        ctx->ms_ent_refresh_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
    }
    au_eval_ms_ent_watchdog_locked(ctx, now_m);
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_set_call_session_active(iccoa_audio_t *ctx, bool active) {
    if (!ctx) return;
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_refresh_use_tel6_unlocked(ctx, now_m, active);
    au_mutex_lock(&ctx->mx);
    int nv = active ? 1 : 0;
    if (ctx->call_session_active != nv) {
        ctx->call_session_active = nv;
        if (nv) {
            ctx->call_first_nz_ms = 0u;
            ctx->call_first_nz_peak = 0;
        } else if (ctx->tel_hfp_yielded && !ctx->session_hfp_yielded) {
            ctx->tel_hfp_restore_req = 1;
        }
        au_eval_call_route_locked(ctx, now_m);
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
    }
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_on_call_connected(iccoa_audio_t *ctx) {
    if (!ctx) return;
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    ctx->call_session_active = 1;
    ctx->call_voice_started = 1;
    ctx->call_stream_active_mask &= ~(1 << (int)ICCOA_AUDIO_STREAM_RING);
    bus_reset(&ctx->ring_bus);
    au_eval_call_route_locked(ctx, now_m);
#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_signal(&ctx->cv);
#endif
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_on_call_ended(iccoa_audio_t *ctx) {
    if (!ctx) return;
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    ctx->call_session_active = 0;
    ctx->call_stream_active_mask = 0;
    ctx->call_voice_stream_mask = 0;
    ctx->call_voice_started = 0;
    ctx->has_call_pcm = 0;
    ctx->has_call_voice_pcm = 0;
    ctx->last_call_pcm_ms = 0u;
    ctx->last_call_voice_pcm_ms = 0u;
    ctx->call_voice_rx_frames = 0u;
    ctx->tel_probe_req = 0;
    ctx->tel_probe_attempted = 0;
    ctx->tel_probe_attempts = 0;
    ctx->tel_probe_last_ms = 0u;
    ctx->tel_hfp_yield_tried = 0;
    ctx->tel_conflict_warned = 0;
    if (ctx->tel_hfp_yielded && !ctx->session_hfp_yielded) {
        ctx->tel_hfp_restore_req = 1;
    }
    bus_reset(&ctx->voice_bus);
    bus_reset(&ctx->ring_bus);
    tel_bus_reset(&ctx->tel_bus);
    au_eval_call_route_locked(ctx, now_m);
#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_signal(&ctx->cv);
#endif
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_session_hfp_yield(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    if (!ctx->session_hfp_yielded) {
        ctx->session_hfp_yield_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
    }
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_session_hfp_restore(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->session_hfp_yield_req = 0;
    if (ctx->session_hfp_yielded || ctx->session_hfp_armed || ctx->tel_hfp_yielded) {
        ctx->tel_hfp_restore_req = 1;
#ifdef ICCOA_AUDIO_QNX_ALSA
        pthread_cond_signal(&ctx->cv);
#endif
    }
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_set_use_tel6(iccoa_audio_t *ctx, bool enable) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->use_tel6_override = enable ? 1 : 0;
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_tick(iccoa_audio_t *ctx, uint64_t now_ms) {
    if (!ctx) return;
    au_refresh_use_tel6_unlocked(ctx, now_ms, false);
    au_mutex_lock(&ctx->mx);
    au_eval_call_route_locked(ctx, now_ms);
    au_eval_ms_ent_watchdog_locked(ctx, now_ms);
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_set_phone_call_active(iccoa_audio_t *ctx, bool active) {
    if (!ctx) return;
    int nv = active ? 1 : 0;
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    if (ctx->manual_phone_call_yield == nv && ctx->phone_call_active == nv) {
        au_mutex_unlock(&ctx->mx);
        return;
    }
    /* v1.8 P0-1 FIX: Mode B HFP yield pauses ALSA & clears music_bus WITHOUT calling /audio/release!
     * Keeping ent=167 lets OEM DSI auto-resume CarLink media within ~2ms when HFP ends. */
    ctx->manual_phone_call_yield = nv;
    au_eval_call_route_locked(ctx, now_m);
#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_cond_signal(&ctx->cv);
#endif
    au_mutex_unlock(&ctx->mx);
}

bool iccoa_audio_is_phone_call_active(const iccoa_audio_t *ctx) {
    return (ctx && ctx->phone_call_active) ? true : false;
}

int iccoa_audio_mic_start(iccoa_audio_t *ctx, int sample_rate, int channels,
                          iccoa_audio_mic_cb_t on_mic_pcm, void *user) {
    if (!ctx) return -1;
    int eff_rate = (sample_rate > 0) ? sample_rate : (int)ICCOA_AUDIO_MIC_RATE;
    int eff_ch   = (channels == 1 || channels == 2) ? channels : (int)ICCOA_AUDIO_MIC_CHANNELS;

    /* v1.8 P0-2 Killer #5 FIX: Idempotent MIC6 reuse when already capturing with identical
     * (rate, ch) — eliminates 3x teardown/reopen per call that disrupted phone AEC delay! */
    au_mutex_lock(&ctx->mx);
#ifdef ICCOA_AUDIO_QNX_ALSA
    int can_reuse = (ctx->mic_started && !ctx->mic_stop && ctx->mic_active &&
                     ctx->mic_rate == eff_rate && ctx->mic_ch == eff_ch);
#else
    int can_reuse = (ctx->mic_active && ctx->mic_rate == eff_rate && ctx->mic_ch == eff_ch);
#endif
    if (can_reuse) {
        ctx->mic_cb   = on_mic_pcm;
        ctx->mic_user = user;
        ctx->mic_reuses++;
        uint64_t reuses = ctx->mic_reuses;
        au_mutex_unlock(&ctx->mx);
        au_log("MIC capture reused idempotently (rate=%dHz ch=%d reuses=%llu)",
               eff_rate, eff_ch, (unsigned long long)reuses);
        return 0;
    }
    au_mutex_unlock(&ctx->mx);

    iccoa_audio_mic_stop(ctx);

    au_mutex_lock(&ctx->mx);
    ctx->mic_rate = eff_rate;
    ctx->mic_ch   = eff_ch;
    ctx->mic_cb   = on_mic_pcm;
    ctx->mic_user = user;
    ctx->mic_active = 1;
    ctx->mic_starts++;
#ifdef ICCOA_AUDIO_QNX_ALSA
    ctx->mic_stop = 0;
#endif
    au_mutex_unlock(&ctx->mx);

#ifdef ICCOA_AUDIO_QNX_ALSA
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 131072);
    if (pthread_create(&ctx->mic_th, &attr, mic_capture_worker_main, ctx) == 0) {
        au_mutex_lock(&ctx->mx);
        ctx->mic_started = 1;
        au_mutex_unlock(&ctx->mx);
    } else {
        au_mutex_lock(&ctx->mx);
        ctx->mic_active = 0;
        au_mutex_unlock(&ctx->mx);
        pthread_attr_destroy(&attr);
        return -1;
    }
    pthread_attr_destroy(&attr);
#endif
    return 0;
}

void iccoa_audio_mic_stop(iccoa_audio_t *ctx) {
    if (!ctx) return;
#ifdef ICCOA_AUDIO_QNX_ALSA
    au_mutex_lock(&ctx->mx);
    int started = ctx->mic_started;
    if (started) {
        ctx->mic_stop = 1;
    }
    au_mutex_unlock(&ctx->mx);
    if (started) {
        pthread_join(ctx->mic_th, NULL);
        au_mutex_lock(&ctx->mx);
        ctx->mic_started = 0;
        au_mutex_unlock(&ctx->mx);
    }
#endif
    au_mutex_lock(&ctx->mx);
    ctx->mic_active = 0;
    ctx->mic_cb = NULL;
    ctx->mic_user = NULL;
    au_mutex_unlock(&ctx->mx);
}

bool iccoa_audio_is_mic_active(const iccoa_audio_t *ctx) {
    return (ctx && ctx->mic_active) ? true : false;
}

int iccoa_audio_apply_mic_aes(int16_t *samples, size_t n_samples,
                              int far_ref_peak, int *io_gain_q8) {
    if (!samples || n_samples == 0u) return io_gain_q8 ? *io_gain_q8 : 256;

    int near_peak = au_compute_pcm_peak(samples, n_samples);
    int cur_g = io_gain_q8 ? *io_gain_q8 : ICCOA_AUDIO_MIC_AES_QUIET_Q8;
    if (cur_g < ICCOA_AUDIO_MIC_AES_ECHO_Q8) cur_g = ICCOA_AUDIO_MIC_AES_ECHO_Q8;
    if (cur_g > 256) cur_g = 256;

    int target_g = ICCOA_AUDIO_MIC_AES_QUIET_Q8;
    if (far_ref_peak >= 600) {
        int dt_thresh = (far_ref_peak * 65) / 100 + 1600;
        if (near_peak >= dt_thresh && near_peak >= 2200) {
            target_g = ICCOA_AUDIO_MIC_AES_DT_Q8;
        } else {
            target_g = ICCOA_AUDIO_MIC_AES_ECHO_Q8;
        }
    }

    /* Smooth attack (fast duck on far echo) / gentle release (natural tail recovery) */
    int alpha_q8 = (target_g < cur_g) ? 110 : 32;
    int next_g = cur_g + (((target_g - cur_g) * alpha_q8) >> 8);
    if (target_g < cur_g && next_g == cur_g) next_g--;
    if (target_g > cur_g && next_g == cur_g) next_g++;
    if (next_g < ICCOA_AUDIO_MIC_AES_ECHO_Q8) next_g = ICCOA_AUDIO_MIC_AES_ECHO_Q8;
    if (next_g > 256) next_g = 256;

    /* Per-sample Q8 linear ramp from cur_g -> next_g (zero step clicks) + 2:1 soft limiter */
    for (size_t i = 0; i < n_samples; i++) {
        int g = cur_g + (int)(((int64_t)(next_g - cur_g) * (int64_t)i) / (int64_t)n_samples);
        int32_t v = ((int32_t)samples[i] * g) >> 8;
        if (v > 20000)       v = 20000 + ((v - 20000) >> 1);
        else if (v < -20000) v = -20000 + ((v + 20000) >> 1);
        if (v > 24000)       v = 24000;
        else if (v < -24000) v = -24000;
        samples[i] = (int16_t)v;
    }

    if (io_gain_q8) *io_gain_q8 = next_g;
    return next_g;
}

void iccoa_audio_set_volume(iccoa_audio_t *ctx, int vol_0_100) {
    if (!ctx) return;
    if (vol_0_100 < 0) vol_0_100 = 0;
    if (vol_0_100 > 100) vol_0_100 = 100;
    ctx->volume_0_100 = vol_0_100;
}

void iccoa_audio_set_mute(iccoa_audio_t *ctx, bool mute) {
    if (ctx) ctx->mute = mute ? 1 : 0;
}

void iccoa_audio_get_stats(iccoa_audio_t *ctx, iccoa_audio_stats_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    out->aac_frames_decoded      = ctx->aac_frames_decoded;
    out->aac_decode_errors       = ctx->aac_decode_errors;
    out->music_frames_in         = ctx->music_frames_in;
    out->overlay_frames_in       = ctx->overlay_frames_in;
    out->mixed_frames_out        = ctx->mixed_frames_out;
    out->ducked_frames           = ctx->ducked_frames;
    out->clipped_samples         = ctx->clipped_samples;
    out->drift_trims             = ctx->drift_trims;
    out->ring_drops              = ctx->ring_drops;
    out->pcm_bytes_written       = ctx->pcm_bytes_written;
    out->underruns               = ctx->underruns;
    out->write_errors            = ctx->write_errors;
    out->gated_drops             = ctx->gated_drops;
    out->call_yield_drops        = ctx->call_yield_drops;
    out->tel_pcm_bytes_written   = ctx->tel_pcm_bytes_written;
    out->call_voice_rx_pkts      = ctx->call_voice_rx_pkts;
    out->call_first_rx_ms        = ctx->call_first_rx_ms;
    out->call_first_nz_ms        = ctx->call_first_nz_ms;
    out->call_first_nz_peak      = ctx->call_first_nz_peak;
    out->tel_probe_reqs          = ctx->tel_probe_reqs;
    out->tel_probe_ok            = ctx->tel_probe_ok;
    out->tel_hfp_yield_reqs      = ctx->tel_hfp_yield_reqs;
    out->tel_hfp_yield_ok        = ctx->tel_hfp_yield_ok;
    out->tel_hfp_restores        = ctx->tel_hfp_restores;
    out->ms_ent_heals            = ctx->ms_ent_heals;
    out->stuck_ann_heals         = ctx->stuck_ann_heals;
    out->tel_first_wr_ms         = ctx->tel_first_wr_ms;
    out->mic_bytes_captured      = ctx->mic_bytes_captured;
    out->mic_starts              = ctx->mic_starts;
    out->mic_reuses              = ctx->mic_reuses;
    out->mic_window_peak         = ctx->mic_window_peak;
    out->music_buffered_frames   = ctx->music_bus.used;
    out->overlay_buffered_frames = au_max_overlay_used_locked(ctx);
    out->voice_buffered_frames   = ctx->voice_bus.used;
    out->ring_buffered_frames    = ctx->ring_bus.used;
    out->prompt_buffered_frames  = ctx->prompt_bus.used;
    out->tel_buffered_samples    = ctx->tel_bus.used;
    out->aac_sample_rate         = ctx->aac_sample_rate_cached;
    out->aac_channels            = ctx->aac_channels_cached;
    out->focus_want              = ctx->focus_want;
    out->focus_held              = ctx->focus_held;
    out->focus_port              = ctx->focus_port;
    out->active_conn             = ctx->active_conn;
    out->veh_active_conn         = ctx->veh_active_conn;
    out->veh_active_ent_conn     = ctx->veh_active_ent_conn;
    out->ms_ent_src              = ctx->ms_ent_src;
    out->ms_ent_verify_pending   = ctx->ms_ent_verify_pending;
    out->user_muted              = ctx->user_muted;
    out->last_peak_abs           = ctx->last_peak_abs;
    out->last_tel_peak_abs       = ctx->last_tel_peak_abs;
    out->phone_call_active       = ctx->phone_call_active;
    out->call_session_active     = ctx->call_session_active;
    out->call_route_mode         = ctx->call_route_mode;
    out->tel_focus_held          = ctx->tel_focus_held;
    out->tel_hfp_yielded         = ctx->tel_hfp_yielded;
    out->session_hfp_yielded     = ctx->session_hfp_yielded;
    out->session_hfp_armed       = ctx->session_hfp_armed;
    out->mic_active              = ctx->mic_active;
    out->overlay_ducking_active  = ctx->overlay_ducking_active;
    out->wireless_mode           = ctx->wireless_mode;
#ifdef ICCOA_AUDIO_QNX_ALSA
    out->alsa_ready              = (ctx->pcm != NULL && ctx->pcm_rate > 0) ? 1 : 0;
    out->tel_alsa_ready          = (ctx->tel_pcm != NULL && ctx->tel_pcm_rate > 0) ? 1 : 0;
#else
    out->alsa_ready              = 0;
    out->tel_alsa_ready          = 0;
#endif
    out->last_focus_release_ms   = ctx->last_focus_release_ms;
    out->next_focus_retry_ms     = ctx->next_focus_retry_ms;
    snprintf(out->dev_name, sizeof(out->dev_name), "%s", ctx->dev_name);
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_get_silence_telemetry(iccoa_audio_t *ctx, iccoa_audio_silence_telemetry_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!ctx) return;
    uint64_t now_m = au_ctx_now_ms(ctx);
    au_mutex_lock(&ctx->mx);
    out->focus_want            = ctx->focus_want;
    out->focus_held            = ctx->focus_held;
    out->muted                 = (ctx->user_muted || ctx->mute || ctx->volume_0_100 <= 0) ? 1 : 0;
    out->phone_call_active     = ctx->phone_call_active;
    out->mic_active            = ctx->mic_active;
    out->overlay_active        = (ctx->overlay_hint_mask != 0 || au_max_overlay_used_locked(ctx) > 0u) ? 1 : 0;
    out->active_conn           = ctx->active_conn;
    int rpeak                  = ctx->recent_music_peak;
    if (ctx->last_music_rx_ms > 0u && now_m >= ctx->last_music_rx_ms &&
        (now_m - ctx->last_music_rx_ms) >= 500ULL) {
        rpeak = 0;
    }
    out->recent_peak           = rpeak;
    out->music_aac_rx_count    = ctx->music_aac_rx_count;
    out->music_frames_in       = ctx->music_frames_in;
    out->music_non_zero_frames = ctx->music_non_zero_frames;
    out->music_non_zero_ms     = ctx->music_non_zero_ms;
    out->last_music_rx_ms      = ctx->last_music_rx_ms;
    out->wd_l2_consecutive     = ctx->wd_l2_consecutive;
    out->wd_last_l2_ms         = ctx->wd_last_l2_ms;
    snprintf(out->dev_name, sizeof(out->dev_name), "%s", ctx->dev_name);
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_clear_recent_peak(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->recent_music_peak = 0;
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_wd_record_l2(iccoa_audio_t *ctx, uint64_t now_ms) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->wd_l2_consecutive++;
    ctx->wd_last_l2_ms = now_ms;
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_wd_reset_l2_failures(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->wd_l2_consecutive = 0u;
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_set_focus_hooks(iccoa_audio_t *ctx, const iccoa_audio_focus_hooks_t *hooks) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    if (hooks) {
        ctx->focus_hooks = *hooks;
    } else {
        memset(&ctx->focus_hooks, 0, sizeof(ctx->focus_hooks));
    }
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_set_ms_ent_hook(iccoa_audio_t *ctx, iccoa_audio_read_ms_ent_fn fn, void *user) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->ms_ent_hook_fn = fn;
    ctx->ms_ent_hook_user = user;
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_drive_focus_begin_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    do_focus_begin_sync(ctx);
}

void iccoa_audio_drive_focus_end_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    do_focus_end_sync(ctx);
}

void iccoa_audio_drive_tel_probe_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    int pending = ctx->tel_probe_req;
    au_mutex_unlock(&ctx->mx);
    if (!pending) return;
    do_tel_focus_probe_sync(ctx);
}

void iccoa_audio_drive_tel_release_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    int pending = ctx->tel_release_req;
    au_mutex_unlock(&ctx->mx);
    if (!pending) return;
    do_tel_focus_release_sync(ctx);
}

void iccoa_audio_drive_session_hfp_yield_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    int pending = ctx->session_hfp_yield_req;
    au_mutex_unlock(&ctx->mx);
    if (!pending) return;
    do_session_hfp_yield_sync(ctx);
}

void iccoa_audio_drive_hfp_restore_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    int pending = ctx->tel_hfp_restore_req || ctx->tel_hfp_yielded ||
                  ctx->session_hfp_yielded || ctx->session_hfp_armed;
    au_mutex_unlock(&ctx->mx);
    if (!pending) return;
    do_hfp_restore_sync(ctx);
}

void iccoa_audio_drive_ms_ent_refresh_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    int pending = ctx->ms_ent_refresh_req;
    au_mutex_unlock(&ctx->mx);
    if (!pending) return;
    do_ms_ent_refresh_sync(ctx);
}

void iccoa_audio_drive_self_heal_sync(iccoa_audio_t *ctx) {
    if (!ctx) return;
    int do_ann = 0, do_ref = 0;
    au_mutex_lock(&ctx->mx);
    if (ctx->stuck_ann_heal_req) do_ann = 1;
    if (ctx->ms_ent_refresh_req) do_ref = 1;
    au_mutex_unlock(&ctx->mx);
    if (do_ann) do_stuck_ann_heal_sync(ctx);
    if (do_ref) do_ms_ent_refresh_sync(ctx);
}

void iccoa_audio_set_no_ann_heal_path(iccoa_audio_t *ctx, const char *path) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    snprintf(ctx->no_ann_heal_path, sizeof(ctx->no_ann_heal_path), "%s",
             (path && path[0]) ? path : ICCOA_AUDIO_NO_ANN_HEAL_PATH);
    au_mutex_unlock(&ctx->mx);
}

void iccoa_audio_set_test_focus_state(iccoa_audio_t *ctx, int focus_held, int user_muted) {
    if (!ctx) return;
    au_mutex_lock(&ctx->mx);
    ctx->focus_held = focus_held ? 1 : 0;
    ctx->user_muted = user_muted ? 1 : 0;
    au_mutex_unlock(&ctx->mx);
}
