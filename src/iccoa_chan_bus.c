/**
 * @file iccoa_chan_bus.c
 * @brief Unified Wired USB AOA (8B Mux + Ch1) <-> Wireless `bcm0` Native
 *        Multi-Socket Channel Router for touareg-iccoa v2.0.
 */

#ifdef _WIN32
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#if defined(__QNX__) || defined(__QNXNTO__)
#include <sys/poll.h>
#else
#include <poll.h>
#endif
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iccoa_chan_bus.h"

#define TAG "CHAN_BUS"

/* ============================================================================
 * 1. Cross-Platform Socket & Mutex Primitives
 * ============================================================================ */

#ifdef _WIN32
typedef CRITICAL_SECTION bus_mutex_t;
static inline void bus_lock_init(bus_mutex_t *m)    { InitializeCriticalSection(m); }
static inline void bus_lock_destroy(bus_mutex_t *m) { DeleteCriticalSection(m); }
static inline void bus_lock(bus_mutex_t *m)         { EnterCriticalSection(m); }
static inline void bus_unlock(bus_mutex_t *m)       { LeaveCriticalSection(m); }

typedef SOCKET bus_sock_t;
#define BUS_INVALID_SOCK INVALID_SOCKET

static LONG g_bus_wsa_init = 0;
static void bus_ensure_wsa(void) {
    if (InterlockedCompareExchange(&g_bus_wsa_init, 1, 0) == 0) {
        WSADATA wsa;
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}

static void bus_close_sock(bus_sock_t *s) {
    if (s && *s != BUS_INVALID_SOCK) {
        closesocket(*s);
        *s = BUS_INVALID_SOCK;
    }
}

static void bus_set_nonblock(bus_sock_t s) {
    u_long nb = 1u;
    (void)ioctlsocket(s, FIONBIO, &nb);
}

static int bus_last_err(void) {
    return WSAGetLastError();
}

static bool bus_err_wouldblock(int err) {
    return (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS || err == WSAEINTR);
}

static bool bus_err_inprogress(int err) {
    return (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS);
}

static int bus_get_so_error(bus_sock_t s) {
    int err = 0;
    int len = (int)sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) != 0) {
        return WSAGetLastError();
    }
    return err;
}

static void bus_tune_tcp(bus_sock_t s, uint32_t rcvbuf) {
    int one = 1;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, (int)sizeof(one));
    (void)setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char *)&one, (int)sizeof(one));
    if (rcvbuf > 0u) {
        int sz = (int)rcvbuf;
        (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&sz, (int)sizeof(sz));
    }
}

static void bus_set_reuseaddr(bus_sock_t s) {
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, (int)sizeof(one));
}

static void bus_set_rcvbuf(bus_sock_t s, uint32_t rcvbuf) {
    if (rcvbuf > 0u) {
        int sz = (int)rcvbuf;
        (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&sz, (int)sizeof(sz));
    }
}

static void bus_set_ip_tos(bus_sock_t s, int tos) {
#ifdef IP_TOS
    if (tos > 0) {
        (void)setsockopt(s, IPPROTO_IP, IP_TOS, (const char *)&tos, (int)sizeof(tos));
    }
#else
    (void)s;
    (void)tos;
#endif
}

static int bus_send_raw(bus_sock_t s, const uint8_t *buf, size_t len) {
    return send(s, (const char *)buf, (int)len, 0);
}

static int bus_recv_raw(bus_sock_t s, uint8_t *buf, size_t cap) {
    return recv(s, (char *)buf, (int)cap, 0);
}

static int bus_wait_writable(bus_sock_t s, uint32_t timeout_ms) {
    fd_set wfds, efds;
    FD_ZERO(&wfds);
    FD_ZERO(&efds);
    FD_SET(s, &wfds);
    FD_SET(s, &efds);
    struct timeval tv;
    tv.tv_sec  = (long)(timeout_ms / 1000u);
    tv.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
    int rc = select(0, NULL, &wfds, &efds, &tv);
    if (rc < 0) return -1;
    if (rc == 0) return 0;
    if (FD_ISSET(s, &efds)) return -1;
    return 1;
}
#else
typedef pthread_mutex_t bus_mutex_t;
static inline void bus_lock_init(bus_mutex_t *m)    { pthread_mutex_init(m, NULL); }
static inline void bus_lock_destroy(bus_mutex_t *m) { pthread_mutex_destroy(m); }
static inline void bus_lock(bus_mutex_t *m)         { pthread_mutex_lock(m); }
static inline void bus_unlock(bus_mutex_t *m)       { pthread_mutex_unlock(m); }

typedef int bus_sock_t;
#define BUS_INVALID_SOCK (-1)

static void bus_ensure_wsa(void) {
}

static void bus_close_sock(bus_sock_t *s) {
    if (s && *s != BUS_INVALID_SOCK) {
        close(*s);
        *s = BUS_INVALID_SOCK;
    }
}

static void bus_set_nonblock(bus_sock_t s) {
    int fl = fcntl(s, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
    }
}

static int bus_last_err(void) {
    return errno;
}

static bool bus_err_wouldblock(int err) {
    return (err == EAGAIN || err == EWOULDBLOCK || err == EINTR);
}

static bool bus_err_inprogress(int err) {
    return (err == EINPROGRESS || err == EWOULDBLOCK);
}

static int bus_get_so_error(bus_sock_t s) {
    int err = 0;
    socklen_t len = (socklen_t)sizeof(err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len) != 0) {
        return errno;
    }
    return err;
}

static void bus_tune_tcp(bus_sock_t s, uint32_t rcvbuf) {
    int one = 1;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, (socklen_t)sizeof(one));
    (void)setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &one, (socklen_t)sizeof(one));
    if (rcvbuf > 0u) {
        int sz = (int)rcvbuf;
        (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, &sz, (socklen_t)sizeof(sz));
    }
}

static void bus_set_reuseaddr(bus_sock_t s) {
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, (socklen_t)sizeof(one));
}

static void bus_set_rcvbuf(bus_sock_t s, uint32_t rcvbuf) {
    if (rcvbuf > 0u) {
        int sz = (int)rcvbuf;
        (void)setsockopt(s, SOL_SOCKET, SO_RCVBUF, &sz, (socklen_t)sizeof(sz));
    }
}

static void bus_set_ip_tos(bus_sock_t s, int tos) {
#ifdef IP_TOS
    if (tos > 0) {
        (void)setsockopt(s, IPPROTO_IP, IP_TOS, &tos, (socklen_t)sizeof(tos));
    }
#else
    (void)s;
    (void)tos;
#endif
}

static int bus_send_raw(bus_sock_t s, const uint8_t *buf, size_t len) {
#ifdef MSG_NOSIGNAL
    ssize_t n = send(s, buf, len, MSG_NOSIGNAL);
#else
    ssize_t n = send(s, buf, len, 0);
#endif
    return (int)n;
}

static int bus_recv_raw(bus_sock_t s, uint8_t *buf, size_t cap) {
    ssize_t n = recv(s, buf, cap, 0);
    return (int)n;
}

static int bus_wait_writable(bus_sock_t s, uint32_t timeout_ms) {
    struct pollfd pfd;
    pfd.fd      = s;
    pfd.events  = POLLOUT;
    pfd.revents = 0;
    int rc = poll(&pfd, 1, (int)timeout_ms);
    if (rc < 0) return (errno == EINTR) ? 0 : -1;
    if (rc == 0) return 0;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
    return 1;
}
#endif

static uint16_t bus_query_sock_port(bus_sock_t s) {
    if (s == BUS_INVALID_SOCK) return 0u;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
#ifdef _WIN32
    int len = (int)sizeof(sa);
#else
    socklen_t len = (socklen_t)sizeof(sa);
#endif
    if (getsockname(s, (struct sockaddr *)&sa, &len) != 0) {
        return 0u;
    }
    return ntohs(sa.sin_port);
}

/* ============================================================================
 * 2. Wireless Multi-Socket State & Bus Structure
 * ============================================================================ */

enum {
    CLI_IDX_CONTROL = 0,
    CLI_IDX_MEDIA   = 1,
    CLI_IDX_SENSOR  = 2,
    CLI_IDX_RTSP    = 3,
    CLI_IDX_UIBC    = 4,
    CLI_IDX_CERT    = 5,
    CLI_IDX_COUNT   = 6
};

typedef enum cli_state {
    CLI_IDLE       = 0,
    CLI_DEFERRED   = 1,
    CLI_CONNECTING = 2,
    CLI_RETRY_WAIT = 3,
    CLI_CONNECTED  = 4,
    CLI_FAILED     = 5
} cli_state_t;

typedef struct wifi_cli_slot {
    int32_t     logical_port;
    uint16_t    remote_port;
    uint32_t    vch_id;
    uint8_t     msg_type;
    bool        fatal_on_close;
    bus_sock_t  fd;
    cli_state_t state;
    uint64_t    attempt_start_ms;
    uint64_t    next_retry_ms;
    uint32_t    retry_count;
} wifi_cli_slot_t;

typedef struct wifi_cfg_stored {
    char     bind_ip[64];
    char     initial_peer_ip[64];
    uint16_t auth_port;
    uint16_t control_port;
    uint16_t media_port;
    uint16_t sensor_port;
    uint16_t cert_port;
    uint16_t rtsp_port;
    uint16_t uibc_port;
    uint16_t rtp_udp_port;
    uint16_t rtp_tcp_port;
    bool     ephemeral_server_ports;
    bool     enable_rtp_udp;
    bool     enable_rtp_tcp;
    bool     rtp_udp_auto_frame_u16be;
    uint32_t connect_attempt_timeout_ms;
    uint32_t connect_retry_interval_ms;
    uint32_t connect_max_retries;
} wifi_cfg_stored_t;

struct iccoa_chan_bus {
    bus_mutex_t                tx_lock;   /* Always acquired BEFORE lock (zero deadlock!) */
    bus_mutex_t                lock;

    iccoa_xport_mode_t         mode;
    iccoa_chan_bus_callbacks_t cbs;
    uint32_t                   idle_timeout_ms;
    bool                       suppress_disconnect;

    /* Backend A: Wired USB AOA (100% passthrough to iccoa_mux_t) */
    iccoa_mux_t               *mux;

    /* Backend B: Wireless bcm0 Direct Multi-Socket */
    wifi_cfg_stored_t          wcfg;
    bus_sock_t                 auth_listen;
    bus_sock_t                 auth_client;
    bus_sock_t                 rtp_udp;
    bus_sock_t                 rtp_tcp_listen;
    bus_sock_t                 rtp_tcp_client;
    uint16_t                   bound_auth_port;
    uint16_t                   bound_rtp_udp_port;
    uint16_t                   bound_rtp_tcp_port;
    bool                       rtp_open_notified;

    char                       peer_ip[64];
    bool                       peer_connected;
    bool                       defer_requires_auth;
    bool                       auth_confirmed;
    bool                       control_ready;
    bool                       watchdog_fired;
    bool                       fatal_connect_failed;
    bool                       fatal_disconnect_fired;
    uint64_t                   last_rx_ms;

    wifi_cli_slot_t            cli[CLI_IDX_COUNT];

