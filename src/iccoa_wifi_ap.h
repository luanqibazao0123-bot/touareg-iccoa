/**
 * @file iccoa_wifi_ap.h
 * @brief VW Touareg CR7 (MH2p_CN_VWG36_P2878 / QNX 6.6) `bcm0` 5GHz SoftAP
 *        wireless infrastructure manager, RAM-only incremental PF merge + 30s
 *        keepalive, `auto_bcm2` scan-freeze mitigation, `castd` stop interlock,
 *        and symmetric CarPlay / HiCar / ICCOA projection arbitration.
 *
 * P2878 Hard Safety Redlines Enforced:
 *   1. NEVER modifies `/ramdisks/sys/connect/dhcp-opts`, `/tmp/dhcp.opts`, or
 *      `/var/useinetinwlan` (preserves CarPlay connectivity & phone 5G cellular).
 *   2. NEVER creates subdirectories or calls `rename()`/`mv`/`ln` under QNX `/tmp`
 *      RAMFS (all temporary/state files are flat single-open writes under `/tmp`).
 *   3. NEVER blindly overwrites PF rules: merges live `pfctl -sr`/`-sn`, strips
 *      `queue(...)` when ALTQ is absent, preserves `bcm2 {2012,8080}`, `50421`,
 *      `ncm0`, `carplay0`, and enforces `pfctl -nf /tmp/iccoa_pf.conf` precheck
 *      before `pfctl -f` (saving `/tmp/iccoa_pf_err.txt` on failure).
 *   4. NEVER trusts sticky `carPlayYield` or `activeEntConn==162`; checks only
 *      authoritative real-time CarPlay + `/tmp/hicar_video_active` + `/tmp/proj_owner.state`.
 */
#ifndef ICCOA_WIFI_AP_H
#define ICCOA_WIFI_AP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iccoa_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. P2878 Constants & Default Paths (all flat files under /tmp)
 * ============================================================================ */

#define ICCOA_WIFI_AP_DEFAULT_IFACE        "bcm0"
#define ICCOA_WIFI_AP_DEFAULT_CONF_PATH    "/tmp/ap.config.bcm0"
#define ICCOA_WIFI_AP_FALLBACK_CONF_PATH   "/tmp/ap.config.bcm1"
#define ICCOA_WIFI_AP_DEFAULT_IP           "10.174.189.1"
#define ICCOA_WIFI_AP_DEFAULT_SUBNET       "10.174.189.0/24"
#define ICCOA_WIFI_AP_DEFAULT_ETC_PF       "/etc/pf.conf"

/* QNX /tmp RAMFS compliant flat PF staging files (zero mkdir, zero rename!) */
#define ICCOA_WIFI_PF_TMP_PATH             "/tmp/iccoa_pf.conf"
#define ICCOA_WIFI_PF_ERR_PATH             "/tmp/iccoa_pf_err.txt"
#define ICCOA_WIFI_PF_FAIL_PATH            "/tmp/iccoa_pf_fail.conf"
#define ICCOA_WIFI_PF_LIVE_TMP_PATH        "/tmp/iccoa_pf_live.tmp"
#define ICCOA_WIFI_STARTUP_FLAG_PATH       "/tmp/startupFinishedFlag"
#define ICCOA_WIFI_PF_KEEPALIVE_MS         30000u
#define ICCOA_WIFI_PF_BOOT_DEFER_MS        25000u
#define ICCOA_WIFI_PF_ALTQ_RETRY_MS        5000u
#define ICCOA_WIFI_PF_ALTQ_MAX_DEFERS      3u
#define ICCOA_WIFI_PF_MAX_SRC_STATES       64u

/* bcm2 wpa_supplicant control socket & scan suppression intervals (anti 100-350ms 2.4GHz / 1.3s 5GHz freeze) */
#define ICCOA_WIFI_WPA_BCM2_CTRL_PATH       "/var/run/wpa_supplicant/bcm2"
#define ICCOA_WIFI_BCM2_SCAN_STREAMING_SEC  300
#define ICCOA_WIFI_BCM2_SCAN_IDLE_SEC       15
#define ICCOA_WIFI_BCM2_SUPPRESS_REFRESH_MS 15000u

/* touareg_castd HTTP stop endpoint */
#define ICCOA_WIFI_CASTD_HOST              "127.0.0.1"
#define ICCOA_WIFI_CASTD_PORT              50423u

