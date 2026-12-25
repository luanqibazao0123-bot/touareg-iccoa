/**
 * @file iccoa_chan_bus.h
 * @brief Unified Wired USB AOA (8B Mux + Ch1) <-> Wireless `bcm0` Direct Socket
 *        Channel Router for touareg-iccoa v2.0.
 *
 * Design Goals:
 *   1. 100% Wired Zero Regression (`ICCOA_XPORT_USB_AOA`):
 *      Transparently delegates to existing `iccoa_usb_aoa` `iccoa_mux_t` (8-byte BE
 *      frame mux + Ch1 CreateSocketMessage + dynamic channel mapping).
 *   2. Native Wireless Direct Socket Data Plane (`ICCOA_XPORT_WIFI_DIRECT`),
 *      100% byte-aligned with Samsung S26U (`wireless_s26u_proto.md`):
 *      - ZERO 8-byte Mux header, ZERO Ch1 `CreateSocketMessage`!
 *      - Car Server (bound to `bind_ip`, SO_REUSEADDR):
 *          * AUTH (57209/TCP) : accepts phone, captures `peer_ip`, normal close after AuthConfirm
 *          * RTP  (15550/UDP + optional TCP): lossless feed to `iccoa_mpegts`
 *            (UDP packets auto-prefixed with u16be length by default so existing
 *             `iccoa_mpegts_feed_rtp_tcp()` works with ZERO session changes!)
 *      - Car Client (active non-blocking connect to `peer_ip:<port>` with short-timeout retry):
 *          * CONTROL (57219/TCP) — connected post-AUTH
 *          * MEDIA   (57229/TCP) — connected post-AUTH
 *          * SENSOR  (57239/TCP) — connected post-AUTH (non-fatal peer close, reconnects on demand)
 *          * RTSP    (7236/TCP)  — gated by post-AUTH+CONTROL settling delay (800ms)
 *          * UIBC    (4321/TCP)  — gated by post-AUTH+CONTROL settling delay (800ms)
 *   3. Graceful Wired <-> Wireless Hot Switching with 50ms TX/ACK Flush Window:
 *      Wired USB AOA takes priority when plugged in; unplug returns cleanly to wireless standby.
 *   4. Cross-platform strict C11 (-Wall -Wextra -Werror) on Windows (Winsock2) and QNX 6.6 (POSIX).
 */
#ifndef ICCOA_CHAN_BUS_H
#define ICCOA_CHAN_BUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iccoa_common.h"
#include "iccoa_usb_aoa.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Transport Mode & Default Wireless Timings
 * ============================================================================ */

typedef enum iccoa_xport_mode {
    ICCOA_XPORT_NONE        = 0,
    ICCOA_XPORT_USB_AOA     = 1, /* Wired USB AOA 8B Mux passthrough */
    ICCOA_XPORT_WIFI_DIRECT = 2  /* Wireless bcm0 native multi-socket (zero 8B Mux, zero Ch1) */
} iccoa_xport_mode_t;

#define ICCOA_CHAN_BUS_DEFAULT_BIND_IP       "10.174.189.1"
#define ICCOA_CHAN_BUS_SWITCH_FLUSH_MS       50u   /* Graceful switch flush (anti-AudioRecord lockup) */
#define ICCOA_CHAN_BUS_CONN_ATTEMPT_MS       400u  /* Single non-blocking connect attempt timeout */
#define ICCOA_CHAN_BUS_CONN_RETRY_MS         80u   /* Backoff between connect retries (phone late bind) */
#define ICCOA_CHAN_BUS_CONN_MAX_RETRIES      40u   /* ~3.5-5s retry budget */
#define ICCOA_CHAN_BUS_RTP_RCVBUF_BYTES      (1024u * 1024u) /* 1048576u (1MB) */
#define ICCOA_CHAN_BUS_MEDIA_RCVBUF_BYTES    (256u * 1024u)
#define ICCOA_CHAN_BUS_TOS_AUDIO_EF          0xB8  /* DSCP EF (46) -> WMM AC_VO (highest priority) */
#define ICCOA_CHAN_BUS_TOS_VIDEO_AF41        0x88  /* DSCP AF41 (34) -> WMM AC_VI */
#define ICCOA_CHAN_BUS_MEDIA_DRAIN_MAX       16    /* Max non-blocking recv loops per poll on MEDIA 57229 */
#define ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX     16    /* Max non-blocking recv loops per poll on RTP 15550/TCP */

