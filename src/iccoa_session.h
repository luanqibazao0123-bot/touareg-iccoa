/**
 * @file iccoa_session.h
 * @brief End-to-end ICCOA CarLink session controller tying together USB AOA Mux,
 *        AUTH (P-256 + AES-128-GCM), CONTROL (57219), MEDIA (57229), SENSOR (57239),
 *        WFD RTSP (7236 M1-M7), RTP/MPEG-TS (15550), UIBC (4321), NVDEC, Audio,
 *        Vehicle HMI/HUD, and VWICCOABridge [16, 59] flag coordination.
 */
#ifndef ICCOA_SESSION_H
#define ICCOA_SESSION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iccoa_common.h"
#include "iccoa_crc_pb.h"
#include "iccoa_crypto.h"
#include "iccoa_mpegts.h"
#include "iccoa_nvdec.h"
#include "iccoa_audio.h"
#include "iccoa_vehicle.h"
#include "iccoa_usb_aoa.h"
#include "iccoa_wifi_ap.h"
#include "iccoa_chan_bus.h"
#include "iccoa_cluster_shm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* VWICCOABridge coordination flags (QNX RAMFS safe flat files under /tmp) */
#define ICCOA_FLAG_NATIVE59_ENABLE    "/tmp/iccoa_native59_enable"
#define ICCOA_FLAG_VIDEO_ACTIVE       "/tmp/iccoa_video_active"
#define ICCOA_FLAG_INTERCEPT          "/tmp/iccoa_probe_intercept"
#define ICCOA_FLAG_REQUIRE_HB         "/tmp/iccoa_require_hb"
#define ICCOA_FLAG_QUIET              "/tmp/iccoa_probe_quiet"
#define ICCOA_FLAG_NO_AUDIO_WATCHDOG  "/tmp/iccoa_no_audio_watchdog"

/* v1.6 P1: Two-stage (L1->L2) post-camera audio silence self-healing watchdog timings */
#define ICCOA_AUDIO_WD_L1_SILENCE_MS    4500u
#define ICCOA_AUDIO_WD_L1_PAUSE_GAP_MS  250u
#define ICCOA_AUDIO_WD_L2_OBSERVE_MS    3500u
#define ICCOA_AUDIO_WD_L2_COOLDOWN_MS   60000u
#define ICCOA_AUDIO_WD_L2_MAX_ATTEMPTS  2u
#define ICCOA_AUDIO_WD_L2_TX_FLUSH_MS   50u
#define ICCOA_KEYCODE_BACK              4
#define ICCOA_KEYCODE_CALL              5
#define ICCOA_KEYCODE_ENDCALL           6
#define ICCOA_KEYCODE_MEDIA_PLAY_PAUSE  85
#define ICCOA_KEYCODE_MEDIA_NEXT        87
#define ICCOA_KEYCODE_MEDIA_PREVIOUS    88
#define ICCOA_KEYCODE_MEDIA_PLAY        126
#define ICCOA_KEYCODE_MEDIA_PAUSE       127
#define ICCOA_KEY_DEBOUNCE_MS           80u

/* Cold-start [16, 59] window-switch grace period before VIEW_RECT(0) triggers Background */
#define ICCOA_VIEW_COLD_GRACE_MS       4000u

/* v1.5 P1 FIX: Debounce transient VIEW_RECT(0) in native59 (popups/AC/animations) so
 * brief <800ms occlusions NEVER cause 600~780ms audio focus release/reacquire storms! */
#define ICCOA_VIEW_HIDE_DEBOUNCE_MS    800u

/* v1.5 P0-3 / v2.0.8: RTSP M13 SET_PARAMETER wfd_idr_request minimum rate-limit interval:
 *   - Wired, 5GHz Wireless, and 2.4GHz Wireless (RTP/AVP/TCP zero-loss): 1000ms */
#define ICCOA_RTSP_IDR_MIN_INTERVAL_MS     1000u
#define ICCOA_RTSP_IDR_MIN_INTERVAL_24G_MS 1000u

/* v1.7 Cluster SHM IDR request file poll cadence (100-200ms) */
#define ICCOA_CLUSTER_IDR_POLL_MS      150u