/* Symmetric multi-ecosystem interlock paths (flat files under /tmp) */
#define ICCOA_WIFI_HICAR_ACTIVE_PATH       "/tmp/hicar_video_active"
#define ICCOA_WIFI_CARPLAY_ACTIVE_PATH     "/tmp/carplay_active"
#define ICCOA_WIFI_CL_STATUS_PATH          "/tmp/cl_status"
#define ICCOA_WIFI_BRIDGE_STATE_PATH       "/tmp/iccoa_touch_probe.state"
#define ICCOA_WIFI_BRIDGE_STATE_ALT_PATH   "/tmp/iccoa_touch.state"
#define ICCOA_WIFI_PROJ_OWNER_PATH         "/tmp/proj_owner.state"
#define ICCOA_WIFI_ACTIVE_STALE_SEC        6
#define ICCOA_WIFI_BRIDGE_STALE_SEC        20

#define ICCOA_WIFI_OWNER_ICCOA             "iccoa"
#define ICCOA_WIFI_OWNER_ICCOA_USB         "iccoa_usb"
#define ICCOA_WIFI_OWNER_ICCOA_WIFI        "iccoa_wifi"
#define ICCOA_WIFI_OWNER_HICAR             "hicar"
#define ICCOA_WIFI_OWNER_CARPLAY           "carplay"

/* Interlock blocker bitmask */
typedef enum iccoa_interlock_reason {
    ICCOA_INTERLOCK_NONE        = 0u,
    ICCOA_INTERLOCK_CARPLAY     = (1u << 0), /* Real CarPlay active (highest priority) */
    ICCOA_INTERLOCK_HICAR       = (1u << 1), /* Fresh /tmp/hicar_video_active */
    ICCOA_INTERLOCK_OWNER_OTHER = (1u << 2)  /* Fresh /tmp/proj_owner.state held by other */
} iccoa_interlock_reason_t;

/* ============================================================================
 * 2. Data Structures
 * ============================================================================ */

typedef struct iccoa_wifi_ap_info {
    char     iface[32];              /* e.g. "bcm0" */
    char     conf_path[256];         /* Matched hostapd conf file (e.g. "/tmp/ap.config.bcm1") */
    char     ssid[64];               /* SoftAP SSID from ap.config.bcm0/bcm1 */
    char     psk[128];               /* WPA2 passphrase from wpa_passphrase= */
    char     bssid[18];              /* "aa:bb:cc:dd:ee:ff" */
    uint8_t  bssid_bytes[6];
    bool     has_bssid;
    char     ip_addr[32];            /* Default "10.174.189.1" */
    char     subnet_cidr[32];        /* Default "10.174.189.0/24" */
    char     hw_mode[8];             /* e.g. "a" (5GHz) or "g" (2.4GHz) */
    int      channel;                /* e.g. 36 or 149 */
    uint32_t freq_mhz;               /* e.g. 5180 or 5745 */
    int      ignore_broadcast_ssid;  /* 0=visible, 1/2=hidden (logs WARN!) */
    bool     ssid_hidden;            /* true iff ignore_broadcast_ssid != 0 */
    uint16_t auth_port;              /* default ICCOA_PORT_AUTH (57209) */
    uint16_t rtp_port;               /* default ICCOA_PORT_RTP  (15550) */
    bool     valid;                  /* true when ssid non-empty && strlen(psk) >= 8 */
} iccoa_wifi_ap_info_t;

typedef struct iccoa_proj_owner {
    bool     present;
    bool     fresh;
    char     owner[32];
    int64_t  pid;
    int64_t  ts_sec;
} iccoa_proj_owner_t;

/* Optional injectable PF backend hooks (NULL -> production QNX pfctl CLI).
 * Enables deterministic host testing of PF keepalive & failure-handling paths. */
typedef struct iccoa_wifi_pf_ops {
    int (*read_live_rules)(void *user, char *out_buf, size_t cap);
    int (*read_live_nat)(void *user, char *out_buf, size_t cap);
    int (*read_etc_pf)(void *user, char *out_buf, size_t cap);
    int (*dry_run_file)(void *user, const char *conf_path, const char *err_path);
    int (*apply_file)(void *user, const char *conf_path, const char *err_path);
    void *user;
} iccoa_wifi_pf_ops_t;

/* Optional injectable bcm2 wpa_supplicant ctrl hook (NULL -> production QNX AF_UNIX SOCK_DGRAM). */
typedef int (*iccoa_wifi_wpa_cmd_fn)(void *user, const char *ctrl_path,
                                     const char *cmd, char *reply, size_t reply_cap);