/* Canonical virtual channel IDs returned by get_channel_for_port() in WIFI_DIRECT mode */
#define ICCOA_VCH_AUTH                       2u
#define ICCOA_VCH_CONTROL                    3u
#define ICCOA_VCH_RTP                        4u
#define ICCOA_VCH_RTSP                       5u
#define ICCOA_VCH_UIBC                       6u
#define ICCOA_VCH_MEDIA                      7u
#define ICCOA_VCH_SENSOR                     8u
#define ICCOA_VCH_CERT                       9u

/* ============================================================================
 * 2. Configuration, Callbacks & Statistics
 * ============================================================================ */

typedef struct iccoa_chan_bus_wifi_cfg {
    const char *bind_ip;                    /* NULL -> "10.174.189.1" ("127.0.0.1" for host tests) */
    const char *initial_peer_ip;            /* Optional pre-known peer IP (usually captured on AUTH accept) */

    /* Physical TCP/UDP port overrides: 0 -> canonical ICCOA_PORT_* (57209/57219/57229/57239/7236/15550/4321).
     * For server sockets (AUTH / RTP), set `ephemeral_server_ports = true` with port=0 in tests
     * to request OS-assigned ephemeral ports (queryable via iccoa_chan_bus_get_bound_port()). */
    uint16_t    auth_port;                  /* 0 -> 57209 (or ephemeral if ephemeral_server_ports) */
    uint16_t    control_port;               /* 0 -> 57219 */
    uint16_t    media_port;                 /* 0 -> 57229 */
    uint16_t    sensor_port;                /* 0 -> 57239 */
    uint16_t    cert_port;                  /* 0 -> 57249 (optional vivo/iQOO CarCertificate) */
    uint16_t    rtsp_port;                  /* 0 -> 7236 */
    uint16_t    uibc_port;                  /* 0 -> 4321 */
    uint16_t    rtp_udp_port;               /* 0 -> 15550 (or ephemeral if ephemeral_server_ports) */
    uint16_t    rtp_tcp_port;               /* 0 -> 15550 (or ephemeral if ephemeral_server_ports) */

    bool        ephemeral_server_ports;     /* Test helper: allow port=0 OS ephemeral server binding */
    bool        enable_rtp_udp;             /* default true  (listens UDP 15550) */
    bool        enable_rtp_tcp;             /* default true  (listens TCP 15550) */
    bool        rtp_udp_auto_frame_u16be;   /* default true  (prepends u16be len for iccoa_mpegts_feed_rtp_tcp) */

    uint32_t    connect_attempt_timeout_ms; /* 0 -> 400ms */
    uint32_t    connect_retry_interval_ms;  /* 0 -> 80ms */
    uint32_t    connect_max_retries;        /* 0 -> 40 */
} iccoa_chan_bus_wifi_cfg_t;

/* Optional wireless-specific callbacks */
typedef void (*iccoa_chan_bus_peer_cb_t)(void *user, const char *peer_ip);
typedef void (*iccoa_chan_bus_rtp_udp_cb_t)(void *user, const uint8_t *rtp_pkt, size_t len);
typedef void (*iccoa_chan_bus_pre_switch_cb_t)(void *user,
                                               iccoa_xport_mode_t old_mode,
                                               iccoa_xport_mode_t new_mode);