/* P0-2 (vivo/iQOO OriginOS 6 compat): proactive AUTH(57209)->RTP(15550) fallback delay
 * when peer does not pre-announce RTSP(7236)/UIBC(4321) immediately on AOA connect */
#define ICCOA_SESS_AUTH_FALLBACK_MS    500u

typedef enum iccoa_session_state {
    ICCOA_SESS_IDLE           = 0,
    ICCOA_SESS_MUX_READY      = 1,
    ICCOA_SESS_AUTHENTICATED  = 2,
    ICCOA_SESS_RTSP_NEGOTIATE = 3,
    ICCOA_SESS_STREAMING      = 4,
    ICCOA_SESS_DISCONNECTING  = 5,
    ICCOA_SESS_CLOSED         = 6
} iccoa_session_state_t;

typedef void (*iccoa_session_peer_cb_t)(void *user, const char *peer_ip);

typedef struct iccoa_session_options {
    const iccoa_config_t *cfg;
    iccoa_crypto_ctx_t   *crypto;      /* required (initialized & identity loaded) */
    iccoa_nvdec_t        *nvdec;       /* optional (NULL = headless) */
    iccoa_audio_t        *audio;       /* optional (NULL = no audio) */
    iccoa_vehicle_t      *vehicle;     /* optional (NULL = no vehicle/HUD) */
    iccoa_cluster_shm_t  *cluster_shm; /* optional (NULL = no Display 4 SHM V2 bypass) */
    iccoa_wifi_ap_t      *wifi_ap;     /* optional (v2.0: symmetric HiCar/CarPlay/owner interlock) */
    uint16_t              probed_vid;  /* optional pre-AOA USB VID for brand detection fallback */
    const char           *pin_override;/* optional PIN override (e.g. BLE wireless pairing PIN) */

    /* Optional overrides for host unit tests (NULL -> production /tmp paths) */
    const char           *flag_native59_path;
    const char           *flag_video_active_path;
    const char           *flag_intercept_path;
    const char           *flag_require_hb_path;
    const char           *flag_quiet_path;
    const char           *flag_no_audio_watchdog_path;
    const char           *idr_req_path; /* NULL -> "/tmp/iccoa_idr_req" */
    uint32_t              usb_idle_timeout_ms; /* 0 -> 12000ms */
    uint32_t              heartbeat_ms;        /* 0 -> 2000ms */
    uint32_t              auth_fallback_delay_ms;/* 0 -> ICCOA_SESS_AUTH_FALLBACK_MS (500ms) */
    uint32_t              view_grace_ms;       /* 0 -> ICCOA_VIEW_COLD_GRACE_MS (4000ms) */
    uint32_t              view_hide_debounce_ms;/* 0 -> ICCOA_VIEW_HIDE_DEBOUNCE_MS (800ms) */
    bool                  disable_bridge_flags;/* true to skip creating /tmp flags */

    /* v1.4 WFD RTSP settling delay & M6-403 adaptive fallback controls */
    uint32_t              rtsp_activate_delay_ms; /* 0 -> immediate (compat/override); main.c defaults to 800ms */
    bool                  wfd_disable_audio;      /* true -> M3 replies "wfd_audio_codecs: none" */
    bool                  wfd_omit_car_mode;      /* true -> M3 omits wfd_car_display_mode & advertises CEA[5] 1280x720p30 only */
    bool                  wfd_force_tcp_rtp;      /* v2.0 wireless: false=prefer RTP/AVP/UDP w/ TCP compat, true=force RTP/AVP/TCP */
    bool                  wifi_prefer_rtp_tcp;    /* v2.0.8: true on 2.4GHz (<5000MHz, zero-loss TCP), false on 5GHz (UDP w/ 461 TCP fallback) */
    uint32_t              wifi_freq_mhz;          /* v2.0.8: active SoftAP center freq in MHz (2.4GHz <5000 -> TCP RTP, 1000ms IDR cooldown) */
    int                   wfd_profile_stage;      /* adaptive profile stage label (0/1/2) for diagnostics */

    /* v2.0 wireless peer accept notification (fired when phone connects AUTH 57209) */
    iccoa_session_peer_cb_t on_peer_connected;
    void                   *peer_cb_user;
} iccoa_session_options_t;

typedef iccoa_session_options_t iccoa_session_config_t;