typedef struct iccoa_wifi_ap_config {
    const char *iface;                /* NULL -> "bcm0" */
    const char *ap_conf_path;         /* NULL -> "/tmp/ap.config.bcm0" */
    const char *ap_conf_fallback_path;/* NULL -> "/tmp/ap.config.bcm1" (auto when default ap_conf_path); "" disables */
    const char *default_ip;           /* NULL -> "10.174.189.1" */
    const char *etc_pf_path;          /* NULL -> "/etc/pf.conf" */
    const char *pf_tmp_path;          /* NULL -> "/tmp/iccoa_pf.conf" */
    const char *pf_err_path;          /* NULL -> "/tmp/iccoa_pf_err.txt" */
    const char *pf_fail_path;         /* NULL -> "/tmp/iccoa_pf_fail.conf" */
    const char *startup_flag_path;    /* QNX default "/tmp/startupFinishedFlag"; ""/NULL disables flag check */
    const char *wpa_bcm2_ctrl_path;   /* NULL -> "/var/run/wpa_supplicant/bcm2" */
    const char *castd_host;           /* NULL -> "127.0.0.1" */
    uint16_t    castd_port;           /* 0    -> 50423 */
    uint16_t    auth_port;            /* 0    -> ICCOA_PORT_AUTH (57209) */
    uint16_t    rtp_port;             /* 0    -> ICCOA_PORT_RTP  (15550) */
    uint32_t    pf_keepalive_ms;      /* 0    -> 30000ms */
    uint32_t    pf_boot_defer_ms;     /* QNX default 25000ms (0 disables boot defer on host tests) */
    uint32_t    pf_altq_retry_ms;     /* 0    -> 5000ms retry after DIOCADDALTQ: Resource busy */

    /* Injectable interlock paths for host unit tests (NULL -> production /tmp paths) */
    const char *hicar_active_path;    /* NULL -> "/tmp/hicar_video_active" */
    const char *carplay_active_path;  /* NULL -> "/tmp/carplay_active" */
    const char *cl_status_path;       /* NULL -> "/tmp/cl_status" */
    const char *bridge_state_path;    /* NULL -> "/tmp/iccoa_touch_probe.state" */
    const char *proj_owner_path;      /* NULL -> "/tmp/proj_owner.state" */
    int         active_stale_sec;     /* 0    -> 6s */
    int         bridge_stale_sec;     /* 0    -> 20s */

    /* Optional injectable PF backend (NULL -> real QNX pfctl) */
    const iccoa_wifi_pf_ops_t *pf_ops;

    /* Optional injectable bcm2 wpa_ctrl command hook (NULL -> real non-blocking AF_UNIX SOCK_DGRAM) */
    iccoa_wifi_wpa_cmd_fn      wpa_cmd_fn;
    void                      *wpa_cmd_user;
} iccoa_wifi_ap_config_t;

typedef struct iccoa_wifi_ap_stats {
    uint64_t pf_checks;
    uint64_t pf_reloads_ok;
    uint64_t pf_reloads_fail;
    uint64_t pf_boot_defers;
    uint64_t pf_altq_defers;
    uint64_t castd_stops_sent;
    uint64_t wpa_cmds_ok;
    uint64_t wpa_cmds_fail;
    uint64_t owner_claims;
    uint64_t owner_conflicts;
    bool     bcm2_scan_backed_off;
    uint32_t last_interlock_mask;
} iccoa_wifi_ap_stats_t;

typedef struct iccoa_wifi_ap iccoa_wifi_ap_t;

/* ============================================================================
 * 3. Pure Host-Testable Utilities (Channel/Freq, ap.config Parser, PF Merger)
 * ============================================================================ */

/* Convert IEEE 802.11 channel number to center frequency in MHz.
 *   - 2.4GHz ch 1..13 -> 2407 + ch*5, ch 14 -> 2484
 *   - 5GHz   ch 32..177 -> 5000 + ch*5 (e.g. Ch36 -> 5180, Ch149 -> 5745)
 * Returns 0 for invalid/unknown channels. */
uint32_t iccoa_wifi_channel_to_freq_mhz(int channel);

/* Returns true iff channel is a standard non-DFS 5GHz channel (UNII-1 36..48 or UNII-3 149..165). */
bool iccoa_wifi_is_5ghz_non_dfs(int channel);

/* Derive /24 CIDR string (e.g. "10.174.189.1" -> "10.174.189.0/24"). */
void iccoa_wifi_derive_subnet_24(const char *ip, char out_cidr[32]);