    /* Reusable RX buffer: +2B headroom for zero-copy u16be UDP RTP framing */
    uint8_t                   *rx_buf;
    size_t                     rx_cap;

    iccoa_chan_bus_stats_t     stats;
};

/* ============================================================================
 * 3. Pure Policy & Config Helpers
 * ============================================================================ */

void iccoa_chan_bus_wifi_cfg_init(iccoa_chan_bus_wifi_cfg_t *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->bind_ip                    = ICCOA_CHAN_BUS_DEFAULT_BIND_IP;
    cfg->auth_port                  = ICCOA_PORT_AUTH;
    cfg->control_port               = ICCOA_PORT_CONTROL;
    cfg->media_port                 = ICCOA_PORT_MEDIA;
    cfg->sensor_port                = ICCOA_PORT_SENSOR;
    cfg->cert_port                  = ICCOA_PORT_CERT;
    cfg->rtsp_port                  = ICCOA_PORT_RTSP;
    cfg->uibc_port                  = ICCOA_PORT_UIBC;
    cfg->rtp_udp_port               = ICCOA_PORT_RTP;
    cfg->rtp_tcp_port               = ICCOA_PORT_RTP;
    cfg->ephemeral_server_ports     = false;
    cfg->enable_rtp_udp             = true;
    cfg->enable_rtp_tcp             = true;
    cfg->rtp_udp_auto_frame_u16be   = true;
    cfg->connect_attempt_timeout_ms = ICCOA_CHAN_BUS_CONN_ATTEMPT_MS;
    cfg->connect_retry_interval_ms  = ICCOA_CHAN_BUS_CONN_RETRY_MS;
    cfg->connect_max_retries        = ICCOA_CHAN_BUS_CONN_MAX_RETRIES;
}

iccoa_xport_mode_t iccoa_chan_bus_select_preferred_mode(bool usb_aoa_attached,
                                                        bool wifi_enabled,
                                                        bool interlock_blocked) {
    if (interlock_blocked) {
        return ICCOA_XPORT_NONE;
    }
    if (usb_aoa_attached) {
        return ICCOA_XPORT_USB_AOA;
    }
    if (wifi_enabled) {
        return ICCOA_XPORT_WIFI_DIRECT;
    }
    return ICCOA_XPORT_NONE;
}

static void store_wifi_cfg(wifi_cfg_stored_t *dst, const iccoa_chan_bus_wifi_cfg_t *src) {
    iccoa_chan_bus_wifi_cfg_t def;
    iccoa_chan_bus_wifi_cfg_init(&def);
    const iccoa_chan_bus_wifi_cfg_t *c = src ? src : &def;

    memset(dst, 0, sizeof(*dst));
    snprintf(dst->bind_ip, sizeof(dst->bind_ip), "%s",
             (c->bind_ip && c->bind_ip[0]) ? c->bind_ip : def.bind_ip);
    if (c->initial_peer_ip && c->initial_peer_ip[0]) {
        snprintf(dst->initial_peer_ip, sizeof(dst->initial_peer_ip), "%s", c->initial_peer_ip);
    }

    dst->ephemeral_server_ports     = c->ephemeral_server_ports;
    dst->auth_port                  = (c->auth_port == 0u && c->ephemeral_server_ports) ? 0u : (c->auth_port ? c->auth_port : def.auth_port);
    dst->control_port               = c->control_port ? c->control_port : def.control_port;
    dst->media_port                 = c->media_port ? c->media_port : def.media_port;
    dst->sensor_port                = c->sensor_port ? c->sensor_port : def.sensor_port;
    dst->cert_port                  = c->cert_port ? c->cert_port : def.cert_port;
    dst->rtsp_port                  = c->rtsp_port ? c->rtsp_port : def.rtsp_port;
    dst->uibc_port                  = c->uibc_port ? c->uibc_port : def.uibc_port;
    dst->rtp_udp_port               = (c->rtp_udp_port == 0u && c->ephemeral_server_ports) ? 0u : (c->rtp_udp_port ? c->rtp_udp_port : def.rtp_udp_port);
    dst->rtp_tcp_port               = (c->rtp_tcp_port == 0u && c->ephemeral_server_ports) ? 0u : (c->rtp_tcp_port ? c->rtp_tcp_port : def.rtp_tcp_port);
    dst->enable_rtp_udp             = c->enable_rtp_udp;
    dst->enable_rtp_tcp             = c->enable_rtp_tcp;
    dst->rtp_udp_auto_frame_u16be   = c->rtp_udp_auto_frame_u16be;
    dst->connect_attempt_timeout_ms = c->connect_attempt_timeout_ms ? c->connect_attempt_timeout_ms : def.connect_attempt_timeout_ms;
    dst->connect_retry_interval_ms  = c->connect_retry_interval_ms ? c->connect_retry_interval_ms : def.connect_retry_interval_ms;
    dst->connect_max_retries        = c->connect_max_retries ? c->connect_max_retries : def.connect_max_retries;
}

static int cli_index_for_port(int32_t logical_port) {
    switch (logical_port) {
        case ICCOA_PORT_CONTROL: return CLI_IDX_CONTROL;
        case ICCOA_PORT_MEDIA:   return CLI_IDX_MEDIA;
        case ICCOA_PORT_SENSOR:  return CLI_IDX_SENSOR;
        case ICCOA_PORT_CERT:    return CLI_IDX_CERT;
        case ICCOA_PORT_RTSP:    return CLI_IDX_RTSP;
        case ICCOA_PORT_UIBC:    return CLI_IDX_UIBC;
        default:                 return -1;
    }
}

/* ============================================================================
 * 4. USB_AOA Mux Passthrough Shims
 * ============================================================================ */

static void mux_shim_open(void *user, int32_t port, uint32_t channel_id, uint8_t msg_type) {
    iccoa_chan_bus_t *bus = (iccoa_chan_bus_t *)user;
    if (bus && bus->cbs.on_channel_open) {
        bus->cbs.on_channel_open(bus->cbs.user, port, channel_id, msg_type);
    }
}

static void mux_shim_deferred(void *user, int32_t port, uint8_t msg_type) {
    iccoa_chan_bus_t *bus = (iccoa_chan_bus_t *)user;
    if (bus && bus->cbs.on_channel_deferred) {
        bus->cbs.on_channel_deferred(bus->cbs.user, port, msg_type);
    }
}

static void mux_shim_close(void *user, int32_t port, uint32_t channel_id) {
    iccoa_chan_bus_t *bus = (iccoa_chan_bus_t *)user;
    if (bus && bus->cbs.on_channel_close) {
        bus->cbs.on_channel_close(bus->cbs.user, port, channel_id);
    }
}

static void mux_shim_data(void *user, int32_t port, uint32_t channel_id,
                          const uint8_t *data, size_t len) {
    iccoa_chan_bus_t *bus = (iccoa_chan_bus_t *)user;
    if (bus && bus->cbs.on_channel_data) {
        bus->cbs.on_channel_data(bus->cbs.user, port, channel_id, data, len);
    }
}

static void mux_shim_disconnect(void *user, int reason_err) {
    iccoa_chan_bus_t *bus = (iccoa_chan_bus_t *)user;
    if (!bus) return;
    if (!bus->suppress_disconnect && bus->cbs.on_disconnect) {
        bus->cbs.on_disconnect(bus->cbs.user, reason_err);
    }
}

/* ============================================================================
 * 5. Wireless Multi-Socket Setup, Connect State Machine & Teardown
 * ============================================================================ */

static bus_sock_t wifi_bind_tcp_server(const char *bind_ip, uint16_t port,
                                       uint32_t rcvbuf_bytes, uint16_t *out_bound_port) {
    bus_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == BUS_INVALID_SOCK) {
        return BUS_INVALID_SOCK;
    }
    bus_set_reuseaddr(s);
    if (rcvbuf_bytes > 0u) {
        bus_set_rcvbuf(s, rcvbuf_bytes);
    }
    bus_set_nonblock(s);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    if (!bind_ip || bind_ip[0] == '\0' || strcmp(bind_ip, "0.0.0.0") == 0) {
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, bind_ip, &sa.sin_addr) != 1) {
        bus_close_sock(&s);
        return BUS_INVALID_SOCK;
    }

    if (bind(s, (const struct sockaddr *)&sa, (int)sizeof(sa)) != 0) {
        ICCOA_LOGE(TAG, "TCP bind(%s:%u) failed err=%d",
                   bind_ip ? bind_ip : "0.0.0.0", (unsigned)port, bus_last_err());
        bus_close_sock(&s);
        return BUS_INVALID_SOCK;
    }
    if (listen(s, 4) != 0) {
        ICCOA_LOGE(TAG, "TCP listen(%s:%u) failed err=%d",
                   bind_ip ? bind_ip : "0.0.0.0", (unsigned)port, bus_last_err());
        bus_close_sock(&s);
        return BUS_INVALID_SOCK;
    }
    if (out_bound_port) {
        *out_bound_port = bus_query_sock_port(s);
    }
    return s;
}

static bus_sock_t wifi_bind_udp_server(const char *bind_ip, uint16_t port, uint16_t *out_bound_port) {
    bus_sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == BUS_INVALID_SOCK) {
        return BUS_INVALID_SOCK;
    }
    bus_set_reuseaddr(s);
    bus_set_rcvbuf(s, ICCOA_CHAN_BUS_RTP_RCVBUF_BYTES);
    bus_set_ip_tos(s, ICCOA_CHAN_BUS_TOS_VIDEO_AF41);
    bus_set_nonblock(s);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(port);
    if (!bind_ip || bind_ip[0] == '\0' || strcmp(bind_ip, "0.0.0.0") == 0) {
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (inet_pton(AF_INET, bind_ip, &sa.sin_addr) != 1) {
        bus_close_sock(&s);
        return BUS_INVALID_SOCK;
    }

    if (bind(s, (const struct sockaddr *)&sa, (int)sizeof(sa)) != 0) {
        ICCOA_LOGE(TAG, "UDP bind(%s:%u) failed err=%d",
                   bind_ip ? bind_ip : "0.0.0.0", (unsigned)port, bus_last_err());
        bus_close_sock(&s);
        return BUS_INVALID_SOCK;
    }
    if (out_bound_port) {
        *out_bound_port = bus_query_sock_port(s);
    }
    return s;
}

