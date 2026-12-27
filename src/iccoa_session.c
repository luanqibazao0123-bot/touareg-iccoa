/**
 * @file iccoa_session.c
 * @brief End-to-end ICCOA CarLink session state machine & subsystem integrator.
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "iccoa_session.h"

#define TAG "SESSION"

/* ============================================================================
 * 1. Cross-Platform Lock & QNX-Safe Flag File Helpers
 * ============================================================================ */

#ifdef _WIN32
typedef CRITICAL_SECTION sess_mutex_t;
static inline void sess_lock_init(sess_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void sess_lock_destroy(sess_mutex_t *m) { DeleteCriticalSection(m); }
static inline void sess_lock(sess_mutex_t *m)         { EnterCriticalSection(m); }
static inline void sess_unlock(sess_mutex_t *m)       { LeaveCriticalSection(m); }
#else
typedef pthread_mutex_t sess_mutex_t;
static inline void sess_lock_init(sess_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void sess_lock_destroy(sess_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void sess_lock(sess_mutex_t *m)         { pthread_mutex_lock(m); }
static inline void sess_unlock(sess_mutex_t *m)       { pthread_mutex_unlock(m); }
#endif

/* QNX /tmp RAMFS compliant single-open atomic-content write (NO mkdir, NO rename!) */
static void sess_write_flag_file(const char *path, const char *content) {
    if (!path || path[0] == '\0') return;
    size_t len = content ? strlen(content) : 0u;
#ifdef _WIN32
    FILE *fp = fopen(path, "wb");
    if (fp) {
        if (len > 0) {
            (void)fwrite(content, 1, len, fp);
        }
        fclose(fp);
    }
#else
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        if (len > 0) {
            (void)write(fd, content, len);
        }
        (void)fchmod(fd, 0666);
        close(fd);
        (void)chmod(path, 0666);
    }
#endif
}

static void sess_remove_flag_file(const char *path) {
    if (!path || path[0] == '\0') return;
#ifdef _WIN32
    (void)remove(path);
#else
    (void)unlink(path);
#endif
}

static bool sess_file_exists(const char *path) {
    if (!path || path[0] == '\0') return false;
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES);
#else
    struct stat st;
    return (stat(path, &st) == 0);
#endif
}

static bool ascii_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || needle[0] == '\0') return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

/* ============================================================================
 * 2. Per-Port UCar Stream Reassembler
 * ============================================================================ */

typedef struct ucar_stream_acc {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
} ucar_stream_acc_t;

static void ucar_acc_free(ucar_stream_acc_t *a) {
    free(a->buf);
    a->buf = NULL;
    a->len = 0;
    a->cap = 0;
}

static int ucar_acc_append(ucar_stream_acc_t *a, const uint8_t *data, size_t len) {
    if (len == 0) return ICCOA_OK;
    if (a->len + len > ICCOA_UCAR_MAX_MSG_LEN + 65536u) {
        a->len = 0;
        return ICCOA_ERR_OVERFLOW;
    }
    if (a->len + len > a->cap) {
        size_t new_cap = (a->cap == 0) ? 4096u : a->cap;
        while (new_cap < a->len + len) {
            new_cap *= 2u;
        }
        uint8_t *nb = (uint8_t *)realloc(a->buf, new_cap);
        if (!nb) return ICCOA_ERR_NOMEM;
        a->buf = nb;
        a->cap = new_cap;
    }
    memcpy(a->buf + a->len, data, len);
    a->len += len;
    return ICCOA_OK;
}

/* ============================================================================
 * 3. Session Context Definition
 * ============================================================================ */

#define SESS_AUDIO_META_SLOTS 20u
#define SESS_RTSP_BUF_CAP     16384u

typedef struct audio_stream_meta {
    bool    configured;
    int32_t sample_rate;
    int32_t channels;
    bool    is_aac;
    bool    playing;
} audio_stream_meta_t;

typedef enum sess_wd_state {
    SESS_WD_IDLE         = 0,
    SESS_WD_L1_WAIT_PLAY = 1,
    SESS_WD_L1_OBSERVE   = 2,
    SESS_WD_L2_FLUSHING  = 3,
    SESS_WD_COOLDOWN     = 4
} sess_wd_state_t;

struct iccoa_session {
    iccoa_config_t        cfg;
    iccoa_crypto_ctx_t   *crypto;
    iccoa_nvdec_t        *nvdec;
    iccoa_audio_t        *audio;
    iccoa_vehicle_t      *vehicle;
    iccoa_cluster_shm_t  *cluster_shm;
    iccoa_wifi_ap_t      *wifi_ap;
    iccoa_chan_bus_t     *bus;
    uint16_t              probed_vid;
    uint8_t               detected_brand_id;
    iccoa_session_peer_cb_t on_peer_connected;
    void                 *peer_cb_user;
    bool                  peer_connected;
    uint64_t              peer_gen;
    char                  peer_ip[64];

    iccoa_auth_session_t  auth;
    iccoa_mpegts_t        mpegts;

    sess_mutex_t          lock;
    iccoa_session_state_t state;
    bool                  alive;
    bool                  disconnected_by_peer;
    bool                  requested_auth_rtp;
    uint64_t              created_ms;
    uint32_t              auth_fallback_delay_ms;

    /* Session key snapshot (valid once auth.confirmed == true) */
    bool                  has_session_key;
    uint8_t               session_key[ICCOA_SESSION_KEY_LEN];
    uint32_t              tx_seq;

    /* Per-port UCar reassemblers */
    ucar_stream_acc_t     acc_auth;
    ucar_stream_acc_t     acc_ctrl;
    ucar_stream_acc_t     acc_media;
    ucar_stream_acc_t     acc_sensor;
    ucar_stream_acc_t     acc_cert;
    bool                  cert_sent;

    /* Reusable decrypt buffer on RX path */
    uint8_t              *rx_dec_buf;
    size_t                rx_dec_cap;

    /* RTSP WFD M1-M7 + M13 (wfd_idr_request) state */
    char                  rtsp_buf[SESS_RTSP_BUF_CAP];
    size_t                rtsp_len;
    uint32_t              rtsp_cseq;
    uint32_t              rtsp_m2_cseq;
    uint32_t              rtsp_m6_cseq;
    uint32_t              rtsp_m7_cseq;
    uint32_t              rtsp_idr_cseqs[4];
    uint32_t              rtsp_idr_cseq_idx;
    uint64_t              last_idr_req_ms;
    uint64_t              first_video_rx_ms;
    bool                  initial_idr_sent;
    char                  rtsp_pres_url[256];
    char                  rtsp_session_id[128];
    bool                  rtsp_pres_url_from_peer;
    bool                  rtsp_m1_done;
    bool                  rtsp_m2_done;
    bool                  rtsp_m3_done;
    bool                  rtsp_m4_done;
    bool                  rtsp_m6_sent;
    bool                  rtsp_playing;
    bool                  uibc_encrypted;
    bool                  wfd_force_tcp_rtp;
    bool                  wifi_prefer_rtp_tcp;
    uint32_t              wifi_freq_mhz;
    bool                  rtsp_use_udp_rtp;
    bool                  rtsp_m6_tcp_fallback_tried;
    bool                  rtsp_m6_udp_fallback_tried;

    /* v1.4 non-blocking post-(AUTH+CONTROL) settling delay & WFD profile controls */
    uint32_t              rtsp_activate_delay_ms;
    bool                  wfd_disable_audio;
    bool                  wfd_omit_car_mode;
    int                   wfd_profile_stage;
    bool                  deferred_arm_pending;
    bool                  deferred_armed;
    uint64_t              deferred_ready_ms;

    /* Audio stream metadata from CONTROL NotifyAudioPlayerState(8) */
    audio_stream_meta_t   audio_meta[SESS_AUDIO_META_SLOTS];

    /* Video / Bridge / CarPlay coordination */
    char                  flag_native59_path[256];
    char                  flag_video_active_path[256];
    char                  flag_intercept_path[256];
    char                  flag_require_hb_path[256];
    char                  flag_quiet_path[256];
    char                  flag_no_audio_watchdog_path[256];
    char                  flag_no_bg_nav_audio_path[256];
    char                  idr_req_path[256];
    bool                  disable_bridge_flags;
    bool                  ctrl_disconnect_sent;
    bool                  phone_in_bg;
    bool                  l2_reconnecting;
    uint64_t              last_cluster_act_try_ms;
    uint64_t              last_idr_poll_ms;
    bool                  has_idr_req_baseline;
    int64_t               last_idr_req_mtime;
    char                  last_idr_req_val[64];

    /* v1.6 P1: Post-camera L1->L2 audio silence watchdog state */
    bool                  music_playing;
    bool                  has_seen_music_paused;
    bool                  music_resumed_from_pause;
    sess_wd_state_t       wd_state;
    uint64_t              wd_silence_since_ms;
    uint64_t              wd_silence_start_aac_rx;
    uint64_t              wd_silence_start_music_in;
    uint64_t              wd_last_non_zero_frames;
    uint64_t              wd_l1_pause_ms;
    uint64_t              wd_l1_play_ms;
    uint64_t              wd_l1_observe_since_ms;
    uint64_t              wd_l2_flush_start_ms;
    uint64_t              wd_flag_check_ms;
    bool                  wd_flag_disabled;
    bool                  video_claimed;
    uint64_t              video_armed_ms;
    bool                  ever_saw_visible_rect;
    uint32_t              view_grace_ms;
    uint32_t              view_hide_debounce_ms;
    bool                  view_hide_pending;
    uint64_t              view_hide_pending_ms;
    uint64_t              last_media_dec_err_log_ms;
    bool                  carplay_yielded;
    bool                  was_streaming_before_yield;
    bool                  foreground;
    bool                  veh_occluded;
    bool                  view_occluded;
    bool                  oem_override;
    bool                  veh_power_off;
    bool                  bg_focus_released;
    bool                  deferred_bg_focus_release;
    bool                  power_off;
    bool                  call_signal_active;
    bool                  nav_active;
    bool                  pending_post_call_reacquire;
    uint64_t              last_nav_diag_ms;
    size_t                last_nav_diag_len;
    size_t                last_nav_diag_icon_len;
    uint32_t              last_nav_diag_unk_mask;
    char                  last_nav_diag_op[64];
    int                   last_active_conn;
    int                   last_active_ent_conn;
    int                   last_night_mode; /* -1=unknown, 0=day, 1=night */
    uint64_t              last_video_hb_ms;
    uint64_t              last_hb_tx_ms;
    uint64_t              last_sensor_tx_ms;
    uint32_t              heartbeat_ms;

    /* Canvas geometry & touch state for UIBC 4321 */
    int                   canvas_w;
    int                   canvas_h;
    bool                  touch_down;
    bool                  touch_dual;
    int                   last_x0, last_y0;
    int                   last_x1, last_y1;

    /* Steering-wheel media key debounce & paired PLAY_PAUSE(85) state */
    uint64_t              last_media_key_down_ms;
    int                   last_media_key_raw;
    int32_t               last_media_key_eff;
    int32_t               active_play_pause_eff;
    bool                  suppress_media_key_up;

    /* Last vehicle status snapshot */
    iccoa_vehicle_status_t veh_status;
    bool                   has_veh_status;

    iccoa_session_stats_t  stats;
};

/* ============================================================================
 * 4. Helper: Send Encrypted or Plain UCar Messages
 * ============================================================================ */

static uint32_t sess_next_seq(iccoa_session_t *s) {
    sess_lock(&s->lock);
    uint32_t seq = ++s->tx_seq;
    sess_unlock(&s->lock);
    return seq;
}

static int sess_send_ucar_encrypted(iccoa_session_t *s, int32_t port,
                                    uint8_t category, uint16_t method,
                                    uint8_t data_format, uint8_t msg_type,
                                    uint32_t seq,
                                    const uint8_t *body, size_t body_len) {
    if (!s || !s->bus || !s->has_session_key) {
        return ICCOA_ERR_PROTO;
    }

    iccoa_ucar_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.seq         = (seq != 0u) ? seq : sess_next_seq(s);
    hdr.timestamp   = iccoa_time_sec();
    hdr.source      = ICCOA_SRC_CAR;
    hdr.data_format = data_format;
    hdr.msg_type    = msg_type;
    hdr.category    = category;
    hdr.method      = method;
    hdr.reserved    = 0;

    size_t plain_cap = ICCOA_UCAR_HEADER_SIZE + body_len;
    size_t enc_cap   = plain_cap + ICCOA_GCM_FRAME_OVERHEAD + 64u;

    uint8_t stack_plain[2048];
    uint8_t stack_enc[2176];
    uint8_t *plain_buf = (plain_cap <= sizeof(stack_plain)) ? stack_plain : (uint8_t *)malloc(plain_cap);
    uint8_t *enc_buf   = (enc_cap <= sizeof(stack_enc)) ? stack_enc : (uint8_t *)malloc(enc_cap);
    if (!plain_buf || !enc_buf) {
        if (plain_buf != stack_plain) free(plain_buf);
        if (enc_buf != stack_enc) free(enc_buf);
        return ICCOA_ERR_NOMEM;
    }

    size_t plain_len = 0;
    size_t enc_len   = 0;
    int rc = iccoa_ucar_build_packet(plain_buf, plain_cap, &hdr, body, body_len, &plain_len);
    if (rc == ICCOA_OK) {
        /* Note: iccoa_ucar_encrypt_message passes 0-byte bodies through untouched! */
        rc = iccoa_ucar_encrypt_message(s->crypto, s->session_key,
                                        plain_buf, plain_len,
                                        enc_buf, enc_cap, &enc_len);
    }
    if (rc == ICCOA_OK) {
        rc = iccoa_chan_bus_send_port(s->bus, port, enc_buf, enc_len);
    }

    if (plain_buf != stack_plain) free(plain_buf);
    if (enc_buf != stack_enc) free(enc_buf);
    return rc;
}

static void sess_send_mandatory_ack(iccoa_session_t *s, int32_t port, uint32_t req_seq) {
    uint8_t ack20[ICCOA_UCAR_HEADER_SIZE];
    if (iccoa_build_ack_header(ack20, req_seq, iccoa_time_sec()) == ICCOA_OK) {
        if (iccoa_chan_bus_send_port(s->bus, port, ack20, sizeof(ack20)) == ICCOA_OK) {
            sess_lock(&s->lock);
            s->stats.acks_sent++;
            sess_unlock(&s->lock);
            ICCOA_LOGT(TAG, "Sent mandatory 20B unencrypted ACK on port=%d seq=%u",
                       (int)port, (unsigned)req_seq);
        }
    }
}

/* ============================================================================
 * 5. Bridge Flags, NVDEC & CarPlay Absolute Yield Coordination
 * ============================================================================ */

static bool sess_nvdec_is_native59(const iccoa_session_t *s) {
    if (!s || !s->nvdec) return true;
    iccoa_nvdec_stats_t nst;
    memset(&nst, 0, sizeof(nst));
    iccoa_nvdec_get_stats(s->nvdec, &nst);
    return (nst.native_carlife != 0);
}

static void sess_release_all_touches(iccoa_session_t *s, int ux, int uy, bool use_last);
static void sess_sync_foreground(iccoa_session_t *s);
static void sess_ensure_video_active(iccoa_session_t *s, uint64_t now_ms);
static int  sess_request_idr_at(iccoa_session_t *s, const char *reason, uint64_t now_ms);

static void sess_deactivate_video_flags(iccoa_session_t *s, bool keep_native59_for_carplay) {
    if (!s->disable_bridge_flags) {
        /* P0-4 & P1-3 FIX: always drop touch intercept/heartbeat/quiet on deactivation;
         * preserve iccoa_native59_enable ONLY during CarPlay yield so CarlifeNativeHost
         * keeps passive yield_real_carplay monitoring active until CarPlay disconnects! */
        sess_remove_flag_file(s->flag_intercept_path);
        sess_remove_flag_file(s->flag_require_hb_path);
        sess_remove_flag_file(s->flag_quiet_path);
        sess_remove_flag_file(s->flag_video_active_path);
        if (!keep_native59_for_carplay) {
            sess_remove_flag_file(s->flag_native59_path);
        }
    }
    sess_lock(&s->lock);
    bool was_claimed = s->video_claimed;
    s->video_claimed = false;
    s->video_armed_ms        = 0u;
    s->ever_saw_visible_rect = false;
    s->view_hide_pending     = false;
    s->view_hide_pending_ms  = 0u;
    s->stats.view_hide_pending = false;
    sess_unlock(&s->lock);
    if (was_claimed) {
        if (s->nvdec) {
            if (!sess_nvdec_is_native59(s)) {
                iccoa_nvdec_set_hidden(s->nvdec, 1);
            }
            iccoa_nvdec_release(s->nvdec);
        }
    }
    if (s->audio) {
        iccoa_audio_focus_end(s->audio);
        s->bg_focus_released = true;
        s->stats.bg_focus_released = true;
    }
    s->stats.video_active = false;
}

static void sess_seed_cluster_sps_pps_from_nvdec(iccoa_session_t *s) {
    if (!s || !s->cluster_shm || !s->nvdec) return;
    iccoa_cluster_shm_stats_t cst;
    iccoa_cluster_shm_get_stats(s->cluster_shm, &cst);
    if (cst.cached_sps_len > 0u && cst.cached_pps_len > 0u) return;
    uint8_t sps[ICCOA_NVDEC_MAX_SPS_LEN];
    uint8_t pps[ICCOA_NVDEC_MAX_PPS_LEN];
    size_t sps_len = iccoa_nvdec_get_cached_sps(s->nvdec, sps, sizeof(sps));
    size_t pps_len = iccoa_nvdec_get_cached_pps(s->nvdec, pps, sizeof(pps));
    if (sps_len > 0u || pps_len > 0u) {
        iccoa_cluster_shm_seed_sps_pps(s->cluster_shm,
                                       sps_len > 0u ? sps : NULL, sps_len,
                                       pps_len > 0u ? pps : NULL, pps_len);
    }
}

static void sess_try_activate_cluster_shm(iccoa_session_t *s, uint64_t now_ms,
                                          bool cp_active, bool force) {
    if (!s || !s->cluster_shm || cp_active || s->carplay_yielded ||
        s->power_off || s->veh_power_off) {
        return;
    }
    if (!force && s->last_cluster_act_try_ms != 0u &&
        now_ms >= s->last_cluster_act_try_ms &&
        (now_ms - s->last_cluster_act_try_ms) < 1000u) {
        return;
    }
    s->last_cluster_act_try_ms = (now_ms != 0u) ? now_ms : 1u;
    if (s->nvdec) {
        iccoa_nvdec_stats_t nst;
        iccoa_nvdec_get_stats(s->nvdec, &nst);
        uint32_t vw = (nst.dec_w > 0) ? (uint32_t)nst.dec_w : (uint32_t)s->cfg.video_w;
        uint32_t vh = (nst.dec_h > 0) ? (uint32_t)nst.dec_h : (uint32_t)s->cfg.video_h;
        iccoa_cluster_shm_set_video_info(s->cluster_shm, vw, vh, (uint32_t)s->cfg.fps);
    } else {
        iccoa_cluster_shm_set_video_info(s->cluster_shm,
                                         (uint32_t)s->cfg.video_w,
                                         (uint32_t)s->cfg.video_h,
                                         (uint32_t)s->cfg.fps);
    }
    sess_seed_cluster_sps_pps_from_nvdec(s);
    if (iccoa_cluster_shm_activate(s->cluster_shm, now_ms, cp_active)) {
        s->stats.cluster_shm_active = true;
        if (s->rtsp_playing) {
            (void)sess_request_idr_at(s, "cluster_shm_attach", now_ms);
        }
    } else {
        s->stats.cluster_shm_active = iccoa_cluster_shm_is_active(s->cluster_shm);
    }
}

static bool sess_has_active_call_audio(const iccoa_session_t *s) {
    if (!s) return false;
    return s->call_signal_active ||
           s->audio_meta[ICCOA_AUDIO_STREAM_MODEM_CALL].playing ||
           s->audio_meta[ICCOA_AUDIO_STREAM_IP_CALL].playing ||
           s->audio_meta[ICCOA_AUDIO_STREAM_RING].playing;
}

static bool sess_has_active_nav_audio_keep(const iccoa_session_t *s) {
    if (!s) return false;
    return s->nav_active ||
           s->audio_meta[ICCOA_AUDIO_STREAM_TTS].playing ||
           s->audio_meta[ICCOA_AUDIO_STREAM_NOTIFICATION].playing ||
           s->audio_meta[ICCOA_AUDIO_STREAM_AI_ASSISTANT].playing;
}

static bool sess_no_bg_nav_audio_disabled(const iccoa_session_t *s) {
    if (!s || s->flag_no_bg_nav_audio_path[0] == '\0') return false;
    struct stat st;
    return stat(s->flag_no_bg_nav_audio_path, &st) == 0;
}

static bool sess_oem_media_took_focus(const iccoa_session_t *s) {
    if (!s || !s->audio || s->last_active_ent_conn <= 0) return false;
    iccoa_audio_stats_t ast;
    iccoa_audio_get_stats(s->audio, &ast);
    int own_conn = (ast.active_conn > 0) ? ast.active_conn : ICCOA_AUDIO_DEFAULT_CONN;
    return (s->last_active_ent_conn != own_conn);
}

static void sess_sync_foreground(iccoa_session_t *s) {
    if (!s) return;
    bool want_fg = !s->power_off && !s->carplay_yielded && !s->veh_occluded && !s->view_occluded;
    bool cluster_keep_bg = (s->cluster_shm != NULL) &&
                           iccoa_cluster_shm_keep_video_in_bg_active(s->cluster_shm);
    s->stats.veh_occluded      = s->veh_occluded;
    s->stats.view_occluded     = s->view_occluded;
    s->stats.view_hide_pending = s->view_hide_pending;

    if (!want_fg) {
        bool must_pause_phone = s->power_off || s->veh_power_off ||
                                s->carplay_yielded || !cluster_keep_bg;
        if (s->foreground) {
            s->foreground       = false;
            s->stats.foreground = false;
            sess_release_all_touches(s, 0, 0, true);
            /* P0-5 FIX: Under NATIVE59, NEVER set SCR_PROP_VISIBLE=0 on transient occlusion
             * (displaymanager owns cid=59 visibility cleanly over reverse cam / AC / popups!).
             * v2.0.3 P0 FIX: Strictly gate NVDEC visibility on video_claimed. */
            if (s->nvdec && s->video_claimed && !sess_nvdec_is_native59(s)) {
                iccoa_nvdec_set_hidden(s->nvdec, 1);
            }
            if (!must_pause_phone) {
                s->stats.bg_suppressed_for_cluster++;
                ICCOA_LOGI(TAG, "Center occluded (veh=%d view=%d) with cluster map active (keep_video_in_bg=1) "
                                "-> suppressing NotifyCarToBackground(5) to keep cluster map streaming",
                           s->veh_occluded ? 1 : 0, s->view_occluded ? 1 : 0);
            }
        }
        if (must_pause_phone && s->has_session_key && !s->phone_in_bg) {
            (void)iccoa_session_send_foreground(s, false);
            s->phone_in_bg = true;
        }
        /* Release audio focus when leaving CarLink view (debounced >=800ms in native59) /
         * OEM override / power-off / CarPlay yield (preserves nav voice during pure reverse overlay).
         * v1.9.1 P0 FIX (A4):
         *   - Hard yield (power_off / veh_power_off / carplay_yielded): ALWAYS clear call state,
         *     restore OEM BT HFP immediately, and release ent=167!
         *   - Pure HMI occlusion (view_occluded / oem_override) during an active ICCOA call/ring:
         *     DEFER releasing ent=167 until call hangup so popups NEVER cut off Mode A MPL8/167 call
         *     audio or let VWTouaregPlus auto-resume BT A2DP music mid-call! */
        bool hard_yield = (s->power_off || s->veh_power_off || s->carplay_yielded);
        if (s->audio && hard_yield) {
            s->deferred_bg_focus_release = false;
            iccoa_audio_set_call_session_active(s->audio, false);
            iccoa_audio_session_hfp_restore(s->audio);
        }
        if (s->audio && !s->bg_focus_released &&
            (hard_yield || s->view_occluded || s->oem_override)) {
            bool keep_call = (!hard_yield && sess_has_active_call_audio(s));
            bool keep_nav  = (!hard_yield && !s->oem_override &&
                              !sess_no_bg_nav_audio_disabled(s) &&
                              sess_has_active_nav_audio_keep(s) &&
                              !sess_oem_media_took_focus(s));
            if (keep_call || keep_nav) {
                if (!s->deferred_bg_focus_release) {
                    s->deferred_bg_focus_release = true;
                    ICCOA_LOGI(TAG, "HMI occluded during active %s -> deferring ent=167 release until %s",
                               keep_call ? "ICCOA call" : "nav/prompt",
                               keep_call ? "call hangup" : "nav ends or OEM media takes focus");
                }
            } else {
                s->deferred_bg_focus_release = false;
                iccoa_audio_focus_end(s->audio);
                s->bg_focus_released = true;
                s->stats.bg_focus_released = true;
            }
        }
    } else {
        if (s->has_session_key && s->phone_in_bg) {
            (void)iccoa_session_send_foreground(s, true);
            s->phone_in_bg = false;
        }
        if (!s->foreground) {
            s->foreground                = true;
            s->stats.foreground          = true;
            s->bg_focus_released         = false;
            s->stats.bg_focus_released   = false;
            s->deferred_bg_focus_release = false;
            if (s->nvdec && s->video_claimed && !sess_nvdec_is_native59(s)) {
                iccoa_nvdec_set_hidden(s->nvdec, 0);
            }
            bool hfp_busy = (s->last_active_conn == 103 || s->last_active_conn == 104 ||
                             s->last_active_conn == 106 || s->last_active_conn == 174) ||
                            (s->audio && iccoa_audio_is_phone_call_active(s->audio));
            if (s->audio && s->video_claimed && !s->carplay_yielded) {
                iccoa_audio_session_hfp_yield(s->audio);
                if (s->call_signal_active) {
                    iccoa_audio_set_call_session_active(s->audio, true);
                }
                if (hfp_busy) {
                    s->pending_post_call_reacquire = true;
                    s->stats.pending_post_call_reacquire = true;
                } else {
                    iccoa_audio_focus_reacquire(s->audio, s->last_active_ent_conn);
                }
            }
            /* v1.5 P0-3 Trigger #2: request immediate IDR keyframe when returning from background */
            if (s->rtsp_playing && !s->carplay_yielded) {
                (void)sess_request_idr_at(s, "foreground_resume", iccoa_monotonic_ms());
            }
        }
    }
}

static void sess_enter_carplay_yield(iccoa_session_t *s) {
    if (!s || s->carplay_yielded) return;
    ICCOA_LOGW(TAG, "Real CarPlay active -> absolute yield (releasing display/cluster-SHM/audio/HUD/touch, keeping native59 observer)");
    s->was_streaming_before_yield = (s->video_claimed || s->rtsp_playing);
    s->carplay_yielded            = true;
    s->stats.carplay_yielded      = true;
    s->l2_reconnecting            = false;
    s->last_idr_req_ms            = 0u; /* ensure immediate IDR upon CarPlay exit */
    s->first_video_rx_ms          = 0u;
    s->initial_idr_sent           = false;
    if (s->cluster_shm) {
        iccoa_cluster_shm_release(s->cluster_shm);
        s->stats.cluster_shm_active = false;
    }
    sess_release_all_touches(s, 0, 0, true);
    if (s->vehicle) {
        (void)iccoa_hud_clear(s->vehicle);
    }
    if (s->audio) {
        iccoa_audio_set_call_session_active(s->audio, false);
        iccoa_audio_session_hfp_restore(s->audio);
    }
    sess_deactivate_video_flags(s, true /* keep_native59_for_carplay */);
    sess_sync_foreground(s);
}