/* Parse hostapd-style `/tmp/ap.config.bcm0` text into `out`.
 * Logs ICCOA_LOGW if `ignore_broadcast_ssid != 0` (S26U WifiNetworkSpecifier pitfall). */
int iccoa_wifi_ap_parse_conf_text(const char *text, iccoa_wifi_ap_info_t *out);

/* Read and parse hostapd ap.config file from `conf_path`. */
int iccoa_wifi_ap_read_conf_file(const char *conf_path, iccoa_wifi_ap_info_t *out);

/* Query live IPv4 address and link-layer BSSID MAC of `iface` (QNX/POSIX getifaddrs;
 * fills default IP when unavailable or on non-QNX host). */
int iccoa_wifi_ap_query_iface_addr(const char *iface,
                                   char *out_ip, size_t ip_cap,
                                   char *out_bssid, size_t bssid_cap,
                                   uint8_t out_mac[6]);

/* Strip trailing/inline PF `queue(...)` or `queue <name>` clauses so PF loads cleanly without ALTQ. */
int iccoa_wifi_pf_strip_queue_clause(const char *line, char *out_buf, size_t out_cap);

/* Check whether live `pfctl -sr` output contains at least one effective non-empty,
 * non-comment rule line (guards against wiping OEM/HiCar rules with empty live_r). */
bool iccoa_wifi_pf_has_effective_rules(const char *live_r);

/* Check whether live `pfctl -sr` output already allows inbound `auth_port` (TCP) and
 * `rtp_port` (TCP + UDP) on `iface`. */
bool iccoa_wifi_pf_has_iccoa_rules(const char *live_r,
                                   const char *iface,
                                   uint16_t auth_port,
                                   uint16_t rtp_port);

/* Pure RAM incremental PF merger (P2878 / OpenBSD 4.x QNX PF section-order compliant):
 *   - Preserves all existing `bcm2` ({2012,8080}), `50421`, `ncm0`, `carplay0`, `lo0`, NAT/RDR, tables.
 *   - Incrementally adds:
 *       pass in quick on <iface> inet proto tcp from <subnet> to (<iface>) port <auth_port> keep state (max 128, source-track rule, max-src-nodes 8, max-src-states 64)
 *       pass in quick on <iface> inet proto {tcp, udp} from <subnet> to (<iface>) port <rtp_port> keep state (max 128, source-track rule, max-src-nodes 8, max-src-states 64)
 *     placed before catch-all `block ... on <iface>` / `block ... all`.
 *   - When `strip_queues == true`, omits `altq`/`queue` definitions and strips `queue(...)` from rules.
 *   - Idempotent: deduplicates prior copies of our ICCOA rules for `auth_port`/`rtp_port` on `iface`. */
int iccoa_wifi_pf_build_merged_conf(const char *etc_pf_conf,
                                    const char *live_r,
                                    const char *live_n,
                                    const char *iface,
                                    const char *subnet_cidr,
                                    uint16_t auth_port,
                                    uint16_t rtp_port,
                                    bool strip_queues,
                                    char *out_buf,
                                    size_t out_cap);

/* ============================================================================
 * 4. Stateful P2878 Wi-Fi SoftAP & Interlock Manager API
 * ============================================================================ */

void             iccoa_wifi_ap_config_init(iccoa_wifi_ap_config_t *cfg);
iccoa_wifi_ap_t *iccoa_wifi_ap_create(const iccoa_wifi_ap_config_t *cfg);
void             iccoa_wifi_ap_destroy(iccoa_wifi_ap_t *ap);

/* Reload `/tmp/ap.config.bcm0` credentials + live `bcm0` IP/BSSID MAC. */
int  iccoa_wifi_ap_refresh_info(iccoa_wifi_ap_t *ap, iccoa_wifi_ap_info_t *out);
int  iccoa_wifi_ap_get_info(const iccoa_wifi_ap_t *ap, iccoa_wifi_ap_info_t *out);

/* Ensure PF rules on `bcm0` allow `57209/TCP` + `15550/{TCP,UDP}` with `pfctl -nf` precheck.
 * Saves `/tmp/iccoa_pf_err.txt` on precheck/apply failure; never blindly overwrites PF. */
int  iccoa_wifi_ap_ensure_pf_rules(iccoa_wifi_ap_t *ap);

/* Lightweight 30s periodic PF keepalive check for main loop:
 * inspects live `pfctl -sr` and automatically re-merges if `touareg_netd` wiped 57209/15550. */