static void wifi_init_client_slots_locked(iccoa_chan_bus_t *bus) {
    static const struct {
        int32_t  logical_port;
        uint32_t vch_id;
        uint8_t  msg_type;
        bool     fatal_on_close;
    } k_defs[CLI_IDX_COUNT] = {
        { ICCOA_PORT_CONTROL, ICCOA_VCH_CONTROL, ICCOA_MUX_MSG_TYPE_UCAR, true  },
        { ICCOA_PORT_MEDIA,   ICCOA_VCH_MEDIA,   ICCOA_MUX_MSG_TYPE_UCAR, false },
        { ICCOA_PORT_SENSOR,  ICCOA_VCH_SENSOR,  ICCOA_MUX_MSG_TYPE_UCAR, false },
        { ICCOA_PORT_RTSP,    ICCOA_VCH_RTSP,    ICCOA_MUX_MSG_TYPE_RAW,  true  },
        { ICCOA_PORT_UIBC,    ICCOA_VCH_UIBC,    ICCOA_MUX_MSG_TYPE_RAW,  false },
        { ICCOA_PORT_CERT,    ICCOA_VCH_CERT,    ICCOA_MUX_MSG_TYPE_UCAR, false }
    };
    uint16_t rem_ports[CLI_IDX_COUNT] = {
        bus->wcfg.control_port,
        bus->wcfg.media_port,
        bus->wcfg.sensor_port,
        bus->wcfg.rtsp_port,
        bus->wcfg.uibc_port,
        bus->wcfg.cert_port
    };
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        bus->cli[i].logical_port     = k_defs[i].logical_port;
        bus->cli[i].remote_port      = rem_ports[i];
        bus->cli[i].vch_id           = k_defs[i].vch_id;
        bus->cli[i].msg_type         = k_defs[i].msg_type;
        bus->cli[i].fatal_on_close   = k_defs[i].fatal_on_close;
        bus->cli[i].fd               = BUS_INVALID_SOCK;
        bus->cli[i].state            = CLI_IDLE;
        bus->cli[i].attempt_start_ms = 0u;
        bus->cli[i].next_retry_ms    = 0u;
        bus->cli[i].retry_count      = 0u;
    }
}

static void wifi_close_active_session_sockets_locked(iccoa_chan_bus_t *bus) {
    bus_close_sock(&bus->auth_client);
    bus_close_sock(&bus->rtp_tcp_client);
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        bus_close_sock(&bus->cli[i].fd);
        bus->cli[i].state            = CLI_IDLE;
        bus->cli[i].attempt_start_ms = 0u;
        bus->cli[i].next_retry_ms    = 0u;
        bus->cli[i].retry_count      = 0u;
    }
    bus->peer_connected         = false;
    bus->auth_confirmed         = false;
    bus->control_ready          = false;
    bus->watchdog_fired         = false;
    bus->fatal_connect_failed   = false;
    bus->fatal_disconnect_fired = false;
    bus->rtp_open_notified      = false;
    if (bus->wcfg.initial_peer_ip[0] != '\0') {
        snprintf(bus->peer_ip, sizeof(bus->peer_ip), "%s", bus->wcfg.initial_peer_ip);
    } else {
        bus->peer_ip[0] = '\0';
    }
    bus->last_rx_ms = iccoa_monotonic_ms();
}

static void wifi_teardown_all_locked(iccoa_chan_bus_t *bus) {
    wifi_close_active_session_sockets_locked(bus);
    bus_close_sock(&bus->auth_listen);
    bus_close_sock(&bus->rtp_udp);
    bus_close_sock(&bus->rtp_tcp_listen);
    bus->bound_auth_port    = 0u;
    bus->bound_rtp_udp_port = 0u;
    bus->bound_rtp_tcp_port = 0u;
}

static int wifi_setup_listeners(iccoa_chan_bus_t *bus) {
    bus_sock_t auth_s = wifi_bind_tcp_server(bus->wcfg.bind_ip, bus->wcfg.auth_port, 0u, &bus->bound_auth_port);
    if (auth_s == BUS_INVALID_SOCK) {
        return ICCOA_ERR_IO;
    }

    bus_sock_t rtp_udp_s = BUS_INVALID_SOCK;
    bus_sock_t rtp_tcp_s = BUS_INVALID_SOCK;
    if (bus->wcfg.enable_rtp_udp) {
        rtp_udp_s = wifi_bind_udp_server(bus->wcfg.bind_ip, bus->wcfg.rtp_udp_port, &bus->bound_rtp_udp_port);
        if (rtp_udp_s == BUS_INVALID_SOCK) {
            bus_close_sock(&auth_s);
            return ICCOA_ERR_IO;
        }
    }
    if (bus->wcfg.enable_rtp_tcp) {
        rtp_tcp_s = wifi_bind_tcp_server(bus->wcfg.bind_ip, bus->wcfg.rtp_tcp_port,
                                         ICCOA_CHAN_BUS_RTP_RCVBUF_BYTES, &bus->bound_rtp_tcp_port);
        if (rtp_tcp_s == BUS_INVALID_SOCK) {
            bus_close_sock(&auth_s);
            bus_close_sock(&rtp_udp_s);
            return ICCOA_ERR_IO;
        }
    }

    bus_lock(&bus->tx_lock);
    bus_lock(&bus->lock);
    bus->auth_listen    = auth_s;
    bus->rtp_udp        = rtp_udp_s;
    bus->rtp_tcp_listen = rtp_tcp_s;
    wifi_init_client_slots_locked(bus);
    if (bus->wcfg.initial_peer_ip[0] != '\0') {
        snprintf(bus->peer_ip, sizeof(bus->peer_ip), "%s", bus->wcfg.initial_peer_ip);
    }
    bus->last_rx_ms = iccoa_monotonic_ms();
    bus_unlock(&bus->lock);
    bus_unlock(&bus->tx_lock);

    ICCOA_LOGI(TAG, "WIFI_DIRECT listeners bound on %s (AUTH=%u/tcp RTP_UDP=%u RTP_TCP=%u)",
               bus->wcfg.bind_ip,
               (unsigned)bus->bound_auth_port,
               (unsigned)bus->bound_rtp_udp_port,
               (unsigned)bus->bound_rtp_tcp_port);
    return ICCOA_OK;
}

typedef struct open_evt {
    int32_t  port;
    uint32_t vch_id;
    uint8_t  msg_type;
} open_evt_t;

static void wifi_mark_cli_failed_locked(iccoa_chan_bus_t *bus, wifi_cli_slot_t *slot, int err) {
    slot->state = CLI_FAILED;
    bus->stats.connect_failures++;
    if (slot->fatal_on_close) {
        bus->fatal_connect_failed = true;
    }
    ICCOA_LOGW(TAG, "WIFI_DIRECT connect %s:%u (port=%d, fatal=%d) failed after %u attempt(s) (err=%d)",
               bus->peer_ip, (unsigned)slot->remote_port, (int)slot->logical_port,
               slot->fatal_on_close ? 1 : 0, (unsigned)slot->retry_count, err);
}

/* Begin one non-blocking TCP connect attempt for client slot (caller holds tx_lock + lock).
 * Sets *out_connected_now=true if loopback connect completed synchronously. */
static void wifi_start_connect_locked(iccoa_chan_bus_t *bus, wifi_cli_slot_t *slot,
                                      uint64_t now_ms, bool *out_connected_now) {
    if (out_connected_now) *out_connected_now = false;
    if (!bus || !slot || bus->peer_ip[0] == '\0') return;
    if (slot->state == CLI_CONNECTED || slot->state == CLI_CONNECTING) return;

    bus_close_sock(&slot->fd);

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(slot->remote_port);
    if (inet_pton(AF_INET, bus->peer_ip, &sa.sin_addr) != 1) {
        wifi_mark_cli_failed_locked(bus, slot, ICCOA_ERR_INVAL);
        return;
    }

    bus_sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == BUS_INVALID_SOCK) {
        int serr = bus_last_err();
        slot->retry_count++;
        if (slot->retry_count >= bus->wcfg.connect_max_retries) {
            wifi_mark_cli_failed_locked(bus, slot, serr);
        } else {
            slot->state         = CLI_RETRY_WAIT;
            slot->next_retry_ms = now_ms + bus->wcfg.connect_retry_interval_ms;
            bus->stats.connect_retries++;
        }
        return;
    }

    bus_set_nonblock(s);
    {
        uint32_t rcvbuf = (slot->logical_port == ICCOA_PORT_MEDIA) ? ICCOA_CHAN_BUS_MEDIA_RCVBUF_BYTES : 0u;
        bus_tune_tcp(s, rcvbuf);
        if (slot->logical_port == ICCOA_PORT_MEDIA) {
            bus_set_ip_tos(s, ICCOA_CHAN_BUS_TOS_AUDIO_EF);
        }
    }
    bus->stats.connect_attempts++;

    int crc = connect(s, (const struct sockaddr *)&sa, (int)sizeof(sa));
    if (crc == 0) {
        slot->fd    = s;
        slot->state = CLI_CONNECTED;
        bus->last_rx_ms = now_ms;
        if (out_connected_now) *out_connected_now = true;
        ICCOA_LOGI(TAG, "WIFI_DIRECT connected %s:%u (logical port=%d, immediate)",
                   bus->peer_ip, (unsigned)slot->remote_port, (int)slot->logical_port);
        return;
    }

    int err = bus_last_err();
    if (bus_err_inprogress(err)) {
        slot->fd               = s;
        slot->state            = CLI_CONNECTING;
        slot->attempt_start_ms = now_ms;
        return;
    }

    /* Immediate failure (e.g. ECONNREFUSED on loopback before phone calls listen()) -> schedule retry */
    bus_close_sock(&s);
    slot->retry_count++;
    if (slot->retry_count >= bus->wcfg.connect_max_retries) {
        wifi_mark_cli_failed_locked(bus, slot, err);
    } else {
        slot->state         = CLI_RETRY_WAIT;
        slot->next_retry_ms = now_ms + bus->wcfg.connect_retry_interval_ms;
        bus->stats.connect_retries++;
    }
}

static void wifi_schedule_retry_locked(iccoa_chan_bus_t *bus, wifi_cli_slot_t *slot,
                                       uint64_t now_ms, int err) {
    bus_close_sock(&slot->fd);
    slot->retry_count++;
    if (slot->retry_count >= bus->wcfg.connect_max_retries) {
        wifi_mark_cli_failed_locked(bus, slot, err);
    } else {
        slot->state         = CLI_RETRY_WAIT;
        slot->next_retry_ms = now_ms + bus->wcfg.connect_retry_interval_ms;
        bus->stats.connect_retries++;
    }
}

static void fire_open_events(iccoa_chan_bus_t *bus, const open_evt_t *evts, size_t count) {
    if (!bus || !bus->cbs.on_channel_open) return;
    for (size_t i = 0u; i < count; i++) {
        bus->cbs.on_channel_open(bus->cbs.user, evts[i].port, evts[i].vch_id, evts[i].msg_type);
    }
}

/* ============================================================================
 * 6. Lifecycle & Graceful 50ms Flush Mode Switching
 * ============================================================================ */

static iccoa_chan_bus_t *bus_alloc_base(const iccoa_chan_bus_callbacks_t *cbs,
                                        uint32_t idle_timeout_ms) {
    bus_ensure_wsa();
    iccoa_chan_bus_t *bus = (iccoa_chan_bus_t *)calloc(1u, sizeof(*bus));
    if (!bus) return NULL;

    bus_lock_init(&bus->tx_lock);
    bus_lock_init(&bus->lock);

    if (cbs) {
        bus->cbs = *cbs;
    }
    bus->idle_timeout_ms     = (idle_timeout_ms > 0u) ? idle_timeout_ms : ICCOA_USB_IDLE_TIMEOUT_MS;
    bus->defer_requires_auth = true;
    bus->auth_listen         = BUS_INVALID_SOCK;
    bus->auth_client         = BUS_INVALID_SOCK;
    bus->rtp_udp             = BUS_INVALID_SOCK;
    bus->rtp_tcp_listen      = BUS_INVALID_SOCK;
    bus->rtp_tcp_client      = BUS_INVALID_SOCK;
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        bus->cli[i].fd = BUS_INVALID_SOCK;
    }

    bus->rx_cap = 65540u; /* 2B u16be headroom + 65535B max UDP datagram + padding */
    bus->rx_buf = (uint8_t *)malloc(bus->rx_cap);
    if (!bus->rx_buf) {
        bus_lock_destroy(&bus->lock);
        bus_lock_destroy(&bus->tx_lock);
        free(bus);
        return NULL;
    }

    store_wifi_cfg(&bus->wcfg, NULL);
    bus->last_rx_ms = iccoa_monotonic_ms();
    return bus;
}