static void sess_leave_carplay_yield(iccoa_session_t *s, uint64_t now_ms) {
    if (!s || !s->carplay_yielded || s->power_off || s->veh_power_off) return;
    ICCOA_LOGI(TAG, "Real CarPlay cleared -> automatically resuming ICCOA CarLink foreground/display/touch");
    s->carplay_yielded         = false;
    s->stats.carplay_yielded   = false;
    s->last_cluster_act_try_ms = 0u;
    if (s->was_streaming_before_yield) {
        s->was_streaming_before_yield = false;
        sess_ensure_video_active(s, now_ms);
    }
    /* v1.5 P0-3 Trigger #1: immediately request fresh SPS+PPS+IDR after CarPlay yield
     * (eliminates 60s black screen when wireless/wired CarPlay dropped initial SPS/PPS+IDR!) */
    if (s->rtsp_playing) {
        (void)sess_request_idr_at(s, "leave_carplay_yield", now_ms);
    }
    sess_sync_foreground(s);
}

static bool sess_external_should_yield(iccoa_session_t *s, uint32_t *out_mask) {
    uint32_t mask = ICCOA_INTERLOCK_NONE;
    if (s) {
        if (s->vehicle != NULL && iccoa_vehicle_is_carplay_active(s->vehicle)) {
            mask |= ICCOA_INTERLOCK_CARPLAY;
        }
        if (s->wifi_ap != NULL) {
            uint32_t wmask = ICCOA_INTERLOCK_NONE;
            if (iccoa_wifi_ap_should_yield(s->wifi_ap, &wmask)) {
                mask |= wmask;
            }
        }
    }
    if (out_mask) {
        *out_mask = mask;
    }
    return (mask != ICCOA_INTERLOCK_NONE);
}

static void sess_ensure_video_active(iccoa_session_t *s, uint64_t now_ms) {
    bool cp_active = sess_external_should_yield(s, NULL);
    if (cp_active || s->power_off) {
        if (!s->carplay_yielded && cp_active) {
            sess_enter_carplay_yield(s);
        }
        return;
    }

    if (s->carplay_yielded) {
        sess_leave_carplay_yield(s, now_ms);
        return;
    }

    if (!s->video_claimed) {
        s->foreground       = !s->power_off && !s->carplay_yielded && !s->veh_occluded;
        s->stats.foreground = s->foreground;
        if (s->nvdec) {
            if (iccoa_nvdec_claim(s->nvdec) == 0 && !sess_nvdec_is_native59(s)) {
                iccoa_nvdec_set_hidden(s->nvdec, s->foreground ? 0 : 1);
            }
        }
        sess_lock(&s->lock);
        s->video_claimed           = true;
        s->video_armed_ms          = now_ms;
        s->ever_saw_visible_rect   = false;
        s->view_occluded           = false;
        s->view_hide_pending       = false;
        s->view_hide_pending_ms    = 0u;
        s->stats.view_occluded     = false;
        s->stats.view_hide_pending = false;
        sess_unlock(&s->lock);
        s->stats.video_active    = true;
        if (!s->disable_bridge_flags) {
            /* P0-4 FIX (aligned with proven touareg-scrcpy startup order):
             *   1) video_active -> 2) require_hb -> 3) quiet -> 4) native59_enable -> 5) probe_intercept
             * NOTE: heartbeat refresh below NEVER recreates probe_intercept so 5-tap panic disarm stays intact! */
            char ts[32];
            snprintf(ts, sizeof(ts), "%llu\n", (unsigned long long)now_ms);
            sess_write_flag_file(s->flag_video_active_path, ts);
            sess_write_flag_file(s->flag_require_hb_path, "1\n");
            sess_write_flag_file(s->flag_quiet_path, "1\n");
            sess_write_flag_file(s->flag_native59_path, "1\n");
            sess_write_flag_file(s->flag_intercept_path, "1\n");
        }
        s->last_video_hb_ms  = now_ms;
        s->bg_focus_released = false;
        s->stats.bg_focus_released = false;
        bool hfp_busy = (s->last_active_conn == 103 || s->last_active_conn == 104 ||
                         s->last_active_conn == 106 || s->last_active_conn == 174) ||
                        (s->audio && iccoa_audio_is_phone_call_active(s->audio));
        if (s->audio) {
            /* v1.9.1 P0 FIX: On ICCOA wired foreground entry, proactively suspend OEM BT HFP
             * via Tier 1 :6035/audio/hfp_yield?mode=session (mirrors OEM CarPlay; never deletes
             * pairing; 100% restored on unplug/disconnect/CarPlay/power-off). */
            iccoa_audio_session_hfp_yield(s->audio);
            if (s->call_signal_active && !s->carplay_yielded && !s->power_off && !s->veh_power_off) {
                iccoa_audio_set_call_session_active(s->audio, true);
            }
            if (hfp_busy) {
                s->pending_post_call_reacquire = true;
                s->stats.pending_post_call_reacquire = true;
            } else {
                iccoa_audio_focus_reacquire(s->audio, s->last_active_ent_conn);
            }
        }
        ICCOA_LOGI(TAG, "Video active: claimed NVDEC & armed VWICCOABridge flags (native59 + intercept + require_hb + quiet; %ums grace)",
                   (unsigned)s->view_grace_ms);
        sess_try_activate_cluster_shm(s, now_ms, cp_active, true);
    } else if (!s->disable_bridge_flags && now_ms >= s->last_video_hb_ms &&
               (now_ms - s->last_video_hb_ms) >= 1000u) {
        /* Refresh ONLY video_active heartbeat; NEVER recreate probe_intercept (preserves 5-tap panic escape!) */
        char ts[32];
        snprintf(ts, sizeof(ts), "%llu\n", (unsigned long long)now_ms);
        sess_write_flag_file(s->flag_video_active_path, ts);
        s->last_video_hb_ms = now_ms;
    }
    if (s->cluster_shm && !iccoa_cluster_shm_is_active(s->cluster_shm)) {
        sess_try_activate_cluster_shm(s, now_ms, cp_active, false);
    }
}

/* ============================================================================
 * 6. MPEG-TS -> NVDEC / FAAD2 Audio Wiring
 * ============================================================================ */

static void on_ts_video_bytes(void *user, const uint8_t *data, size_t len, int64_t pts_90k) {
    (void)pts_90k;
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s || !data || len == 0) return;
    if (!s->carplay_yielded) {
        if (s->cluster_shm) {
            (void)iccoa_cluster_shm_feed_bytes(s->cluster_shm, data, len);
        }
        if (s->nvdec) {
            uint64_t t0 = iccoa_monotonic_ms();
            if (s->first_video_rx_ms == 0u) {
                s->first_video_rx_ms = t0;
            }
            (void)iccoa_nvdec_feed_stream(s->nvdec, data, len);
            uint64_t t1 = iccoa_monotonic_ms();
            /* v1.5 P0-3 Trigger #4: if BeginSequence / decoder init blocked > 50ms, request
             * a clean recovery IDR so any mid-init jitter heals immediately! */
            if (t1 >= t0 && (t1 - t0) > 50u && s->rtsp_playing) {
                ICCOA_LOGI(TAG, "Slow video feed callback (%llums > 50ms, e.g. BeginSequence) -> requesting safety IDR",
                           (unsigned long long)(t1 - t0));
                s->initial_idr_sent = true;
                (void)sess_request_idr_at(s, "slow_begin_sequence", t1);
            }
        }
    }
}

static void on_ts_video_loss(void *user, uint64_t rtp_seq_gaps, uint64_t ts_vid_cc_gaps) {
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s) return;
    sess_lock(&s->lock);
    s->stats.video_loss_events++;
    uint64_t ev = s->stats.video_loss_events;
    sess_unlock(&s->lock);
    ICCOA_LOGW(TAG, "Video RTP/TS loss detected (rtp_gaps=%llu ts_cc_gaps=%llu events=%llu) -> requesting IDR",
               (unsigned long long)rtp_seq_gaps,
               (unsigned long long)ts_vid_cc_gaps,
               (unsigned long long)ev);
    /* v1.5 P0-3 Trigger #3: immediately request IDR on RTP sequence / TS CC discontinuity */
    (void)sess_request_idr_at(s, "rtp_ts_loss", iccoa_monotonic_ms());
}

static void on_ts_video_flush_aud(void *user, int from_idle_timeout) {
    (void)from_idle_timeout;
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s) return;
    if (!s->carplay_yielded) {
        if (s->cluster_shm) {
            (void)iccoa_cluster_shm_flush_au(s->cluster_shm);
        }
        if (s->nvdec) {
            (void)iccoa_nvdec_flush_aud(s->nvdec);
        }
    }
}

static void on_ts_audio_adts(void *user, const uint8_t *adts_frame, size_t frame_len, int64_t pts_90k) {
    (void)pts_90k;
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s || !s->audio || s->carplay_yielded) return;
    (void)iccoa_audio_feed_wfd_adts(s->audio, adts_frame, frame_len);
}

static void on_ts_audio_lpcm(void *user, int sample_rate, int channels,
                             const int16_t *pcm_s16le, size_t num_frames,
                             int64_t pts_90k) {
    (void)pts_90k;
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s || !s->audio || s->carplay_yielded || !pcm_s16le || num_frames == 0u) return;
    (void)iccoa_audio_push_media_pcm(s->audio, ICCOA_AUDIO_STREAM_CAST_MUSIC,
                                     sample_rate, channels, pcm_s16le, num_frames);
}

static void on_ts_pmt_update(void *user, uint16_t video_pid, uint8_t video_type,
                             uint16_t audio_pid, uint8_t audio_type) {
    (void)user;
    ICCOA_LOGI(TAG, "MPEG-TS PMT locked: video_pid=0x%04x(type=0x%02x) audio_pid=0x%04x(type=0x%02x)",
               (unsigned)video_pid, (unsigned)video_type,
               (unsigned)audio_pid, (unsigned)audio_type);
}

/* ============================================================================
 * 7. AUTH (57209) Handler
 * ============================================================================ */

static void sess_try_activate_deferred_channels(iccoa_session_t *s);
static void sess_try_send_car_cert(iccoa_session_t *s);

static void sess_handle_auth_pkt(iccoa_session_t *s, const uint8_t *pkt, size_t pkt_len) {
    iccoa_ucar_header_t hdr;
    if (iccoa_ucar_unpack_header(pkt, &hdr) != ICCOA_OK) {
        ICCOA_LOGW(TAG, "AUTH packet header/CRC invalid (len=%u)", (unsigned)pkt_len);
        return;
    }
    if (iccoa_ucar_needs_ack(&hdr)) {
        sess_send_mandatory_ack(s, ICCOA_PORT_AUTH, hdr.seq);
    }
    if (hdr.category == ICCOA_CAT_ACK) {
        s->stats.acks_rx++;
        return;
    }

    /* Propagate live vehicle day/night mode into AuthResponse before responding */
    if (s->last_night_mode >= 0) {
        s->auth.cfg.day_night_mode = s->last_night_mode ? ICCOA_DAY_NIGHT_NIGHT : ICCOA_DAY_NIGHT_DAY;
    }

    uint8_t resp[1024];
    size_t resp_len = 0;
    int rc = iccoa_auth_handle_packet(&s->auth, pkt, pkt_len, resp, sizeof(resp), &resp_len);
    if (resp_len > 0) {
        (void)iccoa_chan_bus_send_port(s->bus, ICCOA_PORT_AUTH, resp, resp_len);
    }

    if (rc == ICCOA_OK && s->auth.confirmed) {
        sess_lock(&s->lock);
        memcpy(s->session_key, s->auth.session_key, ICCOA_SESSION_KEY_LEN);
        s->has_session_key               = true;
        s->state                         = ICCOA_SESS_AUTHENTICATED;
        s->stats.state                   = s->state;
        s->stats.auth_confirmed          = true;
        s->stats.was_quick_reconnect     = s->auth.was_quick_reconnect;
        s->stats.negotiated_work_modes   = s->auth.negotiated_work_modes;
        sess_unlock(&s->lock);
        s->last_hb_tx_ms = iccoa_monotonic_ms();
        if (iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_WIFI_DIRECT &&
            s->auth.connection_info[0] != '\0') {
            (void)iccoa_chan_bus_set_peer_ip(s->bus, s->auth.connection_info);
        }
        iccoa_chan_bus_set_auth_confirmed(s->bus, true);
        uint8_t brand_id = iccoa_brand_detect(s->auth.peer_model, s->auth.peer_product_name, s->probed_vid);
        s->detected_brand_id       = brand_id;
        s->stats.detected_brand_id = brand_id;
        if (s->cluster_shm) {
            iccoa_cluster_shm_set_peer_info(s->cluster_shm, brand_id,
                                            s->auth.peer_model, s->auth.peer_product_name,
                                            s->probed_vid);
        }
        ICCOA_LOGI(TAG, "AUTH CONFIRMED! model='%s' product='%s' brand=%s(%u) vid=0x%04x quick=%d workModes=%d conn='%s'",
                   s->auth.peer_model, s->auth.peer_product_name,
                   iccoa_brand_name(brand_id), (unsigned)brand_id, (unsigned)s->probed_vid,
                   s->auth.was_quick_reconnect ? 1 : 0,
                   (int)s->auth.negotiated_work_modes, s->auth.connection_info);
        /* If peer (vivo/iQOO OriginOS 6) already opened CERT(57249) before AUTH completed, push cert now! */
        sess_try_send_car_cert(s);
        /* In wireless WIFI_DIRECT mode, vivo/iQOO phones may also listen on CERT(57249)/TCP;
         * initiate an optional non-fatal outbound connect so CarCertificate pushes as soon as connected. */
        if (brand_id == ICCOA_BRAND_VIVO &&
            iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_WIFI_DIRECT) {
            (void)iccoa_chan_bus_connect_port(s->bus, ICCOA_PORT_CERT);
        }
        /* If peer already bound CONTROL(57219) before AUTH completed, activate deferred 7236/4321 now;
         * on S26U CONTROL(57219) arrives next and triggers immediate activation in on_mux_channel_open. */
        sess_try_activate_deferred_channels(s);
    } else if (rc == ICCOA_ERR_AUTH_NEED_NORMAL) {
        ICCOA_LOGI(TAG, "AUTH quick reconnect unknown peer -> replied NEED_NORMAL_PROCEDURE (1)");
    } else if (rc != ICCOA_OK) {
        ICCOA_LOGW(TAG, "AUTH method=%u rc=%s", (unsigned)hdr.method, iccoa_err_str(rc));
    }
}

/* ============================================================================
 * 8. CONTROL (57219) Handler & Senders
 * ============================================================================ */

static void on_mic_pcm_captured(void *user, const uint8_t *pcm_s16le, size_t len_bytes) {
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s || !pcm_s16le || len_bytes == 0) return;
    (void)iccoa_session_push_mic_pcm(s, pcm_s16le, len_bytes);
}

static bool is_cellular_call_active(int32_t cs) {
    return cs == ICCOA_CALL_RINGING  ||
           cs == ICCOA_CALL_OFFHOOK  ||
           cs == ICCOA_CALL_INCOMING ||
           cs == ICCOA_CALL_DIALING  ||
           cs == ICCOA_CALL_ALERTING ||
           cs == ICCOA_CALL_ACTIVE   ||
           cs == ICCOA_CALL_HOLDING;
}

static bool is_veh_hfp_busy_conn(int conn) {
    return (conn == 103 || conn == 104 || conn == 106 || conn == 174);
}

/* v1.8 P0-1 + P1-1: Data-driven call signaling handler (NEVER blindly sets cellular_hfp_backoff
 * or releases DSI focus on CallInfo/NotifyPhoneState!). Audio routing is driven by vehicle
 * activeConn ({103,104,106}) + incoming MEDIA 57229 type=1/2 PCM. Hangup focus checks are
 * edge-deduplicated (CallInfo state=1 vs NotifyPhoneState cs=1) and deferred while HFP is busy. */
static void sess_handle_phone_call_transition(iccoa_session_t *s, bool now_active, const char *src) {
    bool was_active = s->call_signal_active;
    s->call_signal_active = now_active;
    s->stats.phone_call_active = now_active;

    if (now_active && s->audio && !s->carplay_yielded && !s->power_off && !s->veh_power_off) {
        /* v1.9.0 P0 FIX (Call #1 gdrop bug): Arm independent call session state immediately
         * so incoming MEDIA type=1/2 voice PCM is NEVER gated into gdrop when focus_want==0
         * (e.g. when ent=167 acquisition was deferred due to active OEM HFP conn=104/106). */
        iccoa_audio_set_call_session_active(s->audio, true);
    }

    if (was_active && !now_active && s->audio) {
        /* v1.8.0 P2 / v1.9.1 P0 FIX: Immediately notify audio layer on call hangup edge so
         * call buses flush cleanly and any non-session HFP yield restores right away. */
        iccoa_audio_on_call_ended(s->audio);

        if (s->deferred_bg_focus_release && !sess_has_active_nav_audio_keep(s)) {
            s->deferred_bg_focus_release = false;
            if (!s->foreground && (s->view_occluded || s->oem_override || s->power_off ||
                                   s->veh_power_off || s->carplay_yielded)) {
                ICCOA_LOGI(TAG, "Call ended (%s) while HMI still occluded -> completing deferred ent=167 release", src);
                iccoa_audio_focus_end(s->audio);
                s->bg_focus_released = true;
                s->stats.bg_focus_released = true;
                return;
            }
        }

        if (s->video_claimed && !s->bg_focus_released && !s->carplay_yielded) {
            if (is_veh_hfp_busy_conn(s->last_active_conn)) {
                s->pending_post_call_reacquire = true;
                s->stats.pending_post_call_reacquire = true;
                ICCOA_LOGI(TAG, "Call hangup (%s) while vehicle HFP conn=%d active -> deferring focus check until HFP exits",
                           src, s->last_active_conn);
            } else {
                s->pending_post_call_reacquire = false;
                s->stats.pending_post_call_reacquire = false;
                iccoa_audio_stats_t ast;
                iccoa_audio_get_stats(s->audio, &ast);
                if (!ast.focus_want || !ast.focus_held ||
                    (s->last_active_ent_conn >= 0 && s->last_active_ent_conn != ast.active_conn)) {
                    iccoa_audio_focus_reacquire(s->audio, s->last_active_ent_conn);
                }
            }
        }
    } else if (!now_active && s->audio) {
        bool other_voice = s->audio_meta[ICCOA_AUDIO_STREAM_MODEM_CALL].playing ||
                           s->audio_meta[ICCOA_AUDIO_STREAM_IP_CALL].playing;
        if (!other_voice) {
            iccoa_audio_set_call_session_active(s->audio, false);
        }
    }
}