int  iccoa_wifi_ap_check_pf_keepalive(iccoa_wifi_ap_t *ap, uint64_t now_ms);

/* Non-blocking HTTP `GET /stop` to `127.0.0.1:50423` (touareg_castd); degrades safely if absent. */
int  iccoa_wifi_ap_stop_castd(iccoa_wifi_ap_t *ap);

/* Send `SCAN_INTERVAL <sec>` over `/var/run/wpa_supplicant/bcm2` UNIX DGRAM control socket
 * (uses flat `/tmp/iccoa_wpactrl_<pid>_<seq>` client path; degrades gracefully on error). */
int  iccoa_wifi_ap_set_bcm2_scan_interval(iccoa_wifi_ap_t *ap, int interval_sec);

/* v2.0.7: Non-blocking bcm2 scan suppression (`AP_SCAN 0` + `SCAN_INTERVAL 300` on suppress=true,
 * `AP_SCAN 1` + `SCAN_INTERVAL 15` on suppress=false) + lightweight 15s keepalive refresh (<0.1ms,
 * zero system() calls!) to prevent touareg_netd from re-enabling 2.4GHz off-channel scans. */
int  iccoa_wifi_ap_set_bcm2_scan_suppress(iccoa_wifi_ap_t *ap, bool suppress);
int  iccoa_wifi_ap_refresh_bcm2_scan_suppress(iccoa_wifi_ap_t *ap);

/* High-level wireless streaming lifecycle hooks:
 *   - start: stop castd, ensure PF rules, suppress bcm2 scan (AP_SCAN 0 + SCAN_INTERVAL 300), claim proj_owner="iccoa"
 *   - end  : restore bcm2 scan (AP_SCAN 1 + SCAN_INTERVAL 15), release proj_owner (only if owned by "iccoa") */
int  iccoa_wifi_ap_on_session_start(iccoa_wifi_ap_t *ap);
void iccoa_wifi_ap_on_session_end(iccoa_wifi_ap_t *ap);

/* Bidirectional Symmetric Interlocks (CarPlay > HiCar <-> ICCOA; NEVER trusts sticky carPlayYield!) */
void     iccoa_wifi_ap_set_carplay_hint(iccoa_wifi_ap_t *ap, bool active);
void     iccoa_wifi_ap_set_usb_apple_present(iccoa_wifi_ap_t *ap, bool present);
bool     iccoa_wifi_ap_is_hicar_active(const iccoa_wifi_ap_t *ap);
bool     iccoa_wifi_ap_is_carplay_active(const iccoa_wifi_ap_t *ap);
/* Read VWICCOABridge backlight state (/tmp/iccoa_touch_probe.state or fallback /tmp/iccoa_touch.state):
 * returns 1 (backlight=true && !backlight_paused), 0 (backlight=false || backlight_paused=true), -1 (unknown/stale). */
int      iccoa_wifi_ap_read_bridge_backlight(const iccoa_wifi_ap_t *ap);
/* Returns true iff vehicle is in true black-screen sleep (veh_power_off && backlight != ON).
 * Parked ClampS=false with screen backlight=true returns false so BLE/wireless standby works! */
bool     iccoa_wifi_ap_is_sleep_power_off(const iccoa_wifi_ap_t *ap, bool veh_power_off);
uint32_t iccoa_wifi_ap_eval_interlock(iccoa_wifi_ap_t *ap, uint32_t *out_mask);
bool     iccoa_wifi_ap_should_yield(iccoa_wifi_ap_t *ap, uint32_t *out_reason_mask);
bool     iccoa_wifi_ap_should_pause_ble_adv(iccoa_wifi_ap_t *ap);

/* Unified `/tmp/proj_owner.state` ownership lock (flat single-open write, zero rename!) */
bool iccoa_wifi_owner_is_iccoa(const char *owner_name);
int  iccoa_wifi_ap_owner_read(const iccoa_wifi_ap_t *ap, iccoa_proj_owner_t *out);
int  iccoa_wifi_ap_owner_try_claim(iccoa_wifi_ap_t *ap, const char *owner_name);
int  iccoa_wifi_ap_owner_heartbeat(iccoa_wifi_ap_t *ap, const char *owner_name);
void iccoa_wifi_ap_owner_release(iccoa_wifi_ap_t *ap, const char *owner_name);

void iccoa_wifi_ap_get_stats(const iccoa_wifi_ap_t *ap, iccoa_wifi_ap_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_WIFI_AP_H */
