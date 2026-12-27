/**
 * @file main.c
 * @brief touareg_iccoacd v2.0 — Native QNX 6.6 Dual-Mode (Wired USB AOA + Wireless bcm0 5GHz
 *        & RTL8761B 0BDA:8771 BLE HCI/GATT) ICCOA CarLink Daemon for VW Touareg CR7
 *        (MH2p_CN_VWG36_P2878) & Samsung Galaxy S26 Ultra / Xiaomi / OPPO / vivo.
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <process.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <ctype.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iccoa_common.h"
#include "iccoa_crc_pb.h"
#include "iccoa_crypto.h"
#include "iccoa_mpegts.h"
#include "iccoa_nvdec.h"
#include "iccoa_audio.h"
#include "iccoa_vehicle.h"
#include "iccoa_usb_aoa.h"
#include "iccoa_ble_hci.h"
#include "iccoa_wifi_ap.h"
#include "iccoa_chan_bus.h"
#include "iccoa_cluster_shm.h"
#include "iccoa_session.h"

#define TAG "MAIN"

#define TOUAREG_ICCOA_VERSION      ICCOA_VERSION
#define ICCOA_PID_FILE             "/tmp/iccoa_daemon.pid"
#define ICCOA_STOP_FLAG_FILE       "/tmp/iccoa_stop"
#define ICCOA_FLAG_NO_WIRELESS     "/tmp/iccoa_no_wireless"
#define ICCOA_FLAG_NO_BLE          "/tmp/iccoa_no_ble"
#define ICCOA_FLAG_WIRELESS_ONLY   "/tmp/iccoa_wireless_only"

#define ICCOA_AP_CRED_SYNC_BOOT_MS 1500u
#define ICCOA_AP_CRED_SYNC_MS      10000u
#define ICCOA_OWNER_HB_MS          2000u
#define ICCOA_OWNER_YIELD_POLL_MS  50u
#ifndef ICCOA_BLE_HANDSHAKE_TO_MS
#define ICCOA_BLE_HANDSHAKE_TO_MS  40000u
#endif
#define ICCOA_WIFI_BIND_RETRY_MS   5000u

/* ============================================================================
 * 1. Signals, PID File, Flat Flag Helpers & Active Session Routing Lock
 * ============================================================================ */

static volatile sig_atomic_t g_stop_requested = 0;

static void on_term_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

static bool file_exists_safe(const char *path) {
    if (!path || path[0] == '\0') return false;
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    return (attr != INVALID_FILE_ATTRIBUTES);
#else
    struct stat st;
    return (stat(path, &st) == 0);
#endif
}

static bool stop_flag_exists(void) {
    return file_exists_safe(ICCOA_STOP_FLAG_FILE);
}

static bool should_stop(void) {
    return g_stop_requested != 0 || stop_flag_exists();
}

static bool main_stop_check_cb(void *user) {
    (void)user;
    return should_stop();
}

static void write_pid_file(const char *path) {
    char buf[32];
#ifdef _WIN32
    int pid = _getpid();
    snprintf(buf, sizeof(buf), "%d\n", pid);
    FILE *fp = fopen(path, "wb");
    if (fp) {
        (void)fwrite(buf, 1, strlen(buf), fp);
        fclose(fp);
    }
#else
    pid_t pid = getpid();
    snprintf(buf, sizeof(buf), "%ld\n", (long)pid);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, strlen(buf));
        (void)fchmod(fd, 0644);
        close(fd);
        (void)chmod(path, 0644);
    }
#endif
}

static void remove_file_safe(const char *path) {
#ifdef _WIN32
    (void)remove(path);
#else
    (void)unlink(path);
#endif
}

typedef struct daemon_bridge {
#ifdef _WIN32
    CRITICAL_SECTION       lock;
#else
    pthread_mutex_t        lock;
#endif
    iccoa_vehicle_t       *vehicle;
    iccoa_wifi_ap_t       *wifi_ap;
    iccoa_session_t       *active_sess;
    iccoa_vehicle_status_t last_status;
    bool                   has_last_status;
    bool                   veh_power_off;
    bool                   logged_parked_bl_bypass;

    /* BLE UnionShare ...9101 handshake handoff from BLE worker thread -> main loop */
    bool                   ble_handshake_pending;
    uint64_t               ble_handshake_ms;
    char                   ble_client_model[64];
    char                   ble_pending_alt_pin[16];
    uint64_t               ble_pending_alt_pin_ms;
} daemon_bridge_t;

static void bridge_lock(daemon_bridge_t *b) {
#ifdef _WIN32
    EnterCriticalSection(&b->lock);
#else
    pthread_mutex_lock(&b->lock);
#endif
}

static void bridge_unlock(daemon_bridge_t *b) {
#ifdef _WIN32
    LeaveCriticalSection(&b->lock);
#else
    pthread_mutex_unlock(&b->lock);
#endif
}

static void veh_cb_status(void *user, const iccoa_vehicle_status_t *st) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b || !st) return;
    bridge_lock(b);
    b->last_status     = *st;
    b->has_last_status = true;
    b->veh_power_off   = (st->power_off != 0);
    if (b->active_sess) {
        iccoa_session_on_vehicle_status(b->active_sess, st);
    }
    bridge_unlock(b);
}

static void veh_cb_touch(void *user, const iccoa_udp_pkt_t *pkt) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b || !pkt) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_touch(b->active_sess, pkt);
    }
    bridge_unlock(b);
}

static void veh_cb_view_rect(void *user, int view_state, int x, int y, int w, int h) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_view_rect(b->active_sess, view_state, x, y, w, h);
    }
    bridge_unlock(b);
}

static void veh_cb_power(void *user, bool power_off, int reason, int raw_state) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bool sleep_poff = (power_off && b->wifi_ap)
                    ? iccoa_wifi_ap_is_sleep_power_off(b->wifi_ap, true)
                    : power_off;
    bridge_lock(b);
    b->veh_power_off = power_off;
    if (!power_off) {
        b->logged_parked_bl_bypass = false;
    }
    if (b->active_sess) {
        if (!power_off || sleep_poff) {
            iccoa_session_on_power(b->active_sess, power_off, reason, raw_state);
        }
    }
    bridge_unlock(b);
    if (power_off && !sleep_poff) {
        ICCOA_LOGI(TAG, "UDP POWER_OFF (reason=%d raw=%d) received while screen backlight=true (parked ClampS=false) -> keeping BLE/wireless active",
                   reason, raw_state);
    }
}

static void veh_cb_dock_hide(void *user) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_view_rect(b->active_sess, ICCOA_VIEW_HIDDEN_OCCLUDED, 0, 0, 0, 0);
    }
    bridge_unlock(b);
}

static void veh_cb_key_event(void *user, int action, int keycode, int source,
                             int press_ms, int raw_state) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    bridge_lock(b);
    if (b->active_sess) {
        iccoa_session_on_key_event(b->active_sess, action, keycode, source, press_ms, raw_state);
    }
    bridge_unlock(b);
}

/* P0-3 + P0-B FIX (v1.2): Invoked on the single-threaded QNX libusbdi eventloop thread!
 * STRICTLY NEVER call iccoa_session_on_vehicle_status() or trigger any async USB Bulk OUT
 * here (would self-deadlock eventloop waiting for qnx_tx_urb_cb for 5.5s-11s!).
 * Only flip in-memory usb_apple_present flags (<1us); main thread's 5ms tick executes
 * yield/resume & BLE pause safely off the eventloop thread! */
static void usb_cb_apple_change(void *user, bool present) {
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b) return;
    if (b->vehicle) {
        iccoa_vehicle_set_usb_apple_present(b->vehicle, present);
    }
    if (b->wifi_ap) {
        iccoa_wifi_ap_set_usb_apple_present(b->wifi_ap, present);
    }
}

/* BLE UnionShare ...9101 Client Info Write callback (runs on BLE worker thread; keep non-blocking!) */
static void ble_cb_client_info(void *user, const iccoa_ble_client_info_t *client,
                               const char *raw_json, size_t raw_len) {
    (void)raw_json;
    (void)raw_len;
    daemon_bridge_t *b = (daemon_bridge_t *)user;
    if (!b || !client) return;

    bool is_vivo_push_pin = iccoa_ble_is_vivo_push_pin_flow(client);
    const char *auth_kind = is_vivo_push_pin ? "vivo_push_pin"
                          : ((client->pin_or_auth[0] == '{') ? "paired_json"
                          : ((client->pin_or_auth[0] == '\0') ? "trusted_peer" : "wifi_pin"));
    bridge_lock(b);
    b->ble_handshake_pending = true;
    b->ble_handshake_ms      = iccoa_monotonic_ms();
    snprintf(b->ble_client_model, sizeof(b->ble_client_model), "%s", client->model);
    if (is_vivo_push_pin) {
        snprintf(b->ble_pending_alt_pin, sizeof(b->ble_pending_alt_pin), "%s", client->pin_or_auth);
        b->ble_pending_alt_pin_ms = b->ble_handshake_ms;
    } else {
        b->ble_pending_alt_pin[0] = '\0';
        b->ble_pending_alt_pin_ms = 0u;
    }
    bridge_unlock(b);

    ICCOA_LOGI(TAG, "BLE UnionShare ...9101 RX: id='%s' model='%s' name='%s' band=%d type=%d cccd=%d auth=%s",
               client->id, client->model, client->name, (int)client->band, (int)client->type,
               client->cccd_written ? 1 : 0, auth_kind);
}

static void ble_cb_notify_sent(void *user, const iccoa_ble_client_info_t *client,
                               const char *server_json, size_t json_len) {
    (void)user;
    (void)server_json;
    ICCOA_LOGI(TAG, "BLE UnionShare ...9102 TX: sent %uB SoftAP creds to '%s' (port=\"57209\", type=1002)",
               (unsigned)json_len, client ? client->model : "phone");
}

/* ============================================================================
 * 2. Dual-Mode Helpers: AP Creds Sync, BLE Pause Edge Gate, MAC Parser
 * ============================================================================ */