static int bus_init_usb_backend(iccoa_chan_bus_t *bus, iccoa_transport_t usb_transport) {
    if (!bus || !usb_transport.ops || !usb_transport.ops->read_bulk || !usb_transport.ops->write_bulk) {
        return ICCOA_ERR_INVAL;
    }
    iccoa_mux_callbacks_t mcbs;
    memset(&mcbs, 0, sizeof(mcbs));
    mcbs.on_channel_open     = mux_shim_open;
    mcbs.on_channel_deferred = mux_shim_deferred;
    mcbs.on_channel_close    = mux_shim_close;
    mcbs.on_channel_data     = mux_shim_data;
    mcbs.on_disconnect       = mux_shim_disconnect;
    mcbs.user                = bus;

    iccoa_mux_t *mux = iccoa_mux_create(usb_transport, &mcbs, bus->idle_timeout_ms);
    if (!mux) {
        return ICCOA_ERR_NOMEM;
    }
    iccoa_mux_set_auth_gate(mux, bus->defer_requires_auth);

    bus_lock(&bus->tx_lock);
    bus_lock(&bus->lock);
    bus->mux        = mux;
    bus->mode       = ICCOA_XPORT_USB_AOA;
    bus->stats.mode = ICCOA_XPORT_USB_AOA;
    bus_unlock(&bus->lock);
    bus_unlock(&bus->tx_lock);
    return ICCOA_OK;
}

iccoa_chan_bus_t *iccoa_chan_bus_create_usb(iccoa_transport_t usb_transport,
                                            const iccoa_chan_bus_callbacks_t *cbs,
                                            uint32_t idle_timeout_ms) {
    iccoa_chan_bus_t *bus = bus_alloc_base(cbs, idle_timeout_ms);
    if (!bus) return NULL;
    if (bus_init_usb_backend(bus, usb_transport) != ICCOA_OK) {
        iccoa_chan_bus_destroy(bus);
        return NULL;
    }
    return bus;
}

iccoa_chan_bus_t *iccoa_chan_bus_create_wifi(const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                                             const iccoa_chan_bus_callbacks_t *cbs,
                                             uint32_t idle_timeout_ms) {
    iccoa_chan_bus_t *bus = bus_alloc_base(cbs, idle_timeout_ms);
    if (!bus) return NULL;
    store_wifi_cfg(&bus->wcfg, wifi_cfg);
    if (wifi_setup_listeners(bus) != ICCOA_OK) {
        iccoa_chan_bus_destroy(bus);
        return NULL;
    }
    bus->mode       = ICCOA_XPORT_WIFI_DIRECT;
    bus->stats.mode = ICCOA_XPORT_WIFI_DIRECT;
    return bus;
}

void iccoa_chan_bus_destroy(iccoa_chan_bus_t *bus) {
    if (!bus) return;
    bus_lock(&bus->tx_lock);
    bus_lock(&bus->lock);
    iccoa_mux_t *mux = bus->mux;
    bus->mux         = NULL;
    wifi_teardown_all_locked(bus);
    bus->mode        = ICCOA_XPORT_NONE;
    bus->stats.mode  = ICCOA_XPORT_NONE;
    bus_unlock(&bus->lock);
    bus_unlock(&bus->tx_lock);

    if (mux) {
        iccoa_mux_destroy(mux);
    }
    free(bus->rx_buf);
    bus_lock_destroy(&bus->lock);
    bus_lock_destroy(&bus->tx_lock);
    free(bus);
}

int iccoa_chan_bus_switch_mode(iccoa_chan_bus_t *bus,
                               iccoa_xport_mode_t new_mode,
                               const iccoa_transport_t *usb_transport,
                               const iccoa_chan_bus_wifi_cfg_t *wifi_cfg,
                               iccoa_chan_bus_pre_switch_cb_t pre_switch_cb,
                               void *cb_user,
                               uint32_t flush_ms) {
    if (!bus) return ICCOA_ERR_INVAL;
    if (new_mode == ICCOA_XPORT_USB_AOA &&
        (!usb_transport || !usb_transport->ops || !usb_transport->ops->read_bulk || !usb_transport->ops->write_bulk)) {
        return ICCOA_ERR_INVAL;
    }

    iccoa_xport_mode_t old_mode = bus->mode;
    if (old_mode == new_mode) {
        return ICCOA_OK;
    }

    /* 1. Graceful teardown notification + 50ms flush window so peer releases AudioRecord cleanly */
    if (old_mode != ICCOA_XPORT_NONE) {
        if (pre_switch_cb) {
            pre_switch_cb(cb_user, old_mode, new_mode);
        }
        uint32_t wait_ms = (flush_ms > 0u) ? flush_ms : ICCOA_CHAN_BUS_SWITCH_FLUSH_MS;
        uint64_t t_end   = iccoa_monotonic_ms() + (uint64_t)wait_ms;

        bus->suppress_disconnect = true;
        while (iccoa_monotonic_ms() < t_end) {
            uint64_t now = iccoa_monotonic_ms();
            uint32_t rem = (t_end > now) ? (uint32_t)(t_end - now) : 0u;
            uint32_t slice = (rem > 5u) ? 5u : rem;
            if (slice == 0u) break;
            int prc = iccoa_chan_bus_poll_once(bus, slice);
            if (prc < 0) {
                iccoa_sleep_ms(slice);
            }
        }
        bus->suppress_disconnect = false;

        /* 2. Tear down old backend */
        bus_lock(&bus->tx_lock);
        bus_lock(&bus->lock);
        iccoa_mux_t *old_mux = bus->mux;
        bus->mux = NULL;
        wifi_teardown_all_locked(bus);
        bus->mode       = ICCOA_XPORT_NONE;
        bus->stats.mode = ICCOA_XPORT_NONE;
        bus_unlock(&bus->lock);
        bus_unlock(&bus->tx_lock);

        if (old_mux) {
            iccoa_mux_destroy(old_mux);
        }
    }

    /* 3. Bring up new backend */
    int rc = ICCOA_OK;
    if (new_mode == ICCOA_XPORT_USB_AOA) {
        rc = bus_init_usb_backend(bus, *usb_transport);
    } else if (new_mode == ICCOA_XPORT_WIFI_DIRECT) {
        if (wifi_cfg) {
            store_wifi_cfg(&bus->wcfg, wifi_cfg);
        }
        rc = wifi_setup_listeners(bus);
        if (rc == ICCOA_OK) {
            bus_lock(&bus->lock);
            bus->mode       = ICCOA_XPORT_WIFI_DIRECT;
            bus->stats.mode = ICCOA_XPORT_WIFI_DIRECT;
            bus_unlock(&bus->lock);
        }
    }

    if (rc == ICCOA_OK) {
        bus_lock(&bus->lock);
        bus->stats.mode_switches++;
        bus_unlock(&bus->lock);
        ICCOA_LOGI(TAG, "Switched transport mode %d -> %d (flush=%ums)",
                   (int)old_mode, (int)new_mode,
                   (unsigned)((flush_ms > 0u) ? flush_ms : ICCOA_CHAN_BUS_SWITCH_FLUSH_MS));
    }
    return rc;
}

void iccoa_chan_bus_reset(iccoa_chan_bus_t *bus) {
    if (!bus) return;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        iccoa_mux_reset(bus->mux);
        return;
    }
    if (bus->mode == ICCOA_XPORT_WIFI_DIRECT) {
        bus_lock(&bus->tx_lock);
        bus_lock(&bus->lock);
        wifi_close_active_session_sockets_locked(bus);
        bus_unlock(&bus->lock);
        bus_unlock(&bus->tx_lock);
    }
}

iccoa_xport_mode_t iccoa_chan_bus_get_mode(const iccoa_chan_bus_t *bus) {
    return bus ? bus->mode : ICCOA_XPORT_NONE;
}

/* ============================================================================
 * 7. Channel Control, Auth Gate, Deferred Activation & Peer IP
 * ============================================================================ */

void iccoa_chan_bus_set_auth_gate(iccoa_chan_bus_t *bus, bool require_auth) {
    if (!bus) return;
    bus_lock(&bus->lock);
    bus->defer_requires_auth = require_auth;
    iccoa_mux_t *mux = bus->mux;
    bus_unlock(&bus->lock);
    if (mux) {
        iccoa_mux_set_auth_gate(mux, require_auth);
    }
}

static void wifi_trigger_post_auth_connects(iccoa_chan_bus_t *bus) {
    open_evt_t opens[CLI_IDX_COUNT];
    size_t n_opens = 0u;
    int32_t def_ports[2];
    uint8_t def_types[2];
    size_t n_defs = 0u;

    uint64_t now_ms = iccoa_monotonic_ms();

    bus_lock(&bus->tx_lock);
    bus_lock(&bus->lock);
    if (bus->mode == ICCOA_XPORT_WIFI_DIRECT && bus->auth_confirmed && bus->peer_ip[0] != '\0') {
        /* Immediately initiate non-blocking connect for CONTROL(57219), MEDIA(57229), SENSOR(57239) */
        static const int k_immediate[3] = { CLI_IDX_CONTROL, CLI_IDX_MEDIA, CLI_IDX_SENSOR };
        for (int k = 0; k < 3; k++) {
            wifi_cli_slot_t *sl = &bus->cli[k_immediate[k]];
            if (sl->state == CLI_IDLE) {
                bool conn_now = false;
                wifi_start_connect_locked(bus, sl, now_ms, &conn_now);
                if (conn_now) {
                    opens[n_opens].port     = sl->logical_port;
                    opens[n_opens].vch_id   = sl->vch_id;
                    opens[n_opens].msg_type = sl->msg_type;
                    n_opens++;
                }
            }
        }
        /* RTSP(7236) & UIBC(4321): hold in DEFERRED until control_ready opens settling gate */
        static const int k_gated[2] = { CLI_IDX_RTSP, CLI_IDX_UIBC };
        bool gate_open = (!bus->defer_requires_auth) || bus->control_ready;
        for (int k = 0; k < 2; k++) {
            wifi_cli_slot_t *sl = &bus->cli[k_gated[k]];
            if (sl->state == CLI_IDLE) {
                if (gate_open) {
                    bool conn_now = false;
                    wifi_start_connect_locked(bus, sl, now_ms, &conn_now);
                    if (conn_now) {
                        opens[n_opens].port     = sl->logical_port;
                        opens[n_opens].vch_id   = sl->vch_id;
                        opens[n_opens].msg_type = sl->msg_type;
                        n_opens++;
                    }
                } else {
                    sl->state          = CLI_DEFERRED;
                    def_ports[n_defs]  = sl->logical_port;
                    def_types[n_defs]  = sl->msg_type;
                    n_defs++;
                }
            }
        }
    }
    bus_unlock(&bus->lock);
    bus_unlock(&bus->tx_lock);

    for (size_t i = 0u; i < n_defs; i++) {
        if (bus->cbs.on_channel_deferred) {
            bus->cbs.on_channel_deferred(bus->cbs.user, def_ports[i], def_types[i]);
        }
    }
    fire_open_events(bus, opens, n_opens);
}