/* Aligned 1:1 with `iccoa_mux_callbacks_t` so `iccoa_session.c` binds with zero glue! */
typedef struct iccoa_chan_bus_callbacks {
    iccoa_mux_open_cb_t         on_channel_open;
    iccoa_mux_deferred_cb_t     on_channel_deferred;
    iccoa_mux_close_cb_t        on_channel_close;
    iccoa_mux_data_cb_t         on_channel_data;
    iccoa_mux_disconnect_cb_t   on_disconnect;
    iccoa_chan_bus_peer_cb_t    on_peer_connected;   /* optional: Wi-Fi peer IP captured on AUTH accept */
    iccoa_chan_bus_rtp_udp_cb_t on_rtp_udp_packet;   /* optional: raw UDP RTP packet before u16be framing */
    void                       *user;
} iccoa_chan_bus_callbacks_t;

typedef struct iccoa_chan_bus_stats {
    iccoa_xport_mode_t mode;
    uint64_t           frames_rx;
    uint64_t           frames_tx;
    uint64_t           bytes_rx;
    uint64_t           bytes_tx;
    uint64_t           rtp_udp_packets_rx;
    uint64_t           rtp_tcp_chunks_rx;
    uint64_t           connect_attempts;
    uint64_t           connect_retries;
    uint64_t           connect_failures;
    uint64_t           mode_switches;
    uint64_t           watchdog_timeouts;
    iccoa_mux_stats_t  usb_mux;
} iccoa_chan_bus_stats_t;

typedef struct iccoa_chan_bus iccoa_chan_bus_t;

/* ============================================================================
 * 3. Pure Policy Helpers & Wi-Fi Config Initialization
 * ============================================================================ */

void iccoa_chan_bus_wifi_cfg_init(iccoa_chan_bus_wifi_cfg_t *cfg);

/* Unified wired/wireless priority policy:
 *   - Interlock blocked (CarPlay / HiCar) -> ICCOA_XPORT_NONE
 *   - USB AOA attached                    -> ICCOA_XPORT_USB_AOA (wired priority)
 *   - Else if Wi-Fi enabled               -> ICCOA_XPORT_WIFI_DIRECT (wireless standby)
 *   - Else                                -> ICCOA_XPORT_NONE */
iccoa_xport_mode_t iccoa_chan_bus_select_preferred_mode(bool usb_aoa_attached,
                                                        bool wifi_enabled,
                                                        bool interlock_blocked);

/* ============================================================================
 * 4. Lifecycle & Mode Switching API
 * ============================================================================ */

/* Create bus in wired USB AOA mode (100% passthrough to iccoa_mux_t). */
iccoa_chan_bus_t *iccoa_chan_bus_create_usb(iccoa_transport_t usb_transport,
                                            const iccoa_chan_bus_callbacks_t *cbs,
                                            uint32_t idle_timeout_ms);

/* Create bus in wireless bcm0 native multi-socket mode (binds AUTH + RTP listeners). */
iccoa_chan_bus_t *iccoa_chan_bus_create_wifi(const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                                             const iccoa_chan_bus_callbacks_t *cbs,
                                             uint32_t idle_timeout_ms);

void iccoa_chan_bus_destroy(iccoa_chan_bus_t *bus);

/* Graceful transport switch (e.g. WIFI_DIRECT -> USB_AOA on cable plug, or USB_AOA -> WIFI_DIRECT
 * on unplug): invokes optional pre_switch_cb (send RTSP TEARDOWN + CONTROL DISCONNECT),
 * drains/flushes for `flush_ms` (0 -> 50ms), tears down old backend cleanly, brings up new mode. */
int iccoa_chan_bus_switch_mode(iccoa_chan_bus_t *bus,
                               iccoa_xport_mode_t new_mode,
                               const iccoa_transport_t *usb_transport,
                               const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                               iccoa_chan_bus_pre_switch_cb_t pre_switch_cb,
                               void *cb_user,
                               uint32_t flush_ms);

/* Reset active session state (in WIFI_DIRECT: closes active peer/client sockets while keeping
 * AUTH & RTP listening sockets bound and ready for the next phone connection!). */