typedef struct iccoa_session_stats {
    iccoa_session_state_t state;
    bool                  auth_confirmed;
    bool                  was_quick_reconnect;
    int32_t               negotiated_work_modes;
    bool                  rtsp_playing;
    bool                  rtsp_m6_403;
    bool                  rtsp_m6_ok;
    bool                  video_active;
    bool                  foreground;
    bool                  veh_occluded;
    bool                  view_occluded;
    bool                  view_hide_pending;
    bool                  carplay_yielded;
    bool                  phone_call_active;
    bool                  pending_post_call_reacquire;
    bool                  bg_focus_released;
    bool                  mic_active;
    bool                  clean_disconnect;
    int                   last_disconnect_reason;
    bool                  need_usb_soft_reset;
    bool                  music_playing;
    bool                  cluster_shm_active;
    uint8_t               detected_brand_id;

    uint64_t              acks_sent;
    uint64_t              acks_rx;
    uint64_t              heartbeats_tx;
    uint64_t              heartbeats_rx;
    uint64_t              config_reqs_handled;
    uint64_t              nav_info_rx;
    uint64_t              hud_updates;
    uint64_t              music_info_rx;
    uint64_t              phone_state_rx;
    uint64_t              audio_state_rx;
    uint64_t              mic_state_rx;
    uint64_t              mic_packets_tx;
    uint64_t              media_packets_rx;
    uint64_t              sensor_packets_tx;
    uint64_t              cert_tx;
    uint64_t              cert_rx;
    uint64_t              day_night_tx;
    uint64_t              fg_bg_tx;
    uint64_t              custom_keys_tx;
    uint64_t              uibc_events_tx;
    uint64_t              uibc_encrypted_tx;
    bool                  uibc_encrypted;
    int                   uibc_video_w;
    int                   uibc_video_h;
    uint64_t              rtsp_msgs_rx;
    uint64_t              rtsp_msgs_tx;
    uint64_t              idr_reqs_tx;
    uint64_t              idr_reqs_ok;
    uint64_t              video_loss_events;
    uint64_t              media_decrypt_errors;
    uint64_t              rtp_chunks_rx;
    uint64_t              audio_wd_l1_triggers;
    uint64_t              audio_wd_l2_triggers;
    uint64_t              cluster_idr_reqs;
    uint64_t              bg_suppressed_for_cluster;

    iccoa_xport_mode_t    xport_mode;
    bool                  rtsp_udp_negotiated;
    bool                  peer_connected;
    uint64_t              peer_connects;
    char                  peer_ip[64];

    iccoa_mux_stats_t      mux;
    iccoa_chan_bus_stats_t bus;
    iccoa_mpegts_stats_t   mpegts;
} iccoa_session_stats_t;

typedef struct iccoa_session iccoa_session_t;

/* Lifecycle */
iccoa_session_t *iccoa_session_create(iccoa_transport_t transport,
                                      const iccoa_session_options_t *opts);
iccoa_session_t *iccoa_session_create_wifi(const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                                           const iccoa_session_options_t *opts);
void             iccoa_session_destroy(iccoa_session_t *sess);

/* v2.0 Graceful transport hot-switch (e.g. WIFI_DIRECT <-> USB_AOA) with 50ms flush window */
int  iccoa_session_switch_transport(iccoa_session_t *sess,
                                    iccoa_xport_mode_t new_mode,
                                    const iccoa_transport_t *usb_transport,
                                    const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                                    uint32_t flush_ms);

/* v2.0 Graceful teardown with TX/ACK flush window (default 50ms) before closing sockets/USB */
void iccoa_session_graceful_flush_disconnect(iccoa_session_t *sess, uint32_t flush_ms);

/* v2.0 Update wireless/wired AUTH PIN override (e.g. fixed 6-digit wireless PIN) */
void iccoa_session_set_pin(iccoa_session_t *sess, const char *pin);
void iccoa_session_set_pin_override(iccoa_session_t *sess, const char *pin);
void iccoa_session_set_alt_pin_override(iccoa_session_t *sess, const char *alt_pin);