void iccoa_chan_bus_set_auth_confirmed(iccoa_chan_bus_t *bus, bool confirmed) {
    if (!bus) return;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        iccoa_mux_set_auth_confirmed(bus->mux, confirmed);
        return;
    }
    bus_lock(&bus->lock);
    bus->auth_confirmed = confirmed;
    bus_unlock(&bus->lock);

    if (confirmed && bus->mode == ICCOA_XPORT_WIFI_DIRECT) {
        wifi_trigger_post_auth_connects(bus);
    }
}

void iccoa_chan_bus_set_control_ready(iccoa_chan_bus_t *bus, bool ready) {
    if (!bus) return;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        iccoa_mux_set_control_ready(bus->mux, ready);
        return;
    }
    bus_lock(&bus->lock);
    bus->control_ready = ready;
    bus_unlock(&bus->lock);
}

int iccoa_chan_bus_set_peer_ip(iccoa_chan_bus_t *bus, const char *peer_ip_or_conn_info) {
    if (!bus || !peer_ip_or_conn_info || peer_ip_or_conn_info[0] == '\0') {
        return ICCOA_ERR_INVAL;
    }
    char clean[64];
    size_t n = 0u;
    while (peer_ip_or_conn_info[n] != '\0' &&
           peer_ip_or_conn_info[n] != ':' &&
           peer_ip_or_conn_info[n] != '/' &&
           n + 1u < sizeof(clean)) {
        clean[n] = peer_ip_or_conn_info[n];
        n++;
    }
    clean[n] = '\0';

    struct in_addr tmp_addr;
    if (inet_pton(AF_INET, clean, &tmp_addr) != 1) {
        return ICCOA_ERR_INVAL;
    }

    bool trigger = false;
    bus_lock(&bus->lock);
    bool keep_existing_non_loopback =
        (strcmp(clean, "127.0.0.1") == 0 &&
         bus->peer_ip[0] != '\0' &&
         strcmp(bus->peer_ip, "127.0.0.1") != 0);
    if (!keep_existing_non_loopback) {
        snprintf(bus->peer_ip, sizeof(bus->peer_ip), "%s", clean);
    }
    trigger = (bus->mode == ICCOA_XPORT_WIFI_DIRECT && bus->auth_confirmed);
    bus_unlock(&bus->lock);

    if (trigger) {
        wifi_trigger_post_auth_connects(bus);
    }
    return ICCOA_OK;
}

bool iccoa_chan_bus_get_peer_ip(const iccoa_chan_bus_t *bus, char *out_ip, size_t cap) {
    if (!bus || !out_ip || cap == 0u) return false;
    out_ip[0] = '\0';
    iccoa_chan_bus_t *mut = (iccoa_chan_bus_t *)bus;
    bus_lock(&mut->lock);
    bool has = (bus->peer_ip[0] != '\0');
    if (has) {
        snprintf(out_ip, cap, "%s", bus->peer_ip);
    }
    bus_unlock(&mut->lock);
    return has;
}

int iccoa_chan_bus_request_channel(iccoa_chan_bus_t *bus, int32_t port, uint8_t msg_type) {
    if (!bus || port <= 0) return ICCOA_ERR_INVAL;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_request_channel(bus->mux, port, msg_type);
    }
    if (bus->mode == ICCOA_XPORT_WIFI_DIRECT) {
        if (port == ICCOA_PORT_AUTH || port == ICCOA_PORT_RTP) {
            /* Server ports are already bound locally in WIFI_DIRECT mode */
            return ICCOA_OK;
        }
        return iccoa_chan_bus_connect_port(bus, port);
    }
    return ICCOA_ERR_PROTO;
}

bool iccoa_chan_bus_is_port_deferred(iccoa_chan_bus_t *bus, int32_t port) {
    if (!bus || port <= 0) return false;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_is_port_deferred(bus->mux, port);
    }
    if (bus->mode == ICCOA_XPORT_WIFI_DIRECT) {
        int idx = cli_index_for_port(port);
        if (idx < 0) return false;
        bus_lock(&bus->lock);
        bool def = (bus->cli[idx].state == CLI_DEFERRED);
        bus_unlock(&bus->lock);
        return def;
    }
    return false;
}

int iccoa_chan_bus_connect_port(iccoa_chan_bus_t *bus, int32_t port) {
    if (!bus || port <= 0) return ICCOA_ERR_INVAL;
    if (bus->mode != ICCOA_XPORT_WIFI_DIRECT) {
        return ICCOA_ERR_UNSUPPORTED;
    }
    int idx = cli_index_for_port(port);
    if (idx < 0) {
        return ICCOA_ERR_INVAL;
    }

    open_evt_t open_ev;
    bool fire_open = false;
    uint64_t now_ms = iccoa_monotonic_ms();

    bus_lock(&bus->tx_lock);
    bus_lock(&bus->lock);
    if (bus->peer_ip[0] == '\0') {
        bus_unlock(&bus->lock);
        bus_unlock(&bus->tx_lock);
        return ICCOA_ERR_NOT_FOUND;
    }
    wifi_cli_slot_t *sl = &bus->cli[idx];
    if (sl->state == CLI_CONNECTED) {
        bus_unlock(&bus->lock);
        bus_unlock(&bus->tx_lock);
        return ICCOA_OK;
    }
    if (sl->state != CLI_CONNECTING) {
        sl->retry_count = 0u;
        sl->state       = CLI_IDLE;
        wifi_start_connect_locked(bus, sl, now_ms, &fire_open);
        if (fire_open) {
            open_ev.port     = sl->logical_port;
            open_ev.vch_id   = sl->vch_id;
            open_ev.msg_type = sl->msg_type;
        }
    }
    bus_unlock(&bus->lock);
    bus_unlock(&bus->tx_lock);

    if (fire_open) {
        fire_open_events(bus, &open_ev, 1u);
    }
    return ICCOA_OK;
}

int iccoa_chan_bus_activate_deferred_port(iccoa_chan_bus_t *bus, int32_t port) {
    if (!bus || port <= 0) return ICCOA_ERR_INVAL;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_activate_deferred_port(bus->mux, port);
    }
    if (bus->mode == ICCOA_XPORT_WIFI_DIRECT) {
        int idx = cli_index_for_port(port);
        if (idx < 0) return ICCOA_ERR_NOT_FOUND;
        bus_lock(&bus->lock);
        bool was_def = (bus->cli[idx].state == CLI_DEFERRED);
        bus_unlock(&bus->lock);
        if (!was_def) {
            return ICCOA_ERR_NOT_FOUND;
        }
        return iccoa_chan_bus_connect_port(bus, port);
    }
    return ICCOA_ERR_PROTO;
}

int iccoa_chan_bus_activate_all_deferred(iccoa_chan_bus_t *bus) {
    if (!bus) return ICCOA_ERR_INVAL;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_activate_all_deferred(bus->mux);
    }
    if (bus->mode == ICCOA_XPORT_WIFI_DIRECT) {
        int activated = 0;
        if (iccoa_chan_bus_activate_deferred_port(bus, ICCOA_PORT_RTSP) == ICCOA_OK) {
            activated++;
        }
        if (iccoa_chan_bus_activate_deferred_port(bus, ICCOA_PORT_UIBC) == ICCOA_OK) {
            activated++;
        }
        return activated;
    }
    return 0;
}

uint32_t iccoa_chan_bus_get_channel_for_port(iccoa_chan_bus_t *bus, int32_t port) {
    if (!bus || port <= 0) return 0u;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_get_channel_for_port(bus->mux, port);
    }
    if (bus->mode != ICCOA_XPORT_WIFI_DIRECT) {
        return 0u;
    }

    uint32_t vch = 0u;
    bus_lock(&bus->lock);
    if (port == ICCOA_PORT_AUTH) {
        if (bus->auth_client != BUS_INVALID_SOCK) vch = ICCOA_VCH_AUTH;
    } else if (port == ICCOA_PORT_RTP) {
        if (bus->rtp_udp != BUS_INVALID_SOCK || bus->rtp_tcp_client != BUS_INVALID_SOCK) {
            vch = ICCOA_VCH_RTP;
        }
    } else {
        int idx = cli_index_for_port(port);
        if (idx >= 0 && bus->cli[idx].state == CLI_CONNECTED && bus->cli[idx].fd != BUS_INVALID_SOCK) {
            vch = bus->cli[idx].vch_id;
        }
    }
    bus_unlock(&bus->lock);
    return vch;
}

bool iccoa_chan_bus_is_port_open(iccoa_chan_bus_t *bus, int32_t port) {
    return (iccoa_chan_bus_get_channel_for_port(bus, port) != 0u);
}

uint16_t iccoa_chan_bus_get_bound_port(const iccoa_chan_bus_t *bus, int32_t logical_port, bool is_udp) {
    if (!bus || bus->mode != ICCOA_XPORT_WIFI_DIRECT) return 0u;
    if (logical_port == ICCOA_PORT_AUTH && !is_udp) {
        return bus->bound_auth_port;
    }
    if (logical_port == ICCOA_PORT_RTP) {
        return is_udp ? bus->bound_rtp_udp_port : bus->bound_rtp_tcp_port;
    }
    return 0u;
}

/* ============================================================================
 * 8. Thread-Safe Port Send (USB Mux vs Native TCP Socket)
 * ============================================================================ */