static void sess_handle_control_pkt(iccoa_session_t *s, const uint8_t *pkt, size_t pkt_len) {
    iccoa_ucar_header_t hdr;
    if (iccoa_ucar_unpack_header(pkt, &hdr) != ICCOA_OK) {
        ICCOA_LOGW(TAG, "CONTROL header/CRC invalid (len=%u)", (unsigned)pkt_len);
        return;
    }

    /* MANDATORY: acknowledge ANY SEND_SYNC(3) with 20B unencrypted ACK(cat=7) immediately */
    if (iccoa_ucar_needs_ack(&hdr)) {
        sess_send_mandatory_ack(s, ICCOA_PORT_CONTROL, hdr.seq);
    }
    if (hdr.category == ICCOA_CAT_ACK) {
        s->stats.acks_rx++;
        return;
    }
    if (!s->has_session_key) {
        ICCOA_LOGW(TAG, "CONTROL packet before session_key established (method=%u)", (unsigned)hdr.method);
        return;
    }

    /* Decrypt message body (0-byte body passes through untouched) */
    if (pkt_len > s->rx_dec_cap) {
        uint8_t *nb = (uint8_t *)realloc(s->rx_dec_buf, pkt_len);
        if (!nb) return;
        s->rx_dec_buf = nb;
        s->rx_dec_cap = pkt_len;
    }
    size_t dec_len = 0;
    int rc = iccoa_ucar_decrypt_message(s->session_key, pkt, pkt_len,
                                        s->rx_dec_buf, s->rx_dec_cap, &dec_len);
    if (rc != ICCOA_OK || dec_len < ICCOA_UCAR_HEADER_SIZE) {
        ICCOA_LOGW(TAG, "CONTROL decrypt failed (method=%u, rc=%s)",
                   (unsigned)hdr.method, iccoa_err_str(rc));
        return;
    }

    const uint8_t *body = s->rx_dec_buf + ICCOA_UCAR_HEADER_SIZE;
    size_t body_len     = dec_len - ICCOA_UCAR_HEADER_SIZE;

    switch (hdr.method) {
        case ICCOA_CTRL_HEARTBEAT: {
            s->stats.heartbeats_rx++;
            if (hdr.msg_type == ICCOA_MSG_REQ) {
                iccoa_pb_heartbeat_t hb;
                hb.timestamp = iccoa_time_ms();
                uint8_t pb[32];
                size_t pb_len = 0;
                if (iccoa_pb_encode_heartbeat(&hb, pb, sizeof(pb), &pb_len) == ICCOA_OK) {
                    (void)sess_send_ucar_encrypted(s, ICCOA_PORT_CONTROL,
                                                   ICCOA_CAT_CONTROL, ICCOA_CTRL_HEARTBEAT,
                                                   ICCOA_FMT_PB3, ICCOA_MSG_RES,
                                                   hdr.seq, pb, pb_len);
                }
            }
            break;
        }

        case ICCOA_CTRL_GET_UCAR_CONFIG_REQ: {
            iccoa_pb_get_ucar_config_res_t cfg_res;
            iccoa_pb_get_ucar_config_res_from_config(&cfg_res, &s->cfg);
            /* Hard guardrail: ALWAYS lock HEVC off for Tegra K1 H.264 HW decoder */
            cfg_res.has_is_support_hevc = true;
            cfg_res.is_support_hevc     = false;

            uint8_t pb[512];
            size_t pb_len = 0;
            if (iccoa_pb_encode_get_ucar_config_res(&cfg_res, pb, sizeof(pb), &pb_len) == ICCOA_OK) {
                (void)sess_send_ucar_encrypted(s, ICCOA_PORT_CONTROL,
                                               ICCOA_CAT_CONTROL, ICCOA_CTRL_GET_UCAR_CONFIG_RES,
                                               ICCOA_FMT_PB3, ICCOA_MSG_RES,
                                               hdr.seq, pb, pb_len);
                s->stats.config_reqs_handled++;
                ICCOA_LOGI(TAG, "Replied GetUCarConfigResponse (%dx%d@%dfps dpi=%d hevc=false workModes=%d)",
                           (int)cfg_res.video_display_width, (int)cfg_res.video_display_height,
                           (int)cfg_res.fps, (int)cfg_res.dpi, (int)cfg_res.work_modes);
            }
            break;
        }

        case ICCOA_CTRL_NOTIFY_AUDIO_PLAYER_STATE: {
            iccoa_pb_notify_audio_player_state_t ast;
            if (iccoa_pb_decode_notify_audio_player_state(body, body_len, &ast) == ICCOA_OK) {
                s->stats.audio_state_rx++;
                bool playing = (ast.state == ICCOA_AUDIO_STATE_START ||
                                ast.state == ICCOA_AUDIO_STATE_RESUME);
                if (ast.type >= 0 && (size_t)ast.type < SESS_AUDIO_META_SLOTS) {
                    audio_stream_meta_t *m = &s->audio_meta[ast.type];
                    m->configured  = true;
                    m->playing     = playing;
                    if (ast.sample_rate > 0) m->sample_rate = ast.sample_rate;
                    if (ast.channel_mask == ICCOA_CH_MONO) m->channels = 1;
                    else if (ast.channel_mask == ICCOA_CH_STEREO) m->channels = 2;
                    m->is_aac = ast.has_mime_type &&
                                (ascii_contains_ci(ast.mime_type, "aac") ||
                                 ascii_contains_ci(ast.mime_type, "mp4a"));
                }
                if (s->audio) {
                    iccoa_audio_set_stream_state(s->audio,
                                                 (iccoa_audio_stream_type_t)ast.type,
                                                 playing);
                    if (ast.type == ICCOA_AUDIO_STREAM_MODEM_CALL ||
                        ast.type == ICCOA_AUDIO_STREAM_IP_CALL) {
                        if (playing && !s->carplay_yielded && !s->power_off && !s->veh_power_off) {
                            iccoa_audio_set_call_session_active(s->audio, true);
                        } else if (!playing && !s->call_signal_active &&
                                   !s->audio_meta[ICCOA_AUDIO_STREAM_MODEM_CALL].playing &&
                                   !s->audio_meta[ICCOA_AUDIO_STREAM_IP_CALL].playing) {
                            iccoa_audio_set_call_session_active(s->audio, false);
                        }
                    }
                    if (!playing && s->deferred_bg_focus_release &&
                        !sess_has_active_call_audio(s) &&
                        !sess_has_active_nav_audio_keep(s)) {
                        s->deferred_bg_focus_release = false;
                        if (!s->foreground && (s->view_occluded || s->oem_override || s->power_off ||
                                               s->veh_power_off || s->carplay_yielded)) {
                            ICCOA_LOGI(TAG, "Call/ring audio stream stopped while HMI still occluded -> completing deferred ent=167 release");
                            iccoa_audio_focus_end(s->audio);
                            s->bg_focus_released = true;
                            s->stats.bg_focus_released = true;
                        }
                    } else if (playing && ast.type == ICCOA_AUDIO_STREAM_TTS &&
                               !s->foreground && s->bg_focus_released &&
                               !s->power_off && !s->veh_power_off &&
                               !s->carplay_yielded && !s->oem_override &&
                               !sess_no_bg_nav_audio_disabled(s) &&
                               !sess_oem_media_took_focus(s)) {
                        ICCOA_LOGI(TAG, "TTS nav prompt started while HMI occluded (no OEM media active) -> reacquiring ent=167");
                        iccoa_audio_focus_reacquire(s->audio, s->last_active_ent_conn);
                        s->bg_focus_released = false;
                        s->stats.bg_focus_released = false;
                        s->deferred_bg_focus_release = true;
                    }
                }
                ICCOA_LOGI(TAG, "NotifyAudioPlayerState type=%d state=%d rate=%d ch=%d mime='%s'",
                           (int)ast.type, (int)ast.state, (int)ast.sample_rate,
                           (int)ast.channel_mask, ast.has_mime_type ? ast.mime_type : "");
            }
            break;
        }

        case ICCOA_CTRL_NOTIFY_MICROPHONE_STATE: {
            iccoa_pb_notify_mic_state_t mst;
            if (iccoa_pb_decode_notify_mic_state(body, body_len, &mst) == ICCOA_OK) {
                s->stats.mic_state_rx++;
                s->stats.mic_active = mst.state;
                int rate = (mst.sample_rate > 0) ? mst.sample_rate : (int)ICCOA_AUDIO_MIC_RATE;
                int ch   = (mst.channel_mask == ICCOA_CH_STEREO) ? 2 : 1;
                ICCOA_LOGI(TAG, "NotifyMicrophoneState state=%d rate=%d ch=%d",
                           mst.state ? 1 : 0, rate, ch);
                if (s->audio) {
                    if (mst.state) {
                        (void)iccoa_audio_mic_start(s->audio, rate, ch, on_mic_pcm_captured, s);
                    } else {
                        iccoa_audio_mic_stop(s->audio);
                    }
                }
            }
            break;
        }

        case ICCOA_CTRL_NOTIFY_PHONE_STATE: {
            iccoa_pb_notify_phone_state_t pst;
            if (iccoa_pb_decode_notify_phone_state(body, body_len, &pst) == ICCOA_OK) {
                s->stats.phone_state_rx++;
                bool call_active = is_cellular_call_active(pst.cs);
                sess_handle_phone_call_transition(s, call_active, "NotifyPhoneState");
                ICCOA_LOGI(TAG, "NotifyPhoneState cs=%d voip=%d vr=%d -> call_active=%d veh_conn=%d (data-driven route)",
                           (int)pst.cs, pst.is_wechat_qq_call ? 1 : 0,
                           pst.is_voice_assistant_active ? 1 : 0,
                           call_active ? 1 : 0, s->last_active_conn);
            }
            break;
        }

        case ICCOA_CTRL_CALL_INFO: {
            iccoa_pb_call_info_t ci;
            if (iccoa_pb_decode_call_info(body, body_len, &ci) == ICCOA_OK) {
                s->stats.phone_state_rx++;
                bool call_active = is_cellular_call_active(ci.call_state);
                sess_handle_phone_call_transition(s, call_active, "CallInfo");
                if (ci.call_state == ICCOA_CALL_ACTIVE && s->audio &&
                    !s->carplay_yielded && !s->power_off && !s->veh_power_off) {
                    iccoa_audio_on_call_connected(s->audio);
                }
                ICCOA_LOGI(TAG, "CallInfo state=%d ip_call=%d name='%s' -> call_active=%d veh_conn=%d (data-driven route)",
                           (int)ci.call_state, ci.is_ip_call ? 1 : 0, ci.name,
                           call_active ? 1 : 0, s->last_active_conn);
            }
            break;
        }

        case ICCOA_CTRL_NOTIFY_MUSIC_INFO: {
            iccoa_pb_notify_music_info_t mi;
            if (iccoa_pb_decode_notify_music_info(body, body_len, &mi) == ICCOA_OK) {
                s->stats.music_info_rx++;
                bool prev_playing = s->music_playing;
                s->music_playing       = mi.is_playing;
                s->stats.music_playing = mi.is_playing;
                if (!mi.is_playing) {
                    s->has_seen_music_paused    = true;
                    s->music_resumed_from_pause = false;
                    if (prev_playing && s->audio) {
                        iccoa_audio_clear_recent_peak(s->audio);
                    }
                } else if (!prev_playing && s->has_seen_music_paused) {
                    s->music_resumed_from_pause = true;
                }
                ICCOA_LOGI(TAG, "NotifyMusicInfo title='%s' artist='%s' playing=%d cover=%uB",
                           mi.title, mi.artist_name, mi.is_playing ? 1 : 0,
                           (unsigned)mi.cover_art_bitmap_len);
            }
            break;
        }

        case ICCOA_CTRL_NOTIFY_NAVIGATION_INFO: {
            iccoa_pb_notify_nav_info_t nav;
            if (iccoa_pb_decode_notify_nav_info(body, body_len, &nav) == ICCOA_OK) {
                s->stats.nav_info_rx++;
                s->nav_active = nav.is_navigating;

                uint32_t mapped_mt = 5u, mapped_jt = 0u;
                bool op_matched = false;
                (void)iccoa_hud_map_operation_ex(nav.operation, nav.title1, nav.where,
                                                 &mapped_mt, &mapped_jt, &op_matched);

                ICCOA_LOGI(TAG, "NotifyNavigationInfo nav=%d op='%s' dist='%s%s' where='%s' t1='%s' t2='%s' mt=%u match=%d icon=%uB unk=%u(0x%08x) raw=%uB",
                           nav.is_navigating ? 1 : 0, nav.operation, nav.distance,
                           nav.distance_unit, nav.where, nav.title1, nav.title2,
                           (unsigned)mapped_mt, op_matched ? 1 : 0,
                           (unsigned)nav.direction_icon_len,
                           (unsigned)nav.unknown_field_count, (unsigned)nav.unknown_field_mask,
                           (unsigned)body_len);

                bool need_diag = (nav.is_navigating &&
                                  (nav.direction_icon_len > 0u ||
                                   nav.operation[0] == '\0' ||
                                   !op_matched)) ||
                                 (nav.unknown_field_count > 0u);
                if (need_diag && body_len > 0u) {
                    uint64_t dnow = iccoa_monotonic_ms();
                    bool changed = (body_len != s->last_nav_diag_len) ||
                                   (nav.direction_icon_len != s->last_nav_diag_icon_len) ||
                                   (nav.unknown_field_mask != s->last_nav_diag_unk_mask) ||
                                   (strncmp(nav.operation, s->last_nav_diag_op,
                                            sizeof(s->last_nav_diag_op) - 1u) != 0);
                    if (changed || s->last_nav_diag_ms == 0u ||
                        dnow < s->last_nav_diag_ms ||
                        (dnow - s->last_nav_diag_ms) >= 5000u) {
                        static const char hd[] = "0123456789abcdef";
                        size_t dump_n = (body_len < 96u) ? body_len : 96u;
                        char hex[96 * 2 + 1];
                        for (size_t hi = 0; hi < dump_n; hi++) {
                            hex[hi * 2u]      = hd[(body[hi] >> 4) & 0x0Fu];
                            hex[hi * 2u + 1u] = hd[body[hi] & 0x0Fu];
                        }
                        hex[dump_n * 2u] = '\0';
                        if (nav.direction_icon && nav.direction_icon_len > 0u) {
                            size_t ih_n = (nav.direction_icon_len < 16u) ? nav.direction_icon_len : 16u;
                            char ihex[16 * 2 + 1];
                            for (size_t hi = 0; hi < ih_n; hi++) {
                                ihex[hi * 2u]      = hd[(nav.direction_icon[hi] >> 4) & 0x0Fu];
                                ihex[hi * 2u + 1u] = hd[nav.direction_icon[hi] & 0x0Fu];
                            }
                            ihex[ih_n * 2u] = '\0';
                            uint32_t png_w = 0u, png_h = 0u;
                            if (nav.direction_icon_len >= 24u &&
                                nav.direction_icon[0] == 0x89u && nav.direction_icon[1] == 0x50u &&
                                nav.direction_icon[2] == 0x4Eu && nav.direction_icon[3] == 0x47u) {
                                png_w = iccoa_rd_be32(nav.direction_icon + 16u);
                                png_h = iccoa_rd_be32(nav.direction_icon + 20u);
                            }
                            ICCOA_LOGW(TAG, "NotifyNavigationInfo diag png=%ux%u icon_head(%u/%uB): %s raw(%u/%uB): %s",
                                       (unsigned)png_w, (unsigned)png_h,
                                       (unsigned)ih_n, (unsigned)nav.direction_icon_len, ihex,
                                       (unsigned)dump_n, (unsigned)body_len, hex);
                        } else {
                            ICCOA_LOGW(TAG, "NotifyNavigationInfo diag raw(%u/%uB): %s",
                                       (unsigned)dump_n, (unsigned)body_len, hex);
                        }
                        s->last_nav_diag_ms       = dnow;
                        s->last_nav_diag_len      = body_len;
                        s->last_nav_diag_icon_len = nav.direction_icon_len;
                        s->last_nav_diag_unk_mask = nav.unknown_field_mask;
                        snprintf(s->last_nav_diag_op, sizeof(s->last_nav_diag_op), "%s", nav.operation);
                    }
                }
                if (s->vehicle) {
                    iccoa_hud_nav_t hnav;
                    memset(&hnav, 0, sizeof(hnav));
                    hnav.is_navigating = nav.is_navigating;
                    hnav.operation     = nav.operation;
                    hnav.distance      = nav.distance;
                    hnav.distance_unit = nav.distance_unit;
                    hnav.where         = nav.where;
                    hnav.title1        = nav.title1;
                    hnav.title2        = nav.title2;
                    int hrc = iccoa_hud_update_nav(s->vehicle, &hnav);
                    if (hrc == ICCOA_HUD_WRITTEN) {
                        s->stats.hud_updates++;
                    }
                }
                if (!nav.is_navigating && s->audio && s->deferred_bg_focus_release &&
                    !s->foreground && !sess_has_active_call_audio(s) &&
                    !sess_has_active_nav_audio_keep(s) &&
                    (s->view_occluded || s->oem_override || s->power_off ||
                     s->veh_power_off || s->carplay_yielded)) {
                    s->deferred_bg_focus_release = false;
                    ICCOA_LOGI(TAG, "Navigation ended while HMI still occluded -> completing deferred ent=167 release");
                    iccoa_audio_focus_end(s->audio);
                    s->bg_focus_released = true;
                    s->stats.bg_focus_released = true;
                }
            }
            break;
        }

        case ICCOA_CTRL_NOTIFY_MIRROR_STATE: {
            iccoa_pb_notify_mirror_state_t ms;
            if (iccoa_pb_decode_notify_mirror_state(body, body_len, &ms) == ICCOA_OK) {
                ICCOA_LOGI(TAG, "NotifyMirrorState state=%d", (int)ms.mirror_state);
                if (ms.mirror_state == ICCOA_MIRROR_STOP ||
                    ms.mirror_state == ICCOA_MIRROR_DISCONNECT_LINK) {
                    s->disconnected_by_peer = true;
                    if (s->wd_state == SESS_WD_L2_FLUSHING) {
                        ICCOA_LOGI(TAG, "NotifyMirrorState(%d) received during L2 flush -> ACK sent, preserving %ums window for phone cleanup",
                                   (int)ms.mirror_state, (unsigned)ICCOA_AUDIO_WD_L2_TX_FLUSH_MS);
                    } else {
                        s->stats.clean_disconnect = true;
                        s->state = ICCOA_SESS_CLOSED;
                        s->stats.state = s->state;
                        s->alive = false;
                    }
                } else if (ms.mirror_state == ICCOA_MIRROR_GO_TO_DESKTOP) {
                    if (s->nvdec && !sess_nvdec_is_native59(s)) iccoa_nvdec_set_hidden(s->nvdec, 1);
                } else if (ms.mirror_state == ICCOA_MIRROR_BACK_TO_FOREGROUND) {
                    if (s->nvdec && !s->carplay_yielded && !sess_nvdec_is_native59(s)) {
                        iccoa_nvdec_set_hidden(s->nvdec, 0);
                    }
                }
            }
            break;
        }

        case ICCOA_CTRL_DISCONNECT: {
            s->disconnected_by_peer = true;
            if (s->wd_state == SESS_WD_L2_FLUSHING) {
                ICCOA_LOGI(TAG, "CONTROL Disconnect(23) received during L2 flush -> ACK sent, preserving %ums window for phone cleanup",
                           (unsigned)ICCOA_AUDIO_WD_L2_TX_FLUSH_MS);
            } else {
                ICCOA_LOGI(TAG, "Received CONTROL Disconnect(23) from phone -> clean teardown");
                s->stats.clean_disconnect = true;
                s->state                  = ICCOA_SESS_CLOSED;
                s->stats.state            = s->state;
                s->alive                  = false;
            }
            break;
        }

        default:
            ICCOA_LOGD(TAG, "Unhandled CONTROL method=%u body=%uB",
                       (unsigned)hdr.method, (unsigned)body_len);
            break;
    }
}

/* ============================================================================
 * 9. MEDIA (57229) Handler & Mic Uplink
 * ============================================================================ */

static bool adts_header_valid_at(const uint8_t *p, size_t avail, size_t *out_flen) {
    if (!p || avail < 7u) return false;
    /* Strict ADTS syncword 0xFFF (12 bits) + layer == 00 (bits 2..1 of p[1]) */
    if (p[0] != 0xFFu || (p[1] & 0xF6u) != 0xF0u) return false;
    bool prot_absent = ((p[1] & 0x01u) != 0u);
    size_t min_hdr = prot_absent ? 7u : 9u;
    uint8_t sf_idx = (uint8_t)((p[2] >> 2) & 0x0Fu);
    if (sf_idx >= 13u) return false;
    uint8_t ch_cfg = (uint8_t)(((p[2] & 0x01u) << 2) | ((p[3] >> 6) & 0x03u));
    if (ch_cfg < 1u || ch_cfg > 6u) return false;
    size_t flen = (((size_t)p[3] & 0x03u) << 11) |
                  ((size_t)p[4] << 3) |
                  (((size_t)p[5] & 0xE0u) >> 5);
    if (flen < min_hdr || flen > avail) return false;
    if (out_flen) *out_flen = flen;
    return true;
}

bool iccoa_session_payload_looks_like_adts(const uint8_t *p, size_t len) {
    size_t flen = 0u;
    if (!adts_header_valid_at(p, len, &flen)) return false;
    /* Either exact single ADTS frame or concatenated frame immediately followed by another valid ADTS header */
    if (flen == len) return true;
    return adts_header_valid_at(p + flen, len - flen, NULL);
}

static void sess_handle_media_pkt(iccoa_session_t *s, const uint8_t *pkt, size_t pkt_len) {
    iccoa_ucar_header_t hdr;
    if (iccoa_ucar_unpack_header(pkt, &hdr) != ICCOA_OK) {
        ICCOA_LOGW(TAG, "MEDIA header/CRC invalid (len=%u)", (unsigned)pkt_len);
        return;
    }
    if (iccoa_ucar_needs_ack(&hdr)) {
        sess_send_mandatory_ack(s, ICCOA_PORT_MEDIA, hdr.seq);
    }
    if (hdr.category == ICCOA_CAT_ACK) {
        s->stats.acks_rx++;
        return;
    }
    if (!s->has_session_key) return;

    if (pkt_len > s->rx_dec_cap) {
        uint8_t *nb = (uint8_t *)realloc(s->rx_dec_buf, pkt_len);
        if (!nb) return;
        s->rx_dec_buf = nb;
        s->rx_dec_cap = pkt_len;
    }
    size_t dec_len = 0;
    int rc = iccoa_ucar_decrypt_message(s->session_key, pkt, pkt_len,
                                        s->rx_dec_buf, s->rx_dec_cap, &dec_len);
    if (rc != ICCOA_OK || dec_len <= ICCOA_UCAR_HEADER_SIZE) {
        if (rc != ICCOA_OK) {
            s->stats.media_decrypt_errors++;
            uint64_t now_m = iccoa_monotonic_ms();
            if (s->stats.media_decrypt_errors <= 5u ||
                (now_m >= s->last_media_dec_err_log_ms &&
                 (now_m - s->last_media_dec_err_log_ms) >= 3000u)) {
                s->last_media_dec_err_log_ms = now_m;
                ICCOA_LOGW(TAG, "MEDIA decrypt failed (method=%u len=%u rc=%s errs=%llu)",
                           (unsigned)hdr.method, (unsigned)pkt_len, iccoa_err_str(rc),
                           (unsigned long long)s->stats.media_decrypt_errors);
            }
        }
        return;
    }

    s->stats.media_packets_rx++;
    if (!s->audio || s->carplay_yielded) return;
    if (hdr.category != ICCOA_CAT_AUDIO) return;

    const uint8_t *body = s->rx_dec_buf + ICCOA_UCAR_HEADER_SIZE;
    size_t body_len     = dec_len - ICCOA_UCAR_HEADER_SIZE;
    iccoa_audio_stream_type_t stype = (iccoa_audio_stream_type_t)hdr.method;
    if (stype == ICCOA_AUDIO_STREAM_MICROPHONE) {
        return;
    }

    int rate = 48000;
    int ch   = 2;
    bool is_aac = false;
    bool configured = (hdr.method < SESS_AUDIO_META_SLOTS && s->audio_meta[hdr.method].configured);
    if (configured) {
        if (s->audio_meta[hdr.method].sample_rate > 0) rate = s->audio_meta[hdr.method].sample_rate;
        if (s->audio_meta[hdr.method].channels > 0)    ch   = s->audio_meta[hdr.method].channels;
        is_aac = s->audio_meta[hdr.method].is_aac;
    } else if (stype == ICCOA_AUDIO_STREAM_MODEM_CALL) {
        rate = 16000;
        ch   = 2;
    } else if (stype == ICCOA_AUDIO_STREAM_TTS ||
               stype == ICCOA_AUDIO_STREAM_AI_ASSISTANT ||
               stype == ICCOA_AUDIO_STREAM_IP_CALL ||
               stype == ICCOA_AUDIO_STREAM_RING) {
        rate = 16000;
        ch   = 1;
    }

    /* v1.6 P0-3 FIX: When NotifyAudioPlayerState has explicitly configured this stream
     * (e.g. mime='audio/pcm' -> is_aac==false), NEVER run ADTS sniffing so raw PCM samples
     * containing 0xFF 0xF9/0xFx are NEVER misrouted to FAAD2! */
    bool use_adts = configured ? is_aac : iccoa_session_payload_looks_like_adts(body, body_len);
    if (use_adts) {
        /* Split concatenated ADTS frames strictly by validated 7B/9B header before FAAD2 */
        size_t off = 0;
        size_t flen = 0;
        while (adts_header_valid_at(body + off, body_len - off, &flen)) {
            (void)iccoa_audio_push_media_adts(s->audio, stype, body + off, flen);
            off += flen;
        }
    } else {
        size_t bytes_per_frame = (size_t)ch * 2u;
        size_t num_frames = (bytes_per_frame > 0) ? (body_len / bytes_per_frame) : 0u;
        if (num_frames > 0) {
            /* Safe aligned copy for strict ARMv7 alignment when body pointer is unaligned */
            int16_t stack_pcm[2048];
            size_t samples = num_frames * (size_t)ch;
            int16_t *pcm = (samples <= ICCOA_ARRAY_LEN(stack_pcm))
                         ? stack_pcm
                         : (int16_t *)malloc(samples * sizeof(int16_t));
            if (pcm) {
                for (size_t i = 0; i < samples; i++) {
                    pcm[i] = (int16_t)iccoa_rd_le16(body + i * 2u);
                }
                (void)iccoa_audio_push_media_pcm(s->audio, stype, rate, ch, pcm, num_frames);
                if (pcm != stack_pcm) free(pcm);
            }
        }
    }
}

int iccoa_session_push_mic_pcm(iccoa_session_t *sess, const uint8_t *pcm_s16le, size_t len_bytes) {
    if (!sess || !pcm_s16le || len_bytes == 0) return ICCOA_ERR_INVAL;
    if (!sess->has_session_key || !sess->alive) return ICCOA_ERR_PROTO;

    /* STRICT AUDITED VALUES: DataFormat=RAW(0), Category=AUDIO(4), Method=9 (MICROPHONE) */
    int rc = sess_send_ucar_encrypted(sess, ICCOA_PORT_MEDIA,
                                      ICCOA_CAT_AUDIO, ICCOA_AUDIO_MICROPHONE,
                                      ICCOA_FMT_RAW, ICCOA_MSG_SEND,
                                      0u, pcm_s16le, len_bytes);
    if (rc == ICCOA_OK) {
        sess_lock(&sess->lock);
        sess->stats.mic_packets_tx++;
        sess_unlock(&sess->lock);
    }
    return rc;
}

/* ============================================================================
 * 10. SENSOR (57239) Handler & Periodic Senders
 * ============================================================================ */

static void sess_handle_sensor_pkt(iccoa_session_t *s, const uint8_t *pkt, size_t pkt_len) {
    (void)pkt_len;
    iccoa_ucar_header_t hdr;
    if (iccoa_ucar_unpack_header(pkt, &hdr) != ICCOA_OK) return;
    if (iccoa_ucar_needs_ack(&hdr)) {
        sess_send_mandatory_ack(s, ICCOA_PORT_SENSOR, hdr.seq);
    }
    if (hdr.category == ICCOA_CAT_ACK) {
        s->stats.acks_rx++;
    }
}

int iccoa_session_send_sensor_update(iccoa_session_t *sess, const iccoa_vehicle_status_t *st) {
    if (!sess || !st || !sess->has_session_key) return ICCOA_ERR_PROTO;
    if (iccoa_chan_bus_get_channel_for_port(sess->bus, ICCOA_PORT_SENSOR) == 0u) {
        if (iccoa_chan_bus_get_mode(sess->bus) == ICCOA_XPORT_WIFI_DIRECT && sess->auth.confirmed) {
            (void)iccoa_chan_bus_connect_port(sess->bus, ICCOA_PORT_SENSOR);
        }
        return ICCOA_ERR_NOT_FOUND;
    }

    uint8_t pb[128];
    size_t pb_len = 0;

    /* 1. GearInfo(6): gear (1=P,2=D,3=R,4=N) & speed */
    iccoa_pb_sensor_gear_info_t gi;
    memset(&gi, 0, sizeof(gi));
    gi.gear  = st->iccoa_gear;
    gi.speed = (st->speed_kmh >= 0.0) ? (uint32_t)(st->speed_kmh + 0.5) : 0u;
    if (iccoa_pb_encode_sensor_gear_info(&gi, pb, sizeof(pb), &pb_len) == ICCOA_OK) {
        if (sess_send_ucar_encrypted(sess, ICCOA_PORT_SENSOR,
                                     ICCOA_CAT_SENSOR, ICCOA_SENSOR_GEAR_INFO,
                                     ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                     0u, pb, pb_len) == ICCOA_OK) {
            sess->stats.sensor_packets_tx++;
        }
    }

    /* 2. Lights(2): low_beam_on + backup_lamp_on */
    iccoa_pb_sensor_lights_t lt;
    memset(&lt, 0, sizeof(lt));
    lt.low_beam_on       = (st->effective_night == 1);
    lt.clearance_lamp_on = (st->effective_night == 1);
    lt.backup_lamp_on    = (st->reverse_gear != 0);
    if (iccoa_pb_encode_sensor_lights(&lt, pb, sizeof(pb), &pb_len) == ICCOA_OK) {
        if (sess_send_ucar_encrypted(sess, ICCOA_PORT_SENSOR,
                                     ICCOA_CAT_SENSOR, ICCOA_SENSOR_LIGHTS,
                                     ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                     0u, pb, pb_len) == ICCOA_OK) {
            sess->stats.sensor_packets_tx++;
        }
    }

    /* 3. LightSensorInfo(7) */
    iccoa_pb_sensor_light_t ls;
    ls.max_lux     = 10000.0;
    ls.min_lux     = 0.0;
    ls.current_lux = (st->effective_night == 1) ? 10.0 : 5000.0;
    if (iccoa_pb_encode_sensor_light(&ls, pb, sizeof(pb), &pb_len) == ICCOA_OK) {
        if (sess_send_ucar_encrypted(sess, ICCOA_PORT_SENSOR,
                                     ICCOA_CAT_SENSOR, ICCOA_SENSOR_LIGHT_SENSOR_INFO,
                                     ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                     0u, pb, pb_len) == ICCOA_OK) {
            sess->stats.sensor_packets_tx++;
        }
    }
    return ICCOA_OK;
}

/* ============================================================================
 * 10b. CERT (57249) CarVerificationData Push & Inbound Handler
 *      (Fixes vivo / iQOO OriginOS 6 10.000s CountDownLatch timeout ->
 *       NotifyMirrorState STATE_DISCONNECT_LINK(1)!)
 * ============================================================================ */

/* Official ICCOA ucarhusdk v1.5.3 RSA-2048 signed CarVerificationData (ccd.data, 2,120 B,
 * SHA-256: 90b0a1b0d4c7e471a86bf7c7098832071750673967efc650dbe6d5a381584665):
 *   - cryptoConfigIndex: "o-5T4plzjMmcilZs"
 *   - signAlgorithm:     "SHA256withRSA", version: 1, signature: 256 B RSA-2048
 *   - content (147 B):   vendor_id="0001", product_id="0001" (aligned with ICCOA_DEFAULT_MODEL_ID)
 * Verified across official ucarhusdk / MiAuto / QPlay against vivo Jovi InCar / OriginOS 6.
 * Can be overridden at runtime via <persist_dir>/car_cert.b64 without recompilation. */
static const char k_default_ccd_b64[] =
    "eyJjb250ZW50IjpbMTIzLDM0LDExNSwxMDQsMTExLDExNCwxMTYsOTUsMTEwLDk3LDEwOSwxMDEs"
    "MzQsNTgsMzQsLTI2LC03NSwtMTE3LDQ4LC0yNCwtODEsLTEwNyw0OSwtMjQsLTY3LC05MCw1MCwt"
    "MjYsLTEwMCwtNzAsNTEsMzQsNDQsMzQsMTEyLDExNCwxMTEsMTAwLDExNyw5OSwxMTYsOTUsMTEw"
    "LDk3LDEwOSwxMDEsMzQsNTgsMzQsLTI2LC03NSwtMTE3LDQ4LC0yNCwtODEsLTEwNyw0OSwtMjQs"
    "LTY3LC05MCw1MCwtMjYsLTEwMCwtNzAsNTEsMzIsNTAsNDgsNTAsNTAsLTI2LC04NCwtNjYsMzQs"
    "NDQsMzQsMTE4LDEwMSwxMTAsMTAwLDExMSwxMTQsOTUsMTEwLDk3LDEwOSwxMDEsMzQsNTgsMzQs"
    "LTI2LC03NSwtMTE3LDQ4LC0yNCwtODEsLTEwNyw0OSwtMjQsLTY3LC05MCw1MCwtMjcsLTExNCwt"
    "MTI2LDUxLDM0LDQ0LDM0LDExOCwxMDEsMTEwLDEwMCwxMTEsMTE0LDk1LDEwNSwxMDAsMzQsNTgs"
    "MzQsNDgsNDgsNDgsNDksMzQsNDQsMzQsMTEyLDExNCwxMTEsMTAwLDExNyw5OSwxMTYsOTUsMTA1"
    "LDEwMCwzNCw1OCwzNCw0OCw0OCw0OCw0OSwzNCwxMjVdLCJjcnlwdG9Db25maWdJbmRleCI6Im8t"
    "NVQ0cGx6ak1tY2lsWnMiLCJzaWduQWxnb3JpdGhtIjoiU0hBMjU2d2l0aFJTQSIsInNpZ25hdHVy"
    "ZSI6Wzk2LC02NCwxNiw1NiwtMTE0LC05OCwtNDEsNjMsOTEsLTc1LDEyNiwtNjcsLTExMSwyOSwt"
    "NTUsMTUsMjcsLTEwNywtNzYsNDksLTE2LDYyLC00NywtNDYsLTc1LC0xNCwyNCwxMDMsMzksMCwt"
    "MTA3LDEwNCw2LDk4LDEwNyw3MiwzNiwtNDYsODQsODgsLTY4LC0yMCw2NywtMTIyLC0xMDgsLTcx"
    "LC0xMjgsNTUsLTMyLC03LC0yMCwtMTA3LDg0LDExNyw4NSwzMiwtMTI2LC0xMTksNTYsNSwtMTgs"
    "LTg4LC01NywtODgsOTUsLTEyNiwtOTQsLTEwNSw1Miw4OCwtNTUsNiwtOTIsNDAsLTgyLC0zNCwx"
    "MTIsMzUsMjYsLTEzLDM5LC0xMDAsMTAyLDIxLDEyNywtMjksODMsLTQ3LC03OCw2OCw3Miw1MCwt"
    "OCwxMTUsMTUsLTEyNiwtNjgsLTQ1LC01MiwxMTEsNDksNDUsLTcsMjEsLTEwNyw0MywtMTIzLC0z"
    "OCwzNyw2NSwtNzIsMjcsODQsNzUsMTA0LC01NywtOTksMTQsMTExLC01NSwxMTIsLTUxLC0xMDks"
    "LTkyLC04MiwyNSwxMjQsODQsLTMzLDQ2LC01OCwtMTEsMTAyLC05MCwtMTI0LDUzLC0xMTUsLTQ2"
    "LC00MywtNiw5MCwtOSwtMTgsNDEsNDUsNzcsLTgyLC00NiwzMCw5NSw4NiwtNDQsLTExNSwtMTI3"
    "LDcxLDMyLDgsLTExNSwtMTgsODMsLTEwOSwtMTE1LDgxLC03MiwtOTIsOTIsLTYzLC05NywtNDUs"
    "LTM2LDY4LC05NCwtNTIsMTQsMjEsLTk3LC00LDEwOCwzNCw5MSw1MSwtNjQsODgsLTEwNSwtMTEy"
    "LDg5LC03MSwtODMsNTYsLTEwMywxMjIsLTk4LDk1LDEwNiwtNjEsLTYzLC05MSwzMCwtMTAxLDc2"
    "LDksLTk1LC0zMiwtNDYsMzksLTk2LC03NywtNDgsLTI3LDU2LDEwMSwtMTIyLC01MywtOCw3Nywt"
    "MjEsLTExOSwtNzAsMTI3LDkxLDEwOCwtNDUsLTM1LC0xMDQsMzUsLTQ5LDg1LDQxLDEwMSw3LC00"
    "MSwtMTA4LC02OCwzMywtNDksLTYsNDksLTkzLDk1LDM0LC0xMjAsLTgxLC0xNCw3OSwtNzgsLTQz"
    "LDQ5LDQ5LDYyLC04NCwtMTA2LDc3LC0yNywxMDEsNjksMTExXSwidmVyc2lvbiI6MX0=";