void iccoa_chan_bus_reset(iccoa_chan_bus_t *bus);

iccoa_xport_mode_t iccoa_chan_bus_get_mode(const iccoa_chan_bus_t *bus);

/* ============================================================================
 * 5. Channel Control, Routing & I/O API (1:1 parity with iccoa_mux_*)
 * ============================================================================ */

void iccoa_chan_bus_set_auth_gate(iccoa_chan_bus_t *bus, bool require_auth);
void iccoa_chan_bus_set_auth_confirmed(iccoa_chan_bus_t *bus, bool confirmed);
void iccoa_chan_bus_set_control_ready(iccoa_chan_bus_t *bus, bool ready);

/* Set peer IP from decrypted AuthConfirm connection_info (accepts "<ip>" or "<ip>:<port>").
 * In WIFI_DIRECT mode, preserves real non-loopback peer IP captured on AUTH accept if input is "127.0.0.1". */
int  iccoa_chan_bus_set_peer_ip(iccoa_chan_bus_t *bus, const char *peer_ip_or_conn_info);
bool iccoa_chan_bus_get_peer_ip(const iccoa_chan_bus_t *bus, char *out_ip, size_t cap);

/* In USB_AOA: sends Ch1 CreateSocket SERVER(1). In WIFI_DIRECT: no-op for server ports
 * (AUTH/RTP already listening) or triggers outbound connect for client ports. */
int  iccoa_chan_bus_request_channel(iccoa_chan_bus_t *bus, int32_t port, uint8_t msg_type);

/* Deferred gate controls (RTSP 7236 / UIBC 4321 post-AUTH+CONTROL settling). */
bool iccoa_chan_bus_is_port_deferred(iccoa_chan_bus_t *bus, int32_t port);
int  iccoa_chan_bus_activate_deferred_port(iccoa_chan_bus_t *bus, int32_t port);
int  iccoa_chan_bus_activate_all_deferred(iccoa_chan_bus_t *bus);

/* Wireless explicit non-blocking outbound connect initiation (with automatic retry in poll_once). */
int  iccoa_chan_bus_connect_port(iccoa_chan_bus_t *bus, int32_t port);

/* Query open state / channel ID (returns non-zero iff port is open/ready in either mode). */
bool     iccoa_chan_bus_is_port_open(iccoa_chan_bus_t *bus, int32_t port);
uint32_t iccoa_chan_bus_get_channel_for_port(iccoa_chan_bus_t *bus, int32_t port);

/* Query actual OS-bound port for WIFI_DIRECT server sockets (AUTH TCP, RTP UDP/TCP). */
uint16_t iccoa_chan_bus_get_bound_port(const iccoa_chan_bus_t *bus, int32_t logical_port, bool is_udp);

/* Thread-safe send routed by logical ICCOA port (57209/57219/57229/57239/7236/4321/15550). */
int  iccoa_chan_bus_send_port(iccoa_chan_bus_t *bus, int32_t port, const uint8_t *data, size_t len);

/* Poll & dispatch incoming events/frames (returns 1 if event processed, 0 timeout, <0 error/disconnect). */
int  iccoa_chan_bus_poll_once(iccoa_chan_bus_t *bus, uint32_t timeout_ms);

/* Check idle watchdog (USB_AOA: 2.5s zombie + 12s idle; WIFI_DIRECT: active-session idle timeout). */
int  iccoa_chan_bus_check_watchdog(iccoa_chan_bus_t *bus, uint64_t now_ms);

/* Direct accessors & stats */
iccoa_mux_t *iccoa_chan_bus_get_mux(iccoa_chan_bus_t *bus);
uint64_t     iccoa_chan_bus_get_last_rx_ms(iccoa_chan_bus_t *bus);
void         iccoa_chan_bus_get_stats(iccoa_chan_bus_t *bus, iccoa_chan_bus_stats_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ICCOA_CHAN_BUS_H */