int iccoa_chan_bus_send_port(iccoa_chan_bus_t *bus, int32_t port, const uint8_t *data, size_t len) {
    if (!bus || port <= 0 || (!data && len > 0u)) {
        return ICCOA_ERR_INVAL;
    }
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_send_port(bus->mux, port, data, len);
    }
    if (bus->mode != ICCOA_XPORT_WIFI_DIRECT) {
        return ICCOA_ERR_PROTO;
    }
    if (len == 0u) {
        return ICCOA_OK;
    }

    bus_lock(&bus->tx_lock);

    bus_sock_t fd = BUS_INVALID_SOCK;
    bool retry_sensor = false;
    bus_lock(&bus->lock);
    if (port == ICCOA_PORT_AUTH) {
        fd = bus->auth_client;
    } else if (port == ICCOA_PORT_RTP) {
        fd = bus->rtp_tcp_client;
    } else {
        int idx = cli_index_for_port(port);
        if (idx >= 0) {
            if (bus->cli[idx].state == CLI_CONNECTED && bus->cli[idx].fd != BUS_INVALID_SOCK) {
                fd = bus->cli[idx].fd;
            } else if (port == ICCOA_PORT_SENSOR && bus->auth_confirmed &&
                       bus->peer_ip[0] != '\0' && bus->cli[idx].state == CLI_IDLE) {
                retry_sensor = true;
            }
        }
    }
    bus_unlock(&bus->lock);

    if (fd == BUS_INVALID_SOCK) {
        bus_unlock(&bus->tx_lock);
        if (retry_sensor) {
            /* S26U LF6/b.onMessage may close SENSOR(57239) after a packet -> reconnect lazily */
            (void)iccoa_chan_bus_connect_port(bus, ICCOA_PORT_SENSOR);
            return ICCOA_ERR_AGAIN;
        }
        return ICCOA_ERR_NOT_FOUND;
    }

    size_t sent_total = 0u;
    uint64_t deadline = iccoa_monotonic_ms() + 2000u;
    int rc = ICCOA_OK;

    while (sent_total < len) {
        int n = bus_send_raw(fd, data + sent_total, len - sent_total);
        if (n > 0) {
            sent_total += (size_t)n;
            continue;
        }
        int err = bus_last_err();
        if (n < 0 && bus_err_wouldblock(err)) {
            uint64_t now = iccoa_monotonic_ms();
            if (now >= deadline) {
                rc = ICCOA_ERR_TIMEOUT;
                break;
            }
            uint32_t rem = (uint32_t)(deadline - now);
            int wrc = bus_wait_writable(fd, (rem > 50u) ? 50u : rem);
            if (wrc < 0) {
                rc = ICCOA_ERR_IO;
                break;
            }
            continue;
        }
        rc = ICCOA_ERR_IO;
        break;
    }

    if (rc == ICCOA_OK) {
        bus_lock(&bus->lock);
        bus->stats.frames_tx++;
        bus->stats.bytes_tx += (uint64_t)sent_total;
        bus_unlock(&bus->lock);
    }

    bus_unlock(&bus->tx_lock);
    return rc;
}

/* ============================================================================
 * 9. Wireless Event Poll Loop (Windows select / QNX POSIX poll)
 * ============================================================================ */

static void wifi_service_connect_timers(iccoa_chan_bus_t *bus, uint64_t now_ms,
                                        uint32_t *io_wait_ms,
                                        open_evt_t *opens, size_t *n_opens,
                                        bool *out_fatal_failed) {
    if (out_fatal_failed) *out_fatal_failed = false;
    bus_lock(&bus->tx_lock);
    bus_lock(&bus->lock);
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        wifi_cli_slot_t *sl = &bus->cli[i];
        if (sl->state == CLI_RETRY_WAIT) {
            if (now_ms >= sl->next_retry_ms) {
                bool conn_now = false;
                wifi_start_connect_locked(bus, sl, now_ms, &conn_now);
                if (conn_now && *n_opens < CLI_IDX_COUNT) {
                    opens[*n_opens].port     = sl->logical_port;
                    opens[*n_opens].vch_id   = sl->vch_id;
                    opens[*n_opens].msg_type = sl->msg_type;
                    (*n_opens)++;
                }
            } else {
                uint64_t rem = sl->next_retry_ms - now_ms;
                if (rem < (uint64_t)*io_wait_ms) {
                    *io_wait_ms = (uint32_t)rem;
                }
            }
        } else if (sl->state == CLI_CONNECTING) {
            uint64_t elapsed = (now_ms >= sl->attempt_start_ms) ? (now_ms - sl->attempt_start_ms) : 0u;
            if (elapsed >= (uint64_t)bus->wcfg.connect_attempt_timeout_ms) {
                wifi_schedule_retry_locked(bus, sl, now_ms, ICCOA_ERR_TIMEOUT);
                if (sl->state == CLI_RETRY_WAIT && sl->next_retry_ms > now_ms) {
                    uint64_t rem = sl->next_retry_ms - now_ms;
                    if (rem < (uint64_t)*io_wait_ms) {
                        *io_wait_ms = (uint32_t)rem;
                    }
                }
            } else {
                uint64_t rem = (uint64_t)bus->wcfg.connect_attempt_timeout_ms - elapsed;
                if (rem < (uint64_t)*io_wait_ms) {
                    *io_wait_ms = (uint32_t)rem;
                }
            }
        }
    }
    if (bus->fatal_connect_failed && out_fatal_failed) {
        *out_fatal_failed = true;
    }
    bus_unlock(&bus->lock);
    bus_unlock(&bus->tx_lock);
}

static void wifi_emit_fatal_disconnect(iccoa_chan_bus_t *bus, int reason_err) {
    bool should_fire = false;
    bus_lock(&bus->lock);
    if (!bus->suppress_disconnect && !bus->fatal_disconnect_fired) {
        bus->fatal_disconnect_fired = true;
        should_fire                 = true;
    }
    bus_unlock(&bus->lock);
    if (should_fire && bus->cbs.on_disconnect) {
        bus->cbs.on_disconnect(bus->cbs.user, reason_err);
    }
}

static int wifi_handle_tcp_rx(iccoa_chan_bus_t *bus, bus_sock_t fd,
                              int32_t logical_port, uint32_t vch_id,
                              bool *out_closed) {
    if (out_closed) *out_closed = false;
    int max_reads = 1;
    if (logical_port == ICCOA_PORT_MEDIA) {
        max_reads = ICCOA_CHAN_BUS_MEDIA_DRAIN_MAX;
    } else if (logical_port == ICCOA_PORT_RTP) {
        max_reads = ICCOA_CHAN_BUS_RTP_TCP_DRAIN_MAX;
    }
    int got_any = 0;

    for (int iter = 0; iter < max_reads; iter++) {
        int n = bus_recv_raw(fd, bus->rx_buf, 16384u);
        if (n > 0) {
            uint64_t now_ms = iccoa_monotonic_ms();
            bus_lock(&bus->lock);
            bus->last_rx_ms = now_ms;
            bus->stats.frames_rx++;
            bus->stats.bytes_rx += (uint64_t)n;
            if (logical_port == ICCOA_PORT_RTP) {
                bus->stats.rtp_tcp_chunks_rx++;
            }
            bus_unlock(&bus->lock);

            if (bus->cbs.on_channel_data) {
                bus->cbs.on_channel_data(bus->cbs.user, logical_port, vch_id, bus->rx_buf, (size_t)n);
            }
            got_any = 1;
            continue;
        }
        if (n == 0) {
            if (out_closed) *out_closed = true;
            return 1;
        }
        int err = bus_last_err();
        if (bus_err_wouldblock(err)) {
            break;
        }
        if (out_closed) *out_closed = true;
        return 1;
    }
    return got_any;
}

static void wifi_dispatch_cli_rx(iccoa_chan_bus_t *bus, int idx, bus_sock_t fd,
                                 int *io_processed, bool *io_fatal_disconnect) {
    bool closed = false;
    int32_t  lport = bus->cli[idx].logical_port;
    uint32_t vch   = bus->cli[idx].vch_id;
    if (wifi_handle_tcp_rx(bus, fd, lport, vch, &closed) > 0) {
        if (io_processed) *io_processed = 1;
    }
    if (closed) {
        bool is_fatal = false;
        bus_lock(&bus->tx_lock);
        bus_lock(&bus->lock);
        if (bus->cli[idx].fd == fd) {
            bus_close_sock(&bus->cli[idx].fd);
            bus->cli[idx].state = CLI_IDLE;
            is_fatal            = bus->cli[idx].fatal_on_close;
        }
        bus_unlock(&bus->lock);
        bus_unlock(&bus->tx_lock);

        if (bus->cbs.on_channel_close) {
            bus->cbs.on_channel_close(bus->cbs.user, lport, vch);
        }
        if (is_fatal) {
            ICCOA_LOGW(TAG, "WIFI_DIRECT critical channel port=%d closed by peer", (int)lport);
            if (io_fatal_disconnect) *io_fatal_disconnect = true;
        } else {
            ICCOA_LOGD(TAG, "WIFI_DIRECT non-critical channel port=%d closed by peer", (int)lport);
        }
    }
}

static int wifi_poll_once(iccoa_chan_bus_t *bus, uint32_t timeout_ms) {
    uint64_t now_ms = iccoa_monotonic_ms();
    uint32_t wait_ms = timeout_ms;
    open_evt_t early_opens[CLI_IDX_COUNT];
    size_t n_early_opens = 0u;
    bool early_fatal = false;

    wifi_service_connect_timers(bus, now_ms, &wait_ms, early_opens, &n_early_opens, &early_fatal);
    if (n_early_opens > 0u) {
        fire_open_events(bus, early_opens, n_early_opens);
    }
    if (early_fatal) {
        wifi_emit_fatal_disconnect(bus, ICCOA_ERR_IO);
        return ICCOA_ERR_IO;
    }
    if (n_early_opens > 0u) {
        return 1;
    }

    /* Snapshot socket handles under lock (never hold lock during poll/select or callbacks!) */
    bus_sock_t s_auth_listen, s_auth_cli, s_rtp_udp, s_rtp_tcp_listen, s_rtp_tcp_cli;
    bus_sock_t s_cli_fd[CLI_IDX_COUNT];
    cli_state_t s_cli_st[CLI_IDX_COUNT];

    bus_lock(&bus->lock);
    s_auth_listen    = bus->auth_listen;
    s_auth_cli       = bus->auth_client;
    s_rtp_udp        = bus->rtp_udp;
    s_rtp_tcp_listen = bus->rtp_tcp_listen;
    s_rtp_tcp_cli    = bus->rtp_tcp_client;
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        s_cli_fd[i] = bus->cli[i].fd;
        s_cli_st[i] = bus->cli[i].state;
    }
    bus_unlock(&bus->lock);

    bool ev_auth_listen    = false;
    bool ev_auth_cli       = false;
    bool ev_rtp_udp        = false;
    bool ev_rtp_tcp_listen = false;
    bool ev_rtp_tcp_cli    = false;
    bool ev_cli_rd[CLI_IDX_COUNT] = { false };
    bool ev_cli_wr[CLI_IDX_COUNT] = { false };