static bool sess_try_load_custom_cert_b64(const char *persist_dir,
                                          char *out, size_t cap, size_t *out_len) {
    if (!persist_dir || persist_dir[0] == '\0' || !out || cap < 16u || !out_len) return false;
    char path[384];
#ifdef _WIN32
    int pn = snprintf(path, sizeof(path), "%s\\car_cert.b64", persist_dir);
#else
    int pn = snprintf(path, sizeof(path), "%s/car_cert.b64", persist_dir);
#endif
    if (pn <= 0 || (size_t)pn >= sizeof(path)) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    size_t rn = fread(out, 1u, cap - 1u, fp);
    fclose(fp);
    if (rn == 0u) return false;
    out[rn] = '\0';

    /* Strip leading/trailing whitespace & embedded CR/LF (matches CarVerificationData.Builder.read().trim()) */
    size_t w = 0u;
    for (size_t r = 0u; r < rn; r++) {
        unsigned char c = (unsigned char)out[r];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        out[w++] = (char)c;
    }
    out[w] = '\0';
    if (w == 0u) return false;
    *out_len = w;
    return true;
}

static void sess_try_send_car_cert(iccoa_session_t *s) {
    if (!s || s->cert_sent || !s->has_session_key || !s->bus) return;
    if (iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_CERT) == 0u) return;

    char custom_buf[4096];
    const uint8_t *b64_ptr = (const uint8_t *)k_default_ccd_b64;
    size_t b64_len = sizeof(k_default_ccd_b64) - 1u;
    bool custom = sess_try_load_custom_cert_b64(s->cfg.persist_dir, custom_buf, sizeof(custom_buf), &b64_len);
    if (custom) {
        b64_ptr = (const uint8_t *)custom_buf;
    } else {
        b64_len = sizeof(k_default_ccd_b64) - 1u;
    }

    iccoa_pb_car_certificate_t cert_pb;
    cert_pb.content     = b64_ptr;
    cert_pb.content_len = b64_len;

    uint8_t pb_buf[4200];
    size_t pb_len = 0u;
    int erc = iccoa_pb_encode_car_certificate(&cert_pb, pb_buf, sizeof(pb_buf), &pb_len);
    if (erc != ICCOA_OK) {
        ICCOA_LOGW(TAG, "Failed to encode UCarProto.CarCertificate (%s)", iccoa_err_str(erc));
        return;
    }

    int src = sess_send_ucar_encrypted(s, ICCOA_PORT_CERT,
                                       ICCOA_CAT_CERT, ICCOA_CERT_METHOD_CERTIFICATE,
                                       ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                       0u, pb_buf, pb_len);
    if (src == ICCOA_OK) {
        s->cert_sent = true;
        s->stats.cert_tx++;
        ICCOA_LOGI(TAG, "Sent encrypted CarCertificate on CERT(57249) (b64=%uB pb=%uB custom=%d)",
                   (unsigned)b64_len, (unsigned)pb_len, custom ? 1 : 0);
    } else {
        ICCOA_LOGW(TAG, "Failed to send CarCertificate on CERT(57249) (%s)", iccoa_err_str(src));
    }
}

static void sess_handle_cert_pkt(iccoa_session_t *s, const uint8_t *pkt, size_t pkt_len) {
    iccoa_ucar_header_t hdr;
    if (iccoa_ucar_unpack_header(pkt, &hdr) != ICCOA_OK) {
        ICCOA_LOGW(TAG, "CERT(57249) header/CRC invalid (len=%u)", (unsigned)pkt_len);
        return;
    }
    if (iccoa_ucar_needs_ack(&hdr)) {
        sess_send_mandatory_ack(s, ICCOA_PORT_CERT, hdr.seq);
    }
    if (hdr.category == ICCOA_CAT_ACK) {
        s->stats.acks_rx++;
        return;
    }
    s->stats.cert_rx++;
    size_t body_len = (pkt_len >= ICCOA_UCAR_HEADER_SIZE) ? (pkt_len - ICCOA_UCAR_HEADER_SIZE) : 0u;
    ICCOA_LOGW(TAG, "Inbound CERT(57249) packet (category=%u method=%u msg_type=%u body_len=%u)",
               (unsigned)hdr.category, (unsigned)hdr.method,
               (unsigned)hdr.msg_type, (unsigned)body_len);
}

/* ============================================================================
 * 11. WFD RTSP (7236) M1-M7 State Machine
 * ============================================================================ */

static int rtsp_send_text(iccoa_session_t *s, const char *txt) {
    if (!s || !txt) return ICCOA_ERR_INVAL;
    size_t len = strlen(txt);
    int rc = iccoa_chan_bus_send_port(s->bus, ICCOA_PORT_RTSP, (const uint8_t *)txt, len);
    if (rc == ICCOA_OK) {
        s->stats.rtsp_msgs_tx++;
    }
    return rc;
}

static uint16_t sess_get_rtsp_rtp_port(const iccoa_session_t *s) {
    if (s && s->bus && iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_WIFI_DIRECT) {
        uint16_t bp = iccoa_chan_bus_get_bound_port(s->bus, ICCOA_PORT_RTP, s->rtsp_use_udp_rtp);
        if (bp > 0u) {
            return bp;
        }
    }
    return (uint16_t)ICCOA_PORT_RTP;
}

static bool rtsp_is_idr_cseq(const iccoa_session_t *s, uint32_t cseq) {
    if (!s || cseq == 0u) return false;
    for (size_t i = 0; i < ICCOA_ARRAY_LEN(s->rtsp_idr_cseqs); i++) {
        if (s->rtsp_idr_cseqs[i] == cseq) return true;
    }
    return false;
}

uint32_t iccoa_session_calc_idr_cooldown_ms(iccoa_xport_mode_t mode, uint32_t wifi_freq_mhz) {
    if (mode == ICCOA_XPORT_WIFI_DIRECT && wifi_freq_mhz > 0u && wifi_freq_mhz < 5000u) {
        return ICCOA_RTSP_IDR_MIN_INTERVAL_24G_MS;
    }
    return ICCOA_RTSP_IDR_MIN_INTERVAL_MS;
}

static int sess_request_idr_at(iccoa_session_t *sess, const char *reason, uint64_t now_ms) {
    if (!sess || !sess->bus) return ICCOA_ERR_INVAL;

    uint32_t cseq = 0u;
    char pres_url[256];
    char sess_id[128];

    sess_lock(&sess->lock);
    if (!sess->alive || !sess->rtsp_playing || sess->carplay_yielded ||
        sess->rtsp_session_id[0] == '\0') {
        sess_unlock(&sess->lock);
        return ICCOA_ERR_PROTO;
    }
    uint32_t min_idr_ms = iccoa_session_calc_idr_cooldown_ms(
        iccoa_chan_bus_get_mode(sess->bus), sess->wifi_freq_mhz);
    if (sess->last_idr_req_ms != 0u && now_ms >= sess->last_idr_req_ms &&
        (now_ms - sess->last_idr_req_ms) < (uint64_t)min_idr_ms) {
        sess_unlock(&sess->lock);
        return ICCOA_ERR_AGAIN;
    }
    if (iccoa_chan_bus_get_channel_for_port(sess->bus, ICCOA_PORT_RTSP) == 0u) {
        sess_unlock(&sess->lock);
        return ICCOA_ERR_NOT_FOUND;
    }
    cseq = ++sess->rtsp_cseq;
    sess->rtsp_idr_cseqs[sess->rtsp_idr_cseq_idx & 3u] = cseq;
    sess->rtsp_idr_cseq_idx = (sess->rtsp_idr_cseq_idx + 1u) & 3u;
    sess->last_idr_req_ms = now_ms;
    snprintf(pres_url, sizeof(pres_url), "%s",
             sess->rtsp_pres_url[0] ? sess->rtsp_pres_url : "rtsp://127.0.0.1/wfd1.0/streamid=0");
    snprintf(sess_id, sizeof(sess_id), "%s", sess->rtsp_session_id);
    sess_unlock(&sess->lock);

    /* Exact WFD M13 request verified against S26U libheycastcore.so @ 0x71bf0:
     * body MUST be exact 17-byte "wfd_idr_request\r\n" -> PlaybackSession::requestIDRFrame() */
    static const char k_idr_body[] = "wfd_idr_request\r\n";
    char req[640];
    snprintf(req, sizeof(req),
             "SET_PARAMETER %s RTSP/1.0\r\n"
             "CSeq: %u\r\n"
             "Session: %s\r\n"
             "Content-Type: text/parameters\r\n"
             "Content-Length: %u\r\n"
             "\r\n"
             "%s",
             pres_url,
             (unsigned)cseq,
             sess_id,
             (unsigned)(sizeof(k_idr_body) - 1u),
             k_idr_body);

    int rc = rtsp_send_text(sess, req);
    if (rc == ICCOA_OK) {
        sess_lock(&sess->lock);
        sess->stats.idr_reqs_tx++;
        uint64_t total = sess->stats.idr_reqs_tx;
        sess_unlock(&sess->lock);
        ICCOA_LOGI(TAG, "RTSP M13 SET_PARAMETER wfd_idr_request sent (CSeq=%u Session=%s reason=%s total=%llu)",
                   (unsigned)cseq, sess_id, reason ? reason : "manual", (unsigned long long)total);
    } else {
        ICCOA_LOGW(TAG, "RTSP M13 wfd_idr_request send failed (CSeq=%u reason=%s rc=%s)",
                   (unsigned)cseq, reason ? reason : "manual", iccoa_err_str(rc));
    }
    return rc;
}

int iccoa_session_request_idr(iccoa_session_t *sess, const char *reason) {
    return sess_request_idr_at(sess, reason, iccoa_monotonic_ms());
}

static uint32_t rtsp_parse_cseq(const char *headers) {
    const char *p = headers;
    while (p && *p) {
        if ((p[0] == 'C' || p[0] == 'c') &&
            (p[1] == 'S' || p[1] == 's') &&
            (p[2] == 'e' || p[2] == 'E') &&
            (p[3] == 'q' || p[3] == 'Q') && p[4] == ':') {
            p += 5;
            while (*p == ' ' || *p == '\t') p++;
            return (uint32_t)strtoul(p, NULL, 10);
        }
        const char *nl = strchr(p, '\n');
        p = nl ? (nl + 1) : NULL;
    }
    return 0u;
}

static size_t rtsp_parse_content_length(const char *headers) {
    char val[32];
    const char *key = "Content-Length";
    size_t klen = 14u;
    const char *p = headers;
    while (p && *p) {
        size_t i = 0;
        while (i < klen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)key[i])) {
            i++;
        }
        if (i == klen && p[klen] == ':') {
            p += klen + 1u;
            while (*p == ' ' || *p == '\t') p++;
            size_t n = 0;
            while (*p >= '0' && *p <= '9' && n + 1u < sizeof(val)) {
                val[n++] = *p++;
            }
            val[n] = '\0';
            return (size_t)strtoul(val, NULL, 10);
        }
        const char *nl = strchr(p, '\n');
        p = nl ? (nl + 1) : NULL;
    }
    return 0u;
}

static void rtsp_extract_header_val(const char *headers, const char *key, char *out, size_t cap) {
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = headers;
    while (p && *p) {
        size_t i = 0;
        while (i < klen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)key[i])) {
            i++;
        }
        if (i == klen && p[klen] == ':') {
            p += klen + 1u;
            while (*p == ' ' || *p == '\t') p++;
            size_t n = 0;
            while (*p != '\0' && *p != '\r' && *p != '\n' && *p != ';' && n + 1u < cap) {
                out[n++] = *p++;
            }
            while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) n--;
            out[n] = '\0';
            return;
        }
        const char *nl = strchr(p, '\n');
        p = nl ? (nl + 1) : NULL;
    }
}

static void rtsp_extract_presentation_url(const char *body, char *out, size_t cap) {
    const char *p = strstr(body, "wfd_presentation_URL:");
    if (!p) p = strstr(body, "wfd_presentation_url:");
    if (!p) return;
    p = strchr(p, ':');
    if (!p) return;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    size_t n = 0;
    while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && n + 1u < cap) {
        out[n++] = *p++;
    }
    if (n > 0) {
        out[n] = '\0';
    }
}

static void rtsp_format_log_snippet(const char *src, char *out, size_t out_cap) {
    if (!out || out_cap == 0u) return;
    out[0] = '\0';
    if (!src || src[0] == '\0') return;

    const size_t max_chars = 512u;
    size_t limit = (out_cap - 1u < max_chars) ? (out_cap - 1u) : max_chars;
    size_t n = 0u;
    bool truncated = false;
    const char *p = src;

    while (*p == '\r' || *p == '\n') p++;

    while (*p != '\0') {
        if (*p == '\r' || *p == '\n') {
            while (*p == '\r' || *p == '\n') p++;
            if (*p == '\0') break;
            if (n + 3u > limit) {
                truncated = true;
                break;
            }
            out[n++] = ' ';
            out[n++] = '|';
            out[n++] = ' ';
            continue;
        }
        if (n + 1u > limit) {
            truncated = true;
            break;
        }
        unsigned char ch = (unsigned char)*p++;
        out[n++] = (ch >= 0x20u && ch < 0x7Fu) ? (char)ch : ' ';
    }

    if (truncated && out_cap > 4u) {
        if (n + 3u >= out_cap) {
            n = out_cap - 4u;
        }
        out[n++] = '.';
        out[n++] = '.';
        out[n++] = '.';
    }
    out[n] = '\0';
}

/* P1-3: Parse M4 SET_PARAMETER wfd_uibc_capability: ...;uibc_encrypted=true/false
 * Verified against phone UibcServer (LY6/g.d() + SecurityManager.decrypt()):
 * when phone enables uibc_encrypted=true, UIBC JSON bytes are framed with the exact
 * iccoa_gcm_encrypt_payload() AES-128-GCM wire format using session_key. */
static bool rtsp_parse_uibc_encrypted(const char *body, bool *out_encrypted) {
    if (!body || !out_encrypted) return false;
    const char *p = body;
    while (*p != '\0') {
        const char *line_end = strpbrk(p, "\r\n");
        size_t line_len = line_end ? (size_t)(line_end - p) : strlen(p);
        const char *hdr = "wfd_uibc_capability:";
        size_t hlen = 20u;
        if (line_len >= hlen) {
            size_t i = 0u;
            while (i < hlen && tolower((unsigned char)p[i]) == (unsigned char)hdr[i]) {
                i++;
            }
            if (i == hlen) {
                const char *key = "uibc_encrypted=";
                size_t klen = 15u;
                for (size_t off = hlen; off + klen <= line_len; off++) {
                    size_t j = 0u;
                    while (j < klen && tolower((unsigned char)p[off + j]) == (unsigned char)key[j]) {
                        j++;
                    }
                    if (j == klen) {
                        size_t vpos = off + klen;
                        while (vpos < line_len && (p[vpos] == ' ' || p[vpos] == '\t')) vpos++;
                        size_t rem = line_len - vpos;
                        if ((rem >= 4u &&
                             tolower((unsigned char)p[vpos]) == 't' &&
                             tolower((unsigned char)p[vpos + 1]) == 'r' &&
                             tolower((unsigned char)p[vpos + 2]) == 'u' &&
                             tolower((unsigned char)p[vpos + 3]) == 'e') ||
                            (rem >= 1u && p[vpos] == '1')) {
                            *out_encrypted = true;
                            return true;
                        }
                        if ((rem >= 5u &&
                             tolower((unsigned char)p[vpos]) == 'f' &&
                             tolower((unsigned char)p[vpos + 1]) == 'a' &&
                             tolower((unsigned char)p[vpos + 2]) == 'l' &&
                             tolower((unsigned char)p[vpos + 3]) == 's' &&
                             tolower((unsigned char)p[vpos + 4]) == 'e') ||
                            (rem >= 1u && p[vpos] == '0')) {
                            *out_encrypted = false;
                            return true;
                        }
                    }
                }
            }
        }
        if (!line_end) break;
        p = line_end;
        while (*p == '\r' || *p == '\n') p++;
    }
    return false;
}