/* v2.0.3 / v2.0.7: Update wireless RTP/AVP/TCP preference & SoftAP center frequency (MHz) */
void     iccoa_session_set_wifi_prefer_rtp_tcp(iccoa_session_t *sess, bool prefer_tcp);
void     iccoa_session_set_wifi_freq_mhz(iccoa_session_t *sess, uint32_t freq_mhz);
uint32_t iccoa_session_calc_idr_cooldown_ms(iccoa_xport_mode_t mode, uint32_t wifi_freq_mhz);

/* v2.0 Reset active wireless peer & protocol state while keeping AUTH(57209) and
 * RTP(15550) listener sockets continuously bound (zero listen vacuum across reconnects). */
void iccoa_session_reset_wifi_peer(iccoa_session_t *sess);

/* Process one incoming Mux frame (for single-threaded/deterministic tests or event loop).
 * Returns 1 if a frame was processed, 0 on timeout, <0 on disconnect/error. */
int  iccoa_session_poll_once(iccoa_session_t *sess, uint32_t timeout_ms);

/* Periodic housekeeping tick (MUST be called regularly, e.g. every 5ms):
 *   - 5ms MPEG-TS idle AUD flush (anti-freeze)
 *   - 2s encrypted CONTROL Heartbeat
 *   - 1s SENSOR GearInfo/Lights/LightSensorInfo & video_active heartbeat refresh
 *   - 12s USB AOA read idle watchdog & usbd_reset_device() self-healing
 *   - CarPlay interlock absolute yield check */
int  iccoa_session_tick(iccoa_session_t *sess, uint64_t now_ms);

/* Graceful disconnect: sends RTSP TEARDOWN + encrypted CONTROL Disconnect(23),
 * clears /tmp/iccoa_native59_enable & /tmp/iccoa_video_active, clears HUD if owned,
 * releases audio focus & NVDEC. */
void iccoa_session_disconnect(iccoa_session_t *sess);

/* Vehicle / HMI event inputs (wired to iccoa_vehicle callbacks in main.c and callable in tests) */
void iccoa_session_on_vehicle_status(iccoa_session_t *sess, const iccoa_vehicle_status_t *st);
void iccoa_session_on_touch(iccoa_session_t *sess, const iccoa_udp_pkt_t *pkt);
void iccoa_session_on_view_rect(iccoa_session_t *sess, int view_state, int x, int y, int w, int h);
void iccoa_session_on_power(iccoa_session_t *sess, bool power_off, int reason, int raw_state);
void iccoa_session_on_key_event(iccoa_session_t *sess, int action, int keycode, int source,
                                int press_ms, int raw_state);

/* Explicit control & media helpers (also useful in host E2E tests) */
int  iccoa_session_send_day_night(iccoa_session_t *sess, bool is_night);
int  iccoa_session_send_foreground(iccoa_session_t *sess, bool foreground);
int  iccoa_session_send_custom_key(iccoa_session_t *sess, int32_t action, int32_t keycode);
int  iccoa_session_send_sensor_update(iccoa_session_t *sess, const iccoa_vehicle_status_t *st);
int  iccoa_session_push_mic_pcm(iccoa_session_t *sess, const uint8_t *pcm_s16le, size_t len_bytes);

/* v1.5 P0-3: Rate-limited (>=1000ms) RTSP M13 SET_PARAMETER wfd_idr_request\r\n keyframe recovery */
int  iccoa_session_request_idr(iccoa_session_t *sess, const char *reason);

/* v1.6 P0-3: Tightened ADTS frame heuristic validator (used only for unconfigured MEDIA streams) */
bool iccoa_session_payload_looks_like_adts(const uint8_t *p, size_t len);

/* Direct accessors / snapshots */
bool                  iccoa_session_is_alive(const iccoa_session_t *sess);
bool                  iccoa_session_has_peer(const iccoa_session_t *sess);
uint64_t              iccoa_session_get_peer_gen(const iccoa_session_t *sess);
iccoa_session_state_t iccoa_session_get_state(const iccoa_session_t *sess);
iccoa_xport_mode_t    iccoa_session_get_xport_mode(const iccoa_session_t *sess);
iccoa_mux_t          *iccoa_session_get_mux(iccoa_session_t *sess);
iccoa_chan_bus_t     *iccoa_session_get_bus(iccoa_session_t *sess);
void                  iccoa_session_get_stats(iccoa_session_t *sess, iccoa_session_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_SESSION_H */