#ifdef _WIN32
    fd_set rfds, wfds, efds;
    FD_ZERO(&rfds);
    FD_ZERO(&wfds);
    FD_ZERO(&efds);
    int fd_cnt = 0;

    if (s_auth_listen    != BUS_INVALID_SOCK) { FD_SET(s_auth_listen,    &rfds); fd_cnt++; }
    if (s_auth_cli       != BUS_INVALID_SOCK) { FD_SET(s_auth_cli,       &rfds); fd_cnt++; }
    if (s_rtp_udp        != BUS_INVALID_SOCK) { FD_SET(s_rtp_udp,        &rfds); fd_cnt++; }
    if (s_rtp_tcp_listen != BUS_INVALID_SOCK) { FD_SET(s_rtp_tcp_listen, &rfds); fd_cnt++; }
    if (s_rtp_tcp_cli    != BUS_INVALID_SOCK) { FD_SET(s_rtp_tcp_cli,    &rfds); fd_cnt++; }
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        if (s_cli_fd[i] == BUS_INVALID_SOCK) continue;
        if (s_cli_st[i] == CLI_CONNECTED) {
            FD_SET(s_cli_fd[i], &rfds);
            fd_cnt++;
        } else if (s_cli_st[i] == CLI_CONNECTING) {
            FD_SET(s_cli_fd[i], &wfds);
            FD_SET(s_cli_fd[i], &efds);
            fd_cnt++;
        }
    }

    if (fd_cnt == 0) {
        if (wait_ms > 0u) iccoa_sleep_ms(wait_ms);
        return 0;
    }

    struct timeval tv;
    tv.tv_sec  = (long)(wait_ms / 1000u);
    tv.tv_usec = (long)((wait_ms % 1000u) * 1000u);
    int sel = select(0, &rfds, &wfds, &efds, &tv);
    if (sel <= 0) {
        return 0;
    }
    if (s_auth_listen    != BUS_INVALID_SOCK && FD_ISSET(s_auth_listen,    &rfds)) ev_auth_listen    = true;
    if (s_auth_cli       != BUS_INVALID_SOCK && FD_ISSET(s_auth_cli,       &rfds)) ev_auth_cli       = true;
    if (s_rtp_udp        != BUS_INVALID_SOCK && FD_ISSET(s_rtp_udp,        &rfds)) ev_rtp_udp        = true;
    if (s_rtp_tcp_listen != BUS_INVALID_SOCK && FD_ISSET(s_rtp_tcp_listen, &rfds)) ev_rtp_tcp_listen = true;
    if (s_rtp_tcp_cli    != BUS_INVALID_SOCK && FD_ISSET(s_rtp_tcp_cli,    &rfds)) ev_rtp_tcp_cli    = true;
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        if (s_cli_fd[i] == BUS_INVALID_SOCK) continue;
        if (s_cli_st[i] == CLI_CONNECTED && FD_ISSET(s_cli_fd[i], &rfds)) {
            ev_cli_rd[i] = true;
        } else if (s_cli_st[i] == CLI_CONNECTING &&
                   (FD_ISSET(s_cli_fd[i], &wfds) || FD_ISSET(s_cli_fd[i], &efds))) {
            ev_cli_wr[i] = true;
        }
    }
#else
    struct pollfd pfds[5 + CLI_IDX_COUNT];
    int map_kind[5 + CLI_IDX_COUNT];
    nfds_t nfds = 0u;

    /* map_kind: 0=auth_l, 1=auth_c, 2=rtp_udp, 3=rtp_tcp_l, 4=rtp_tcp_c, 10+i=cli[i] */
    if (s_auth_listen != BUS_INVALID_SOCK) {
        pfds[nfds].fd = s_auth_listen; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
        map_kind[nfds++] = 0;
    }
    if (s_auth_cli != BUS_INVALID_SOCK) {
        pfds[nfds].fd = s_auth_cli; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
        map_kind[nfds++] = 1;
    }
    if (s_rtp_udp != BUS_INVALID_SOCK) {
        pfds[nfds].fd = s_rtp_udp; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
        map_kind[nfds++] = 2;
    }
    if (s_rtp_tcp_listen != BUS_INVALID_SOCK) {
        pfds[nfds].fd = s_rtp_tcp_listen; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
        map_kind[nfds++] = 3;
    }
    if (s_rtp_tcp_cli != BUS_INVALID_SOCK) {
        pfds[nfds].fd = s_rtp_tcp_cli; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
        map_kind[nfds++] = 4;
    }
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        if (s_cli_fd[i] == BUS_INVALID_SOCK) continue;
        if (s_cli_st[i] == CLI_CONNECTED) {
            pfds[nfds].fd = s_cli_fd[i]; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
            map_kind[nfds++] = 10 + i;
        } else if (s_cli_st[i] == CLI_CONNECTING) {
            pfds[nfds].fd = s_cli_fd[i]; pfds[nfds].events = POLLOUT; pfds[nfds].revents = 0;
            map_kind[nfds++] = 10 + i;
        }
    }

    if (nfds == 0u) {
        if (wait_ms > 0u) iccoa_sleep_ms(wait_ms);
        return 0;
    }

    int prc = poll(pfds, nfds, (int)wait_ms);
    if (prc <= 0) {
        return 0;
    }
    for (nfds_t k = 0u; k < nfds; k++) {
        if (pfds[k].revents == 0) continue;
        int kind = map_kind[k];
        if (kind == 0)      ev_auth_listen    = true;
        else if (kind == 1) ev_auth_cli       = true;
        else if (kind == 2) ev_rtp_udp        = true;
        else if (kind == 3) ev_rtp_tcp_listen = true;
        else if (kind == 4) ev_rtp_tcp_cli    = true;
        else if (kind >= 10 && kind < 10 + CLI_IDX_COUNT) {
            int idx = kind - 10;
            if (s_cli_st[idx] == CLI_CONNECTED)  ev_cli_rd[idx] = true;
            if (s_cli_st[idx] == CLI_CONNECTING) ev_cli_wr[idx] = true;
        }
    }