static void rtsp_handle_message(iccoa_session_t *s, const char *hdrs, const char *body) {
    s->stats.rtsp_msgs_rx++;
    uint32_t cseq = rtsp_parse_cseq(hdrs);

    /* Case 1: RTSP Response from phone (replies to our M2 OPTIONS / M6 SETUP / M7 PLAY) */
    if (strncmp(hdrs, "RTSP/", 5) == 0) {
        char status_line[160];
        size_t sl = 0;
        while (hdrs[sl] != '\0' && hdrs[sl] != '\r' && hdrs[sl] != '\n' &&
               sl + 1u < sizeof(status_line)) {
            status_line[sl] = hdrs[sl];
            sl++;
        }
        status_line[sl] = '\0';

        int status = 0;
        (void)sscanf(status_line, "RTSP/%*s %d", &status);
        if (status != 200) {
            char hdr_dump[560];
            rtsp_format_log_snippet(hdrs, hdr_dump, sizeof(hdr_dump));
            if (status == 461 &&
                s->rtsp_m6_sent && s->rtsp_m7_cseq == 0u &&
                (cseq == 0u || cseq == s->rtsp_m6_cseq) &&
                iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_WIFI_DIRECT &&
                s->rtsp_use_udp_rtp && !s->rtsp_m6_tcp_fallback_tried) {
                /* Wireless phone rejected RTP/AVP/UDP with 461 Unsupported Transport ->
                 * seamlessly fall back to RTP/AVP/TCP;unicast;client_port=<port>! */
                s->rtsp_use_udp_rtp           = false;
                s->rtsp_m6_tcp_fallback_tried = true;
                s->rtsp_m6_cseq               = ++s->rtsp_cseq;
                uint16_t tcp_port             = sess_get_rtsp_rtp_port(s);
                char m6_tcp[512];
                snprintf(m6_tcp, sizeof(m6_tcp),
                         "SETUP %s RTSP/1.0\r\n"
                         "CSeq: %u\r\n"
                         "Transport: RTP/AVP/TCP;unicast;client_port=%u\r\n"
                         "\r\n",
                         s->rtsp_pres_url, (unsigned)s->rtsp_m6_cseq, (unsigned)tcp_port);
                (void)rtsp_send_text(s, m6_tcp);
                ICCOA_LOGW(TAG, "RTSP M6 UDP returned 461 Unsupported Transport -> auto-retrying M6 with RTP/AVP/TCP;unicast;client_port=%u (CSeq=%u)",
                           (unsigned)tcp_port, (unsigned)s->rtsp_m6_cseq);
                return;
            }
            if (status == 461 &&
                s->rtsp_m6_sent && s->rtsp_m7_cseq == 0u &&
                (cseq == 0u || cseq == s->rtsp_m6_cseq) &&
                iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_WIFI_DIRECT &&
                !s->wfd_force_tcp_rtp && !s->rtsp_use_udp_rtp && !s->rtsp_m6_udp_fallback_tried) {
                /* Wireless phone rejected 2.4GHz preferred RTP/AVP/TCP with 461 ->
                 * seamlessly fall back to RTP/AVP/UDP;unicast;client_port=<port>! */
                s->rtsp_use_udp_rtp           = true;
                s->rtsp_m6_udp_fallback_tried = true;
                s->rtsp_m6_cseq               = ++s->rtsp_cseq;
                uint16_t udp_port             = sess_get_rtsp_rtp_port(s);
                char m6_udp[512];
                snprintf(m6_udp, sizeof(m6_udp),
                         "SETUP %s RTSP/1.0\r\n"
                         "CSeq: %u\r\n"
                         "Transport: RTP/AVP/UDP;unicast;client_port=%u\r\n"
                         "\r\n",
                         s->rtsp_pres_url, (unsigned)s->rtsp_m6_cseq, (unsigned)udp_port);
                (void)rtsp_send_text(s, m6_udp);
                ICCOA_LOGW(TAG, "RTSP M6 TCP returned 461 Unsupported Transport -> auto-retrying M6 with RTP/AVP/UDP;unicast;client_port=%u (CSeq=%u)",
                           (unsigned)udp_port, (unsigned)s->rtsp_m6_cseq);
                return;
            }
            ICCOA_LOGE(TAG, "RTSP error response (CSeq=%u, status=%d, stage=%d): %s",
                       (unsigned)cseq, status, s->wfd_profile_stage, hdr_dump);
            if (s->rtsp_m6_sent && s->rtsp_m7_cseq == 0u &&
                (cseq == 0u || cseq == s->rtsp_m6_cseq)) {
                sess_lock(&s->lock);
                s->stats.rtsp_m6_403 = true;
                sess_unlock(&s->lock);
            }
            return;
        }

        char sess_id[128];
        rtsp_extract_header_val(hdrs, "Session", sess_id, sizeof(sess_id));
        if (sess_id[0] != '\0') {
            snprintf(s->rtsp_session_id, sizeof(s->rtsp_session_id), "%s", sess_id);
        }

        if (cseq != 0u && cseq == s->rtsp_m2_cseq) {
            s->rtsp_m2_done = true;
            ICCOA_LOGI(TAG, "RTSP M2 200 OK received");
        } else if (s->rtsp_m7_cseq == 0u &&
                   ((cseq != 0u && cseq == s->rtsp_m6_cseq) ||
                    (s->rtsp_m6_sent && !s->rtsp_playing && s->rtsp_session_id[0] != '\0'))) {
            if (s->rtsp_session_id[0] == '\0') {
                ICCOA_LOGW(TAG, "RTSP M6 200 OK missing Session header (CSeq=%u, line='%s') -> refusing to send M7 PLAY",
                           (unsigned)cseq, status_line);
                return;
            }
            /* Inspect negotiated Transport header in M6 200 OK (UDP vs TCP) */
            char xport_hdr[128];
            rtsp_extract_header_val(hdrs, "Transport", xport_hdr, sizeof(xport_hdr));
            bool udp_ok = s->rtsp_use_udp_rtp;
            if (xport_hdr[0] != '\0') {
                if (ascii_contains_ci(xport_hdr, "RTP/AVP/TCP")) {
                    udp_ok = false;
                } else if (ascii_contains_ci(xport_hdr, "RTP/AVP/UDP")) {
                    udp_ok = true;
                }
            }
            /* M6 SETUP 200 OK with valid Session -> send M7 PLAY immediately */
            s->rtsp_m7_cseq = ++s->rtsp_cseq;
            char req[512];
            snprintf(req, sizeof(req),
                     "PLAY %s RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "Session: %s\r\n"
                     "\r\n",
                     s->rtsp_pres_url,
                     (unsigned)s->rtsp_m7_cseq,
                     s->rtsp_session_id);
            if (rtsp_send_text(s, req) == ICCOA_OK) {
                sess_lock(&s->lock);
                s->stats.rtsp_m6_ok          = true;
                s->stats.rtsp_udp_negotiated = udp_ok;
                sess_unlock(&s->lock);
            }
            ICCOA_LOGI(TAG, "RTSP M6 200 OK (Session=%s, rtp=%s, stage=%d) -> sent M7 PLAY (CSeq=%u)",
                       s->rtsp_session_id, udp_ok ? "UDP" : "TCP",
                       s->wfd_profile_stage, (unsigned)s->rtsp_m7_cseq);
        } else if (cseq != 0u && cseq == s->rtsp_m7_cseq) {
            s->rtsp_playing        = true;
            s->state               = ICCOA_SESS_STREAMING;
            s->stats.state         = s->state;
            s->stats.rtsp_playing  = true;
            ICCOA_LOGI(TAG, "RTSP M7 PLAY 200 OK -> STREAMING ACTIVE (%ux%u@%ufps)",
                       (unsigned)s->cfg.video_w, (unsigned)s->cfg.video_h, (unsigned)s->cfg.fps);
            /* Pre-arm native59 [16,59] switch on M7 PLAY 200 OK to cut first-frame latency
             * (still idempotently ensured upon first RTP chunk arrival). */
            sess_ensure_video_active(s, iccoa_monotonic_ms());
        } else if (cseq != 0u && rtsp_is_idr_cseq(s, cseq)) {
            sess_lock(&s->lock);
            s->stats.idr_reqs_ok++;
            uint64_t ok_cnt = s->stats.idr_reqs_ok;
            sess_unlock(&s->lock);
            ICCOA_LOGI(TAG, "RTSP M13 wfd_idr_request 200 OK received (CSeq=%u, total_ok=%llu)",
                       (unsigned)cseq, (unsigned long long)ok_cnt);
        } else {
            ICCOA_LOGD(TAG, "RTSP 200 OK received (CSeq=%u, line='%s')",
                       (unsigned)cseq, status_line);
        }
        return;
    }

    /* Case 2: M1 OPTIONS from phone */
    if (strncmp(hdrs, "OPTIONS ", 8) == 0) {
        s->state       = ICCOA_SESS_RTSP_NEGOTIATE;
        s->stats.state = s->state;
        char resp[256];
        snprintf(resp, sizeof(resp),
                 "RTSP/1.0 200 OK\r\n"
                 "CSeq: %u\r\n"
                 "Public: org.wfa.wfd1.0, GET_PARAMETER, SET_PARAMETER\r\n"
                 "\r\n",
                 (unsigned)cseq);
        (void)rtsp_send_text(s, resp);
        s->rtsp_m1_done = true;

        /* Send M2 OPTIONS immediately */
        s->rtsp_m2_cseq = ++s->rtsp_cseq;
        char m2[256];
        snprintf(m2, sizeof(m2),
                 "OPTIONS * RTSP/1.0\r\n"
                 "CSeq: %u\r\n"
                 "Require: org.wfa.wfd1.0\r\n"
                 "\r\n",
                 (unsigned)s->rtsp_m2_cseq);
        (void)rtsp_send_text(s, m2);
        ICCOA_LOGI(TAG, "RTSP M1 OPTIONS handled (CSeq=%u) -> sent M2 OPTIONS (CSeq=%u)",
                   (unsigned)cseq, (unsigned)s->rtsp_m2_cseq);
        return;
    }

    /* Case 3: M3 GET_PARAMETER (capability query) or M16 keepalive */
    if (strncmp(hdrs, "GET_PARAMETER ", 14) == 0) {
        if (!body || body[0] == '\0') {
            /* M16 keepalive */
            char ka[256];
            if (s->rtsp_session_id[0] != '\0') {
                snprintf(ka, sizeof(ka),
                         "RTSP/1.0 200 OK\r\nCSeq: %u\r\nSession: %s\r\n\r\n",
                         (unsigned)cseq, s->rtsp_session_id);
            } else {
                snprintf(ka, sizeof(ka), "RTSP/1.0 200 OK\r\nCSeq: %u\r\n\r\n", (unsigned)cseq);
            }
            (void)rtsp_send_text(s, ka);
            return;
        }

        /* M3 WFD capability response (v1.4 — supports Stage 0/1/2 adaptive fallback):
         *  - Stage 0 (default): wfd_car_display_mode=1664:736@30 + 28 00 03 7F FFFFFFFF... + AAC 0000000F 00
         *  - Stage 1 (wfd_disable_audio=true): wfd_audio_codecs: none (skips libheycastcore addAudioSource)
         *  - Stage 2 (wfd_omit_car_mode=true): omits wfd_car_display_mode & advertises ONLY verified
         *    CEA[5]=0x00000020 (1280x720p30, native=0x28, exact 64B spec) to bypass mCodecCapability branch!
         *  - ALWAYS omit ovm_control_capability (libheycastcore @ 0x6fa68 checks key presence only!) */
        char car_mode_line[128];
        if (s->wfd_omit_car_mode) {
            car_mode_line[0] = '\0';
        } else {
            snprintf(car_mode_line, sizeof(car_mode_line),
                     "wfd_car_display_mode: mode=0;display=%u:%u;dpi=%u;fps=%u\r\n",
                     (unsigned)s->cfg.video_w, (unsigned)s->cfg.video_h,
                     (unsigned)s->cfg.dpi, (unsigned)s->cfg.fps);
        }
        /* Verified against S26U libheycastcore.so VideoFormats::mResolutionTable(0x41b70) &
         * parseH264Codec(0x73178) & parseFormatSpec(0x73478, CHECK_LE(offset+58, size) => >=64B):
         *   CEA[5] = 1280x720p30, bit = (1<<5) = 0x00000020, native = (5<<3)|0 = 0x28, exact 64B! */
        const char *video_formats_val = s->wfd_omit_car_mode
            ? "28 00 03 7F 00000020 00000000 00000000 00 0000 0000 00 none none"
            : "28 00 03 7F FFFFFFFF FFFFFFFF FFFFFFFF 00 0000 0000 00 none none";
        const char *audio_codecs_val = s->wfd_disable_audio
            ? "none"
            : "AAC 0000000F 00";

        const char *rtp_proto_m3 = s->rtsp_use_udp_rtp ? "RTP/AVP/UDP" : "RTP/AVP/TCP";
        uint16_t rtp_port_m3 = sess_get_rtsp_rtp_port(s);

        char m3_body[1024];
        snprintf(m3_body, sizeof(m3_body),
                 "%s"
                 "wfd_video_formats: %s\r\n"
                 "wfd_audio_codecs: %s\r\n"
                 "wfd_client_rtp_ports: %s;unicast %u 0 mode=play\r\n"
                 "wfd_uibc_capability: input_category_list=GENERIC;generic_cap_list=Keyboard, Mouse, SingleTouch, MultiTouch;hidc_cap_list=none;port=%d;uibc_encrypted=false\r\n"
                 "wfd_coupled_sink: none\r\n"
                 "wfd_content_protection: none\r\n"
                 "wfd_standby_resume_capability: supported\r\n",
                 car_mode_line,
                 video_formats_val,
                 audio_codecs_val,
                 rtp_proto_m3, (unsigned)rtp_port_m3, ICCOA_PORT_UIBC);

        char m3_resp[1400];
        snprintf(m3_resp, sizeof(m3_resp),
                 "RTSP/1.0 200 OK\r\n"
                 "CSeq: %u\r\n"
                 "Content-Type: text/parameters\r\n"
                 "Content-Length: %u\r\n"
                 "\r\n"
                 "%s",
                 (unsigned)cseq, (unsigned)strlen(m3_body), m3_body);
        (void)rtsp_send_text(s, m3_resp);
        s->rtsp_m3_done = true;
        if (s->wfd_omit_car_mode) {
            ICCOA_LOGI(TAG, "RTSP M3 GET_PARAMETER replied (stage=%d no-car-mode CEA[5]=1280x720p30 audio=%s rtp=%s MultiTouch)",
                       s->wfd_profile_stage, s->wfd_disable_audio ? "none" : "AAC-only", rtp_proto_m3);
        } else {
            ICCOA_LOGI(TAG, "RTSP M3 GET_PARAMETER replied (stage=%d %u:%u@%u audio=%s rtp=%s MultiTouch)",
                       s->wfd_profile_stage,
                       (unsigned)s->cfg.video_w, (unsigned)s->cfg.video_h, (unsigned)s->cfg.fps,
                       s->wfd_disable_audio ? "none" : "AAC-only", rtp_proto_m3);
        }
        return;
    }

    /* Case 4: M4 / M5 SET_PARAMETER */
    if (strncmp(hdrs, "SET_PARAMETER ", 14) == 0) {
        if (body && body[0] != '\0') {
            char prev_url[256];
            snprintf(prev_url, sizeof(prev_url), "%s", s->rtsp_pres_url);
            rtsp_extract_presentation_url(body, s->rtsp_pres_url, sizeof(s->rtsp_pres_url));
            if (strcmp(prev_url, s->rtsp_pres_url) != 0) {
                s->rtsp_pres_url_from_peer = true;
            }
            /* Wireless M4 transport negotiation: honor phone's explicit RTP/AVP/TCP or RTP/AVP/UDP
             * (2.4GHz wifi_prefer_rtp_tcp still honors phone UDP for full compatibility unless wfd_force_tcp_rtp). */
            if (iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_WIFI_DIRECT &&
                ascii_contains_ci(body, "wfd_client_rtp_ports:")) {
                if (ascii_contains_ci(body, "RTP/AVP/TCP")) {
                    s->rtsp_use_udp_rtp = false;
                } else if (ascii_contains_ci(body, "RTP/AVP/UDP") && !s->wfd_force_tcp_rtp) {
                    s->rtsp_use_udp_rtp = true;
                }
            }
        }

        char ok[256];
        snprintf(ok, sizeof(ok), "RTSP/1.0 200 OK\r\nCSeq: %u\r\n\r\n", (unsigned)cseq);
        (void)rtsp_send_text(s, ok);

        if (body && ascii_contains_ci(body, "wfd_trigger_method:") &&
            ascii_contains_ci(body, "SETUP")) {
            /* M5 trigger SETUP -> immediately send M6 SETUP with client_port=<rtp_port> */
            const char *rtp_proto_m6 = s->rtsp_use_udp_rtp ? "RTP/AVP/UDP" : "RTP/AVP/TCP";
            uint16_t rtp_port_m6 = sess_get_rtsp_rtp_port(s);
            s->rtsp_m6_cseq = ++s->rtsp_cseq;
            s->rtsp_m6_sent = true;
            char m6[512];
            snprintf(m6, sizeof(m6),
                     "SETUP %s RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "Transport: %s;unicast;client_port=%u\r\n"
                     "\r\n",
                     s->rtsp_pres_url, (unsigned)s->rtsp_m6_cseq, rtp_proto_m6, (unsigned)rtp_port_m6);
            (void)rtsp_send_text(s, m6);
            ICCOA_LOGI(TAG, "RTSP M5 trigger SETUP -> sent M6 SETUP (url='%s', Transport='%s;unicast;client_port=%u', CSeq=%u, stage=%d)",
                       s->rtsp_pres_url, rtp_proto_m6, (unsigned)rtp_port_m6,
                       (unsigned)s->rtsp_m6_cseq, s->wfd_profile_stage);
        } else if (body && ascii_contains_ci(body, "wfd_trigger_method:") &&
                   ascii_contains_ci(body, "TEARDOWN")) {
            s->disconnected_by_peer = true;
            if (s->wd_state == SESS_WD_L2_FLUSHING) {
                ICCOA_LOGI(TAG, "RTSP M5 trigger TEARDOWN received during L2 flush -> 200 OK sent, preserving %ums window for phone cleanup",
                           (unsigned)ICCOA_AUDIO_WD_L2_TX_FLUSH_MS);
            } else {
                ICCOA_LOGI(TAG, "RTSP M5 trigger TEARDOWN -> closing session");
                s->stats.clean_disconnect = true;
                s->state                  = ICCOA_SESS_CLOSED;
                s->stats.state            = s->state;
                s->alive                  = false;
            }
        } else {
            s->rtsp_m4_done = true;
            bool uibc_enc = false;
            if (body && rtsp_parse_uibc_encrypted(body, &uibc_enc)) {
                sess_lock(&s->lock);
                s->uibc_encrypted       = uibc_enc;
                s->stats.uibc_encrypted = uibc_enc;
                sess_unlock(&s->lock);
                ICCOA_LOGI(TAG, "RTSP M4 negotiated uibc_encrypted=%s",
                           uibc_enc ? "true (AES-128-GCM)" : "false (plaintext)");
            }
            char body_dump[560];
            rtsp_format_log_snippet(body ? body : "", body_dump, sizeof(body_dump));
            ICCOA_LOGI(TAG, "RTSP M4 SET_PARAMETER handled (url='%s', body='%s')",
                       s->rtsp_pres_url, body_dump);
        }
        return;
    }

    /* Fallback: reply 200 OK to any other RTSP request */
    char ok[128];
    snprintf(ok, sizeof(ok), "RTSP/1.0 200 OK\r\nCSeq: %u\r\n\r\n", (unsigned)cseq);
    (void)rtsp_send_text(s, ok);
}

static void sess_feed_rtsp_bytes(iccoa_session_t *s, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    if (s->rtsp_len + len >= sizeof(s->rtsp_buf)) {
        ICCOA_LOGW(TAG, "RTSP buffer overflow -> resetting");
        s->rtsp_len = 0;
        if (len >= sizeof(s->rtsp_buf)) return;
    }
    memcpy(s->rtsp_buf + s->rtsp_len, data, len);
    s->rtsp_len += len;
    s->rtsp_buf[s->rtsp_len] = '\0';

    for (;;) {
        char *sep = strstr(s->rtsp_buf, "\r\n\r\n");
        size_t sep_len = 4u;
        if (!sep) {
            sep = strstr(s->rtsp_buf, "\n\n");
            sep_len = 2u;
        }
        if (!sep) break;

        size_t hdr_len = (size_t)(sep - s->rtsp_buf);
        *sep = '\0';
        size_t content_len = rtsp_parse_content_length(s->rtsp_buf);
        size_t total_msg   = hdr_len + sep_len + content_len;
        if (s->rtsp_len < total_msg) {
            *sep = (sep_len == 4u) ? '\r' : '\n';
            break;
        }

        char body_stack[2048];
        char *body = body_stack;
        if (content_len + 1u > sizeof(body_stack)) {
            body = (char *)malloc(content_len + 1u);
            if (!body) {
                s->rtsp_len = 0;
                break;
            }
        }
        if (content_len > 0) {
            memcpy(body, s->rtsp_buf + hdr_len + sep_len, content_len);
        }
        body[content_len] = '\0';

        rtsp_handle_message(s, s->rtsp_buf, body);

        if (body != body_stack) free(body);

        size_t rem = s->rtsp_len - total_msg;
        if (rem > 0) {
            memmove(s->rtsp_buf, s->rtsp_buf + total_msg, rem);
        }
        s->rtsp_len = rem;
        s->rtsp_buf[s->rtsp_len] = '\0';
    }
}

/* ============================================================================
 * 12. UIBC (4321) Touch & Key JSON Encoder
 * ============================================================================ */

/* Android MotionEvent action codes expected verbatim by S26U LY6/g.f() */
#define UIBC_ACTION_DOWN         0
#define UIBC_ACTION_UP           1
#define UIBC_ACTION_MOVE         2
#define UIBC_ACTION_POINTER_DOWN 261 /* ACTION_POINTER_DOWN (5) | (1 << 8) for pointerIndex=1 */
#define UIBC_ACTION_POINTER_UP   262 /* ACTION_POINTER_UP   (6) | (1 << 8) for pointerIndex=1 */

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* P1-3: Resolve active UIBC video coordinate dimensions dynamically:
 *   1. Prefer live H.264 decoded dimensions from NVDEC (dec_w x dec_h > 0) so any
 *      phone-chosen encoding resolution (1664x736, 1280x720, 1920x1080, etc.) maps 1:1.
 *   2. When WFD fallback omits wfd_car_display_mode (CEA[5] 1280x720p30) and
 *      NVDEC has not yet reported SPS geometry, use 1280x720.
 *   3. Otherwise fall back to configured cfg.video_w x cfg.video_h. */
static void sess_get_uibc_video_dims(const iccoa_session_t *s, int *out_w, int *out_h) {
    int vw = (s && s->cfg.video_w > 0) ? (int)s->cfg.video_w : (int)ICCOA_DEFAULT_VIDEO_W;
    int vh = (s && s->cfg.video_h > 0) ? (int)s->cfg.video_h : (int)ICCOA_DEFAULT_VIDEO_H;
    if (s) {
        if (s->nvdec) {
            iccoa_nvdec_stats_t nst;
            memset(&nst, 0, sizeof(nst));
            iccoa_nvdec_get_stats(s->nvdec, &nst);
            if (nst.dec_w > 0 && nst.dec_h > 0) {
                vw = nst.dec_w;
                vh = nst.dec_h;
            } else if (s->wfd_omit_car_mode) {
                vw = 1280;
                vh = 720;
            }
        } else if (s->wfd_omit_car_mode) {
            vw = 1280;
            vh = 720;
        }
    }
    if (out_w) *out_w = vw;
    if (out_h) *out_h = vh;
}

static void map_canvas_to_video(const iccoa_session_t *s, int cx, int cy, int *vx, int *vy) {
    int cw = (s->canvas_w > 0) ? s->canvas_w : ICCOA_CENTER_WIN_W;
    int ch = (s->canvas_h > 0) ? s->canvas_h : ICCOA_CENTER_WIN_H;
    int vw = 0, vh = 0;
    sess_get_uibc_video_dims(s, &vw, &vh);

    int dx = 0, dy = 0, dw = 0, dh = 0;
    if (s->nvdec && iccoa_nvdec_get_dst_rect(s->nvdec, &dx, &dy, &dw, &dh) &&
        dw > 0 && dh > 0) {
        iccoa_nvdec_stats_t nst;
        memset(&nst, 0, sizeof(nst));
        iccoa_nvdec_get_stats(s->nvdec, &nst);
        int ww = (nst.win_w > 0) ? nst.win_w : ICCOA_CENTER_WIN_W;
        int wh = (nst.win_h > 0) ? nst.win_h : ICCOA_CENTER_WIN_H;
        int px = (cw == ww) ? cx : (int)(((int64_t)cx * ww) / cw);
        int py = (ch == wh) ? cy : (int)(((int64_t)cy * wh) / ch);
        int rx = clamp_int(px - dx, 0, dw - 1);
        int ry = clamp_int(py - dy, 0, dh - 1);
        *vx = clamp_int((int)(((int64_t)rx * vw) / dw), 0, vw - 1);
        *vy = clamp_int((int)(((int64_t)ry * vh) / dh), 0, vh - 1);
        return;
    }

    *vx = clamp_int((int)(((int64_t)cx * vw) / cw), 0, vw - 1);
    *vy = clamp_int((int)(((int64_t)cy * vh) / ch), 0, vh - 1);
}

static void uibc_send_json(iccoa_session_t *s, const char *json) {
    if (!s || !json || !s->alive) return;
    if (iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_UIBC) == 0u) return;
    size_t len = strlen(json);
    if (len == 0u) return;

    bool want_enc = false;
    sess_lock(&s->lock);
    want_enc = s->uibc_encrypted && s->has_session_key && (s->crypto != NULL);
    sess_unlock(&s->lock);

    if (want_enc) {
        uint8_t stack_enc[512];
        size_t enc_cap = len + ICCOA_GCM_FRAME_OVERHEAD + 32u;
        uint8_t *enc_buf = (enc_cap <= sizeof(stack_enc)) ? stack_enc : (uint8_t *)malloc(enc_cap);
        if (!enc_buf) return;
        size_t enc_len = 0u;
        int erc = iccoa_gcm_encrypt_payload(s->crypto, s->session_key,
                                            (const uint8_t *)json, len,
                                            enc_buf, enc_cap, &enc_len);
        if (erc == ICCOA_OK && enc_len > 0u) {
            if (iccoa_chan_bus_send_port(s->bus, ICCOA_PORT_UIBC, enc_buf, enc_len) == ICCOA_OK) {
                sess_lock(&s->lock);
                s->stats.uibc_events_tx++;
                s->stats.uibc_encrypted_tx++;
                sess_unlock(&s->lock);
            }
        } else {
            ICCOA_LOGW(TAG, "UIBC AES-128-GCM encrypt failed (rc=%s, len=%u)",
                       iccoa_err_str(erc), (unsigned)len);
        }
        if (enc_buf != stack_enc) free(enc_buf);
        return;
    }

    if (iccoa_chan_bus_send_port(s->bus, ICCOA_PORT_UIBC, (const uint8_t *)json, len) == ICCOA_OK) {
        sess_lock(&s->lock);
        s->stats.uibc_events_tx++;
        sess_unlock(&s->lock);
    }
}

static void uibc_send_touch_1(iccoa_session_t *s, int action, int x0, int y0) {
    int vw = 0, vh = 0;
    sess_get_uibc_video_dims(s, &vw, &vh);
    sess_lock(&s->lock);
    s->stats.uibc_video_w = vw;
    s->stats.uibc_video_h = vh;
    sess_unlock(&s->lock);
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"type\":1,\"action\":%d,\"width\":%d,\"height\":%d,\"count\":1,"
             "\"trackID0\":0,\"x0\":%d,\"y0\":%d}",
             action, vw, vh, x0, y0);
    uibc_send_json(s, buf);
}

static void uibc_send_touch_2(iccoa_session_t *s, int action, int x0, int y0, int x1, int y1) {
    int vw = 0, vh = 0;
    sess_get_uibc_video_dims(s, &vw, &vh);
    sess_lock(&s->lock);
    s->stats.uibc_video_w = vw;
    s->stats.uibc_video_h = vh;
    sess_unlock(&s->lock);
    char buf[320];
    snprintf(buf, sizeof(buf),
             "{\"type\":1,\"action\":%d,\"width\":%d,\"height\":%d,\"count\":2,"
             "\"trackID0\":0,\"x0\":%d,\"y0\":%d,\"trackID1\":1,\"x1\":%d,\"y1\":%d}",
             action, vw, vh, x0, y0, x1, y1);
    uibc_send_json(s, buf);
}

static void uibc_send_key(iccoa_session_t *s, int action, int keycode) {
    char buf[128];
    snprintf(buf, sizeof(buf),
             "{\"type\":2,\"action\":%d,\"keycode\":%d,\"metaState\":0}",
             action, keycode);
    uibc_send_json(s, buf);
}

static void sess_release_all_touches(iccoa_session_t *s, int ux, int uy, bool use_last) {
    if (!s) return;
    if (s->touch_dual) {
        uibc_send_touch_2(s, UIBC_ACTION_POINTER_UP,
                          s->last_x0, s->last_y0, s->last_x1, s->last_y1);
        s->touch_dual = false;
        iccoa_vehicle_reset_raw2_track();
    }
    if (s->touch_down) {
        int rx = use_last ? s->last_x0 : ux;
        int ry = use_last ? s->last_y0 : uy;
        uibc_send_touch_1(s, UIBC_ACTION_UP, rx, ry);
        s->touch_down = false;
    }
}

void iccoa_session_on_touch(iccoa_session_t *sess, const iccoa_udp_pkt_t *pkt) {
    if (!sess || !pkt || !sess->alive || sess->carplay_yielded) return;

    int vx = 0, vy = 0;
    map_canvas_to_video(sess, pkt->rel_x, pkt->rel_y, &vx, &vy);

    /* P0-2 FIX (aligned with proven P2878 scrcpy_proto.c:695-701):
     * P2878 emits PRESS(4,g1=1) -> TAP(1,g1=0) for single taps and terminates gestures
     * with g1<=0 or type in {1,2,3,12,17,19,20,21,-101}. Never double-tap or leak UP! */
    bool is_terminal = (pkt->g1 <= 0 ||
                        pkt->type == ICCOA_UDP_TYPE_TAP ||          /* 1 */
                        pkt->type == 2  /* DOUBLETAP */ ||
                        pkt->type == ICCOA_UDP_TYPE_RELEASE ||      /* 3 */
                        pkt->type == 12 /* RIGHTCLICK */ ||
                        pkt->type == 17 /* FORCE_TAP */ ||
                        pkt->type == 19 /* FORCE_RELEASE */ ||
                        pkt->type == 20 /* TAP2 */ ||
                        pkt->type == 21 /* DOUBLETAP2 */ ||
                        pkt->type == ICCOA_UDP_TYPE_RELEASE_ALL);   /* -101 */
    if (is_terminal) {
        if (sess->touch_dual || sess->touch_down) {
            bool use_last = (pkt->type == ICCOA_UDP_TYPE_RELEASE_ALL ||
                             sess->touch_dual ||
                             (pkt->rel_x == 0 && pkt->rel_y == 0));
            sess_release_all_touches(sess, vx, vy, use_last);
        } else if (pkt->type == ICCOA_UDP_TYPE_TAP) {
            /* Isolated TAP with no preceding PRESS: synthesize DOWN + UP */
            uibc_send_touch_1(sess, UIBC_ACTION_DOWN, vx, vy);
            uibc_send_touch_1(sess, UIBC_ACTION_UP,   vx, vy);
        }
        return;
    }

    switch (pkt->type) {
        case ICCOA_UDP_TYPE_PRESS:
            if (sess->touch_dual || sess->touch_down) {
                sess_release_all_touches(sess, 0, 0, true);
            }
            sess->touch_down = true;
            sess->touch_dual = false;
            sess->last_x0 = vx;
            sess->last_y0 = vy;
            uibc_send_touch_1(sess, UIBC_ACTION_DOWN, vx, vy);
            break;

        case ICCOA_UDP_TYPE_DRAG:
        case ICCOA_UDP_TYPE_FLICK:
            if (!sess->touch_down) {
                sess->touch_down = true;
                uibc_send_touch_1(sess, UIBC_ACTION_DOWN, vx, vy);
            }
            if (sess->touch_dual) {
                uibc_send_touch_2(sess, UIBC_ACTION_POINTER_UP,
                                  sess->last_x0, sess->last_y0,
                                  sess->last_x1, sess->last_y1);
                sess->touch_dual = false;
                iccoa_vehicle_reset_raw2_track();
            }
            sess->last_x0 = vx;
            sess->last_y0 = vy;
            uibc_send_touch_1(sess, UIBC_ACTION_MOVE, vx, vy);
            break;

        case ICCOA_UDP_TYPE_RAW2: {
            int cw = (sess->canvas_w > 0) ? sess->canvas_w : ICCOA_CENTER_WIN_W;
            int ch = (sess->canvas_h > 0) ? sess->canvas_h : ICCOA_CENTER_WIN_H;
            int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
            iccoa_vehicle_expand_raw2(pkt->rel_x, pkt->rel_y, pkt->p1, pkt->p2,
                                      cw, ch, ICCOA_VEHICLE_RAW2_DIST_SCALE,
                                      &cx0, &cy0, &cx1, &cy1);
            int vx0 = 0, vy0 = 0, vx1 = 0, vy1 = 0;
            map_canvas_to_video(sess, cx0, cy0, &vx0, &vy0);
            map_canvas_to_video(sess, cx1, cy1, &vx1, &vy1);

            if (!sess->touch_dual) {
                if (!sess->touch_down) {
                    sess->touch_down = true;
                    uibc_send_touch_1(sess, UIBC_ACTION_DOWN, vx0, vy0);
                }
                sess->touch_dual = true;
                uibc_send_touch_2(sess, UIBC_ACTION_POINTER_DOWN, vx0, vy0, vx1, vy1);
            } else {
                uibc_send_touch_2(sess, UIBC_ACTION_MOVE, vx0, vy0, vx1, vy1);
            }
            sess->last_x0 = vx0;
            sess->last_y0 = vy0;
            sess->last_x1 = vx1;
            sess->last_y1 = vy1;
            break;
        }

        default:
            break;
    }
}

/* ============================================================================
 * 13. Mux Callbacks (Dynamic Port Routing — ZERO Hardcoded Channel IDs!)
 * ============================================================================ */

static void sess_drain_ucar_stream(iccoa_session_t *s, int32_t port,
                                   ucar_stream_acc_t *acc,
                                   void (*handler)(iccoa_session_t *, const uint8_t *, size_t)) {
    while (acc->len >= ICCOA_UCAR_HEADER_SIZE) {
        uint32_t total_len = iccoa_rd_be32(acc->buf);
        if (total_len < ICCOA_UCAR_HEADER_SIZE || total_len > ICCOA_UCAR_MAX_MSG_LEN) {
            ICCOA_LOGE(TAG, "Invalid UCar total_len=%u on port=%d -> resetting stream accumulator",
                       (unsigned)total_len, (int)port);
            acc->len = 0;
            break;
        }
        if (acc->len < total_len) {
            break;
        }
        handler(s, acc->buf, total_len);
        size_t rem = acc->len - total_len;
        if (rem > 0) {
            memmove(acc->buf, acc->buf + total_len, rem);
        }
        acc->len = rem;
    }
}

static void sess_request_auth_rtp_once(iccoa_session_t *s) {
    if (!s || !s->bus || s->requested_auth_rtp) return;
    if (iccoa_chan_bus_get_mode(s->bus) != ICCOA_XPORT_USB_AOA) {
        /* Wireless WIFI_DIRECT has zero Ch1 CreateSocket: AUTH(57209) & RTP(15550) are native listeners */
        s->requested_auth_rtp = true;
        return;
    }
    s->requested_auth_rtp = true;
    bool need_auth = (!s->auth.confirmed &&
                      iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_AUTH) == 0u);
    bool need_rtp  = (iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_RTP) == 0u);
    /* STRICT S26U ORDER: AUTH(57209) MUST precede RTP(15550) so phone LK6/d.a barrier
     * unlocks with 57209 ready before CarAuthClient dials 127.0.0.1:57209! */
    if (need_auth) {
        (void)iccoa_chan_bus_request_channel(s->bus, ICCOA_PORT_AUTH, ICCOA_MUX_MSG_TYPE_UCAR);
    }
    if (need_rtp) {
        (void)iccoa_chan_bus_request_channel(s->bus, ICCOA_PORT_RTP, ICCOA_MUX_MSG_TYPE_RAW);
    }
    if (need_auth || need_rtp) {
        ICCOA_LOGI(TAG, "Requested dynamic channels from phone (auth=%d rtp=%d)",
                   need_auth ? 1 : 0, need_rtp ? 1 : 0);
    }
}