static bool parse_mac_hex6(const char *s, uint8_t out[6]) {
    if (!s || !out) return false;
    unsigned v[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6 &&
        sscanf(s, "%x-%x-%x-%x-%x-%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        if (v[i] > 0xFFu) return false;
        out[i] = (uint8_t)v[i];
    }
    return true;
}

static void fill_ble_creds_from_ap(const iccoa_config_t *cfg,
                                   const iccoa_wifi_ap_info_t *ap_info,
                                   iccoa_ble_wifi_creds_t *out) {
    memset(out, 0, sizeof(*out));
    snprintf(out->car_name, sizeof(out->car_name), "%s",
             (cfg && cfg->short_name[0] != '\0') ? cfg->short_name : ICCOA_DEFAULT_SHORT_NAME);
    snprintf(out->wifi_pin, sizeof(out->wifi_pin), "%s",
             (cfg && iccoa_wifi_pin_is_valid(cfg->wifi_pin)) ? cfg->wifi_pin : ICCOA_DEFAULT_WIFI_PIN);
    out->port      = ICCOA_PORT_AUTH;
    out->wifi_type = ICCOA_BLE_WIFI_TYPE_SOFTAP;
    if (ap_info) {
        if (ap_info->ssid[0] != '\0') {
            snprintf(out->ssid, sizeof(out->ssid), "%s", ap_info->ssid);
        }
        if (ap_info->psk[0] != '\0') {
            snprintf(out->psk, sizeof(out->psk), "%s", ap_info->psk);
        }
        if (ap_info->has_bssid && ap_info->bssid[0] != '\0') {
            snprintf(out->bssid, sizeof(out->bssid), "%s", ap_info->bssid);
        }
        if (ap_info->ip_addr[0] != '\0') {
            snprintf(out->ip, sizeof(out->ip), "%s", ap_info->ip_addr);
        }
        out->channel  = (ap_info->channel > 0) ? (uint16_t)ap_info->channel : 0u;
        out->freq_mhz = (uint16_t)ap_info->freq_mhz;
        if (out->freq_mhz == 0u && out->channel > 0u) {
            out->freq_mhz = iccoa_ble_wifi_channel_to_freq(out->channel);
        }
        if (ap_info->auth_port > 0u) {
            out->port = ap_info->auth_port;
        }
    }
    if (out->ip[0] == '\0') {
        snprintf(out->ip, sizeof(out->ip), "%s", ICCOA_WIFI_AP_DEFAULT_IP);
    }
}

static bool ap_info_creds_ready(const iccoa_wifi_ap_info_t *info) {
    return info != NULL && info->valid &&
           info->ssid[0] != '\0' &&
           strlen(info->psk) >= 8u;
}

static bool ble_creds_equal(const iccoa_ble_wifi_creds_t *a, const iccoa_ble_wifi_creds_t *b) {
    return strcmp(a->car_name, b->car_name) == 0 &&
           strcmp(a->ssid, b->ssid) == 0 &&
           strcmp(a->psk, b->psk) == 0 &&
           strcmp(a->bssid, b->bssid) == 0 &&
           strcmp(a->ip, b->ip) == 0 &&
           strcmp(a->wifi_pin, b->wifi_pin) == 0 &&
           a->port == b->port &&
           a->channel == b->channel &&
           a->freq_mhz == b->freq_mhz &&
           a->wifi_type == b->wifi_type;
}

static void main_sync_trusted_ids_to_ble(const iccoa_crypto_ctx_t *crypto,
                                         iccoa_ble_hci_t *ble,
                                         uint64_t *io_last_gen,
                                         const char *reason) {
    if (!crypto || !ble) return;
    char id_buf[ICCOA_MAX_PEERS][64];
    size_t n = iccoa_crypto_list_peer_ids(crypto, id_buf, ICCOA_MAX_PEERS);
    const char *ptrs[ICCOA_MAX_PEERS];
    for (size_t i = 0u; i < n; i++) {
        ptrs[i] = id_buf[i];
    }
    int rc = iccoa_ble_hci_set_trusted_ids(ble, ptrs, n);
    if (io_last_gen) {
        *io_last_gen = iccoa_crypto_get_peers_gen(crypto);
    }
    ICCOA_LOGI(TAG, "Synced %u trusted paired peer ID(s) from peers.bin to BLE (%s, rc=%s)",
               (unsigned)n, reason ? reason : "sync", iccoa_err_str(rc));
}

static void main_set_ble_paused(iccoa_ble_hci_t *ble, bool *cur_paused, bool want_paused, const char *reason) {
    if (!ble || !cur_paused) return;
    if (*cur_paused == want_paused) return;
    *cur_paused = want_paused;
    int rc = iccoa_ble_hci_set_adv_paused(ble, want_paused);
    ICCOA_LOGI(TAG, "BLE advertising -> %s (reason=%s, rc=%d)",
               want_paused ? "PAUSED" : "RESUMED",
               reason ? reason : "state", rc);
}

static bool main_eval_interlock(iccoa_vehicle_t *vehicle,
                                iccoa_wifi_ap_t *wifi_ap,
                                daemon_bridge_t *bridge,
                                uint32_t *out_mask) {
    uint32_t mask = ICCOA_INTERLOCK_NONE;
    bool cp_veh = (vehicle != NULL) && iccoa_vehicle_is_carplay_active(vehicle);
    if (cp_veh) {
        mask |= ICCOA_INTERLOCK_CARPLAY;
    }
    if (wifi_ap) {
        iccoa_wifi_ap_set_carplay_hint(wifi_ap, cp_veh);
        uint32_t wmask = ICCOA_INTERLOCK_NONE;
        if (iccoa_wifi_ap_should_yield(wifi_ap, &wmask)) {
            mask |= wmask;
        }
    }
    if (out_mask) {
        *out_mask = mask;
    }
    bool poff = false;
    bool log_bypass = false;
    if (bridge) {
        bridge_lock(bridge);
        poff = bridge->veh_power_off;
        bridge_unlock(bridge);
    }
    bool sleep_poff = wifi_ap ? iccoa_wifi_ap_is_sleep_power_off(wifi_ap, poff) : poff;
    if (bridge) {
        bridge_lock(bridge);
        if (poff && !sleep_poff && !bridge->logged_parked_bl_bypass) {
            bridge->logged_parked_bl_bypass = true;
            log_bypass = true;
        } else if (!poff || sleep_poff) {
            bridge->logged_parked_bl_bypass = false;
        }
        bridge_unlock(bridge);
    }
    if (log_bypass) {
        ICCOA_LOGI(TAG, "Parked ClampS=false with screen backlight=true -> allowing BLE/wireless standby (true sleep backlight=false still hard-stops BLE)");
    }
    return (mask != ICCOA_INTERLOCK_NONE) || sleep_poff;
}

static bool main_usb_is_attached(iccoa_usb_aoa_t *usb, const iccoa_transport_t *usb_tr, bool wireless_only) {
    if (wireless_only || !usb || !usb_tr || !usb_tr->ops || !usb_tr->ops->is_connected) {
        return false;
    }
    return usb_tr->ops->is_connected(usb_tr->impl);
}

static void main_seed_session_vehicle_state(daemon_bridge_t *bridge,
                                            iccoa_vehicle_t *vehicle,
                                            iccoa_session_t *sess) {
    bool cp_now = (vehicle != NULL) && iccoa_vehicle_is_carplay_active(vehicle);
    bridge_lock(bridge);
    bridge->active_sess = sess;
    if (bridge->has_last_status) {
        bridge->last_status.carplay_active = cp_now ? 1 : 0;
        iccoa_session_on_vehicle_status(sess, &bridge->last_status);
    } else if (cp_now) {
        iccoa_vehicle_status_t init_st;
        memset(&init_st, 0, sizeof(init_st));
        init_st.effective_night = -1;
        init_st.active_conn     = -1;
        init_st.active_ent_conn = -1;
        init_st.carplay_active  = 1;
        iccoa_session_on_vehicle_status(sess, &init_st);
    }
    bridge_unlock(bridge);
}

static void main_log_session_summary(const char *mode_label,
                                     int wfd_stage,
                                     const iccoa_session_stats_t *sst,
                                     iccoa_audio_t *audio) {
    ICCOA_LOGI(TAG, "[%s] Session ended (stage=%d auth=%d quick=%d m6_ok=%d m6_403=%d rtp_mode=%s rtsp=%d rtp=%llu "
                    "idr=%llu/%llu vloss=%llu dec_err=%llu nav=%llu mic_tx=%llu uibc=%llu acks=%llu "
                    "wd_l1=%llu wd_l2=%llu soft_rst=%d peer=%s)",
               mode_label, wfd_stage,
               sst->auth_confirmed ? 1 : 0, sst->was_quick_reconnect ? 1 : 0,
               sst->rtsp_m6_ok ? 1 : 0, sst->rtsp_m6_403 ? 1 : 0,
               sst->rtsp_udp_negotiated ? "UDP" : "TCP",
               sst->rtsp_playing ? 1 : 0, (unsigned long long)sst->rtp_chunks_rx,
               (unsigned long long)sst->idr_reqs_tx, (unsigned long long)sst->idr_reqs_ok,
               (unsigned long long)sst->video_loss_events, (unsigned long long)sst->media_decrypt_errors,
               (unsigned long long)sst->nav_info_rx, (unsigned long long)sst->mic_packets_tx,
               (unsigned long long)sst->uibc_events_tx, (unsigned long long)sst->acks_sent,
               (unsigned long long)sst->audio_wd_l1_triggers,
               (unsigned long long)sst->audio_wd_l2_triggers,
               sst->need_usb_soft_reset ? 1 : 0,
               sst->peer_ip[0] ? sst->peer_ip : "usb");
    if (audio) {
        iccoa_audio_stats_t ast;
        iccoa_audio_get_stats(audio, &ast);
        ICCOA_LOGI(TAG, "[%s] Session audio telemetry (dev=%s conn=%d ms_ent=%d muted=%d cmode=%d tel=%d "
                        "aac_dec=%llu(err=%llu) music_in=%llu ov_in=%llu pcm_KB=%llu tel_KB=%llu "
                        "call_rx=%llu tel_req=%llu/%llu yld=%llu/%llu rst=%llu "
                        "peak=%d urun=%llu write_err=%llu gdrop=%llu cdrop=%llu mic_reuse=%llu/%llu)",
                   mode_label, ast.dev_name, ast.active_conn, ast.ms_ent_src, ast.user_muted,
                   ast.call_route_mode, ast.tel_focus_held,
                   (unsigned long long)ast.aac_frames_decoded, (unsigned long long)ast.aac_decode_errors,
                   (unsigned long long)ast.music_frames_in, (unsigned long long)ast.overlay_frames_in,
                   (unsigned long long)(ast.pcm_bytes_written / 1024ULL),
                   (unsigned long long)(ast.tel_pcm_bytes_written / 1024ULL),
                   (unsigned long long)ast.call_voice_rx_pkts,
                   (unsigned long long)ast.tel_probe_ok, (unsigned long long)ast.tel_probe_reqs,
                   (unsigned long long)ast.tel_hfp_yield_ok, (unsigned long long)ast.tel_hfp_yield_reqs,
                   (unsigned long long)ast.tel_hfp_restores,
                   ast.last_peak_abs,
                   (unsigned long long)ast.underruns, (unsigned long long)ast.write_errors,
                   (unsigned long long)ast.gated_drops, (unsigned long long)ast.call_yield_drops,
                   (unsigned long long)ast.mic_reuses, (unsigned long long)ast.mic_starts);
    }
}

/* ============================================================================
 * 3. CLI Argument Parsing
 * ============================================================================ */

static const char *wfd_stage_desc(int stage) {
    switch (stage) {
        case 0:  return "delay=800ms, audio=AAC, car_mode=1664:736@30";
        case 1:  return "delay=1500ms, audio=none, car_mode=1664:736@30";
        case 2:  return "delay=1500ms, audio=none, no-car-mode(CEA[5]=1280x720p30)";
        default: return "custom";
    }
}

static void print_version(void) {
#if defined(__QNX__) || defined(__QNXNTO__)
    const char *platform = "QNX 6.6 ARMv7 softfp (MH2p P2878)";
#elif defined(_WIN32)
    const char *platform = "Windows Host Build";
#else
    const char *platform = "POSIX Host Build";
#endif
    printf("touareg_iccoacd v%s [%s]\n", TOUAREG_ICCOA_VERSION, platform);
    printf("Protocol : ICCOA CarLink Dual-Mode Wired USB AOA + Wireless bcm0 5GHz Direct Socket (v1.5=1281 / S26U v1.7=1793, sdk=%s)\n",
           ICCOA_SDK_VERSION);
    printf("Wireless : RTL8761B (0BDA:8771) Dual-Mode (Shared BT Hub %s UDP :50441<->:50442 + Standalone USB-HCI/EPATCH) + BLE 0xFCFB/UnionShare + bcm0 SoftAP(type=1002, TCP 57209 / RTP 15550 UDP+TCP)\n",
           ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE);
    printf("Defaults : %ux%u @ %ufps, dpi=%u, rtsp_delay=%ums, idle_flush=%ums, H.264-only (HEVC=off)\n",
           (unsigned)ICCOA_DEFAULT_VIDEO_W, (unsigned)ICCOA_DEFAULT_VIDEO_H,
           (unsigned)ICCOA_DEFAULT_FPS, (unsigned)ICCOA_DEFAULT_DPI,
           (unsigned)ICCOA_DEFAULT_RTSP_DELAY_MS, (unsigned)ICCOA_MPEGTS_IDLE_FLUSH_MS);
    printf("Audio    : paired %s(conn=%d) -> MPL6(156) [no ANN8 auto-fallback], mic=%s(fb=%s), persist=%s\n",
           ICCOA_AUDIO_DEFAULT_DEV, ICCOA_AUDIO_DEFAULT_CONN,
           ICCOA_AUDIO_MIC_DEFAULT_DEV, ICCOA_AUDIO_MIC_FALLBACK_DEV,
           ICCOA_DEFAULT_PERSIST_DIR);
    printf("Guards   : Wired priority + 50ms flush | Idle-only PF 30s keepalive + bcm2 AP_SCAN 0 / 300s 15s keepalive | CarPlay/HiCar interlock | BLE trusted_ids + HCI_Reset\n");
    printf("Cluster  : SHM V2 (%s, %uB) lock-free H.264 bypass + multi-brand detect + wireless CarPlay guard\n",
           CLUSTER_SHM_NAME, (unsigned)CLUSTER_SHM_V2_SIZE);
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n", prog ? prog : "touareg_iccoacd");
    printf("  --version              Print version and dual-mode protocol capabilities\n");
    printf("  --probe-only           Detect phone (0x04E8 etc., skip 0x08 SSD / 0x0BDA BT), run AOA 51/52/53,\n");
    printf("                         verify 0x18D1:0x2D0x Interface 0 (0xFF/0xFF/0x00) and exit\n");
    printf("  --res WxH              Video & screen resolution (default %ux%u)\n",
           (unsigned)ICCOA_DEFAULT_VIDEO_W, (unsigned)ICCOA_DEFAULT_VIDEO_H);
    printf("  --dpi N                Display DPI (default %u)\n", (unsigned)ICCOA_DEFAULT_DPI);
    printf("  --fps N                Target FPS (default %u)\n", (unsigned)ICCOA_DEFAULT_FPS);
    printf("  --audio-conn N         Force DSI audio conn ID (default 0 = auto paired MPL8/167->MPL6/156, no ANN8)\n");
    printf("  --audio-dev <path>     Force ALSA playback device (default auto; e.g. /dev/snd/MPL8 or /dev/snd/MPL6)\n");
    printf("  --rtsp-delay-ms <ms>   Post-(AUTH+CONTROL) delay before RTSP(7236)/UIBC(4321) (default %u, 0..10000; locks stage)\n",
           (unsigned)ICCOA_DEFAULT_RTSP_DELAY_MS);
    printf("  --wfd-no-audio         Reply wfd_audio_codecs: none in M3 (skips WFD AAC encoder; locks stage)\n");
    printf("  --wfd-no-car-mode      Omit wfd_car_display_mode & advertise CEA[5] 1280x720p30 only (locks stage)\n");
    printf("  --wfd-force-tcp-rtp    Wireless: request RTP/AVP/TCP in M3/M6 instead of RTP/AVP/UDP\n");
    printf("  --no-wireless          Disable wireless bcm0 + BLE subsystem (pure wired USB AOA)\n");
    printf("  --no-ble               Disable RTL8761B USB-HCI BLE engine (keep Wi-Fi 57209 listener)\n");
    printf("  --wireless-only        Disable wired USB AOA watcher (wireless mode only)\n");
    printf("  --ap-conf <path>       Hostapd bcm0 config path (default %s)\n", ICCOA_WIFI_AP_DEFAULT_CONF_PATH);
    printf("  --bt-hub-file <path>   Shared BT Hub port file (default %s; empty disables Hub proxy)\n",
           ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE);
    printf("  --car-bt-mac <mac>     Override 6B BLE ADV car_id with OEM classic BT MAC (aa:bb:cc:dd:ee:ff)\n");
    printf("  --wireless-pin <6dig>  Override 6-digit numeric wireless pairing PIN (default %s or %s/%s)\n",
           ICCOA_DEFAULT_WIFI_PIN, ICCOA_DEFAULT_PERSIST_DIR, ICCOA_WIFI_PIN_FILENAME);
    printf("  --persist-dir <dir>    Persistent identity/peers directory (default %s)\n",
           ICCOA_DEFAULT_PERSIST_DIR);
    printf("  --log-level N          Log verbosity 0=ERR 1=WARN 2=INFO 3=DBG 4=TRACE (default 2)\n");
    printf("  --log-path <path>      Log file path (default %s)\n", ICCOA_DEFAULT_LOG_PATH);
    printf("  -h, --help             Show this help message\n");
}

static bool parse_res_arg(const char *s, uint16_t *out_w, uint16_t *out_h) {
    if (!s || !out_w || !out_h) return false;
    unsigned w = 0, h = 0;
    if (sscanf(s, "%ux%u", &w, &h) != 2 && sscanf(s, "%uX%u", &w, &h) != 2) {
        return false;
    }
    if (w < 320u || w > 3840u || h < 240u || h > 2160u) {
        return false;
    }
    /* Align down to 16-pixel H.264 macroblock boundary */
    w &= ~15u;
    h &= ~15u;
    *out_w = (uint16_t)w;
    *out_h = (uint16_t)h;
    return true;
}

static void fill_session_wfd_opts(iccoa_session_options_t *sopts,
                                  int wfd_stage,
                                  bool cli_wfd_override,
                                  uint32_t cli_rtsp_delay_ms,
                                  bool cli_wfd_no_audio,
                                  bool cli_wfd_no_car_mode,
                                  bool cli_wfd_force_tcp_rtp) {
    sopts->wfd_profile_stage = wfd_stage;
    sopts->wfd_force_tcp_rtp = cli_wfd_force_tcp_rtp;
    if (cli_wfd_override) {
        sopts->rtsp_activate_delay_ms = cli_rtsp_delay_ms;
        sopts->wfd_disable_audio      = cli_wfd_no_audio;
        sopts->wfd_omit_car_mode      = cli_wfd_no_car_mode;
    } else if (wfd_stage == 0) {
        sopts->rtsp_activate_delay_ms = ICCOA_DEFAULT_RTSP_DELAY_MS; /* 800ms */
        sopts->wfd_disable_audio      = false;
        sopts->wfd_omit_car_mode      = false;
    } else if (wfd_stage == 1) {
        sopts->rtsp_activate_delay_ms = 1500u;
        sopts->wfd_disable_audio      = true;
        sopts->wfd_omit_car_mode      = false;
    } else {
        sopts->rtsp_activate_delay_ms = 1500u;
        sopts->wfd_disable_audio      = true;
        sopts->wfd_omit_car_mode      = true;
    }
}

/* ============================================================================
 * 4. Main Daemon Entry Point (Dual-Mode Wired USB AOA + Wireless bcm0/BLE)
 * ============================================================================ */

int main(int argc, char **argv) {
    iccoa_config_t cfg;
    iccoa_config_init_defaults(&cfg);

    bool probe_only = false;
    uint32_t probe_timeout_ms = 30000u;
    int audio_conn_id = 0; /* 0 -> auto strict paired fallback MPL8/167 -> MPL6/156 (no ANN8!) */
    const char *audio_dev = "auto";
    bool cli_wfd_override = false;
    uint32_t cli_rtsp_delay_ms = ICCOA_DEFAULT_RTSP_DELAY_MS;
    bool cli_wfd_no_audio = false;
    bool cli_wfd_no_car_mode = false;
    bool cli_wfd_force_tcp_rtp = false;
    bool cli_fps_explicit = false;
    bool cli_no_wireless = false;
    bool cli_no_ble = false;
    bool cli_wireless_only = false;
    const char *ap_conf_path = ICCOA_WIFI_AP_DEFAULT_CONF_PATH;
    bool cli_ap_conf_explicit = false;
    const char *bt_hub_file = ICCOA_BLE_BT_HUB_DEFAULT_PORT_FILE;
    bool has_bt_mac_override = false;
    uint8_t bt_mac_override[6] = {0};
    bool has_cli_wireless_pin = false;
    char cli_wireless_pin[16];
    cli_wireless_pin[0] = '\0';

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            print_version();
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--probe-only") == 0) {
            probe_only = true;
        } else if (strcmp(argv[i], "--res") == 0 && i + 1 < argc) {
            uint16_t w = 0, h = 0;
            if (!parse_res_arg(argv[++i], &w, &h)) {
                fprintf(stderr, "Invalid --res value (expected WxH, e.g. 1664x736)\n");
                return 2;
            }
            cfg.video_w  = w;
            cfg.video_h  = h;
            cfg.screen_w = w;
            cfg.screen_h = h;
        } else if (strcmp(argv[i], "--dpi") == 0 && i + 1 < argc) {
            int dpi = atoi(argv[++i]);
            if (dpi < 80 || dpi > 640) {
                fprintf(stderr, "Invalid --dpi value (80..640)\n");
                return 2;
            }
            cfg.dpi      = (uint16_t)dpi;
            cfg.real_dpi = (uint16_t)dpi;
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            int fps = atoi(argv[++i]);
            if (fps < 15 || fps > 120) {
                fprintf(stderr, "Invalid --fps value (15..120)\n");
                return 2;
            }
            cfg.fps = (uint8_t)fps;
            cli_fps_explicit = true;
        } else if (strcmp(argv[i], "--audio-conn") == 0 && i + 1 < argc) {
            int conn = atoi(argv[++i]);
            if (conn < 0 || conn > 512) {
                fprintf(stderr, "Invalid --audio-conn value (0=auto, or positive DSI conn ID)\n");
                return 2;
            }
            audio_conn_id = conn;
        } else if (strcmp(argv[i], "--audio-dev") == 0 && i + 1 < argc) {
            audio_dev = argv[++i];
        } else if (strcmp(argv[i], "--rtsp-delay-ms") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            char *endp = NULL;
            unsigned long v = strtoul(arg, &endp, 10);
            if (!arg[0] || !endp || *endp != '\0' || v > 10000ul) {
                fprintf(stderr, "Invalid --rtsp-delay-ms value (0..10000)\n");
                return 2;
            }
            cli_rtsp_delay_ms = (uint32_t)v;
            cli_wfd_override  = true;
        } else if (strcmp(argv[i], "--wfd-no-audio") == 0) {
            cli_wfd_no_audio = true;
            cli_wfd_override = true;
        } else if (strcmp(argv[i], "--wfd-no-car-mode") == 0) {
            cli_wfd_no_car_mode = true;
            cli_wfd_override    = true;
        } else if (strcmp(argv[i], "--wfd-force-tcp-rtp") == 0) {
            cli_wfd_force_tcp_rtp = true;
        } else if (strcmp(argv[i], "--no-wireless") == 0) {
            cli_no_wireless = true;
        } else if (strcmp(argv[i], "--no-ble") == 0) {
            cli_no_ble = true;
        } else if (strcmp(argv[i], "--wireless-only") == 0) {
            cli_wireless_only = true;
        } else if (strcmp(argv[i], "--ap-conf") == 0 && i + 1 < argc) {
            ap_conf_path = argv[++i];
            cli_ap_conf_explicit = true;
        } else if (strcmp(argv[i], "--bt-hub-file") == 0 && i + 1 < argc) {
            bt_hub_file = argv[++i];
        } else if (strcmp(argv[i], "--car-bt-mac") == 0 && i + 1 < argc) {
            if (!parse_mac_hex6(argv[++i], bt_mac_override)) {
                fprintf(stderr, "Invalid --car-bt-mac (expected aa:bb:cc:dd:ee:ff)\n");
                return 2;
            }
            has_bt_mac_override = true;
        } else if (strcmp(argv[i], "--wireless-pin") == 0 && i + 1 < argc) {
            const char *pin_arg = argv[++i];
            if (!iccoa_wifi_pin_is_valid(pin_arg)) {
                fprintf(stderr, "Invalid --wireless-pin (expected exactly 6 ASCII digits, e.g. 123456)\n");
                return 2;
            }
            snprintf(cli_wireless_pin, sizeof(cli_wireless_pin), "%s", pin_arg);
            has_cli_wireless_pin = true;
        } else if (strcmp(argv[i], "--persist-dir") == 0 && i + 1 < argc) {
            snprintf(cfg.persist_dir, sizeof(cfg.persist_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--log-level") == 0 && i + 1 < argc) {
            cfg.log_level = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--log-path") == 0 && i + 1 < argc) {
            snprintf(cfg.log_path, sizeof(cfg.log_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--probe-timeout") == 0 && i + 1 < argc) {
            probe_timeout_ms = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    /* Enforce Tegra K1 H.264-only invariant */
    cfg.support_hevc = false;
    cfg.work_modes   = ICCOA_WORK_MODE_NORMAL_CAST;

#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    signal(SIGINT,  on_term_signal);
    signal(SIGTERM, on_term_signal);

    (void)iccoa_log_init(cfg.log_path, cfg.log_level, true);

    bool wireless_enabled = !cli_no_wireless && !file_exists_safe(ICCOA_FLAG_NO_WIRELESS);
    bool ble_enabled      = wireless_enabled && !cli_no_ble && !file_exists_safe(ICCOA_FLAG_NO_BLE);
    bool wireless_only    = cli_wireless_only || file_exists_safe(ICCOA_FLAG_WIRELESS_ONLY);
    if (wireless_only && !wireless_enabled) {
        ICCOA_LOGW(TAG, "Both wireless-only and no-wireless active -> defaulting to wired USB AOA");
        wireless_only = false;
    }

    ICCOA_LOGI(TAG, "=== touareg_iccoacd v%s starting (%ux%u@%ufps dpi=%u persist=%s wired=%d wifi=%d ble=%d) ===",
               TOUAREG_ICCOA_VERSION, (unsigned)cfg.video_w, (unsigned)cfg.video_h,
               (unsigned)cfg.fps, (unsigned)cfg.dpi, cfg.persist_dir,
               wireless_only ? 0 : 1, wireless_enabled ? 1 : 0, ble_enabled ? 1 : 0);

    /* Ensure persist_dir (/mnt/persist_new/vw_iccoa) is mounted & writable before crypto load */
    if (cfg.persist_dir[0] != '\0') {
        uint32_t persist_attempts = 0u;
        uint32_t persist_wait_ms = probe_only ? 0u : ICCOA_PERSIST_WAIT_MAX_MS;
        int wrc = iccoa_persist_dir_wait_ready(cfg.persist_dir,
                                               persist_wait_ms,
                                               ICCOA_PERSIST_WAIT_STEP_MS,
                                               main_stop_check_cb,
                                               NULL, NULL,
                                               &persist_attempts);
        if (wrc == ICCOA_ERR_AGAIN) {
            ICCOA_LOGI(TAG, "Stop requested while waiting for persist_dir '%s' (attempts=%u)",
                       cfg.persist_dir, (unsigned)persist_attempts);
            iccoa_log_close();
            return 0;
        } else if (wrc == ICCOA_OK) {
            if (persist_attempts > 1u) {
                ICCOA_LOGI(TAG, "persist_dir '%s' became writable after %u attempts",
                           cfg.persist_dir, (unsigned)persist_attempts);
            }
        } else {
            ICCOA_LOGW(TAG, "persist_dir '%s' not writable after %u ms (%u attempts); continuing with in-memory key fallback",
                       cfg.persist_dir, (unsigned)persist_wait_ms, (unsigned)persist_attempts);
        }
    }

    /* Load or create persistent car_id, P-256 identity keypair & paired phones table */
    iccoa_crypto_ctx_t crypto;
    int rc = iccoa_crypto_init(&crypto, cfg.persist_dir);
    if (rc != ICCOA_OK) {
        ICCOA_LOGE(TAG, "iccoa_crypto_init failed: %s", iccoa_err_str(rc));
        iccoa_log_close();
        return 1;
    }
    rc = iccoa_crypto_load_or_create_identity(&crypto, &cfg);
    if (rc != ICCOA_OK) {
        ICCOA_LOGW(TAG, "Persistent identity load/save returned %s (continuing with in-memory key)",
                   iccoa_err_str(rc));
    }

    /* Resolve independent 6-digit wireless pairing PIN (keeps wired cfg.usb_pin 100% untouched!) */
    const char *wifi_pin_source = "default(123456)";
    if (has_cli_wireless_pin) {
        snprintf(cfg.wifi_pin, sizeof(cfg.wifi_pin), "%s", cli_wireless_pin);
        wifi_pin_source = "cli";
    } else if (cfg.persist_dir[0] != '\0') {
        char pin_path[300];
        snprintf(pin_path, sizeof(pin_path), "%s/%s", cfg.persist_dir, ICCOA_WIFI_PIN_FILENAME);
        if (iccoa_config_load_wifi_pin_file(&cfg, pin_path)) {
            wifi_pin_source = ICCOA_WIFI_PIN_FILENAME;
        }
    }

    if (probe_only) {
        int prc = iccoa_usb_aoa_probe_only(&cfg, probe_timeout_ms);
        iccoa_crypto_free(&crypto);
        iccoa_log_close();
        return (prc == ICCOA_OK) ? 0 : 1;
    }

    /* Clean any stale bridge flags from an unexpected previous crash and write PID file */
    remove_file_safe(ICCOA_FLAG_INTERCEPT);
    remove_file_safe(ICCOA_FLAG_REQUIRE_HB);
    remove_file_safe(ICCOA_FLAG_QUIET);
    remove_file_safe(ICCOA_FLAG_NATIVE59_ENABLE);
    remove_file_safe(ICCOA_FLAG_VIDEO_ACTIVE);
    write_pid_file(ICCOA_PID_FILE);

    /* Initialize P2878 subsystems: NVDEC, Audio, Vehicle, Cluster SHM, Wi-Fi AP, USB AOA, BLE HCI */
    iccoa_nvdec_config_t nv_cfg;
    memset(&nv_cfg, 0, sizeof(nv_cfg));
    nv_cfg.win_x       = ICCOA_CENTER_WIN_X;
    nv_cfg.win_y       = ICCOA_CENTER_WIN_Y;
    nv_cfg.win_w       = ICCOA_CENTER_WIN_W;
    nv_cfg.win_h       = ICCOA_CENTER_WIN_H;
    nv_cfg.target_fps  = cli_fps_explicit ? (int)cfg.fps : (int)ICCOA_WIRED_DEFAULT_FPS;
    nv_cfg.fill_mode   = ICCOA_FILL_LETTER;
    nv_cfg.render_mode = ICCOA_RENDER_NATIVE59;
    iccoa_nvdec_t *nvdec = iccoa_nvdec_create(&nv_cfg);

    iccoa_audio_config_t au_cfg;
    memset(&au_cfg, 0, sizeof(au_cfg));
    au_cfg.playback_dev = audio_dev;
    au_cfg.dsi_conn_id  = audio_conn_id;
    au_cfg.mic_dev      = ICCOA_AUDIO_MIC_DEFAULT_DEV;
    au_cfg.start_worker = 1;
    au_cfg.mic_duck_q8  = ICCOA_AUDIO_GAIN_MIC_MUTE_Q8;
    iccoa_audio_t *audio = iccoa_audio_create(&au_cfg);

    daemon_bridge_t bridge;
    memset(&bridge, 0, sizeof(bridge));
#ifdef _WIN32
    InitializeCriticalSection(&bridge.lock);
#else
    pthread_mutex_init(&bridge.lock, NULL);
#endif

    iccoa_vehicle_config_t veh_cfg;
    memset(&veh_cfg, 0, sizeof(veh_cfg));
    veh_cfg.plus_http_port = ICCOA_VEHICLE_HTTP_PORT;
    veh_cfg.udp_port       = ICCOA_VEHICLE_UDP_PORT;
    veh_cfg.on_status      = veh_cb_status;
    veh_cfg.on_touch       = veh_cb_touch;
    veh_cfg.on_view_rect   = veh_cb_view_rect;
    veh_cfg.on_power       = veh_cb_power;
    veh_cfg.on_dock_hide   = veh_cb_dock_hide;
    veh_cfg.on_key_event   = veh_cb_key_event;
    veh_cfg.user           = &bridge;

    iccoa_vehicle_t *vehicle = iccoa_vehicle_create(&veh_cfg);
    bridge.vehicle = vehicle;
    if (vehicle) {
        (void)iccoa_vehicle_start(vehicle);
    }

    iccoa_cluster_shm_t *cluster_shm = iccoa_cluster_shm_create(NULL);

    /* Always instantiate iccoa_wifi_ap for unified CarPlay/HiCar/proj_owner interlocks */
    iccoa_wifi_ap_config_t ap_cfg;
    iccoa_wifi_ap_config_init(&ap_cfg);
    ap_cfg.ap_conf_path = ap_conf_path;
    if (cli_ap_conf_explicit) {
        ap_cfg.ap_conf_fallback_path = "";
    }
    iccoa_wifi_ap_t *wifi_ap = iccoa_wifi_ap_create(&ap_cfg);
    bridge.wifi_ap = wifi_ap;

    iccoa_usb_aoa_t *usb = NULL;
    iccoa_transport_t usb_tr;
    memset(&usb_tr, 0, sizeof(usb_tr));

    iccoa_ble_usb_t *ble_usb = NULL;
    iccoa_ble_hci_t *ble     = NULL;
    iccoa_session_t *wifi_sess = NULL;
    bool wifi_hooks_active = false;
    bool ble_paused = false;
    uint64_t last_synced_peers_gen = 0u;

    if (!wireless_only) {
        usb = iccoa_usb_aoa_create(&cfg);
        if (usb) {
            iccoa_usb_aoa_set_apple_cb(usb, usb_cb_apple_change, &bridge);
        }
        if (!usb || iccoa_usb_aoa_start(usb) != ICCOA_OK) {
            ICCOA_LOGE(TAG, "Failed to start QNX USB AOA host controller");
            if (!wireless_enabled) {
                goto cleanup;
            }
            ICCOA_LOGW(TAG, "Continuing in wireless-only degraded mode after USB AOA start failure");
            if (usb) {
                iccoa_usb_aoa_destroy(usb);
                usb = NULL;
            }
        } else {
            usb_tr = iccoa_usb_aoa_as_transport(usb);
            bool has_apple = iccoa_usb_aoa_has_apple_device(usb);
            if (vehicle) {
                iccoa_vehicle_set_usb_apple_present(vehicle, has_apple);
            }
            if (wifi_ap) {
                iccoa_wifi_ap_set_usb_apple_present(wifi_ap, has_apple);
            }
        }
    }

    /* Wireless SoftAP bcm0 credentials sync + initial PF merge + RTL8761B BLE bring-up */
    iccoa_wifi_ap_info_t ap_info;
    memset(&ap_info, 0, sizeof(ap_info));
    iccoa_ble_wifi_creds_t last_ble_creds;
    memset(&last_ble_creds, 0, sizeof(last_ble_creds));
    bool ap_creds_ready = false;

    if (wireless_enabled && wifi_ap) {
        int irc = iccoa_wifi_ap_refresh_info(wifi_ap, &ap_info);
        ap_creds_ready = ap_info_creds_ready(&ap_info);
        if (irc == ICCOA_OK && ap_creds_ready) {
            const char *band = (ap_info.freq_mhz >= 5000u) ? "5GHz"
                             : ((ap_info.freq_mhz >= 2400u) ? "2.4GHz" : "unknown");
            ICCOA_LOGI(TAG, "SoftAP %s ready (conf=%s): ssid='%s' ip=%s band=%s ch=%d(%uMHz) bssid=%s hidden=%d psk_len=%u",
                       ap_info.iface, ap_info.conf_path[0] ? ap_info.conf_path : ap_conf_path,
                       ap_info.ssid, ap_info.ip_addr, band,
                       ap_info.channel, (unsigned)ap_info.freq_mhz,
                       ap_info.has_bssid ? ap_info.bssid : "n/a",
                       ap_info.ssid_hidden ? 1 : 0, (unsigned)strlen(ap_info.psk));
        } else {
            ICCOA_LOGW(TAG, "SoftAP config '%s'%s not ready yet (%s, valid=%d, psk_len=%u); BLE adv paused & polling every %ums",
                       ap_conf_path, cli_ap_conf_explicit ? "" : " (or /tmp/ap.config.bcm1)",
                       iccoa_err_str(irc), ap_info.valid ? 1 : 0,
                       (unsigned)strlen(ap_info.psk), (unsigned)ICCOA_AP_CRED_SYNC_BOOT_MS);
            (void)iccoa_wifi_ap_get_info(wifi_ap, &ap_info);
            ap_creds_ready = ap_info_creds_ready(&ap_info);
        }

        int pfrc = iccoa_wifi_ap_ensure_pf_rules(wifi_ap);
        if (pfrc == ICCOA_ERR_AGAIN) {
            ICCOA_LOGI(TAG, "Initial PF ensure deferred cleanly (waiting startupFinishedFlag / ALTQ settle; keepalive will auto-apply)");
        } else if (pfrc != ICCOA_OK && pfrc != ICCOA_ERR_UNSUPPORTED) {
            ICCOA_LOGW(TAG, "Initial PF ensure returned %s (30s keepalive will retry safely)",
                       iccoa_err_str(pfrc));
        }

        fill_ble_creds_from_ap(&cfg, &ap_info, &last_ble_creds);

        if (ble_enabled) {
            iccoa_ble_hci_config_t ble_cfg;
            iccoa_ble_hci_config_init_defaults(&ble_cfg);
            ble_cfg.wifi = last_ble_creds;
            snprintf(ble_cfg.hub_port_file, sizeof(ble_cfg.hub_port_file), "%s",
                     bt_hub_file ? bt_hub_file : "");
            ble_cfg.has_car_id_override = true;
            if (has_bt_mac_override) {
                memcpy(ble_cfg.car_id, bt_mac_override, 6u);
            } else {
                memcpy(ble_cfg.car_id, cfg.car_id_bytes, 6u);
            }
            bool init_blocked = !ap_creds_ready ||
                                main_eval_interlock(vehicle, wifi_ap, &bridge, NULL) ||
                                main_usb_is_attached(usb, &usb_tr, wireless_only);
            ble_cfg.start_paused = init_blocked;
            ble_paused           = init_blocked;

            iccoa_ble_hci_callbacks_t ble_cbs;
            memset(&ble_cbs, 0, sizeof(ble_cbs));
            ble_cbs.on_client_info = ble_cb_client_info;
            ble_cbs.on_notify_sent = ble_cb_notify_sent;
            ble_cbs.user           = &bridge;

            ble_usb = iccoa_ble_usb_create();
            if (ble_usb) {
                iccoa_ble_usb_set_hub_port_file(ble_usb, ble_cfg.hub_port_file, ble_cfg.hub_ttl_sec);
                iccoa_ble_hub_info_t hub_info;
                bool hub_alive = iccoa_ble_hub_probe(ble_cfg.hub_port_file, 0u,
                                                     ble_cfg.hub_ttl_sec, &hub_info);
                if (hub_alive) {
                    /* Shared BT Hub (touareg_hicard v2.0) is alive: NEVER touch direct USB! */
                    ICCOA_LOGI(TAG, "Shared BT Hub detected (%s -> 127.0.0.1:%u bt_mac=%s) -> starting BLE in Hub Proxy mode",
                               ble_cfg.hub_port_file, (unsigned)hub_info.port,
                               hub_info.has_bt_mac ? hub_info.bt_mac : "pending");
                } else {
                    /* Do NOT pre-call iccoa_ble_usb_start() here: iccoa_ble_hci owns acquire()/release()
                     * exclusively so a Hub arriving at startup can NEVER leave an untracked USB handle! */
                    ICCOA_LOGI(TAG, "Shared BT Hub absent at startup (%s) -> BLE worker will acquire direct RTL8761B USB on demand",
                               ble_cfg.hub_port_file);
                }

                ble = iccoa_ble_hci_create(iccoa_ble_usb_as_transport(ble_usb), &ble_cfg, &ble_cbs);
                if (ble) {
                    /* v2.0.7: Seed persisted peers.bin trusted_ids BEFORE starting BLE worker
                     * so the very first Hub iccoa_sync & Direct USB ...9101 accept paired peers! */
                    main_sync_trusted_ids_to_ble(&crypto, ble, &last_synced_peers_gen, "startup");
                }
                if (ble && iccoa_ble_hci_start(ble) == ICCOA_OK) {
                    ICCOA_LOGI(TAG, "BLE engine started (mode=%s start_paused=%d ap_creds_ready=%d)",
                               hub_alive ? "BT_HUB_PROXY" : "DIRECT_USB_HCI",
                               init_blocked ? 1 : 0, ap_creds_ready ? 1 : 0);
                } else {
                    ICCOA_LOGW(TAG, "BLE HCI engine failed to start -> degrading cleanly to wired/Wi-Fi");
                    if (ble) { iccoa_ble_hci_destroy(ble); ble = NULL; }
                    iccoa_ble_usb_stop(ble_usb);
                    iccoa_ble_usb_destroy(ble_usb);
                    ble_usb = NULL;
                }
            } else {
                ICCOA_LOGW(TAG, "RTL8761B USB-HCI watcher allocation failed -> degrading cleanly (wired USB AOA 100%% unaffected)");
            }
        }
    }

    ICCOA_LOGI(TAG, "Daemon v%s ready (car_id=%s, usb_pin=%s, wifi_pin_src=%s, wired=%s, wireless=%s, ble=%s)",
               TOUAREG_ICCOA_VERSION, cfg.car_id, cfg.usb_pin, wifi_pin_source,
               usb ? "ON" : "OFF",
               wireless_enabled ? "ON" : "OFF",
               ble ? "ON" : "OFF");

    /* Daemon-level cross-session WFD M6-403 adaptive fallback state (Stage 0 -> 1 -> 2). */
    int  wfd_stage = cli_wfd_override
        ? (cli_wfd_no_car_mode ? 2 : (cli_wfd_no_audio ? 1 : 0))
        : 0;
    bool wfd_stage_locked = cli_wfd_override;
    if (cli_wfd_override) {
        ICCOA_LOGI(TAG, "WFD profile locked by CLI override (rtsp_delay=%ums, audio=%s, car_mode=%s)",
                   (unsigned)cli_rtsp_delay_ms,
                   cli_wfd_no_audio ? "none" : "AAC",
                   cli_wfd_no_car_mode ? "omitted(CEA5-720p30)" : "enabled");
    }

    uint64_t last_ap_sync_ms       = iccoa_monotonic_ms();
    uint64_t last_owner_hb_ms      = 0u;
    uint64_t last_bcm2_suppress_ms = 0u;
    uint64_t last_wifi_bind_try_ms = 0u;
    uint64_t wifi_hs_arm_ms        = 0u;
    uint64_t last_seen_peer_gen    = 0u;

    while (!should_stop()) {
        uint64_t now_ms = iccoa_monotonic_ms();

        /* 1. Periodic Display 4 Cluster SHM reconnect tick when idle */
        if (cluster_shm && (!wifi_sess || !iccoa_session_has_peer(wifi_sess)) &&
            (iccoa_cluster_shm_is_active(cluster_shm) ||
             iccoa_cluster_shm_is_reconnecting(cluster_shm))) {
            bool cp_wait = main_eval_interlock(vehicle, wifi_ap, &bridge, NULL);
            iccoa_cluster_shm_tick(cluster_shm, now_ms, cp_wait);
        }

        /* 2. Periodic 30s PF keepalive (IDLE-ONLY: skipped whenever wireless peer/hooks active to
         *    prevent 100~400ms synchronous system("pfctl") freezes on the main RX thread!) &
         *    /tmp/ap.config.bcm0 credential hot-sync (1.5s boot poll -> 10s steady refresh) */
        if (wireless_enabled && wifi_ap) {
            bool wifi_active_now = wifi_hooks_active ||
                                   (wifi_sess != NULL && iccoa_session_has_peer(wifi_sess));
            if (!wifi_active_now) {
                (void)iccoa_wifi_ap_check_pf_keepalive(wifi_ap, now_ms);
            }

            uint32_t ap_sync_interval = ap_creds_ready ? ICCOA_AP_CRED_SYNC_MS : ICCOA_AP_CRED_SYNC_BOOT_MS;
            if (now_ms >= last_ap_sync_ms && (now_ms - last_ap_sync_ms) >= ap_sync_interval) {
                last_ap_sync_ms = now_ms;
                iccoa_wifi_ap_info_t fresh_info;
                if (iccoa_wifi_ap_refresh_info(wifi_ap, &fresh_info) == ICCOA_OK) {
                    bool was_ready = ap_creds_ready;
                    ap_info        = fresh_info;
                    ap_creds_ready = ap_info_creds_ready(&ap_info);
                    iccoa_ble_wifi_creds_t new_creds;
                    fill_ble_creds_from_ap(&cfg, &ap_info, &new_creds);
                    if (!ble_creds_equal(&last_ble_creds, &new_creds)) {
                        last_ble_creds = new_creds;
                        if (ble) {
                            (void)iccoa_ble_hci_update_wifi_creds(ble, &new_creds);
                        }
                        if (wifi_sess) {
                            /* v2.0.8: 2.4GHz (<5000MHz) prefers RTP/AVP/TCP (zero video loss/macroblocking);
                             * 5GHz (>=5000MHz) prefers RTP/AVP/UDP (auto RTSP 461 TCP fallback). */
                            bool prefer_rtp_tcp = (ap_info.freq_mhz > 0u && ap_info.freq_mhz < 5000u);
                            iccoa_session_set_wifi_prefer_rtp_tcp(wifi_sess, prefer_rtp_tcp);
                            iccoa_session_set_wifi_freq_mhz(wifi_sess, ap_info.freq_mhz);
                        }
                        ICCOA_LOGI(TAG, "Synced updated bcm0 creds to BLE: ssid='%s' ch=%u(%uMHz) ip=%s port=%u type=%d ready=%d",
                                   new_creds.ssid, (unsigned)new_creds.channel,
                                   (unsigned)new_creds.freq_mhz, new_creds.ip,
                                   (unsigned)new_creds.port, (int)new_creds.wifi_type,
                                   ap_creds_ready ? 1 : 0);
                    }
                    if (!ap_creds_ready) {
                        main_set_ble_paused(ble, &ble_paused, true, "ap_creds_invalid");
                    } else if (!was_ready) {
                        (void)iccoa_wifi_ap_ensure_pf_rules(wifi_ap);
                        if (!wifi_sess) {
                            last_wifi_bind_try_ms = 0u;
                        }
                        bool blocked_now = main_eval_interlock(vehicle, wifi_ap, &bridge, NULL) ||
                                           main_usb_is_attached(usb, &usb_tr, wireless_only) ||
                                           wifi_hooks_active ||
                                           (wifi_sess != NULL && iccoa_session_has_peer(wifi_sess));
                        if (!blocked_now) {
                            main_set_ble_paused(ble, &ble_paused, false, "late_ap_creds_ready");
                        }
                    }
                }
            }
        }

        /* 3. Evaluate CarPlay / HiCar / Power interlocks & USB AOA presence */
        uint32_t il_mask = ICCOA_INTERLOCK_NONE;
        bool interlock_blocked = main_eval_interlock(vehicle, wifi_ap, &bridge, &il_mask);
        bool usb_attached      = main_usb_is_attached(usb, &usb_tr, wireless_only);
        iccoa_xport_mode_t pref = iccoa_chan_bus_select_preferred_mode(
            usb_attached, wireless_enabled, interlock_blocked);

        /* ====================================================================
         * MODE A: WIRED USB AOA (ABSOLUTE PRIORITY OVER WIRELESS!)
         * ==================================================================== */
        if (pref == ICCOA_XPORT_USB_AOA && usb != NULL) {
            /* Pause BLE immediately so no wireless phone attempts concurrent connect */
            main_set_ble_paused(ble, &ble_paused, true, "wired_usb_priority");

            /* Tear down any standby/active wireless session with 50ms flush before USB AOA */
            if (wifi_sess) {
                bridge_lock(&bridge);
                if (bridge.active_sess == wifi_sess) {
                    bridge.active_sess = NULL;
                }
                bridge_unlock(&bridge);
                if (iccoa_session_has_peer(wifi_sess)) {
                    ICCOA_LOGI(TAG, "Wired USB AOA inserted -> 50ms flush tearing down wireless session");
                    iccoa_session_graceful_flush_disconnect(wifi_sess, ICCOA_CHAN_BUS_SWITCH_FLUSH_MS);
                } else {
                    iccoa_session_disconnect(wifi_sess);
                }
                iccoa_session_destroy(wifi_sess);
                wifi_sess = NULL;
                last_seen_peer_gen = 0u;
                last_wifi_bind_try_ms = 0u;
            }
            if (wifi_hooks_active && wifi_ap) {
                iccoa_wifi_ap_on_session_end(wifi_ap);
                wifi_hooks_active = false;
                wifi_hs_arm_ms    = 0u;
            }
            if (audio) {
                iccoa_audio_set_wireless_mode(audio, false);
            }

            /* Claim /tmp/proj_owner.state=iccoa_usb */
            bool usb_owner_claimed = false;
            if (wifi_ap) {
                if (iccoa_wifi_ap_owner_try_claim(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_OK) {
                    usb_owner_claimed = true;
                }
                last_owner_hb_ms = iccoa_monotonic_ms();
            }

            iccoa_config_t wired_cfg = cfg;
            if (!cli_fps_explicit) {
                wired_cfg.fps = file_exists_safe(ICCOA_FLAG_FPS_30)
                                    ? (uint8_t)ICCOA_WIRELESS_DEFAULT_FPS
                                    : (uint8_t)ICCOA_WIRED_DEFAULT_FPS;
            }

            iccoa_session_options_t sopts;
            memset(&sopts, 0, sizeof(sopts));
            sopts.cfg                 = &wired_cfg;
            sopts.crypto              = &crypto;
            sopts.nvdec               = nvdec;
            sopts.audio               = audio;
            sopts.vehicle             = vehicle;
            sopts.cluster_shm         = cluster_shm;
            sopts.wifi_ap             = wifi_ap;
            sopts.probed_vid          = iccoa_usb_aoa_get_last_probed_vid(usb, iccoa_monotonic_ms());
            sopts.usb_idle_timeout_ms = ICCOA_USB_IDLE_TIMEOUT_MS;
            sopts.heartbeat_ms        = ICCOA_HEARTBEAT_INTERVAL_MS;
            fill_session_wfd_opts(&sopts, wfd_stage, cli_wfd_override,
                                  cli_rtsp_delay_ms, cli_wfd_no_audio,
                                  cli_wfd_no_car_mode, false);

            ICCOA_LOGI(TAG, "AOA USB transport connected -> starting ICCOA wired session (fps=%u stage=%d locked=%d rtsp_delay=%ums audio=%s car_mode=%s)",
                       (unsigned)wired_cfg.fps,
                       sopts.wfd_profile_stage, wfd_stage_locked ? 1 : 0,
                       (unsigned)sopts.rtsp_activate_delay_ms,
                       sopts.wfd_disable_audio ? "none" : "AAC",
                       sopts.wfd_omit_car_mode ? "omitted(CEA5-720p30)" : "enabled");

            if (audio) {
                iccoa_audio_set_wireless_mode(audio, false);
                iccoa_audio_reset_primary_route(audio);
            }

            iccoa_session_t *sess = iccoa_session_create(usb_tr, &sopts);
            if (!sess) {
                ICCOA_LOGE(TAG, "iccoa_session_create(USB_AOA) failed");
                if (usb_tr.ops && usb_tr.ops->close_session) usb_tr.ops->close_session(usb_tr.impl);
                if (wifi_ap) iccoa_wifi_ap_owner_release(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_USB);
                iccoa_sleep_ms(500u);
                continue;
            }

            main_seed_session_vehicle_state(&bridge, vehicle, sess);

            uint64_t last_yield_check_ms = 0u;
            bool     prev_cp_now         = false;
            while (!should_stop() && iccoa_session_is_alive(sess)) {
                int prc = iccoa_session_poll_once(sess, 5u);
                if (prc < 0) {
                    break;
                }
                for (int burst = 0; prc > 0 && burst < 128 && !should_stop() && iccoa_session_is_alive(sess); burst++) {
                    prc = iccoa_session_poll_once(sess, 0u);
                }
                if (prc < 0) {
                    break;
                }
                uint64_t t_now = iccoa_monotonic_ms();
                if (wifi_ap) {
                    bool cp_now = (vehicle != NULL) && iccoa_vehicle_is_carplay_active(vehicle);
                    iccoa_wifi_ap_set_carplay_hint(wifi_ap, cp_now);
                    if (cp_now != prev_cp_now || last_yield_check_ms == 0u ||
                        t_now < last_yield_check_ms ||
                        (t_now - last_yield_check_ms) >= ICCOA_OWNER_YIELD_POLL_MS) {
                        prev_cp_now         = cp_now;
                        last_yield_check_ms = t_now;
                        bool yield_now      = iccoa_wifi_ap_should_yield(wifi_ap, NULL);
                        if (yield_now) {
                            if (usb_owner_claimed) {
                                ICCOA_LOGI(TAG, "MODE A yield triggered (CarPlay/HiCar) -> immediately releasing owner=%s",
                                           ICCOA_WIFI_OWNER_ICCOA_USB);
                                iccoa_wifi_ap_owner_release(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_USB);
                                usb_owner_claimed = false;
                            }
                        } else if (!usb_owner_claimed) {
                            if (iccoa_wifi_ap_owner_try_claim(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_USB) == ICCOA_OK) {
                                usb_owner_claimed = true;
                                last_owner_hb_ms  = t_now;
                                ICCOA_LOGI(TAG, "MODE A yield cleared -> reclaimed owner=%s",
                                           ICCOA_WIFI_OWNER_ICCOA_USB);
                            }
                        }
                    }
                    if (usb_owner_claimed && t_now >= last_owner_hb_ms &&
                        (t_now - last_owner_hb_ms) >= ICCOA_OWNER_HB_MS) {
                        (void)iccoa_wifi_ap_owner_heartbeat(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_USB);
                        last_owner_hb_ms = t_now;
                    }
                    /* v2.0.3 P0 FIX: PF keepalive runs only in idle/wireless outer loop;
                     * never invoke popen("pfctl") inside wired USB AOA active playback loop! */
                }
                if (iccoa_session_tick(sess, t_now) != ICCOA_OK) {
                    break;
                }
                if (ble && iccoa_crypto_get_peers_gen(&crypto) != last_synced_peers_gen) {
                    main_sync_trusted_ids_to_ble(&crypto, ble, &last_synced_peers_gen, "wired_peer_paired");
                }
            }

            bridge_lock(&bridge);
            bridge.active_sess = NULL;
            bridge_unlock(&bridge);

            iccoa_session_stats_t sst;
            iccoa_session_get_stats(sess, &sst);
            main_log_session_summary("USB_AOA", wfd_stage, &sst, audio);

            if (sst.rtsp_m6_ok) {
                if (!wfd_stage_locked) {
                    wfd_stage_locked = true;
                    ICCOA_LOGI(TAG, "WFD M6 SUCCEEDED at stage=%d -> locking profile for this boot",
                               wfd_stage);
                }
            } else if (!wfd_stage_locked && sst.rtsp_m6_403) {
                int prev_stage = wfd_stage;
                wfd_stage = (wfd_stage + 1) % 3;
                ICCOA_LOGW(TAG, "WFD M6 returned non-200/403 at stage=%d -> next connect will use stage=%d (%s)",
                           prev_stage, wfd_stage, wfd_stage_desc(wfd_stage));
            }

            iccoa_session_disconnect(sess);
            iccoa_session_destroy(sess);
            if (sst.need_usb_soft_reset && usb_tr.ops && usb_tr.ops->reset_device) {
                ICCOA_LOGW(TAG, "Session requested USB AOA soft reset -> issuing tr.ops->reset_device() on main thread");
                (void)usb_tr.ops->reset_device(usb_tr.impl);
            }
            if (usb_tr.ops && usb_tr.ops->close_session) {
                usb_tr.ops->close_session(usb_tr.impl);
            }

            /* Release iccoa_usb owner lock and resume BLE advertising if clear & creds ready */
            if (wifi_ap) {
                iccoa_wifi_ap_owner_release(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_USB);
            }
            if (!should_stop()) {
                bool still_blocked = !ap_creds_ready ||
                                     main_eval_interlock(vehicle, wifi_ap, &bridge, NULL) ||
                                     main_usb_is_attached(usb, &usb_tr, wireless_only);
                main_set_ble_paused(ble, &ble_paused, still_blocked,
                                    still_blocked ? "post_usb_still_blocked" : "usb_unplugged_resume_ble");
                last_wifi_bind_try_ms = 0u;
                iccoa_sleep_ms(300u);
            }
            continue;
        }

        /* ====================================================================
         * MODE B: WIRELESS bcm0 5GHz DIRECT SOCKET STANDBY & ACTIVE SESSION
         * ==================================================================== */
        if (pref == ICCOA_XPORT_WIFI_DIRECT) {
            /* Bring up wireless standby listener session (57209/TCP + 15550/UDP+TCP) if absent */
            if (!wifi_sess &&
                (last_wifi_bind_try_ms == 0u || now_ms < last_wifi_bind_try_ms ||
                 (now_ms - last_wifi_bind_try_ms) >= ICCOA_WIFI_BIND_RETRY_MS)) {
                last_wifi_bind_try_ms = now_ms;

                iccoa_chan_bus_wifi_cfg_t wcfg;
                iccoa_chan_bus_wifi_cfg_init(&wcfg);
                wcfg.bind_ip = (ap_info.ip_addr[0] != '\0') ? ap_info.ip_addr : ICCOA_WIFI_AP_DEFAULT_IP;

                bool prefer_rtp_tcp = (ap_info.freq_mhz > 0u && ap_info.freq_mhz < 5000u);
                iccoa_session_options_t sopts;
                memset(&sopts, 0, sizeof(sopts));
                sopts.cfg                 = &cfg;
                sopts.crypto              = &crypto;
                sopts.nvdec               = nvdec;
                sopts.audio               = audio;
                sopts.vehicle             = vehicle;
                sopts.cluster_shm         = cluster_shm;
                sopts.wifi_ap             = wifi_ap;
                sopts.pin_override        = cfg.wifi_pin;
                sopts.wifi_prefer_rtp_tcp = prefer_rtp_tcp;
                sopts.wifi_freq_mhz       = ap_info.freq_mhz;
                sopts.usb_idle_timeout_ms = ICCOA_USB_IDLE_TIMEOUT_MS;
                sopts.heartbeat_ms        = ICCOA_HEARTBEAT_INTERVAL_MS;
                fill_session_wfd_opts(&sopts, wfd_stage, cli_wfd_override,
                                      cli_rtsp_delay_ms, cli_wfd_no_audio,
                                      cli_wfd_no_car_mode, cli_wfd_force_tcp_rtp);

                wifi_sess = iccoa_session_create_wifi(&wcfg, &sopts);
                if (!wifi_sess && strcmp(wcfg.bind_ip, "0.0.0.0") != 0) {
                    /* Early boot fallback when bcm0 IP isn't assigned yet (PF still restricts to bcm0!) */
                    ICCOA_LOGW(TAG, "WIFI_DIRECT bind on %s failed -> falling back to 0.0.0.0 (PF guarded on bcm0)",
                               wcfg.bind_ip);
                    wcfg.bind_ip = "0.0.0.0";
                    wifi_sess = iccoa_session_create_wifi(&wcfg, &sopts);
                }
                if (wifi_sess) {
                    iccoa_session_set_pin_override(wifi_sess, cfg.wifi_pin);
                    last_seen_peer_gen = iccoa_session_get_peer_gen(wifi_sess);
                    main_seed_session_vehicle_state(&bridge, vehicle, wifi_sess);
                    ICCOA_LOGI(TAG, "WIFI_DIRECT standby ready (AUTH :57209/tcp + RTP :15550/udp+tcp, stage=%d, wifi_pin_src=%s, rtp_pref=%s, freq=%uMHz)",
                               wfd_stage, wifi_pin_source,
                               (cli_wfd_force_tcp_rtp || prefer_rtp_tcp) ? "TCP" : "UDP",
                               (unsigned)ap_info.freq_mhz);
                }
            }

            /* Check BLE UnionShare ...9101 handshake trigger from BLE worker thread
             * (v2.0.3 P0: NEVER overwrite wifi_sess fixed 6-digit cfg.wifi_pin with client code!) */
            bool hs_now = false;
            char hs_alt_pin[16];
            hs_alt_pin[0] = '\0';
            bridge_lock(&bridge);
            if (bridge.ble_handshake_pending) {
                hs_now = true;
                bridge.ble_handshake_pending = false;
                if (bridge.ble_pending_alt_pin[0] != '\0' &&
                    now_ms >= bridge.ble_pending_alt_pin_ms &&
                    (now_ms - bridge.ble_pending_alt_pin_ms) <= 60000u) {
                    snprintf(hs_alt_pin, sizeof(hs_alt_pin), "%s", bridge.ble_pending_alt_pin);
                }
                bridge.ble_pending_alt_pin[0] = '\0';
                bridge.ble_pending_alt_pin_ms = 0u;
            }
            bridge_unlock(&bridge);

            if (hs_now && wifi_sess) {
                iccoa_session_set_alt_pin_override(wifi_sess, hs_alt_pin[0] ? hs_alt_pin : NULL);
            }

            if (hs_now) {
                if (!wifi_hooks_active && wifi_ap) {
                    int hrc = iccoa_wifi_ap_on_session_start(wifi_ap);
                    if (hrc == ICCOA_OK) {
                        (void)iccoa_wifi_ap_owner_try_claim(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_WIFI);
                        wifi_hooks_active     = true;
                        wifi_hs_arm_ms        = now_ms;
                        last_owner_hb_ms      = now_ms;
                        last_bcm2_suppress_ms = now_ms;
                        if (audio) {
                            iccoa_audio_set_wireless_mode(audio, true);
                        }
                        main_set_ble_paused(ble, &ble_paused, true, "ble_handshake_wifi_start");
                    } else {
                        ICCOA_LOGW(TAG, "BLE handshake wireless start blocked by interlock (%s)",
                                   iccoa_err_str(hrc));
                        main_set_ble_paused(ble, &ble_paused, true, "interlock_blocked_hs");
                    }
                }
            }

            /* Ensure BLE advertising matches standby vs active state (strictly gated on ap_creds_ready) */
            bool has_wifi_peer = (wifi_sess != NULL) && iccoa_session_has_peer(wifi_sess);
            if (!has_wifi_peer && !wifi_hooks_active) {
                main_set_ble_paused(ble, &ble_paused, !ap_creds_ready,
                                    ap_creds_ready ? "wireless_standby" : "wireless_standby_wait_ap_creds");
            }

            if (wifi_sess) {
                uint32_t poll_ms = has_wifi_peer ? 5u : 25u;
                int prc = iccoa_session_poll_once(wifi_sess, poll_ms);
                if (prc > 0) {
                    for (int burst = 0; prc > 0 && burst < 64 && !should_stop() && iccoa_session_is_alive(wifi_sess); burst++) {
                        prc = iccoa_session_poll_once(wifi_sess, 0u);
                    }
                }

                uint64_t t_now        = iccoa_monotonic_ms();
                has_wifi_peer         = iccoa_session_has_peer(wifi_sess);
                uint64_t cur_peer_gen = iccoa_session_get_peer_gen(wifi_sess);
                bool new_peer_edge    = has_wifi_peer && (cur_peer_gen != last_seen_peer_gen);

                if (has_wifi_peer) {
                    /* Peer dialed 57209 -> clear BLE pre-connect arm timeout unconditionally */
                    wifi_hs_arm_ms = 0u;

                    /* If phone connected directly to 57209 without preceding BLE trigger, arm wireless hooks now */
                    if (!wifi_hooks_active) {
                        if (wifi_ap) {
                            int hrc = iccoa_wifi_ap_on_session_start(wifi_ap);
                            if (hrc != ICCOA_OK) {
                                ICCOA_LOGW(TAG, "Incoming wireless 57209 blocked by interlock (%s) -> dropping peer",
                                           iccoa_err_str(hrc));
                                main_set_ble_paused(ble, &ble_paused, true, "wifi_blocked_interlock");
                                iccoa_session_reset_wifi_peer(wifi_sess);
                                iccoa_session_set_pin_override(wifi_sess, cfg.wifi_pin);
                                last_seen_peer_gen = iccoa_session_get_peer_gen(wifi_sess);
                                continue;
                            }
                            (void)iccoa_wifi_ap_owner_try_claim(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_WIFI);
                        }
                        wifi_hooks_active     = true;
                        last_owner_hb_ms      = t_now;
                        last_bcm2_suppress_ms = t_now;
                        main_set_ble_paused(ble, &ble_paused, true, "wifi_peer_active");
                    }

                    /* On EVERY new wireless peer, enable wireless audio profile, reset audio route & enforce local fixed 6-digit wifi_pin */
                    if (new_peer_edge) {
                        last_seen_peer_gen = cur_peer_gen;
                        iccoa_session_set_pin_override(wifi_sess, cfg.wifi_pin);
                        if (audio) {
                            iccoa_audio_set_wireless_mode(audio, true);
                            iccoa_audio_reset_primary_route(audio);
                        }
                        ICCOA_LOGI(TAG, "Wireless peer active (gen=%llu) -> audio wireless mode ON & primary route reset, castd stopped, bcm2 AP_SCAN 0 + SCAN_INTERVAL 300s, iccoa_wifi claimed, BLE paused",
                                   (unsigned long long)cur_peer_gen);
                    }
                } else if (wifi_hooks_active && wifi_hs_arm_ms == 0u) {
                    /* Pre-AUTH 57209 close (e.g. QUICK->NEED_NORMAL): arm 40s recovery window if phone doesn't redial */
                    wifi_hs_arm_ms = t_now;
                }

                /* Maintain /tmp/proj_owner.state heartbeat while wireless hooks/session active */
                if (wifi_hooks_active && wifi_ap &&
                    t_now >= last_owner_hb_ms && (t_now - last_owner_hb_ms) >= ICCOA_OWNER_HB_MS) {
                    (void)iccoa_wifi_ap_owner_heartbeat(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_WIFI);
                    last_owner_hb_ms = t_now;
                }

                /* v2.0.7: Every 15s refresh non-blocking bcm2 AP_SCAN 0 + SCAN_INTERVAL 300 (<0.1ms)
                 * to defeat touareg_netd 20s scan-interval overwrites on 2.4GHz single-radio hardware! */
                if (wifi_hooks_active && wifi_ap &&
                    t_now >= last_bcm2_suppress_ms &&
                    (t_now - last_bcm2_suppress_ms) >= ICCOA_WIFI_BCM2_SUPPRESS_REFRESH_MS) {
                    (void)iccoa_wifi_ap_refresh_bcm2_scan_suppress(wifi_ap);
                    last_bcm2_suppress_ms = t_now;
                }

                /* Expire BLE-armed wireless hooks if phone never dialed/redialed 57209 within 40s */
                if (wifi_hooks_active && !has_wifi_peer &&
                    wifi_hs_arm_ms != 0u && t_now >= wifi_hs_arm_ms &&
                    (t_now - wifi_hs_arm_ms) >= ICCOA_BLE_HANDSHAKE_TO_MS) {
                    ICCOA_LOGW(TAG, "BLE/wireless pre-auth handshake timed out (%ums without 57209 connect) -> restoring bcm2 scan & BLE adv",
                               (unsigned)ICCOA_BLE_HANDSHAKE_TO_MS);
                    if (wifi_ap) iccoa_wifi_ap_on_session_end(wifi_ap);
                    if (audio) iccoa_audio_set_wireless_mode(audio, false);
                    wifi_hooks_active = false;
                    wifi_hs_arm_ms    = 0u;
                    main_set_ble_paused(ble, &ble_paused, !ap_creds_ready,
                                        ap_creds_ready ? "ble_handshake_timeout_resume" : "ble_hs_timeout_wait_ap_creds");
                }

                int trc = ICCOA_OK;
                if (prc >= 0 && iccoa_session_is_alive(wifi_sess)) {
                    trc = iccoa_session_tick(wifi_sess, t_now);
                }

                /* v2.0.7: Immediately push updated trusted_ids to BLE & BT Hub (:50441)
                 * the instant a newly paired phone writes peers.bin (same-boot PIN-less reconnect!) */
                if (ble && iccoa_crypto_get_peers_gen(&crypto) != last_synced_peers_gen) {
                    main_sync_trusted_ids_to_ble(&crypto, ble, &last_synced_peers_gen, "wifi_peer_paired");
                }

                /* Check wired USB preemption or external interlock yield mid-session */
                bool usb_preempt = main_usb_is_attached(usb, &usb_tr, wireless_only);
                bool ext_yield   = main_eval_interlock(vehicle, wifi_ap, &bridge, NULL);

                if (prc < 0 || trc != ICCOA_OK || !iccoa_session_is_alive(wifi_sess) ||
                    (has_wifi_peer && (usb_preempt || ext_yield))) {
                    iccoa_session_stats_t sst;
                    iccoa_session_get_stats(wifi_sess, &sst);
                    bool wfd_stage_changed = false;
                    if (has_wifi_peer || sst.auth_confirmed || sst.rtsp_msgs_rx > 0u) {
                        main_log_session_summary("WIFI_DIRECT", wfd_stage, &sst, audio);
                        if (sst.rtsp_m6_ok) {
                            if (!wfd_stage_locked) {
                                wfd_stage_locked = true;
                                ICCOA_LOGI(TAG, "WFD M6 SUCCEEDED (wireless) at stage=%d -> locking profile", wfd_stage);
                            }
                        } else if (!wfd_stage_locked && sst.rtsp_m6_403) {
                            int prev_stage = wfd_stage;
                            wfd_stage = (wfd_stage + 1) % 3;
                            wfd_stage_changed = true;
                            ICCOA_LOGW(TAG, "WFD M6 returned non-200/403 (wireless) at stage=%d -> next connect stage=%d (%s)",
                                       prev_stage, wfd_stage, wfd_stage_desc(wfd_stage));
                        }
                    }

                    if (usb_preempt || ext_yield || wfd_stage_changed || should_stop()) {
                        bridge_lock(&bridge);
                        if (bridge.active_sess == wifi_sess) {
                            bridge.active_sess = NULL;
                        }
                        bridge_unlock(&bridge);

                        if (usb_preempt || ext_yield) {
                            ICCOA_LOGI(TAG, "Wireless session preempted (%s) -> 50ms flush teardown",
                                       usb_preempt ? "wired_usb_inserted" : "carplay_or_hicar_yield");
                            main_set_ble_paused(ble, &ble_paused, true,
                                                usb_preempt ? "usb_preempt_wifi" : "interlock_yield_wifi");
                            iccoa_session_graceful_flush_disconnect(wifi_sess, ICCOA_CHAN_BUS_SWITCH_FLUSH_MS);
                        } else {
                            iccoa_session_disconnect(wifi_sess);
                        }
                        iccoa_session_destroy(wifi_sess);
                        wifi_sess = NULL;
                        last_seen_peer_gen = 0u;
                        last_wifi_bind_try_ms = 0u;
                    } else {
                        /* Normal/abnormal wireless disconnect: keep 57209 & 15550 continuously bound
                         * (zero listen vacuum!) so reconnect #2 / #3 attaches immediately with 0 FD churn. */
                        iccoa_session_reset_wifi_peer(wifi_sess);
                        iccoa_session_set_pin_override(wifi_sess, cfg.wifi_pin);
                        iccoa_session_set_alt_pin_override(wifi_sess, NULL);
                        bool prefer_rtp_tcp = (ap_info.freq_mhz > 0u && ap_info.freq_mhz < 5000u);
                        iccoa_session_set_wifi_prefer_rtp_tcp(wifi_sess, prefer_rtp_tcp);
                        iccoa_session_set_wifi_freq_mhz(wifi_sess, ap_info.freq_mhz);
                        main_seed_session_vehicle_state(&bridge, vehicle, wifi_sess);
                        last_seen_peer_gen = iccoa_session_get_peer_gen(wifi_sess);
                    }

                    if (audio) {
                        iccoa_audio_set_wireless_mode(audio, false);
                    }
                    if (wifi_hooks_active && wifi_ap) {
                        iccoa_wifi_ap_on_session_end(wifi_ap);
                        wifi_hooks_active = false;
                        wifi_hs_arm_ms    = 0u;
                    }

                    if (!usb_preempt && !ext_yield && !should_stop()) {
                        main_set_ble_paused(ble, &ble_paused, !ap_creds_ready,
                                            ap_creds_ready ? "wifi_session_ended_resume_ble" : "wifi_ended_wait_ap_creds");
                    }
                }
            } else {
                /* Wait briefly before retrying wireless bind (instant wakeup if USB AOA arrives) */
                if (usb && !wireless_only) {
                    (void)iccoa_usb_aoa_wait_connected(usb, 100u);
                } else {
                    iccoa_sleep_ms(100u);
                }
            }
            continue;
        }

        /* ====================================================================
         * MODE C: INTERLOCK BLOCKED (CarPlay / HiCar / Power-Off) OR WIRED WAIT
         * ==================================================================== */
        if (interlock_blocked) {
            main_set_ble_paused(ble, &ble_paused, true, "interlock_yield");
            if (wifi_sess && iccoa_session_has_peer(wifi_sess)) {
                ICCOA_LOGW(TAG, "External interlock active (mask=0x%x) -> stopping wireless stream & releasing owner",
                           (unsigned)il_mask);
                bridge_lock(&bridge);
                if (bridge.active_sess == wifi_sess) bridge.active_sess = NULL;
                bridge_unlock(&bridge);
                iccoa_session_graceful_flush_disconnect(wifi_sess, ICCOA_CHAN_BUS_SWITCH_FLUSH_MS);
                iccoa_session_destroy(wifi_sess);
                wifi_sess = NULL;
                last_seen_peer_gen = 0u;
                last_wifi_bind_try_ms = 0u;
            }
            if (wifi_hooks_active && wifi_ap) {
                iccoa_wifi_ap_on_session_end(wifi_ap);
                wifi_hooks_active = false;
                wifi_hs_arm_ms    = 0u;
            }
            if (audio) {
                iccoa_audio_set_wireless_mode(audio, false);
            }
        }

        uint32_t wait_ms = (cluster_shm && iccoa_cluster_shm_is_reconnecting(cluster_shm)) ? 200u : 250u;
        if (usb && !wireless_only && !interlock_blocked) {
            (void)iccoa_usb_aoa_wait_connected(usb, wait_ms);
        } else {
            iccoa_sleep_ms(wait_ms);
        }
    }

    ICCOA_LOGI(TAG, "Graceful shutdown triggered (signal=%d, stop_flag=%d)",
               (int)g_stop_requested, stop_flag_exists() ? 1 : 0);

cleanup:
    /* 1. Tear down any active wireless session cleanly with 50ms flush */
    if (wifi_sess) {
        bridge_lock(&bridge);
        if (bridge.active_sess == wifi_sess) {
            bridge.active_sess = NULL;
        }
        bridge_unlock(&bridge);
        iccoa_session_graceful_flush_disconnect(wifi_sess, ICCOA_CHAN_BUS_SWITCH_FLUSH_MS);
        iccoa_session_destroy(wifi_sess);
        wifi_sess = NULL;
    }

    /* 2. HARD IGNITION-OFF PROTECTION: Disconnect BLE + LE_Set_Adv_Enable(0) + HCI_Reset(0x0C03)! */
    if (ble) {
        (void)iccoa_ble_hci_shutdown(ble);
        iccoa_ble_hci_destroy(ble);
        ble = NULL;
    }
    if (ble_usb) {
        iccoa_ble_usb_stop(ble_usb);
        iccoa_ble_usb_destroy(ble_usb);
        ble_usb = NULL;
    }

    /* 3. Restore bcm2 SCAN_INTERVAL 20s and release any ICCOA proj_owner.state lock */
    if (wifi_ap) {
        iccoa_wifi_ap_on_session_end(wifi_ap);
        iccoa_wifi_ap_owner_release(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_USB);
        iccoa_wifi_ap_owner_release(wifi_ap, ICCOA_WIFI_OWNER_ICCOA_WIFI);
        iccoa_wifi_ap_owner_release(wifi_ap, ICCOA_WIFI_OWNER_ICCOA);
        iccoa_wifi_ap_destroy(wifi_ap);
        wifi_ap = NULL;
    }

    if (cluster_shm) {
        iccoa_cluster_shm_release(cluster_shm);
        iccoa_cluster_shm_destroy(cluster_shm);
    }
    if (usb) {
        iccoa_usb_aoa_stop(usb);
        iccoa_usb_aoa_destroy(usb);
    }
    if (vehicle) {
        (void)iccoa_hud_clear(vehicle);
        iccoa_vehicle_stop(vehicle);
        iccoa_vehicle_destroy(vehicle);
    }
    if (audio) {
        iccoa_audio_mic_stop(audio);
        iccoa_audio_release_sync(audio);
        iccoa_audio_destroy(audio);
    }
    if (nvdec) {
        iccoa_nvdec_emergency_restore(nvdec);
        iccoa_nvdec_destroy(nvdec);
    }
#ifdef _WIN32
    DeleteCriticalSection(&bridge.lock);
#else
    pthread_mutex_destroy(&bridge.lock);
#endif
    iccoa_crypto_free(&crypto);

    remove_file_safe(ICCOA_FLAG_INTERCEPT);
    remove_file_safe(ICCOA_FLAG_REQUIRE_HB);
    remove_file_safe(ICCOA_FLAG_QUIET);
    remove_file_safe(ICCOA_FLAG_NATIVE59_ENABLE);
    remove_file_safe(ICCOA_FLAG_VIDEO_ACTIVE);
    remove_file_safe(ICCOA_PID_FILE);

    ICCOA_LOGI(TAG, "=== touareg_iccoacd v%s stopped cleanly ===", TOUAREG_ICCOA_VERSION);
    iccoa_log_close();
    return 0;
}