#endif

    int processed = 0;
    bool fatal_disconnect = false;

    /* 1. Accept incoming AUTH (57209/TCP) FIRST so fast 2-3s phone reconnect supersedes
     *    any stale session sockets cleanly with zero stale-FD read or leak! */
    if (ev_auth_listen) {
        struct sockaddr_in peer_sa;
        memset(&peer_sa, 0, sizeof(peer_sa));
#ifdef _WIN32
        int peer_len = (int)sizeof(peer_sa);
#else
        socklen_t peer_len = (socklen_t)sizeof(peer_sa);
#endif
        bus_sock_t cli = accept(s_auth_listen, (struct sockaddr *)&peer_sa, &peer_len);
        if (cli != BUS_INVALID_SOCK) {
            bus_set_nonblock(cli);
            bus_tune_tcp(cli, 0u);

            char peer_str[64];
            peer_str[0] = '\0';
            if (inet_ntop(AF_INET, &peer_sa.sin_addr, peer_str, sizeof(peer_str)) == NULL) {
                snprintf(peer_str, sizeof(peer_str), "127.0.0.1");
            }

            open_evt_t closed_evts[CLI_IDX_COUNT + 1];
            size_t n_closed = 0u;
            bool had_prev = false;

            bus_lock(&bus->tx_lock);
            bus_lock(&bus->lock);
            if (bus->auth_confirmed || bus->rtp_tcp_client != BUS_INVALID_SOCK) {
                had_prev = true;
            }
            for (int i = 0; i < CLI_IDX_COUNT; i++) {
                if (bus->cli[i].fd != BUS_INVALID_SOCK || bus->cli[i].state != CLI_IDLE) {
                    had_prev = true;
                }
            }

            /* Close old AUTH / RTP TCP / all cli[] sockets and reset session state cleanly */
            bus_close_sock(&bus->auth_client);
            if (bus->rtp_tcp_client != BUS_INVALID_SOCK) {
                bus_close_sock(&bus->rtp_tcp_client);
                closed_evts[n_closed].port   = ICCOA_PORT_RTP;
                closed_evts[n_closed].vch_id = ICCOA_VCH_RTP;
                n_closed++;
            }
            for (int i = 0; i < CLI_IDX_COUNT; i++) {
                bool was_conn = (bus->cli[i].state == CLI_CONNECTED);
                bus_close_sock(&bus->cli[i].fd);
                bus->cli[i].state            = CLI_IDLE;
                bus->cli[i].attempt_start_ms = 0u;
                bus->cli[i].next_retry_ms    = 0u;
                bus->cli[i].retry_count      = 0u;
                if (was_conn && n_closed < ICCOA_ARRAY_LEN(closed_evts)) {
                    closed_evts[n_closed].port   = bus->cli[i].logical_port;
                    closed_evts[n_closed].vch_id = bus->cli[i].vch_id;
                    n_closed++;
                }
            }

            bus->auth_confirmed         = false;
            bus->control_ready          = false;
            bus->rtp_open_notified      = false;
            bus->watchdog_fired         = false;
            bus->fatal_connect_failed   = false;
            bus->fatal_disconnect_fired = false;
            bus->auth_client            = cli;
            bus->peer_connected         = true;
            bus->last_rx_ms             = iccoa_monotonic_ms();
            snprintf(bus->peer_ip, sizeof(bus->peer_ip), "%s", peer_str);
            bus_unlock(&bus->lock);
            bus_unlock(&bus->tx_lock);

            if (had_prev) {
                ICCOA_LOGI(TAG, "WIFI_DIRECT fast reconnect on AUTH(57209) from %s:%u -> closed prior session sockets (%u) & reset bus state",
                           peer_str, (unsigned)ntohs(peer_sa.sin_port), (unsigned)n_closed);
                if (bus->cbs.on_channel_close) {
                    for (size_t k = 0u; k < n_closed; k++) {
                        bus->cbs.on_channel_close(bus->cbs.user, closed_evts[k].port, closed_evts[k].vch_id);
                    }
                }
            } else {
                ICCOA_LOGI(TAG, "WIFI_DIRECT AUTH accepted from %s:%u",
                           peer_str, (unsigned)ntohs(peer_sa.sin_port));
            }
            if (bus->cbs.on_peer_connected) {
                bus->cbs.on_peer_connected(bus->cbs.user, peer_str);
            }
            if (bus->cbs.on_channel_open) {
                bus->cbs.on_channel_open(bus->cbs.user, ICCOA_PORT_AUTH,
                                         ICCOA_VCH_AUTH, ICCOA_MUX_MSG_TYPE_UCAR);
            }
            /* Return immediately so we never process stale snapshots of closed FDs */
            return 1;
        }
    }

    /* 2. Complete pending non-blocking outbound connects */
    open_evt_t done_opens[CLI_IDX_COUNT];
    size_t n_done_opens = 0u;
    now_ms = iccoa_monotonic_ms();

    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        if (!ev_cli_wr[i]) continue;
        int so_err = bus_get_so_error(s_cli_fd[i]);
        bus_lock(&bus->tx_lock);
        bus_lock(&bus->lock);
        wifi_cli_slot_t *sl = &bus->cli[i];
        if (sl->state == CLI_CONNECTING && sl->fd == s_cli_fd[i]) {
            if (so_err == 0) {
                sl->state       = CLI_CONNECTED;
                bus->last_rx_ms = now_ms;
                {
                    uint32_t rcvbuf = (sl->logical_port == ICCOA_PORT_MEDIA) ? ICCOA_CHAN_BUS_MEDIA_RCVBUF_BYTES : 0u;
                    bus_tune_tcp(sl->fd, rcvbuf);
                    if (sl->logical_port == ICCOA_PORT_MEDIA) {
                        bus_set_ip_tos(sl->fd, ICCOA_CHAN_BUS_TOS_AUDIO_EF);
                    }
                }
                done_opens[n_done_opens].port     = sl->logical_port;
                done_opens[n_done_opens].vch_id   = sl->vch_id;
                done_opens[n_done_opens].msg_type = sl->msg_type;
                n_done_opens++;
                ICCOA_LOGI(TAG, "WIFI_DIRECT connected %s:%u (logical port=%d, retries=%u)",
                           bus->peer_ip, (unsigned)sl->remote_port, (int)sl->logical_port,
                           (unsigned)sl->retry_count);
            } else {
                wifi_schedule_retry_locked(bus, sl, now_ms, so_err);
                if (bus->fatal_connect_failed) {
                    fatal_disconnect = true;
                }
            }
            processed = 1;
        }
        bus_unlock(&bus->lock);
        bus_unlock(&bus->tx_lock);
    }
    fire_open_events(bus, done_opens, n_done_opens);

    /* 3. Accept incoming RTP TCP (15550/TCP) connection from phone */
    if (ev_rtp_tcp_listen) {
        struct sockaddr_in peer_sa;
        memset(&peer_sa, 0, sizeof(peer_sa));
#ifdef _WIN32
        int peer_len = (int)sizeof(peer_sa);
#else
        socklen_t peer_len = (socklen_t)sizeof(peer_sa);
#endif
        bus_sock_t cli = accept(s_rtp_tcp_listen, (struct sockaddr *)&peer_sa, &peer_len);
        if (cli != BUS_INVALID_SOCK) {
            bus_set_nonblock(cli);
            bus_tune_tcp(cli, ICCOA_CHAN_BUS_RTP_RCVBUF_BYTES);
            bus_set_ip_tos(cli, ICCOA_CHAN_BUS_TOS_VIDEO_AF41);

            bool fire_rtp_open = false;
            bus_lock(&bus->tx_lock);
            bus_lock(&bus->lock);
            bus_close_sock(&bus->rtp_tcp_client);
            bus->rtp_tcp_client = cli;
            bus->last_rx_ms     = iccoa_monotonic_ms();
            if (!bus->rtp_open_notified) {
                bus->rtp_open_notified = true;
                fire_rtp_open          = true;
            }
            bus_unlock(&bus->lock);
            bus_unlock(&bus->tx_lock);

            ICCOA_LOGI(TAG, "WIFI_DIRECT RTP TCP(15550) accepted");
            if (fire_rtp_open && bus->cbs.on_channel_open) {
                bus->cbs.on_channel_open(bus->cbs.user, ICCOA_PORT_RTP,
                                         ICCOA_VCH_RTP, ICCOA_MUX_MSG_TYPE_RAW);
            }
            processed = 1;
        }
    }

    /* 4. v2.0.7 P0 Priority: Drain MEDIA (57229/TCP) audio BEFORE RTP (15550) video
     *    so video HW decode bursts NEVER starve incoming audio packets! */
    if (ev_cli_rd[CLI_IDX_MEDIA]) {
        wifi_dispatch_cli_rx(bus, CLI_IDX_MEDIA, s_cli_fd[CLI_IDX_MEDIA], &processed, &fatal_disconnect);
    }

    /* 5. Drain UDP RTP (15550/UDP) datagrams (lossless u16be framing for iccoa_mpegts_feed_rtp_tcp) */
    if (ev_rtp_udp) {
        for (int burst = 0; burst < 16; burst++) {
#ifdef _WIN32
            int n = recvfrom(s_rtp_udp, (char *)(bus->rx_buf + 2u), 65535, 0, NULL, NULL);
#else
            ssize_t rn = recvfrom(s_rtp_udp, bus->rx_buf + 2u, 65535u, 0, NULL, NULL);
            int n = (int)rn;
#endif
            if (n <= 0) {
                break;
            }
            uint64_t ts = iccoa_monotonic_ms();
            bool auto_frame = false;
            bus_lock(&bus->lock);
            bus->last_rx_ms = ts;
            bus->stats.rtp_udp_packets_rx++;
            bus->stats.frames_rx++;
            bus->stats.bytes_rx += (uint64_t)n;
            auto_frame = bus->wcfg.rtp_udp_auto_frame_u16be;
            bus_unlock(&bus->lock);

            if (bus->cbs.on_rtp_udp_packet) {
                bus->cbs.on_rtp_udp_packet(bus->cbs.user, bus->rx_buf + 2u, (size_t)n);
            }
            if (bus->cbs.on_channel_data) {
                if (auto_frame) {
                    iccoa_wr_be16(bus->rx_buf, (uint16_t)n);
                    bus->cbs.on_channel_data(bus->cbs.user, ICCOA_PORT_RTP, ICCOA_VCH_RTP,
                                             bus->rx_buf, (size_t)n + 2u);
                } else {
                    bus->cbs.on_channel_data(bus->cbs.user, ICCOA_PORT_RTP, ICCOA_VCH_RTP,
                                             bus->rx_buf + 2u, (size_t)n);
                }
            }
            processed = 1;
        }
    }

    /* 5. Read AUTH TCP data (note: peer closing AUTH after AuthConfirm is NORMAL!) */
    if (ev_auth_cli) {
        bool closed = false;
        if (wifi_handle_tcp_rx(bus, s_auth_cli, ICCOA_PORT_AUTH, ICCOA_VCH_AUTH, &closed) > 0) {
            processed = 1;
        }
        if (closed) {
            bool auth_ok = false;
            bool ctrl_up = false;
            bus_lock(&bus->tx_lock);
            bus_lock(&bus->lock);
            if (bus->auth_client == s_auth_cli) {
                bus_close_sock(&bus->auth_client);
            }
            auth_ok = bus->auth_confirmed;
            ctrl_up = (bus->cli[CLI_IDX_CONTROL].state == CLI_CONNECTED ||
                       bus->cli[CLI_IDX_CONTROL].state == CLI_CONNECTING);
            if (!auth_ok && !ctrl_up) {
                /* Pre-AuthConfirm close (e.g. S26U QUICK -> NEED_NORMAL -> immediate NORMAL):
                 * keep 57209 listener alive with zero gap and pause idle watchdog! */
                bus->peer_connected = false;
            }
            bus_unlock(&bus->lock);
            bus_unlock(&bus->tx_lock);

            if (bus->cbs.on_channel_close) {
                bus->cbs.on_channel_close(bus->cbs.user, ICCOA_PORT_AUTH, ICCOA_VCH_AUTH);
            }
            if (!auth_ok && !ctrl_up) {
                ICCOA_LOGI(TAG, "WIFI_DIRECT AUTH closed pre-AuthConfirm (e.g. QUICK->NEED_NORMAL) -> keeping 57209 listener alive");
            } else {
                ICCOA_LOGD(TAG, "WIFI_DIRECT AUTH socket closed cleanly post-AuthConfirm");
            }
        }
    }

    /* 6. Drain RTP TCP (15550/TCP) data (v2.0.8: bounded 16-read non-blocking loop prevents
     *    large video frames from stalling the 1MB 2.4GHz TCP receive window & jittering audio) */
    if (ev_rtp_tcp_cli) {
        bool closed = false;
        if (wifi_handle_tcp_rx(bus, s_rtp_tcp_cli, ICCOA_PORT_RTP, ICCOA_VCH_RTP, &closed) > 0) {
            processed = 1;
        }
        if (closed) {
            bus_lock(&bus->tx_lock);
            bus_lock(&bus->lock);
            if (bus->rtp_tcp_client == s_rtp_tcp_cli) {
                bus_close_sock(&bus->rtp_tcp_client);
            }
            bus_unlock(&bus->lock);
            bus_unlock(&bus->tx_lock);
            if (bus->cbs.on_channel_close) {
                bus->cbs.on_channel_close(bus->cbs.user, ICCOA_PORT_RTP, ICCOA_VCH_RTP);
            }
        }
    }

    /* 7. Read remaining connected outbound client sockets (CONTROL/SENSOR/RTSP/UIBC; MEDIA handled in step 4) */
    for (int i = 0; i < CLI_IDX_COUNT; i++) {
        if (i == CLI_IDX_MEDIA || !ev_cli_rd[i]) continue;
        wifi_dispatch_cli_rx(bus, i, s_cli_fd[i], &processed, &fatal_disconnect);
    }

    if (fatal_disconnect) {
        wifi_emit_fatal_disconnect(bus, ICCOA_ERR_IO);
        return ICCOA_ERR_IO;
    }
    return processed;
}

int iccoa_chan_bus_poll_once(iccoa_chan_bus_t *bus, uint32_t timeout_ms) {
    if (!bus) return ICCOA_ERR_INVAL;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_poll_once(bus->mux, timeout_ms);
    }
    if (bus->mode == ICCOA_XPORT_WIFI_DIRECT) {
        return wifi_poll_once(bus, timeout_ms);
    }
    if (timeout_ms > 0u) {
        iccoa_sleep_ms(timeout_ms);
    }
    return 0;
}

/* ============================================================================
 * 10. Watchdog & Stats Accessors
 * ============================================================================ */

int iccoa_chan_bus_check_watchdog(iccoa_chan_bus_t *bus, uint64_t now_ms) {
    if (!bus) return ICCOA_ERR_INVAL;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_check_watchdog(bus->mux, now_ms);
    }
    if (bus->mode != ICCOA_XPORT_WIFI_DIRECT) {
        return ICCOA_OK;
    }

    bool fire = false;
    bus_lock(&bus->lock);
    if (bus->watchdog_fired) {
        bus_unlock(&bus->lock);
        return ICCOA_ERR_TIMEOUT;
    }
    /* Only enforce idle timeout while a wireless peer session is actually active */
    bool session_active = bus->peer_connected || bus->auth_confirmed;
    if (session_active &&
        now_ms >= bus->last_rx_ms &&
        (now_ms - bus->last_rx_ms) >= (uint64_t)bus->idle_timeout_ms) {
        bus->watchdog_fired = true;
        bus->stats.watchdog_timeouts++;
        fire = true;
    }
    bus_unlock(&bus->lock);

    if (fire) {
        ICCOA_LOGW(TAG, "WIFI_DIRECT active session read idle watchdog expired (%ums)",
                   (unsigned)bus->idle_timeout_ms);
        if (!bus->suppress_disconnect && bus->cbs.on_disconnect) {
            bus->cbs.on_disconnect(bus->cbs.user, ICCOA_ERR_TIMEOUT);
        }
        return ICCOA_ERR_TIMEOUT;
    }
    return ICCOA_OK;
}

iccoa_mux_t *iccoa_chan_bus_get_mux(iccoa_chan_bus_t *bus) {
    if (!bus || bus->mode != ICCOA_XPORT_USB_AOA) return NULL;
    return bus->mux;
}

uint64_t iccoa_chan_bus_get_last_rx_ms(iccoa_chan_bus_t *bus) {
    if (!bus) return 0u;
    if (bus->mode == ICCOA_XPORT_USB_AOA && bus->mux) {
        return iccoa_mux_get_last_rx_ms(bus->mux);
    }
    bus_lock(&bus->lock);
    uint64_t v = bus->last_rx_ms;
    bus_unlock(&bus->lock);
    return v;
}

void iccoa_chan_bus_get_stats(iccoa_chan_bus_t *bus, iccoa_chan_bus_stats_t *out) {
    if (!bus || !out) return;
    bus_lock(&bus->lock);
    *out = bus->stats;
    out->mode = bus->mode;
    iccoa_mux_t *mux = bus->mux;
    bus_unlock(&bus->lock);
    if (mux) {
        iccoa_mux_get_stats(mux, &out->usb_mux);
        out->frames_rx         = out->usb_mux.frames_rx;
        out->frames_tx         = out->usb_mux.frames_tx;
        out->bytes_rx          = out->usb_mux.bytes_rx;
        out->bytes_tx          = out->usb_mux.bytes_tx;
        out->watchdog_timeouts = out->usb_mux.watchdog_timeouts;
    }
}