static void sess_try_activate_deferred_channels(iccoa_session_t *s) {
    if (!s || !s->bus || !s->auth.confirmed) {
        return;
    }
    if (iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_CONTROL) == 0u) {
        return;
    }
    if (s->deferred_armed) {
        int extra = iccoa_chan_bus_activate_all_deferred(s->bus);
        if (extra > 0) {
            ICCOA_LOGI(TAG, "Activated %d late deferred channel(s) (stage=%d)",
                       extra, s->wfd_profile_stage);
        }
        return;
    }
    if (s->rtsp_activate_delay_ms == 0u) {
        s->deferred_arm_pending = false;
        s->deferred_armed       = true;
        iccoa_chan_bus_set_control_ready(s->bus, true);
        int activated = iccoa_chan_bus_activate_all_deferred(s->bus);
        if (activated > 0) {
            ICCOA_LOGI(TAG, "Activated %d deferred channel(s) after AUTH + CONTROL(57219) (delay=0ms, stage=%d)",
                       activated, s->wfd_profile_stage);
        }
        return;
    }
    if (!s->deferred_arm_pending) {
        s->deferred_ready_ms    = iccoa_monotonic_ms();
        s->deferred_arm_pending = true;
        ICCOA_LOGI(TAG, "AUTH+CONTROL ready -> settling %ums before activating deferred RTSP(7236)/UIBC(4321) (stage=%d)",
                   (unsigned)s->rtsp_activate_delay_ms, s->wfd_profile_stage);
    }
}

static void sess_release_local_subsystems(iccoa_session_t *sess);
static void sess_reset_protocol_state(iccoa_session_t *sess, iccoa_xport_mode_t mode);

static void on_bus_peer_connected(void *user, const char *peer_ip) {
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s || !peer_ip) return;

    sess_lock(&s->lock);
    bool was_active_session = s->has_session_key || s->rtsp_m6_sent ||
                              s->rtsp_playing || s->video_claimed ||
                              (s->state >= ICCOA_SESS_AUTHENTICATED);
    sess_unlock(&s->lock);

    if (was_active_session) {
        ICCOA_LOGI(TAG, "Fast wireless reconnect on AUTH(57209) from %s -> resetting prior active session state",
                   peer_ip);
        sess_release_local_subsystems(s);
        sess_reset_protocol_state(s, ICCOA_XPORT_WIFI_DIRECT);
    } else {
        /* Pre-AUTH retry (e.g., QUICK -> NEED_NORMAL -> immediate NORMAL): drop stale auth bytes, keep PIN */
        sess_lock(&s->lock);
        s->acc_auth.len = 0u;
        s->disconnected_by_peer = false;
        s->ctrl_disconnect_sent = false;
        s->alive = true;
        sess_unlock(&s->lock);
        iccoa_auth_session_reset(&s->auth);
    }

    sess_lock(&s->lock);
    s->peer_connected       = true;
    s->stats.peer_connected = true;
    s->peer_gen++;
    s->stats.peer_connects  = s->peer_gen;
    snprintf(s->peer_ip, sizeof(s->peer_ip), "%s", peer_ip);
    snprintf(s->stats.peer_ip, sizeof(s->stats.peer_ip), "%s", peer_ip);
    if (!s->rtsp_pres_url_from_peer && peer_ip[0] != '\0') {
        snprintf(s->rtsp_pres_url, sizeof(s->rtsp_pres_url), "rtsp://%s/wfd1.0/streamid=0", peer_ip);
    }
    uint64_t gen = s->peer_gen;
    iccoa_session_peer_cb_t cb = s->on_peer_connected;
    void *cb_user = s->peer_cb_user;
    sess_unlock(&s->lock);
    ICCOA_LOGI(TAG, "Wireless peer connected on AUTH(57209): peer_ip=%s gen=%llu",
               peer_ip, (unsigned long long)gen);
    if (cb) {
        cb(cb_user, peer_ip);
    }
}

static void on_mux_channel_deferred(void *user, int32_t port, uint8_t msg_type) {
    (void)msg_type;
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s) return;

    ICCOA_LOGI(TAG, "Logical channel deferred (peer SERVER pre-AUTH/settling): port=%d -> holding CLIENT(2) reply",
               (int)port);

    if (s->state == ICCOA_SESS_IDLE) {
        s->state       = ICCOA_SESS_MUX_READY;
        s->stats.state = s->state;
    }

    if (port == ICCOA_PORT_RTSP || port == ICCOA_PORT_UIBC) {
        sess_request_auth_rtp_once(s);
    }
}

static void on_mux_channel_open(void *user, int32_t port, uint32_t channel_id, uint8_t msg_type) {
    (void)msg_type;
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s) return;

    ICCOA_LOGI(TAG, "Logical channel open: port=%d <-> dynamic ch=%u", (int)port, (unsigned)channel_id);

    if (s->state == ICCOA_SESS_IDLE) {
        s->state       = ICCOA_SESS_MUX_READY;
        s->stats.state = s->state;
    }

    /* Per Samsung S25U/S26U observed sequence: once phone opens RTSP(7236) or UIBC(4321),
     * car proactively requests AUTH(57209) & RTP(15550) via Ch1 (peer assigns dynamic ch_id!).
     * P0-2 (vivo/iQOO OriginOS 6 compat): if phone opens CONTROL(57219)/MEDIA(57229)/SENSOR(57239)
     * before AUTH(57209) is established and without pre-announcing 7236/4321, trigger
     * AUTH(57209)->RTP(15550) immediately so car & phone never deadlock. */
    if (port == ICCOA_PORT_RTSP || port == ICCOA_PORT_UIBC) {
        sess_request_auth_rtp_once(s);
    } else if (port != ICCOA_PORT_AUTH && port != ICCOA_PORT_RTP &&
               !s->requested_auth_rtp && !s->auth.confirmed &&
               s->bus && iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_USB_AOA &&
               iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_AUTH) == 0u) {
        ICCOA_LOGI(TAG, "Peer opened non-WFD port=%d before AUTH/RTSP -> proactively requesting AUTH(57209) & RTP(15550)",
                   (int)port);
        sess_request_auth_rtp_once(s);
    }

    /* P1 FIX (v1.2): Once AUTH is confirmed AND CONTROL(57219) is bound (phone LY6/e.a()
     * has bound 57219/7236/4321), immediately activate deferred 7236(RTSP) & 4321(UIBC)! */
    if (port == ICCOA_PORT_CONTROL) {
        sess_try_activate_deferred_channels(s);
    } else if (port == ICCOA_PORT_CERT) {
        /* vivo / iQOO OriginOS 6 opens CERT(57249) with a 10.0s CountDownLatch waiting for
         * encrypted UCarProto.CarCertificate; push immediately so CarVerifier succeeds! */
        sess_try_send_car_cert(s);
    }
}

static void on_mux_channel_close(void *user, int32_t port, uint32_t channel_id) {
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s) return;
    ICCOA_LOGI(TAG, "Logical channel closed: port=%d (ch=%u)", (int)port, (unsigned)channel_id);
    /* In WIFI_DIRECT pre-AUTH (e.g. QUICK -> NEED_NORMAL), AUTH(57209) closes while listener stays up.
     * Clear peer_connected & acc_auth so standby/reconnect stays clean until NORMAL arrives. */
    if (port == ICCOA_PORT_AUTH && s->bus &&
        iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_WIFI_DIRECT &&
        iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_CONTROL) == 0u) {
        sess_lock(&s->lock);
        if (!s->has_session_key) {
            s->peer_connected       = false;
            s->stats.peer_connected = false;
            s->acc_auth.len         = 0u;
            if (s->state == ICCOA_SESS_MUX_READY) {
                s->state       = ICCOA_SESS_IDLE;
                s->stats.state = ICCOA_SESS_IDLE;
            }
        }
        sess_unlock(&s->lock);
    }
}

static void on_mux_channel_data(void *user, int32_t port, uint32_t channel_id,
                                const uint8_t *data, size_t len) {
    (void)channel_id;
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s || !data || len == 0) return;

    switch (port) {
        case ICCOA_PORT_AUTH:
            if (ucar_acc_append(&s->acc_auth, data, len) == ICCOA_OK) {
                sess_drain_ucar_stream(s, port, &s->acc_auth, sess_handle_auth_pkt);
            }
            break;

        case ICCOA_PORT_CONTROL:
            if (ucar_acc_append(&s->acc_ctrl, data, len) == ICCOA_OK) {
                sess_drain_ucar_stream(s, port, &s->acc_ctrl, sess_handle_control_pkt);
            }
            break;

        case ICCOA_PORT_MEDIA:
            if (ucar_acc_append(&s->acc_media, data, len) == ICCOA_OK) {
                sess_drain_ucar_stream(s, port, &s->acc_media, sess_handle_media_pkt);
            }
            break;

        case ICCOA_PORT_SENSOR:
            if (ucar_acc_append(&s->acc_sensor, data, len) == ICCOA_OK) {
                sess_drain_ucar_stream(s, port, &s->acc_sensor, sess_handle_sensor_pkt);
            }
            break;

        case ICCOA_PORT_CERT:
            if (ucar_acc_append(&s->acc_cert, data, len) == ICCOA_OK) {
                sess_drain_ucar_stream(s, port, &s->acc_cert, sess_handle_cert_pkt);
            }
            break;

        case ICCOA_PORT_RTSP:
            sess_feed_rtsp_bytes(s, data, len);
            break;

        case ICCOA_PORT_RTP: {
            uint64_t now_ms = iccoa_monotonic_ms();
            s->stats.rtp_chunks_rx++;
            sess_ensure_video_active(s, now_ms);
            (void)iccoa_mpegts_feed_rtp_tcp(&s->mpegts, data, len, now_ms);
            break;
        }

        case ICCOA_PORT_UIBC:
            /* Phone rarely sends UIBC downstream; ignore safely */
            break;

        default:
            ICCOA_LOGD(TAG, "Ignoring %u B on unused port=%d", (unsigned)len, (int)port);
            break;
    }
}

static void on_mux_disconnect(void *user, int reason_err) {
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s) return;
    if (reason_err == ICCOA_ERR_USB_UNPLUGGED) {
        ICCOA_LOGI(TAG, "Transport bus disconnected (reason=%s)", iccoa_err_str(reason_err));
    } else {
        ICCOA_LOGW(TAG, "Transport bus disconnected (reason=%s)", iccoa_err_str(reason_err));
    }
    bool is_usb = (iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_USB_AOA);
    sess_lock(&s->lock);
    s->stats.last_disconnect_reason = reason_err;
    if (reason_err == ICCOA_ERR_PROTO && is_usb) {
        s->stats.need_usb_soft_reset = true;
    }
    s->alive       = false;
    s->state       = ICCOA_SESS_CLOSED;
    s->stats.state = s->state;
    sess_unlock(&s->lock);
}

/* ============================================================================
 * 14. Public Session Control & Vehicle Event API
 * ============================================================================ */

int iccoa_session_send_day_night(iccoa_session_t *sess, bool is_night) {
    if (!sess || !sess->has_session_key) return ICCOA_ERR_PROTO;
    iccoa_pb_switch_day_night_t dn;
    dn.mode = is_night ? ICCOA_DAY_NIGHT_NIGHT : ICCOA_DAY_NIGHT_DAY;
    uint8_t pb[16];
    size_t pb_len = 0;
    int rc = iccoa_pb_encode_switch_day_night(&dn, pb, sizeof(pb), &pb_len);
    if (rc != ICCOA_OK) return rc;
    rc = sess_send_ucar_encrypted(sess, ICCOA_PORT_CONTROL,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_NOTIFY_SWITCH_DAY_OR_NIGHT,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                  0u, pb, pb_len);
    if (rc == ICCOA_OK) {
        sess->stats.day_night_tx++;
    }
    return rc;
}

int iccoa_session_send_foreground(iccoa_session_t *sess, bool foreground) {
    if (!sess || !sess->has_session_key) return ICCOA_ERR_PROTO;
    uint8_t pb[32];
    size_t pb_len = 0;
    uint16_t method = foreground ? ICCOA_CTRL_NOTIFY_CAR_TO_FOREGROUND
                                 : ICCOA_CTRL_NOTIFY_CAR_TO_BACKGROUND;
    if (foreground) {
        iccoa_pb_car_foreground_t fg;
        fg.timestamp = iccoa_time_ms();
        (void)iccoa_pb_encode_car_foreground(&fg, pb, sizeof(pb), &pb_len);
    } else {
        iccoa_pb_car_background_t bg;
        bg.timestamp = iccoa_time_ms();
        (void)iccoa_pb_encode_car_background(&bg, pb, sizeof(pb), &pb_len);
    }
    int rc = sess_send_ucar_encrypted(sess, ICCOA_PORT_CONTROL,
                                      ICCOA_CAT_CONTROL, method,
                                      ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                      0u, pb, pb_len);
    if (rc == ICCOA_OK) {
        sess->stats.fg_bg_tx++;
    }
    return rc;
}

int iccoa_session_send_custom_key(iccoa_session_t *sess, int32_t action, int32_t keycode) {
    if (!sess || !sess->has_session_key) return ICCOA_ERR_PROTO;
    iccoa_pb_custom_key_event_t ev;
    ev.action     = action;
    ev.keycode    = keycode;
    ev.meta_state = 0;
    ev.timestamp  = iccoa_time_ms();
    uint8_t pb[64];
    size_t pb_len = 0;
    int rc = iccoa_pb_encode_custom_key_event(&ev, pb, sizeof(pb), &pb_len);
    if (rc != ICCOA_OK) return rc;
    rc = sess_send_ucar_encrypted(sess, ICCOA_PORT_CONTROL,
                                  ICCOA_CAT_CONTROL, ICCOA_CTRL_CUSTOM_KEY_EVENT,
                                  ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                  0u, pb, pb_len);
    if (rc == ICCOA_OK) {
        sess->stats.custom_keys_tx++;
    }
    return rc;
}

void iccoa_session_on_vehicle_status(iccoa_session_t *sess, const iccoa_vehicle_status_t *st) {
    if (!sess || !st) return;

    sess_lock(&sess->lock);
    sess->veh_status           = *st;
    sess->has_veh_status       = true;
    if (st->active_conn >= 0) {
        sess->last_active_conn = st->active_conn;
    }
    sess->last_active_ent_conn = st->active_ent_conn;
    sess_unlock(&sess->lock);

    /* 0. v1.8 P0-1/P1-1/P1-2: Real-time vehicle DSI state sync to audio subsystem
     *    (live MUTE_USER activeConn==8 for L2 watchdog, Mode A/B/C HFP routing, MS_ENT refresh,
     *     and deferred post-call focus recovery once HFP {103,104,106,174} clears). */
    if ((st->active_conn >= 0 || st->active_ent_conn >= 0) && sess->audio) {
        if (st->active_conn >= 0) {
            iccoa_audio_set_user_muted(sess->audio, st->active_conn == 8);
        }
        iccoa_audio_on_vehicle_audio_state(sess->audio, st->active_conn, st->active_ent_conn);

        if (sess->deferred_bg_focus_release && !sess->foreground &&
            !sess_has_active_call_audio(sess) && sess_oem_media_took_focus(sess)) {
            sess->deferred_bg_focus_release = false;
            ICCOA_LOGI(TAG, "OEM media took focus (activeEntConn=%d) while nav occluded -> releasing ent=167 immediately",
                       st->active_ent_conn);
            iccoa_audio_focus_end(sess->audio);
            sess->bg_focus_released = true;
            sess->stats.bg_focus_released = true;
        }

        if (sess->pending_post_call_reacquire && !is_veh_hfp_busy_conn(st->active_conn)) {
            sess->pending_post_call_reacquire = false;
            sess->stats.pending_post_call_reacquire = false;
            if (sess->video_claimed && !sess->bg_focus_released && !sess->carplay_yielded) {
                iccoa_audio_stats_t ast;
                iccoa_audio_get_stats(sess->audio, &ast);
                if (st->active_conn == ast.active_conn && ast.focus_want && ast.focus_held) {
                    ICCOA_LOGI(TAG, "Vehicle HFP exited (activeConn=%d) -> DSI auto-restored focus cleanly",
                               st->active_conn);
                } else if (!ast.focus_want || !ast.focus_held ||
                           (st->active_ent_conn >= 0 && st->active_ent_conn != ast.active_conn)) {
                    ICCOA_LOGI(TAG, "Vehicle HFP exited (activeConn=%d ent=%d) -> executing deferred focus reacquire",
                               st->active_conn, st->active_ent_conn);
                    iccoa_audio_focus_reacquire(sess->audio, sess->last_active_ent_conn);
                }
            }
        }
    }

    /* 1. Day/Night mode sync (effectiveNight -> NotifySwitchDayOrNight(15)) */
    if (st->effective_night >= 0 && st->effective_night != sess->last_night_mode) {
        sess->last_night_mode = st->effective_night;
        sess->cfg.day_night_mode = st->effective_night ? ICCOA_DAY_NIGHT_NIGHT : ICCOA_DAY_NIGHT_DAY;
        if (sess->has_session_key) {
            (void)iccoa_session_send_day_night(sess, st->effective_night != 0);
        }
    }

    /* 2. Update independent vehicle occlusion state (NEVER clobbers view_occluded!) */
    bool prev_veh_poff  = sess->veh_power_off;
    sess->oem_override  = (st->oem_override != 0);
    sess->veh_power_off = (st->power_off != 0);
    sess->veh_occluded  = (st->reverse_gear != 0) || (st->oem_override != 0) || (st->power_off != 0);
    sess->stats.veh_occluded = sess->veh_occluded;
    if (sess->veh_power_off) {
        sess->l2_reconnecting = false;
        if (sess->cluster_shm) {
            iccoa_cluster_shm_release(sess->cluster_shm);
            sess->stats.cluster_shm_active = false;
        }
    } else if (prev_veh_poff) {
        sess->last_cluster_act_try_ms = 0u;
    }

    /* 3. Real CarPlay / HiCar symmetric interlock yield & automatic recovery (P1-3 + v2.0 FIX) */
    bool cp_active = (st->carplay_active != 0) || sess_external_should_yield(sess, NULL);
    if (cp_active) {
        if (!sess->carplay_yielded) {
            sess_enter_carplay_yield(sess);
        }
        return;
    } else if (sess->carplay_yielded && !sess->power_off && !sess->veh_power_off) {
        sess_leave_carplay_yield(sess, iccoa_monotonic_ms());
    }

    /* 4. Evaluate unified foreground/background state machine */
    sess_sync_foreground(sess);
}

void iccoa_session_on_view_rect(iccoa_session_t *sess, int view_state, int x, int y, int w, int h) {
    (void)x; (void)y;
    if (!sess) return;
    /* v2.0.3 P0 FIX (#256): In standby before real video projection is claimed, ONLY record
     * valid canvas dimensions; never arm 800ms debounce, flip view_occluded, spam logs,
     * or invoke sess_sync_foreground() (prevents stealing BT audio conn=21 -> conn=167!). */
    sess_lock(&sess->lock);
    bool claimed = sess->video_claimed;
    if (!claimed) {
        if (view_state != ICCOA_VIEW_HIDDEN_OCCLUDED && w >= 200 && h >= 120) {
            sess->canvas_w = w;
            sess->canvas_h = h;
        }
        sess_unlock(&sess->lock);
        return;
    }
    sess_unlock(&sess->lock);

    uint64_t now_ms = iccoa_monotonic_ms();
    if (view_state == ICCOA_VIEW_HIDDEN_OCCLUDED) {
        /* P0-1 FIX (4s cold-start window switch grace period):
         * CarlifeNativeHost needs 150..600ms to enter [16,59]; ignore early VIEW_RECT(0)
         * before the first visible rect arrives so S26U doesn't call pauseDisplay()! */
        if (sess->video_claimed && !sess->ever_saw_visible_rect &&
            now_ms >= sess->video_armed_ms &&
            (now_ms - sess->video_armed_ms) < (uint64_t)sess->view_grace_ms) {
            ICCOA_LOGI(TAG, "Ignoring VIEW_RECT(0) during %ums cold-start window-switch grace period (%llums elapsed)",
                       (unsigned)sess->view_grace_ms,
                       (unsigned long long)(now_ms - sess->video_armed_ms));
            return;
        }
        /* Always release active touches immediately so fingers never stick on HMI popups */
        sess_release_all_touches(sess, 0, 0, true);

        /* v1.5 P1 FIX: Under NATIVE59, debounce transient VIEW_RECT(0) for 800ms before
         * sending Background or releasing audio focus (eliminates 600~780ms focus storms!).
         * P2 FIX: Protect cross-thread view_hide_pending/view_hide_pending_ms with sess->lock
         * (prevents ARMv7 weak-memory reordering between UDP thread and main tick thread). */
        if (sess_nvdec_is_native59(sess) && sess->view_hide_debounce_ms > 0u) {
            bool armed_now = false;
            sess_lock(&sess->lock);
            if (!sess->view_occluded && !sess->view_hide_pending) {
                sess->view_hide_pending_ms    = now_ms;
                sess->view_hide_pending       = true;
                sess->stats.view_hide_pending = true;
                armed_now = true;
            }
            sess_unlock(&sess->lock);
            if (armed_now) {
                ICCOA_LOGD(TAG, "VIEW_RECT(0) in native59 -> debouncing %ums before Background/audio release",
                           (unsigned)sess->view_hide_debounce_ms);
            }
            return;
        }
        sess_lock(&sess->lock);
        sess->view_hide_pending       = false;
        sess->view_hide_pending_ms    = 0u;
        sess->stats.view_hide_pending = false;
        sess->view_occluded           = true;
        sess_unlock(&sess->lock);
        sess_sync_foreground(sess);
    } else {
        if (w >= 200 && h >= 120) {
            sess->canvas_w = w;
            sess->canvas_h = h;
        }
        bool was_pending = false;
        uint64_t held_ms = 0u;
        sess_lock(&sess->lock);
        if (sess->view_hide_pending) {
            held_ms = (now_ms >= sess->view_hide_pending_ms) ? (now_ms - sess->view_hide_pending_ms) : 0u;
            sess->view_hide_pending       = false;
            sess->view_hide_pending_ms    = 0u;
            sess->stats.view_hide_pending = false;
            was_pending = true;
        }
        sess->ever_saw_visible_rect = true;
        sess->view_occluded         = false;
        sess_unlock(&sess->lock);
        if (was_pending) {
            ICCOA_LOGI(TAG, "Transient VIEW_RECT(0) cancelled after %llums on visible %dx%d (zero audio focus thrash)",
                       (unsigned long long)held_ms, w, h);
        }
        sess_sync_foreground(sess);
    }
}

void iccoa_session_on_power(iccoa_session_t *sess, bool power_off, int reason, int raw_state) {
    (void)reason; (void)raw_state;
    if (!sess) return;
    sess->power_off = power_off;
    if (power_off) {
        sess->l2_reconnecting = false;
        if (sess->cluster_shm) {
            iccoa_cluster_shm_release(sess->cluster_shm);
            sess->stats.cluster_shm_active = false;
        }
        sess_release_all_touches(sess, 0, 0, true);
        sess_deactivate_video_flags(sess, false /* remove all flags on power off */);
        sess_sync_foreground(sess);
    } else {
        sess->last_cluster_act_try_ms = 0u;
        sess_sync_foreground(sess);
    }
}

static bool is_debounced_media_key(int keycode) {
    return keycode == ICCOA_KEYCODE_MEDIA_NEXT
        || keycode == ICCOA_KEYCODE_MEDIA_PREVIOUS
        || keycode == ICCOA_KEYCODE_MEDIA_PLAY_PAUSE
        || keycode == ICCOA_KEYCODE_MEDIA_PLAY
        || keycode == ICCOA_KEYCODE_MEDIA_PAUSE;
}

static bool keycode_uses_ctrl12(int keycode) {
    return (keycode >= 8100)
        || (keycode == ICCOA_KEYCODE_MEDIA_NEXT)
        || (keycode == ICCOA_KEYCODE_MEDIA_PREVIOUS)
        || (keycode == ICCOA_KEYCODE_MEDIA_PLAY)
        || (keycode == ICCOA_KEYCODE_MEDIA_PAUSE)
        || (keycode == ICCOA_KEYCODE_MEDIA_PLAY_PAUSE)
        || (keycode == ICCOA_KEYCODE_CALL)
        || (keycode == ICCOA_KEYCODE_ENDCALL)
        || (keycode == ICCOA_KEYCODE_BACK);
}

void iccoa_session_on_key_event(iccoa_session_t *sess, int action, int keycode, int source,
                                int press_ms, int raw_state) {
    (void)press_ms; (void)raw_state;
    if (!sess) return;
    if (!sess->alive || sess->carplay_yielded) {
        ICCOA_LOGI(TAG, "[KEY] dropped key=%d action=%d src=%d alive=%d cp_yield=%d",
                   keycode, action, source, sess->alive ? 1 : 0, sess->carplay_yielded ? 1 : 0);
        return;
    }

    int32_t eff_kc = keycode;
    bool debounced_media = is_debounced_media_key(keycode);
    uint64_t now_ms = iccoa_monotonic_ms();

    /* Guard against HMI rapid double-fire (e.g. 7ms duplicate DOWN+UP pairs) while keeping
     * normal steering-wheel repeat cadence (>=200ms) 100% responsive. */
    if (debounced_media) {
        if (action == ICCOA_KEY_ACTION_DOWN || action == ICCOA_KEY_ACTION_CLICK) {
            if (sess->last_media_key_down_ms != 0u &&
                keycode == sess->last_media_key_raw &&
                now_ms >= sess->last_media_key_down_ms &&
                (now_ms - sess->last_media_key_down_ms) < ICCOA_KEY_DEBOUNCE_MS) {
                if (action == ICCOA_KEY_ACTION_DOWN) {
                    sess->suppress_media_key_up = true;
                }
                ICCOA_LOGI(TAG, "[KEY] debounced dup key=%d action=%d src=%d gap=%llums",
                           keycode, action, source,
                           (unsigned long long)(now_ms - sess->last_media_key_down_ms));
                return;
            }
            sess->last_media_key_down_ms = now_ms;
            sess->last_media_key_raw     = keycode;
            sess->suppress_media_key_up  = false;
        } else if (action == ICCOA_KEY_ACTION_UP &&
                   sess->suppress_media_key_up &&
                   keycode == sess->last_media_key_raw) {
            sess->suppress_media_key_up = false;
            ICCOA_LOGD(TAG, "[KEY] debounced paired UP key=%d src=%d", keycode, source);
            return;
        }
    }

    /* Official UCarCommon.KeyCodeType has PLAY(126)/PAUSE(127) rather than 85(PLAY_PAUSE).
     * Map 85 -> 127/126 using live music_playing state, keeping DOWN and UP paired. */
    if (keycode == ICCOA_KEYCODE_MEDIA_PLAY_PAUSE) {
        if (action == ICCOA_KEY_ACTION_UP && sess->active_play_pause_eff != 0) {
            eff_kc = sess->active_play_pause_eff;
            sess->active_play_pause_eff = 0;
        } else {
            eff_kc = sess->music_playing ? ICCOA_KEYCODE_MEDIA_PAUSE : ICCOA_KEYCODE_MEDIA_PLAY;
            if (action == ICCOA_KEY_ACTION_DOWN) {
                sess->active_play_pause_eff = eff_kc;
            }
        }
    }

    if (debounced_media && action != ICCOA_KEY_ACTION_UP) {
        sess->last_media_key_eff = eff_kc;
    }

    /* Official ICCOA SDK (UCarAdapter.sendKeyEvent -> ControlManager.sendKeyEventToPhone):
     * Media (87 NEXT / 88 PREV / 126 PLAY / 127 PAUSE), Call (5/6), Back (4), and custom keys
     * (>=8100, e.g. 0x1FAB VR_START) MUST travel on encrypted CONTROL(12) CUSTOM_KEY_EVENT.
     * Sending 87 over UIBC JSON type=2 is silently dropped by vivo/iQOO OriginOS 6. */
    if (keycode_uses_ctrl12(keycode)) {
        int rc = ICCOA_OK;
        if (action == ICCOA_KEY_ACTION_CLICK) {
            rc = iccoa_session_send_custom_key(sess, ICCOA_KEY_ACTION_DOWN, eff_kc);
            int rc_up = iccoa_session_send_custom_key(sess, ICCOA_KEY_ACTION_UP, eff_kc);
            if (rc == ICCOA_OK) rc = rc_up;
        } else {
            rc = iccoa_session_send_custom_key(sess, action, eff_kc);
        }
        ICCOA_LOGI(TAG, "[KEY] tx key=%d(raw=%d) action=%d src=%d via=CTRL12 rc=%d",
                   (int)eff_kc, keycode, action, source, rc);
        return;
    }

    /* Fallback for remaining Android DPAD/nav keys -> UIBC JSON type=2 */
    if (action == ICCOA_KEY_ACTION_CLICK) {
        uibc_send_key(sess, ICCOA_KEY_ACTION_DOWN, (int)eff_kc);
        uibc_send_key(sess, ICCOA_KEY_ACTION_UP, (int)eff_kc);
    } else {
        uibc_send_key(sess, action, (int)eff_kc);
    }
    ICCOA_LOGI(TAG, "[KEY] tx key=%d action=%d src=%d via=UIBC", (int)eff_kc, action, source);
}

/* ============================================================================
 * 15. Lifecycle, Event Poll, Tick, Hot-Switch & Clean Disconnect
 * ============================================================================ */

static iccoa_session_t *sess_alloc_common(const iccoa_session_options_t *opts,
                                          iccoa_xport_mode_t mode) {
    if (!opts || !opts->crypto) {
        return NULL;
    }

    iccoa_session_t *s = (iccoa_session_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;

    if (opts->cfg) {
        s->cfg = *opts->cfg;
    } else {
        iccoa_config_init_defaults(&s->cfg);
    }
    /* Hard guardrail: Tegra K1 is H.264-only */
    s->cfg.support_hevc = false;
    if (s->cfg.work_modes == 0u) {
        s->cfg.work_modes = ICCOA_WORK_MODE_NORMAL_CAST;
    }

    s->crypto               = opts->crypto;
    s->nvdec                = opts->nvdec;
    s->audio                = opts->audio;
    s->vehicle              = opts->vehicle;
    s->cluster_shm          = opts->cluster_shm;
    s->wifi_ap              = opts->wifi_ap;
    s->probed_vid           = opts->probed_vid;
    s->on_peer_connected    = opts->on_peer_connected;
    s->peer_cb_user         = opts->peer_cb_user;
    s->disable_bridge_flags = opts->disable_bridge_flags;
    s->heartbeat_ms           = (opts->heartbeat_ms > 0) ? opts->heartbeat_ms : ICCOA_HEARTBEAT_INTERVAL_MS;
    s->auth_fallback_delay_ms = (opts->auth_fallback_delay_ms > 0u) ? opts->auth_fallback_delay_ms : ICCOA_SESS_AUTH_FALLBACK_MS;
    s->view_grace_ms          = (opts->view_grace_ms > 0u) ? opts->view_grace_ms : ICCOA_VIEW_COLD_GRACE_MS;
    s->view_hide_debounce_ms  = (opts->view_hide_debounce_ms > 0u) ? opts->view_hide_debounce_ms : ICCOA_VIEW_HIDE_DEBOUNCE_MS;
    s->rtsp_activate_delay_ms = opts->rtsp_activate_delay_ms;
    s->wfd_disable_audio      = opts->wfd_disable_audio;
    s->wfd_omit_car_mode      = opts->wfd_omit_car_mode;
    s->wfd_force_tcp_rtp      = opts->wfd_force_tcp_rtp;
    s->wifi_prefer_rtp_tcp    = opts->wifi_prefer_rtp_tcp;
    s->wifi_freq_mhz          = opts->wifi_freq_mhz;
    s->wfd_profile_stage      = opts->wfd_profile_stage;
    /* Wired USB AOA strictly uses RTP/AVP/TCP (100% zero regression);
     * Wireless WIFI_DIRECT uses RTP/AVP/TCP on 2.4GHz (wifi_prefer_rtp_tcp=true, zero video loss)
     * and RTP/AVP/UDP on 5GHz (wifi_prefer_rtp_tcp=false, automatic RTSP 461 TCP fallback). */
    s->rtsp_use_udp_rtp       = (mode == ICCOA_XPORT_WIFI_DIRECT) &&
                                !opts->wfd_force_tcp_rtp &&
                                !opts->wifi_prefer_rtp_tcp;
    s->foreground             = true;
    s->stats.foreground       = true;
    s->stats.xport_mode       = mode;
    s->alive                  = true;
    s->last_night_mode        = -1;
    s->last_active_conn       = -1;
    s->last_active_ent_conn   = -1;
    s->canvas_w               = ICCOA_CENTER_WIN_W;
    s->canvas_h               = ICCOA_CENTER_WIN_H;

    snprintf(s->flag_native59_path, sizeof(s->flag_native59_path), "%s",
             opts->flag_native59_path ? opts->flag_native59_path : ICCOA_FLAG_NATIVE59_ENABLE);
    snprintf(s->flag_video_active_path, sizeof(s->flag_video_active_path), "%s",
             opts->flag_video_active_path ? opts->flag_video_active_path : ICCOA_FLAG_VIDEO_ACTIVE);
    snprintf(s->flag_intercept_path, sizeof(s->flag_intercept_path), "%s",
             opts->flag_intercept_path ? opts->flag_intercept_path : ICCOA_FLAG_INTERCEPT);
    snprintf(s->flag_require_hb_path, sizeof(s->flag_require_hb_path), "%s",
             opts->flag_require_hb_path ? opts->flag_require_hb_path : ICCOA_FLAG_REQUIRE_HB);
    snprintf(s->flag_quiet_path, sizeof(s->flag_quiet_path), "%s",
             opts->flag_quiet_path ? opts->flag_quiet_path : ICCOA_FLAG_QUIET);
    snprintf(s->flag_no_audio_watchdog_path, sizeof(s->flag_no_audio_watchdog_path), "%s",
             opts->flag_no_audio_watchdog_path ? opts->flag_no_audio_watchdog_path : ICCOA_FLAG_NO_AUDIO_WATCHDOG);
    snprintf(s->flag_no_bg_nav_audio_path, sizeof(s->flag_no_bg_nav_audio_path), "%s",
             "/tmp/iccoa_no_bg_nav_audio");
    snprintf(s->idr_req_path, sizeof(s->idr_req_path), "%s",
             opts->idr_req_path ? opts->idr_req_path : ICCOA_CLUSTER_IDR_REQ_PATH);
    snprintf(s->rtsp_pres_url, sizeof(s->rtsp_pres_url), "rtsp://127.0.0.1/wfd1.0/streamid=0");

    /* Snapshot initial /tmp/iccoa_idr_req baseline so stale pre-session file won't false-trigger */
    {
        struct stat ist;
        if (stat(s->idr_req_path, &ist) == 0) {
            s->last_idr_req_mtime = (int64_t)ist.st_mtime;
            FILE *ifp = fopen(s->idr_req_path, "rb");
            if (ifp) {
                size_t rn = fread(s->last_idr_req_val, 1, sizeof(s->last_idr_req_val) - 1u, ifp);
                fclose(ifp);
                s->last_idr_req_val[rn] = '\0';
            }
        }
        s->has_idr_req_baseline = true;
    }

    /* v1.6 P0-1 FIX: Always reset audio route back to primary MPL8/167 on every new session
     * (unless explicit CLI --audio-dev/--audio-conn or /tmp/iccoa_force_audio_dev override). */
    if (s->audio) {
        iccoa_audio_reset_primary_route(s->audio);
        iccoa_audio_silence_telemetry_t init_tel;
        iccoa_audio_get_silence_telemetry(s->audio, &init_tel);
        s->wd_last_non_zero_frames = init_tel.music_non_zero_frames;
    }

    sess_lock_init(&s->lock);

    s->rx_dec_cap = 65536u;
    s->rx_dec_buf = (uint8_t *)malloc(s->rx_dec_cap);
    if (!s->rx_dec_buf) {
        sess_lock_destroy(&s->lock);
        free(s);
        return NULL;
    }

    if (iccoa_auth_session_init(&s->auth, s->crypto, &s->cfg) != ICCOA_OK) {
        free(s->rx_dec_buf);
        sess_lock_destroy(&s->lock);
        free(s);
        return NULL;
    }
    if (opts->pin_override && opts->pin_override[0] != '\0') {
        iccoa_auth_session_set_pin(&s->auth, opts->pin_override);
    }

    iccoa_mpegts_config_t ts_cfg;
    memset(&ts_cfg, 0, sizeof(ts_cfg));
    ts_cfg.on_video_bytes      = on_ts_video_bytes;
    ts_cfg.on_video_flush_aud  = on_ts_video_flush_aud;
    ts_cfg.on_audio_adts_frame = on_ts_audio_adts;
    ts_cfg.on_audio_lpcm_pcm   = on_ts_audio_lpcm;
    ts_cfg.on_pmt_update       = on_ts_pmt_update;
    ts_cfg.on_video_loss       = on_ts_video_loss;
    ts_cfg.user                = s;
    ts_cfg.idle_flush_ms       = ICCOA_MPEGTS_DEFAULT_IDLE_MS;
    (void)iccoa_mpegts_init(&s->mpegts, &ts_cfg);

    uint64_t now = iccoa_monotonic_ms();
    s->created_ms        = now;
    s->last_hb_tx_ms     = now;
    s->last_sensor_tx_ms = now;
    return s;
}

static void sess_fill_bus_callbacks(iccoa_session_t *s, iccoa_chan_bus_callbacks_t *cbs) {
    memset(cbs, 0, sizeof(*cbs));
    cbs->on_channel_open     = on_mux_channel_open;
    cbs->on_channel_deferred = on_mux_channel_deferred;
    cbs->on_channel_close    = on_mux_channel_close;
    cbs->on_channel_data     = on_mux_channel_data;
    cbs->on_disconnect       = on_mux_disconnect;
    cbs->on_peer_connected   = on_bus_peer_connected;
    cbs->user                = s;
}

iccoa_session_t *iccoa_session_create(iccoa_transport_t transport,
                                      const iccoa_session_options_t *opts) {
    iccoa_session_t *s = sess_alloc_common(opts, ICCOA_XPORT_USB_AOA);
    if (!s) return NULL;

    iccoa_chan_bus_callbacks_t bus_cbs;
    sess_fill_bus_callbacks(s, &bus_cbs);

    uint32_t idle_ms = (opts->usb_idle_timeout_ms > 0) ? opts->usb_idle_timeout_ms : ICCOA_USB_IDLE_TIMEOUT_MS;
    s->bus = iccoa_chan_bus_create_usb(transport, &bus_cbs, idle_ms);
    if (!s->bus) {
        free(s->rx_dec_buf);
        sess_lock_destroy(&s->lock);
        free(s);
        return NULL;
    }
    iccoa_chan_bus_set_auth_gate(s->bus, true);
    return s;
}

iccoa_session_t *iccoa_session_create_wifi(const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                                           const iccoa_session_options_t *opts) {
    iccoa_session_t *s = sess_alloc_common(opts, ICCOA_XPORT_WIFI_DIRECT);
    if (!s) return NULL;

    iccoa_chan_bus_callbacks_t bus_cbs;
    sess_fill_bus_callbacks(s, &bus_cbs);

    uint32_t idle_ms = (opts->usb_idle_timeout_ms > 0) ? opts->usb_idle_timeout_ms : ICCOA_USB_IDLE_TIMEOUT_MS;
    s->bus = iccoa_chan_bus_create_wifi(wifi_cfg, &bus_cbs, idle_ms);
    if (!s->bus) {
        free(s->rx_dec_buf);
        sess_lock_destroy(&s->lock);
        free(s);
        return NULL;
    }
    iccoa_chan_bus_set_auth_gate(s->bus, true);
    return s;
}

void iccoa_session_set_pin(iccoa_session_t *sess, const char *pin) {
    if (!sess) return;
    sess_lock(&sess->lock);
    iccoa_auth_session_set_pin(&sess->auth, pin);
    sess_unlock(&sess->lock);
}

void iccoa_session_set_pin_override(iccoa_session_t *sess, const char *pin) {
    iccoa_session_set_pin(sess, pin);
}

void iccoa_session_set_alt_pin_override(iccoa_session_t *sess, const char *alt_pin) {
    if (!sess) return;
    sess_lock(&sess->lock);
    iccoa_auth_session_set_alt_pin(&sess->auth, alt_pin);
    sess_unlock(&sess->lock);
}

void iccoa_session_set_wifi_prefer_rtp_tcp(iccoa_session_t *sess, bool prefer_tcp) {
    if (!sess) return;
    sess_lock(&sess->lock);
    sess->wifi_prefer_rtp_tcp = prefer_tcp;
    if (!sess->rtsp_m3_done && !sess->rtsp_m6_sent && !sess->rtsp_playing &&
        sess->bus && iccoa_chan_bus_get_mode(sess->bus) == ICCOA_XPORT_WIFI_DIRECT) {
        sess->rtsp_use_udp_rtp = !sess->wfd_force_tcp_rtp && !sess->wifi_prefer_rtp_tcp;
    }
    sess_unlock(&sess->lock);
}

void iccoa_session_set_wifi_freq_mhz(iccoa_session_t *sess, uint32_t freq_mhz) {
    if (!sess) return;
    sess_lock(&sess->lock);
    sess->wifi_freq_mhz = freq_mhz;
    sess_unlock(&sess->lock);
}

static void sess_send_teardown_and_disconnect(iccoa_session_t *sess) {
    if (!sess || !sess->bus) return;
    if (sess->state == ICCOA_SESS_CLOSED || sess->state == ICCOA_SESS_DISCONNECTING) {
        return;
    }
    sess->state       = ICCOA_SESS_DISCONNECTING;
    sess->stats.state = sess->state;

    /* 1. Send RTSP TEARDOWN if RTSP was active and peer didn't already close */
    if (!sess->disconnected_by_peer &&
        iccoa_chan_bus_get_channel_for_port(sess->bus, ICCOA_PORT_RTSP) != 0u &&
        (sess->rtsp_m6_sent || sess->rtsp_playing)) {
        uint32_t cseq = ++sess->rtsp_cseq;
        char td[512];
        if (sess->rtsp_session_id[0] != '\0') {
            snprintf(td, sizeof(td),
                     "TEARDOWN %s RTSP/1.0\r\nCSeq: %u\r\nSession: %s\r\n\r\n",
                     sess->rtsp_pres_url, (unsigned)cseq, sess->rtsp_session_id);
        } else {
            snprintf(td, sizeof(td),
                     "TEARDOWN %s RTSP/1.0\r\nCSeq: %u\r\n\r\n",
                     sess->rtsp_pres_url, (unsigned)cseq);
        }
        (void)rtsp_send_text(sess, td);
    }

    /* 2. Send CONTROL Disconnect(23) (empty 0B body, SEND_SYNC) if authenticated */
    if (!sess->disconnected_by_peer && !sess->ctrl_disconnect_sent && sess->has_session_key &&
        iccoa_chan_bus_get_channel_for_port(sess->bus, ICCOA_PORT_CONTROL) != 0u) {
        (void)sess_send_ucar_encrypted(sess, ICCOA_PORT_CONTROL,
                                       ICCOA_CAT_CONTROL, ICCOA_CTRL_DISCONNECT,
                                       ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC,
                                       0u, NULL, 0u);
        sess->ctrl_disconnect_sent = true;
    }
}

static void sess_release_local_subsystems(iccoa_session_t *sess) {
    if (!sess) return;
    sess->call_signal_active        = false;
    sess->deferred_bg_focus_release = false;
    sess->stats.phone_call_active   = false;
    if (sess->audio) {
        iccoa_audio_mic_stop(sess->audio);
        iccoa_audio_set_call_session_active(sess->audio, false);
        iccoa_audio_set_phone_call_active(sess->audio, false);
        iccoa_audio_session_hfp_restore(sess->audio);
        iccoa_audio_flush(sess->audio);
        iccoa_audio_release_sync(sess->audio);
    }
    if (sess->vehicle) {
        (void)iccoa_hud_clear(sess->vehicle);
    }
    if (sess->cluster_shm) {
        if (sess->l2_reconnecting && !sess->carplay_yielded &&
            !sess->power_off && !sess->veh_power_off) {
            iccoa_cluster_shm_begin_reconnect(sess->cluster_shm, iccoa_monotonic_ms(),
                                              ICCOA_CLUSTER_RECONNECT_GRACE_MS);
            sess->stats.cluster_shm_active = iccoa_cluster_shm_is_active(sess->cluster_shm);
        } else {
            iccoa_cluster_shm_release(sess->cluster_shm);
            sess->stats.cluster_shm_active = false;
        }
    }
    sess_deactivate_video_flags(sess, false /* remove all bridge flags on session disconnect */);
}

void iccoa_session_disconnect(iccoa_session_t *sess) {
    if (!sess) return;

    sess_send_teardown_and_disconnect(sess);
    sess_release_local_subsystems(sess);

    sess->alive       = false;
    sess->state       = ICCOA_SESS_CLOSED;
    sess->stats.state = sess->state;
}

void iccoa_session_graceful_flush_disconnect(iccoa_session_t *sess, uint32_t flush_ms) {
    if (!sess) return;
    bool had_active_peer = sess->peer_connected || sess->has_session_key ||
                           sess->rtsp_m6_sent || sess->rtsp_playing;
    sess_send_teardown_and_disconnect(sess);

    if (had_active_peer && sess->bus) {
        uint32_t wait_ms = (flush_ms > 0u) ? flush_ms : ICCOA_CHAN_BUS_SWITCH_FLUSH_MS;
        uint64_t t_end   = iccoa_monotonic_ms() + (uint64_t)wait_ms;
        while (iccoa_monotonic_ms() < t_end) {
            uint64_t now = iccoa_monotonic_ms();
            uint32_t rem = (t_end > now) ? (uint32_t)(t_end - now) : 0u;
            uint32_t slice = (rem > 5u) ? 5u : rem;
            if (slice == 0u) break;
            int prc = iccoa_chan_bus_poll_once(sess->bus, slice);
            if (prc < 0) {
                iccoa_sleep_ms(slice);
            }
        }
    }
    iccoa_session_disconnect(sess);
}

static void sess_pre_switch_cb(void *user, iccoa_xport_mode_t old_mode, iccoa_xport_mode_t new_mode) {
    iccoa_session_t *s = (iccoa_session_t *)user;
    if (!s) return;
    ICCOA_LOGI(TAG, "Graceful transport switch %d -> %d: sending RTSP TEARDOWN + CONTROL Disconnect(23)",
               (int)old_mode, (int)new_mode);
    sess_send_teardown_and_disconnect(s);
}

static void sess_reset_protocol_state(iccoa_session_t *sess, iccoa_xport_mode_t mode) {
    if (!sess) return;
    sess_lock(&sess->lock);
    sess->has_session_key            = false;
    memset(sess->session_key, 0, sizeof(sess->session_key));
    sess->tx_seq                     = 0u;
    sess->detected_brand_id          = 0u;
    sess->disconnected_by_peer       = false;
    sess->ctrl_disconnect_sent       = false;
    sess->requested_auth_rtp         = false;
    sess->peer_connected             = false;
    sess->peer_ip[0]                 = '\0';
    sess->acc_auth.len               = 0u;
    sess->acc_ctrl.len               = 0u;
    sess->acc_media.len              = 0u;
    sess->acc_sensor.len             = 0u;
    sess->acc_cert.len               = 0u;
    sess->cert_sent                  = false;
    sess->rtsp_len                   = 0u;
    sess->rtsp_buf[0]                = '\0';
    sess->rtsp_cseq                  = 0u;
    sess->rtsp_m2_cseq               = 0u;
    sess->rtsp_m6_cseq               = 0u;
    sess->rtsp_m7_cseq               = 0u;
    memset(sess->rtsp_idr_cseqs, 0, sizeof(sess->rtsp_idr_cseqs));
    sess->rtsp_idr_cseq_idx          = 0u;
    sess->rtsp_session_id[0]         = '\0';
    sess->rtsp_pres_url_from_peer    = false;
    snprintf(sess->rtsp_pres_url, sizeof(sess->rtsp_pres_url), "rtsp://127.0.0.1/wfd1.0/streamid=0");
    sess->rtsp_m1_done               = false;
    sess->rtsp_m2_done               = false;
    sess->rtsp_m3_done               = false;
    sess->rtsp_m4_done               = false;
    sess->rtsp_m6_sent               = false;
    sess->rtsp_playing               = false;
    sess->uibc_encrypted             = false;
    sess->rtsp_m6_tcp_fallback_tried = false;
    sess->rtsp_m6_udp_fallback_tried = false;
    sess->rtsp_use_udp_rtp           = (mode == ICCOA_XPORT_WIFI_DIRECT) &&
                                       !sess->wfd_force_tcp_rtp &&
                                       !sess->wifi_prefer_rtp_tcp;
    sess->deferred_arm_pending       = false;
    sess->deferred_armed             = false;
    sess->deferred_ready_ms          = 0u;
    sess->first_video_rx_ms          = 0u;
    sess->initial_idr_sent           = false;
    sess->last_idr_req_ms            = 0u;
    sess->phone_in_bg                = false;
    sess->l2_reconnecting            = false;
    sess->last_cluster_act_try_ms    = 0u;
    sess->music_playing              = false;
    sess->has_seen_music_paused      = false;
    sess->music_resumed_from_pause   = false;
    sess->wd_state                   = SESS_WD_IDLE;
    sess->wd_silence_since_ms        = 0u;
    sess->wd_silence_start_aac_rx    = 0u;
    sess->wd_silence_start_music_in  = 0u;
    sess->wd_l1_pause_ms             = 0u;
    sess->wd_l1_play_ms              = 0u;
    sess->wd_l1_observe_since_ms     = 0u;
    sess->wd_l2_flush_start_ms       = 0u;
    sess->video_claimed              = false;
    sess->video_armed_ms             = 0u;
    sess->ever_saw_visible_rect      = false;
    sess->view_hide_pending          = false;
    sess->view_hide_pending_ms       = 0u;
    sess->last_media_dec_err_log_ms  = 0u;
    sess->carplay_yielded            = false;
    sess->was_streaming_before_yield = false;
    sess->foreground                 = true;
    sess->view_occluded              = false;
    sess->bg_focus_released          = false;
    sess->stats.bg_focus_released    = false;
    sess->deferred_bg_focus_release  = false;
    sess->call_signal_active         = false;
    sess->nav_active                 = false;
    sess->last_nav_diag_ms           = 0u;
    sess->last_nav_diag_len          = 0u;
    sess->last_nav_diag_icon_len     = 0u;
    sess->last_nav_diag_unk_mask     = 0u;
    sess->last_nav_diag_op[0]        = '\0';
    sess->pending_post_call_reacquire = false;
    sess->last_video_hb_ms           = 0u;
    sess->touch_down                 = false;
    sess->touch_dual                 = false;
    memset(sess->audio_meta, 0, sizeof(sess->audio_meta));
    sess->state                      = ICCOA_SESS_IDLE;
    sess->alive                      = true;
    sess->stats.state                = ICCOA_SESS_IDLE;
    sess->stats.auth_confirmed       = false;
    sess->stats.was_quick_reconnect  = false;
    sess->stats.negotiated_work_modes = 0;
    sess->stats.rtsp_playing         = false;
    sess->stats.rtsp_m6_ok           = false;
    sess->stats.rtsp_m6_403          = false;
    sess->stats.video_active         = false;
    sess->stats.foreground           = true;
    sess->stats.view_occluded        = false;
    sess->stats.view_hide_pending    = false;
    sess->stats.carplay_yielded      = false;
    sess->stats.phone_call_active    = false;
    sess->stats.pending_post_call_reacquire = false;
    sess->stats.mic_active           = false;
    sess->stats.clean_disconnect     = false;
    sess->stats.last_disconnect_reason = 0;
    sess->stats.need_usb_soft_reset  = false;
    sess->stats.music_playing        = false;
    sess->stats.detected_brand_id    = 0u;
    sess->stats.rtsp_udp_negotiated  = false;
    sess->stats.peer_connected       = false;
    sess->stats.peer_ip[0]           = '\0';
    sess->stats.uibc_encrypted       = false;
    sess->stats.uibc_video_w         = 0;
    sess->stats.uibc_video_h         = 0;
    sess->stats.xport_mode           = mode;
    sess_unlock(&sess->lock);

    iccoa_auth_session_reset(&sess->auth);
    iccoa_crypto_gcm_cache_clear();
    iccoa_mpegts_reset(&sess->mpegts);
    if (sess->bus) {
        iccoa_chan_bus_set_auth_gate(sess->bus, true);
    }
    if (sess->audio) {
        iccoa_audio_reset_primary_route(sess->audio);
        iccoa_audio_silence_telemetry_t init_tel;
        iccoa_audio_get_silence_telemetry(sess->audio, &init_tel);
        sess->wd_last_non_zero_frames = init_tel.music_non_zero_frames;
    }
    uint64_t now = iccoa_monotonic_ms();
    sess->created_ms        = now;
    sess->last_hb_tx_ms     = now;
    sess->last_sensor_tx_ms = now;
}

void iccoa_session_reset_wifi_peer(iccoa_session_t *sess) {
    if (!sess || !sess->bus) return;
    if (iccoa_chan_bus_get_mode(sess->bus) != ICCOA_XPORT_WIFI_DIRECT) {
        return;
    }
    sess_send_teardown_and_disconnect(sess);
    sess_release_local_subsystems(sess);
    iccoa_chan_bus_reset(sess->bus);
    sess_reset_protocol_state(sess, ICCOA_XPORT_WIFI_DIRECT);
}

int iccoa_session_switch_transport(iccoa_session_t *sess,
                                   iccoa_xport_mode_t new_mode,
                                   const iccoa_transport_t *usb_transport,
                                   const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                                   uint32_t flush_ms) {
    if (!sess || !sess->bus) return ICCOA_ERR_INVAL;

    int rc = iccoa_chan_bus_switch_mode(sess->bus, new_mode, usb_transport, wifi_cfg,
                                        sess_pre_switch_cb, sess,
                                        flush_ms > 0u ? flush_ms : ICCOA_CHAN_BUS_SWITCH_FLUSH_MS);
    if (rc != ICCOA_OK) {
        return rc;
    }

    sess_release_local_subsystems(sess);
    sess_reset_protocol_state(sess, new_mode);
    return ICCOA_OK;
}

void iccoa_session_destroy(iccoa_session_t *sess) {
    if (!sess) return;
    iccoa_session_disconnect(sess);
    iccoa_chan_bus_destroy(sess->bus);
    ucar_acc_free(&sess->acc_auth);
    ucar_acc_free(&sess->acc_ctrl);
    ucar_acc_free(&sess->acc_media);
    ucar_acc_free(&sess->acc_sensor);
    ucar_acc_free(&sess->acc_cert);
    free(sess->rx_dec_buf);
    iccoa_auth_session_reset(&sess->auth);
    iccoa_crypto_gcm_cache_clear();
    memset(sess->session_key, 0, sizeof(sess->session_key));
    sess_lock_destroy(&sess->lock);
    free(sess);
}

int iccoa_session_poll_once(iccoa_session_t *sess, uint32_t timeout_ms) {
    if (!sess || !sess->bus) return ICCOA_ERR_INVAL;
    if (!sess->alive) return ICCOA_ERR_IO;
    int rc = iccoa_chan_bus_poll_once(sess->bus, timeout_ms);
    if (rc < 0) {
        sess->alive = false;
    }
    return rc;
}

/* v1.6 P1: Two-stage (L1->L2) post-camera audio silence self-healing watchdog.
 *   - Escape hatch: /tmp/iccoa_no_audio_watchdog skips completely.
 *   - L1 (4.5s silence): CONTROL CUSTOM_KEY_EVENT(12) MEDIA_PAUSE(127) -> 250ms -> MEDIA_PLAY(126).
 *   - L2 (+3.5s persistent peak==0 && playing==1): CONTROL DISCONNECT(23) -> 50ms TX flush ->
 *     sst.need_usb_soft_reset = true (USB_AOA only; main thread issues reset_device(), max 2 consecutive / >=60s cooldown;
 *     consecutive failure counter resets immediately whenever peak > 0 returns!). */
static bool sess_no_audio_wd_disabled(iccoa_session_t *s, uint64_t now_ms, bool force_check) {
    if (!s || s->flag_no_audio_watchdog_path[0] == '\0') return false;
    if (force_check || s->wd_flag_check_ms == 0u ||
        now_ms < s->wd_flag_check_ms || (now_ms - s->wd_flag_check_ms) >= 250u) {
        s->wd_flag_disabled = sess_file_exists(s->flag_no_audio_watchdog_path);
        s->wd_flag_check_ms = now_ms;
    }
    return s->wd_flag_disabled;
}

static void sess_tick_audio_silence_watchdog(iccoa_session_t *s, uint64_t now_ms) {
    if (!s || !s->audio) return;

    /* Stage L2 TX flush completion: wait 50ms after CONTROL DISCONNECT(23) then close session */
    if (s->wd_state == SESS_WD_L2_FLUSHING) {
        if (now_ms >= s->wd_l2_flush_start_ms &&
            (now_ms - s->wd_l2_flush_start_ms) >= (uint64_t)ICCOA_AUDIO_WD_L2_TX_FLUSH_MS) {
            bool is_usb = (iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_USB_AOA);
            sess_lock(&s->lock);
            if (is_usb) {
                s->stats.need_usb_soft_reset = true;
            }
            s->state                     = ICCOA_SESS_CLOSED;
            s->stats.state               = s->state;
            s->alive                     = false;
            sess_unlock(&s->lock);
            ICCOA_LOGW(TAG, "Audio silence watchdog L2: %ums TX flush done -> closing session (%s)",
                       (unsigned)ICCOA_AUDIO_WD_L2_TX_FLUSH_MS,
                       is_usb ? "USB AOA soft reset" : "wireless reconnect");
        }
        return;
    }

    iccoa_audio_silence_telemetry_t tel;
    iccoa_audio_get_silence_telemetry(s->audio, &tel);

    /* Non-blocking L1 step 2: ALWAYS complete MEDIA_PLAY(126) 250ms after MEDIA_PAUSE(127)
     * (even if phone briefly emitted NotifyMusicInfo playing=0 in response to our PAUSE!) */
    if (s->wd_state == SESS_WD_L1_WAIT_PLAY) {
        if (s->carplay_yielded || !s->foreground || s->stats.phone_call_active ||
            tel.phone_call_active || sess_no_audio_wd_disabled(s, now_ms, true)) {
            s->wd_state = SESS_WD_IDLE;
            s->wd_silence_since_ms = 0u;
            return;
        }
        if (now_ms >= s->wd_l1_pause_ms &&
            (now_ms - s->wd_l1_pause_ms) >= (uint64_t)ICCOA_AUDIO_WD_L1_PAUSE_GAP_MS) {
            (void)iccoa_session_send_custom_key(s, 0 /* DOWN */, ICCOA_KEYCODE_MEDIA_PLAY);
            (void)iccoa_session_send_custom_key(s, 1 /* UP */,   ICCOA_KEYCODE_MEDIA_PLAY);
            sess_lock(&s->lock);
            s->stats.audio_wd_l1_triggers++;
            sess_unlock(&s->lock);
            ICCOA_LOGI(TAG, "Audio silence watchdog L1: MEDIA_PAUSE(127)->MEDIA_PLAY(126)");
            s->wd_state                = SESS_WD_L1_OBSERVE;
            s->wd_l1_play_ms           = now_ms;
            s->wd_l1_observe_since_ms  = s->music_playing ? now_ms : 0u;
            s->wd_last_non_zero_frames = tel.music_non_zero_frames;
        }
        return;
    }

    /* Any real non-zero music audio immediately clears silence timer & consecutive L2 failure count! */
    if (tel.recent_peak > 0 || tel.music_non_zero_frames > s->wd_last_non_zero_frames) {
        s->wd_last_non_zero_frames  = tel.music_non_zero_frames;
        s->music_resumed_from_pause = false;
        s->wd_silence_since_ms      = 0u;
        if (s->wd_state == SESS_WD_L1_OBSERVE) {
            ICCOA_LOGI(TAG, "Audio silence watchdog L1 recovered audio (peak=%d) -> resetting watchdog",
                       tel.recent_peak);
        }
        s->wd_state = SESS_WD_IDLE;
        if (tel.wd_l2_consecutive > 0u) {
            iccoa_audio_wd_reset_l2_failures(s->audio);
        }
        return;
    }

    /* Strict pre-condition gating (all must hold) */
    bool env_ok = s->rtsp_playing &&
                  s->foreground &&
                  !s->carplay_yielded &&
                  !s->stats.phone_call_active &&
                  !tel.phone_call_active &&
                  !s->stats.mic_active &&
                  !tel.mic_active &&
                  !tel.overlay_active &&
                  (tel.focus_held != 0) &&
                  (tel.muted == 0) &&
                  s->has_session_key &&
                  !sess_no_audio_wd_disabled(s, now_ms, false);
    if (!env_ok) {
        s->wd_silence_since_ms = 0u;
        if (s->wd_state == SESS_WD_L1_OBSERVE) {
            s->wd_state = SESS_WD_IDLE;
        }
        return;
    }

    if (s->wd_state == SESS_WD_L1_OBSERVE) {
        if (!s->music_playing) {
            /* Brief grace for phone player to flip playing 0->1 after our PAUSE->PLAY;
             * if it stays playing==0 past 1500ms, do NOT trigger L2. */
            if (now_ms >= s->wd_l1_play_ms && (now_ms - s->wd_l1_play_ms) >= 1500u) {
                s->wd_state = SESS_WD_IDLE;
                s->wd_silence_since_ms = 0u;
            } else {
                s->wd_l1_observe_since_ms = 0u;
            }
            return;
        }
        if (s->wd_l1_observe_since_ms == 0u) {
            s->wd_l1_observe_since_ms = now_ms;
        }
        if (now_ms >= s->wd_l1_observe_since_ms &&
            (now_ms - s->wd_l1_observe_since_ms) >= (uint64_t)ICCOA_AUDIO_WD_L2_OBSERVE_MS) {
            if (sess_no_audio_wd_disabled(s, now_ms, true)) {
                s->wd_state = SESS_WD_IDLE;
                s->wd_silence_since_ms = 0u;
                return;
            }
            if (tel.wd_l2_consecutive >= ICCOA_AUDIO_WD_L2_MAX_ATTEMPTS) {
                ICCOA_LOGW(TAG, "Audio silence watchdog L2 suppressed (max %u/%u consecutive resets reached without peak>0)",
                           (unsigned)tel.wd_l2_consecutive, (unsigned)ICCOA_AUDIO_WD_L2_MAX_ATTEMPTS);
                s->wd_state = SESS_WD_COOLDOWN;
                s->wd_silence_since_ms = 0u;
                return;
            }
            if (tel.wd_last_l2_ms > 0u && now_ms >= tel.wd_last_l2_ms &&
                (now_ms - tel.wd_last_l2_ms) < (uint64_t)ICCOA_AUDIO_WD_L2_COOLDOWN_MS) {
                ICCOA_LOGW(TAG, "Audio silence watchdog L2 deferred by 60s cooldown (%llums remaining)",
                           (unsigned long long)((uint64_t)ICCOA_AUDIO_WD_L2_COOLDOWN_MS - (now_ms - tel.wd_last_l2_ms)));
                s->wd_state = SESS_WD_COOLDOWN;
                s->wd_silence_since_ms = 0u;
                return;
            }
            /* Trigger L2: send CONTROL DISCONNECT(23) to force S26U stopAudioRecord() -> flush 50ms -> reset */
            if (iccoa_chan_bus_get_channel_for_port(s->bus, ICCOA_PORT_CONTROL) != 0u) {
                (void)sess_send_ucar_encrypted(s, ICCOA_PORT_CONTROL,
                                               ICCOA_CAT_CONTROL, ICCOA_CTRL_DISCONNECT,
                                               ICCOA_FMT_PB3, ICCOA_MSG_SEND_SYNC,
                                               0u, NULL, 0u);
                s->ctrl_disconnect_sent = true;
            }
            bool is_usb = (iccoa_chan_bus_get_mode(s->bus) == ICCOA_XPORT_USB_AOA);
            iccoa_audio_wd_record_l2(s->audio, now_ms);
            sess_lock(&s->lock);
            s->stats.audio_wd_l2_triggers++;
            if (is_usb) {
                s->stats.need_usb_soft_reset = true;
            }
            sess_unlock(&s->lock);
            s->l2_reconnecting       = true;
            s->wd_state              = SESS_WD_L2_FLUSHING;
            s->wd_l2_flush_start_ms  = now_ms;
            s->wd_silence_since_ms   = 0u;
            ICCOA_LOGW(TAG, "Audio silence watchdog L2: sent CONTROL DISCONNECT(23) -> flushing %ums (attempt %u/%u)",
                       (unsigned)ICCOA_AUDIO_WD_L2_TX_FLUSH_MS,
                       (unsigned)(tel.wd_l2_consecutive + 1u),
                       (unsigned)ICCOA_AUDIO_WD_L2_MAX_ATTEMPTS);
        }
        return;
    }

    if (s->wd_state == SESS_WD_COOLDOWN) {
        if (tel.wd_l2_consecutive < ICCOA_AUDIO_WD_L2_MAX_ATTEMPTS &&
            (tel.wd_last_l2_ms == 0u ||
             (now_ms >= tel.wd_last_l2_ms &&
              (now_ms - tel.wd_last_l2_ms) >= (uint64_t)ICCOA_AUDIO_WD_L2_COOLDOWN_MS))) {
            s->wd_state = SESS_WD_IDLE;
            s->wd_silence_since_ms = 0u;
        }
        return;
    }

    /* SESS_WD_IDLE: accumulate continuous silence while playing==1 && recent_peak==0 */
    if (!s->music_playing) {
        s->wd_silence_since_ms = 0u;
        return;
    }
    if (s->wd_silence_since_ms == 0u) {
        s->wd_silence_since_ms      = now_ms;
        s->wd_silence_start_aac_rx  = tel.music_aac_rx_count;
        s->wd_silence_start_music_in = tel.music_frames_in;
        s->wd_last_non_zero_frames  = tel.music_non_zero_frames;
        return;
    }
    if (now_ms >= s->wd_silence_since_ms &&
        (now_ms - s->wd_silence_since_ms) >= (uint64_t)ICCOA_AUDIO_WD_L1_SILENCE_MS) {
        bool zero_aac_rx   = (tel.music_aac_rx_count > s->wd_silence_start_aac_rx);
        bool resumed_stall = (s->music_resumed_from_pause && tel.music_frames_in == s->wd_silence_start_music_in);
        if (!zero_aac_rx && !resumed_stall) {
            return;
        }
        if (sess_no_audio_wd_disabled(s, now_ms, true)) {
            s->wd_silence_since_ms = 0u;
            return;
        }
        if (tel.wd_l2_consecutive >= ICCOA_AUDIO_WD_L2_MAX_ATTEMPTS) {
            /* Already reached max consecutive L2 resets with no audio recovery -> stay quiet until peak>0 */
            s->wd_state = SESS_WD_COOLDOWN;
            s->wd_silence_since_ms = 0u;
            return;
        }
        /* Trigger L1 step 1: non-blocking CONTROL CUSTOM_KEY_EVENT(12) KEYCODE_MEDIA_PAUSE(127) */
        (void)iccoa_session_send_custom_key(s, 0 /* DOWN */, ICCOA_KEYCODE_MEDIA_PAUSE);
        (void)iccoa_session_send_custom_key(s, 1 /* UP */,   ICCOA_KEYCODE_MEDIA_PAUSE);
        s->wd_state       = SESS_WD_L1_WAIT_PLAY;
        s->wd_l1_pause_ms = now_ms;
        ICCOA_LOGI(TAG, "Audio silence watchdog L1 armed (silence=%llums zero_aac=%d resumed_stall=%d aac_delta=%llu) -> sent MEDIA_PAUSE(127), PLAY(126) in %ums",
                   (unsigned long long)(now_ms - s->wd_silence_since_ms),
                   zero_aac_rx ? 1 : 0, resumed_stall ? 1 : 0,
                   (unsigned long long)(tel.music_aac_rx_count - s->wd_silence_start_aac_rx),
                   (unsigned)ICCOA_AUDIO_WD_L1_PAUSE_GAP_MS);
    }
}

int iccoa_session_tick(iccoa_session_t *sess, uint64_t now_ms) {
    if (!sess) return ICCOA_ERR_INVAL;
    if (!sess->alive) return ICCOA_ERR_IO;

    /* 0a. P0-2 (vivo/iQOO OriginOS 6 compat): on wired USB AOA, if peer has not announced
     *     AUTH/RTSP/UIBC within auth_fallback_delay_ms (default 500ms), proactively request
     *     AUTH(57209)->RTP(15550) so phones waiting for car-initiated Ch1 still authenticate! */
    if (!sess->requested_auth_rtp && !sess->has_session_key && sess->bus &&
        iccoa_chan_bus_get_mode(sess->bus) == ICCOA_XPORT_USB_AOA &&
        sess->auth_fallback_delay_ms > 0u &&
        now_ms >= sess->created_ms &&
        (now_ms - sess->created_ms) >= (uint64_t)sess->auth_fallback_delay_ms) {
        ICCOA_LOGI(TAG, "Peer silent for %ums after AOA attach -> proactively requesting AUTH(57209)/RTP(15550)",
                   (unsigned)sess->auth_fallback_delay_ms);
        sess_request_auth_rtp_once(sess);
    }

    /* 0. Non-blocking post-(AUTH+CONTROL) settling delay for deferred RTSP(7236)/UIBC(4321)
     *    (v1.4 P0 fix: lets S26U LA1/b.run() finish MediaCodecList scan & setCodecCapability!) */
    if (sess->deferred_arm_pending && !sess->deferred_armed &&
        now_ms >= sess->deferred_ready_ms &&
        (now_ms - sess->deferred_ready_ms) >= (uint64_t)sess->rtsp_activate_delay_ms) {
        sess->deferred_arm_pending = false;
        sess->deferred_armed       = true;
        iccoa_chan_bus_set_control_ready(sess->bus, true);
        int activated = iccoa_chan_bus_activate_all_deferred(sess->bus);
        ICCOA_LOGI(TAG, "Settling delay %ums elapsed -> activated %d deferred channel(s) (stage=%d)",
                   (unsigned)sess->rtsp_activate_delay_ms, activated, sess->wfd_profile_stage);
    }

    /* 1. 150ms MPEG-TS lost-tail AUD safety flush */
    (void)iccoa_mpegts_check_idle_flush(&sess->mpegts, now_ms);

    /* 1b. v1.5 P1/P2 + v2.0.3 P0: Debounced VIEW_RECT(0) expiry check under sess->lock
     *     (native59 >=800ms -> Background & focus release; strictly gated on video_claimed!) */
    bool view_hide_expired = false;
    sess_lock(&sess->lock);
    if (!sess->video_claimed) {
        sess->view_hide_pending       = false;
        sess->view_hide_pending_ms    = 0u;
        sess->stats.view_hide_pending = false;
    } else if (sess->view_hide_pending && !sess->view_occluded &&
               now_ms >= sess->view_hide_pending_ms &&
               (now_ms - sess->view_hide_pending_ms) >= (uint64_t)sess->view_hide_debounce_ms) {
        sess->view_hide_pending       = false;
        sess->view_hide_pending_ms    = 0u;
        sess->stats.view_hide_pending = false;
        sess->view_occluded           = true;
        view_hide_expired             = true;
    }
    sess_unlock(&sess->lock);
    if (view_hide_expired) {
        ICCOA_LOGI(TAG, "VIEW_RECT(0) persisted >=%ums -> entering background & evaluating audio focus",
                   (unsigned)sess->view_hide_debounce_ms);
        sess_sync_foreground(sess);
    }

    /* 1c. v1.5 P0-3 Trigger #4: one-shot safety IDR 500ms after first video bytes stabilize */
    if (sess->rtsp_playing && !sess->carplay_yielded && !sess->initial_idr_sent &&
        sess->first_video_rx_ms != 0u && now_ms >= sess->first_video_rx_ms &&
        (now_ms - sess->first_video_rx_ms) >= 500u) {
        sess->initial_idr_sent = true;
        (void)sess_request_idr_at(sess, "initial_stream_sync", now_ms);
    }

    /* 2. NVDEC periodic housekeeping */
    if (sess->nvdec && sess->video_claimed && !sess->carplay_yielded) {
        iccoa_nvdec_tick(sess->nvdec);
    }

    /* 3. Symmetric CarPlay / HiCar interlock check, automatic recovery & /tmp/iccoa_video_active 1s heartbeat */
    bool cp_now = sess_external_should_yield(sess, NULL);
    if (cp_now) {
        if (!sess->carplay_yielded) {
            sess_enter_carplay_yield(sess);
        }
    } else if (sess->carplay_yielded && !sess->power_off) {
        /* P1-3 FIX: automatically clear yield, send Foreground, and re-arm NVDEC/flags! */
        sess_leave_carplay_yield(sess, now_ms);
    } else if (sess->video_claimed && !sess->disable_bridge_flags &&
               now_ms >= sess->last_video_hb_ms &&
               (now_ms - sess->last_video_hb_ms) >= 1000u) {
        /* P0-4 FIX: refresh ONLY video_active heartbeat; never recreate probe_intercept! */
        char ts[32];
        snprintf(ts, sizeof(ts), "%llu\n", (unsigned long long)now_ms);
        sess_write_flag_file(sess->flag_video_active_path, ts);
        sess->last_video_hb_ms = now_ms;
    }

    /* 3b. v1.7 Display 4 Cluster SHM V2 housekeeping + 150ms /tmp/iccoa_idr_req monitor */
    if (sess->cluster_shm) {
        if (sess->nvdec) {
            iccoa_nvdec_stats_t nst;
            iccoa_nvdec_get_stats(sess->nvdec, &nst);
            if (nst.dec_w > 0 && nst.dec_h > 0) {
                iccoa_cluster_shm_set_video_info(sess->cluster_shm,
                                                 (uint32_t)nst.dec_w,
                                                 (uint32_t)nst.dec_h,
                                                 (uint32_t)sess->cfg.fps);
            }
        }
        bool was_cl_active = iccoa_cluster_shm_is_active(sess->cluster_shm);
        bool power_down    = sess->power_off || sess->veh_power_off;
        iccoa_cluster_shm_tick(sess->cluster_shm, now_ms,
                               cp_now || sess->carplay_yielded || power_down);
        if (sess->rtsp_playing && !cp_now && !sess->carplay_yielded && !power_down &&
            !iccoa_cluster_shm_is_active(sess->cluster_shm)) {
            sess_try_activate_cluster_shm(sess, now_ms, cp_now, false);
        }
        bool is_cl_active = iccoa_cluster_shm_is_active(sess->cluster_shm);
        sess->stats.cluster_shm_active = is_cl_active;
        /* If cluster bypass was just turned off while occluded, re-evaluate foreground/background */
        if (was_cl_active && !is_cl_active && !sess->foreground) {
            sess_sync_foreground(sess);
        }
    }

    if (sess->idr_req_path[0] != '\0' &&
        (sess->last_idr_poll_ms == 0u || now_ms < sess->last_idr_poll_ms ||
         (now_ms - sess->last_idr_poll_ms) >= (uint64_t)ICCOA_CLUSTER_IDR_POLL_MS)) {
        sess->last_idr_poll_ms = now_ms;
        struct stat ist;
        if (stat(sess->idr_req_path, &ist) == 0) {
            char cur_val[64];
            cur_val[0] = '\0';
            FILE *ifp = fopen(sess->idr_req_path, "rb");
            if (ifp) {
                size_t rn = fread(cur_val, 1, sizeof(cur_val) - 1u, ifp);
                fclose(ifp);
                cur_val[rn] = '\0';
            }
            int64_t mtime_now = (int64_t)ist.st_mtime;
            if (!sess->has_idr_req_baseline) {
                sess->has_idr_req_baseline = true;
                sess->last_idr_req_mtime   = mtime_now;
                snprintf(sess->last_idr_req_val, sizeof(sess->last_idr_req_val), "%s", cur_val);
            } else if (mtime_now != sess->last_idr_req_mtime ||
                       strcmp(cur_val, sess->last_idr_req_val) != 0) {
                sess->last_idr_req_mtime = mtime_now;
                snprintf(sess->last_idr_req_val, sizeof(sess->last_idr_req_val), "%s", cur_val);
                if (sess->cluster_shm) {
                    iccoa_cluster_shm_mark_idr_requested(sess->cluster_shm);
                }
                if (sess->rtsp_playing && !sess->carplay_yielded) {
                    sess->stats.cluster_idr_reqs++;
                    (void)sess_request_idr_at(sess, "cluster_idr_req", now_ms);
                }
            }
        } else {
            sess->last_idr_req_mtime  = 0;
            sess->last_idr_req_val[0] = '\0';
        }
    }

    /* 4. 2s encrypted CONTROL Heartbeat */
    if (sess->has_session_key &&
        iccoa_chan_bus_get_channel_for_port(sess->bus, ICCOA_PORT_CONTROL) != 0u &&
        now_ms >= sess->last_hb_tx_ms &&
        (now_ms - sess->last_hb_tx_ms) >= (uint64_t)sess->heartbeat_ms) {
        iccoa_pb_heartbeat_t hb;
        hb.timestamp = iccoa_time_ms();
        uint8_t pb[32];
        size_t pb_len = 0;
        if (iccoa_pb_encode_heartbeat(&hb, pb, sizeof(pb), &pb_len) == ICCOA_OK) {
            if (sess_send_ucar_encrypted(sess, ICCOA_PORT_CONTROL,
                                         ICCOA_CAT_CONTROL, ICCOA_CTRL_HEARTBEAT,
                                         ICCOA_FMT_PB3, ICCOA_MSG_SEND,
                                         0u, pb, pb_len) == ICCOA_OK) {
                sess->stats.heartbeats_tx++;
            }
        }
        sess->last_hb_tx_ms = now_ms;
    }

    /* 5. 1s SENSOR GearInfo / Lights / LightSensorInfo periodic update */
    if (sess->has_session_key && sess->has_veh_status &&
        now_ms >= sess->last_sensor_tx_ms &&
        (now_ms - sess->last_sensor_tx_ms) >= 1000u) {
        iccoa_vehicle_status_t snap;
        sess_lock(&sess->lock);
        snap = sess->veh_status;
        sess_unlock(&sess->lock);
        (void)iccoa_session_send_sensor_update(sess, &snap);
        sess->last_sensor_tx_ms = now_ms;
    }

    /* 5b. v1.8 data-driven call routing timers (Mode B 350ms / Mode C TEL6 600ms idle release) */
    if (sess->audio) {
        iccoa_audio_tick(sess->audio, now_ms);
    }

    /* 5c. v1.6 P1: Post-camera L1->L2 audio silence self-healing watchdog */
    sess_tick_audio_silence_watchdog(sess, now_ms);
    if (!sess->alive) {
        return ICCOA_OK;
    }

    /* 6. Transport watchdog (USB_AOA: 2.5s zombie + 12s idle; WIFI_DIRECT: active-peer 12s idle) */
    int wrc = iccoa_chan_bus_check_watchdog(sess->bus, now_ms);
    if (wrc != ICCOA_OK) {
        if (wrc == ICCOA_ERR_PROTO && iccoa_chan_bus_get_mode(sess->bus) == ICCOA_XPORT_USB_AOA) {
            sess_lock(&sess->lock);
            sess->stats.need_usb_soft_reset = true;
            sess_unlock(&sess->lock);
        }
        sess->alive = false;
        return wrc;
    }

    return ICCOA_OK;
}

bool iccoa_session_is_alive(const iccoa_session_t *sess) {
    return sess && sess->alive;
}

bool iccoa_session_has_peer(const iccoa_session_t *sess) {
    if (!sess) return false;
    iccoa_session_t *mut = (iccoa_session_t *)sess;
    sess_lock(&mut->lock);
    bool has = sess->peer_connected || sess->has_session_key ||
               (sess->state >= ICCOA_SESS_MUX_READY && sess->state < ICCOA_SESS_DISCONNECTING);
    sess_unlock(&mut->lock);
    return has;
}

uint64_t iccoa_session_get_peer_gen(const iccoa_session_t *sess) {
    if (!sess) return 0u;
    iccoa_session_t *mut = (iccoa_session_t *)sess;
    sess_lock(&mut->lock);
    uint64_t gen = sess->peer_gen;
    sess_unlock(&mut->lock);
    return gen;
}

iccoa_session_state_t iccoa_session_get_state(const iccoa_session_t *sess) {
    return sess ? sess->state : ICCOA_SESS_CLOSED;
}

iccoa_xport_mode_t iccoa_session_get_xport_mode(const iccoa_session_t *sess) {
    return (sess && sess->bus) ? iccoa_chan_bus_get_mode(sess->bus) : ICCOA_XPORT_NONE;
}

iccoa_mux_t *iccoa_session_get_mux(iccoa_session_t *sess) {
    return (sess && sess->bus) ? iccoa_chan_bus_get_mux(sess->bus) : NULL;
}

iccoa_chan_bus_t *iccoa_session_get_bus(iccoa_session_t *sess) {
    return sess ? sess->bus : NULL;
}

void iccoa_session_get_stats(iccoa_session_t *sess, iccoa_session_stats_t *out) {
    if (!sess || !out) return;
    sess_lock(&sess->lock);
    *out = sess->stats;
    out->state = sess->state;
    out->peer_connected = sess->peer_connected;
    snprintf(out->peer_ip, sizeof(out->peer_ip), "%s", sess->peer_ip);
    sess_unlock(&sess->lock);
    if (sess->bus) {
        iccoa_chan_bus_get_stats(sess->bus, &out->bus);
        out->xport_mode = out->bus.mode;
        out->mux        = out->bus.usb_mux;
    }
    iccoa_mpegts_get_stats(&sess->mpegts, &out->mpegts);
}
